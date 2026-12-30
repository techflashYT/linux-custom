// SPDX-License-Identifier: GPL-2.0-or-later
/*
 *  Nintendo 3DS Secure Digital Host Controller driver
 *
 *  Copyright (C) 2021 Santiago Herrera
 *
 *  Based on toshsd.c, copyright (C) 2014 Ondrej Zary and 2007 Richard Betts
 */

#define DRIVER_NAME	"3ds-sdhc"
#define pr_fmt(fmt) DRIVER_NAME ": " fmt

#include <linux/io.h>
#include <linux/of.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/mutex.h>
#include <linux/device.h>
#include <linux/module.h>
#include <linux/mmc/mmc.h>
#include <linux/mmc/host.h>
#include <linux/mmc/sdio.h>
#include <linux/dmaengine.h>
#include <linux/interrupt.h>
#include <linux/pm_runtime.h>
#include <linux/scatterlist.h>
#include <linux/dma-mapping.h>
#include <linux/dma-direction.h>
#include <linux/platform_device.h>
#include <linux/mod_devicetable.h>

#include "ctr_sdhc.h"

enum {
	DMABUF_UNMAPPED = 1,
	DMABUF_MAPPED = 2,
};

#define SDHC_ERRMASK \
	(SDHC_ERR_BAD_CMD | SDHC_ERR_CRC_FAIL | SDHC_ERR_STOP_BIT | \
	 SDHC_ERR_DATATIMEOUT | SDHC_ERR_TX_OVERFLOW | SDHC_ERR_RX_UNDERRUN | \
	 SDHC_ERR_CMD_TIMEOUT | SDHC_ERR_ILLEGAL_ACC)

#define SDHC_IRQMASK \
	(SDHC_STAT_CARDREMOVE | SDHC_STAT_CARDINSERT | \
	 SDHC_STAT_DATA_END | \
	 SDHC_ERRMASK | SDHC_STAT_CMDRESPEND)

#define SDHC_DEFAULT_CARDOPT \
	(SDHC_CARD_OPTION_RETRIES(14) | \
	SDHC_CARD_OPTION_TIMEOUT(14) | \
	SDHC_CARD_OPTION_NOC2) // maximum timeouts and a magic bit

// freeze the CLK pin when inactive if running above 10MHz
#define SDHC_CLKFREEZE_THRESHOLD	(10000000)

// largest transfer; also the size of the bounce buffer for unaligned ones
#define CTR_SDHC_MAX_REQ_SIZE	(128 * 1024)
#define CTR_SDHC_MAX_SEGS	32

#define ctr_sdhc_reg16_set(h, o, v)	iowrite16((v), (h)->regs + (o))
#define ctr_sdhc_reg32_set(h, o, v)	iowrite32((v), (h)->regs + (o))

#define ctr_sdhc_reg16_get(h, o)	ioread16((h)->regs + (o))
#define ctr_sdhc_reg32_get(h, o)	ioread32((h)->regs + (o))

static int ctr_sdhc_reset(struct ctr_sdhc *host)
{
	u32 stat;
	u16 portsel;

	/* reset controller */
	ctr_sdhc_reg16_set(host, SDHC_SOFTRESET, 0);
	ctr_sdhc_reg16_set(host, SDHC_SOFTRESET, 1);

	/*
	 * select the socket the card is actually wired to: the TMIO core
	 * reports port 0 in SIGSTATE (bit 5) and port 1 on the alternate
	 * SIGSTATE_A (bit 10). On the 3DS SD slot the card sits on port 1.
	 */
	stat = ctr_sdhc_reg32_get(host, SDHC_IRQ_STAT);
	/* the card is detected on the alternate (port 1) card-detect signal
	 * on this unit, so route commands/data there */
	portsel = (!(stat & SDHC_STAT_CARDPRESENT) &&
		   (stat & SDHC_STAT_CARDPRESENT_A)) ? 1 : 0;
	dev_dbg(host->dev, "reset: IRQ_STAT=%08X selecting port %d\n",
		stat, portsel);

	/* clear registers */
	ctr_sdhc_reg16_set(host, SDHC_CARD_PORTSEL, portsel);
	ctr_sdhc_reg16_set(host, SDHC_CARD_CLKCTL, 0);
	ctr_sdhc_reg32_set(host, SDHC_ERROR_STATUS, 0);
	ctr_sdhc_reg16_set(host, SDHC_STOP_INTERNAL, 0);

	ctr_sdhc_reg16_set(host, SDHC_DATA16_BLK_CNT, 0);
	ctr_sdhc_reg16_set(host, SDHC_DATA16_BLK_LEN, 0);

	ctr_sdhc_reg16_set(host, SDHC_DATA32_BLK_CNT, 0);
	ctr_sdhc_reg16_set(host, SDHC_DATA32_BLK_LEN, 0);

	/* always use the 32bit FIFO (DMA data path) */
	ctr_sdhc_reg16_set(host, SDHC_DATA_CTL, SDHC_DATA_CTL_WORD_FIFO_EN);
	ctr_sdhc_reg16_set(host, SDHC_DATA32_CTL,
			   SDHC_DATA32_CTL_WORD_FIFO_EN |
			   SDHC_DATA32_CTL_WORD_FIFO_CLR);

	/* set interrupt masks */
	ctr_sdhc_reg32_set(host, SDHC_IRQ_MASK, ~SDHC_IRQMASK);
	ctr_sdhc_reg32_set(host, SDHC_IRQ_STAT, ~SDHC_IRQMASK);

	ctr_sdhc_reg16_set(host, SDHC_CARD_OPTION, SDHC_DEFAULT_CARDOPT);
	return 0;
}

static int ctr_sdhc_set_clk_opt(struct ctr_sdhc *host, u16 clk, u16 opt)
{
	ctr_sdhc_reg16_set(host, SDHC_CARD_CLKCTL, clk);
	ctr_sdhc_reg16_set(host, SDHC_CARD_OPTION, opt);
	return 0;
}

static int ctr_sdhc_send_cmdarg(struct ctr_sdhc *host, u16 cmd, u32 arg)
{
	ctr_sdhc_reg32_set(host, SDHC_CMD_PARAM, arg);
	ctr_sdhc_reg16_set(host, SDHC_CMD, cmd);
	return 0;
}

static int ctr_sdhc_set_blk_len_cnt(struct ctr_sdhc *host, u16 len, u16 cnt)
{
	ctr_sdhc_reg16_set(host, SDHC_DATA16_BLK_LEN, len);
	ctr_sdhc_reg16_set(host, SDHC_DATA16_BLK_CNT, cnt);

	ctr_sdhc_reg16_set(host, SDHC_DATA32_BLK_LEN, len);
	ctr_sdhc_reg16_set(host, SDHC_DATA32_BLK_CNT, cnt);
	return 0;
}

static int ctr_sdhc_get_resp(struct ctr_sdhc *host, u32 *resp, unsigned n)
{
	int i;
	for (i = 0; i < n; i++)
		resp[i] = ctr_sdhc_reg32_get(host, SDHC_CMD_RESPONSE + (i * 4));
	return 0;
}

static int ctr_sdhc_stop_internal_set(struct ctr_sdhc *host, u16 val)
{
	ctr_sdhc_reg16_set(host, SDHC_STOP_INTERNAL, val);
	return 0;
}

static u32 ctr_sdhc_irqstat_get(struct ctr_sdhc *host)
{
	return ctr_sdhc_reg32_get(host, SDHC_IRQ_STAT);
}

static int ctr_sdhc_irqstat_ack(struct ctr_sdhc *host, u32 ack)
{
	ctr_sdhc_reg32_set(host, SDHC_IRQ_STAT, ~ack);
	return 0;
}

static int ctr_sdhc_irqmask_set(struct ctr_sdhc *host, u32 mask)
{
	ctr_sdhc_reg32_set(host, SDHC_IRQ_MASK, mask);
	return 0;
}

/*
 * Arm or disarm delivery of the in-band SDIO (DAT1) card interrupt. Gates it
 * with both controls nocash uses: CARD_IRQ_CTL bit0 enables DAT1 detection and
 * CARD_IRQ_MASK bit0 (1 = masked) gates delivery. Disarming has to actually
 * drop the controller's output to the GIC - the line is level-triggered, so a
 * still-asserted source would re-fire the moment genirq unmasks it - hence we
 * turn off detection as well as masking. Caller holds sdio_lock.
 */
static void ctr_sdhc_sdioirq_arm(struct ctr_sdhc *host, bool armed)
{
	u16 ctl = ctr_sdhc_reg16_get(host, SDHC_CARD_IRQ_CTL);

	if (armed)
		ctl |= 1;
	else
		ctl &= ~1;
	ctr_sdhc_reg16_set(host, SDHC_CARD_IRQ_CTL, ctl);
	ctr_sdhc_reg16_set(host, SDHC_CARD_IRQ_MASK, armed ? 0xfffe : 0xffff);
}

static void __ctr_sdhc_set_ios(struct ctr_sdhc *host, struct mmc_ios *ios)
{
	u16 clk_ctl, card_opt;

	if (ios->clock) {
		unsigned int clkdiv = clk_get_rate(host->sdclk) / ios->clock;

		// get the divider that best achieves the desired clkrate
		clk_ctl = (clkdiv <= 1) ? 0 : (roundup_pow_of_two(clkdiv) / 4);

		clk_ctl |= SDHC_CARD_CLKCTL_PIN_ENABLE;

		if (ios->clock >= SDHC_CLKFREEZE_THRESHOLD)
			clk_ctl |= SDHC_CARD_CLKCTL_PIN_FREEZE;
	} else {
		// power off the clock entirely
		clk_ctl = 0;
	}

	switch (ios->bus_width) {
	default:
		dev_err(host->dev, "invalid bus width %d\n", ios->bus_width);
		return;
	case MMC_BUS_WIDTH_1:
		card_opt = SDHC_DEFAULT_CARDOPT | SDHC_CARD_OPTION_1BIT;
		break;
	case MMC_BUS_WIDTH_4:
		card_opt = SDHC_DEFAULT_CARDOPT | SDHC_CARD_OPTION_4BIT;
		break;
	}

	if (ios->power_mode == MMC_POWER_OFF)
		clk_ctl = 0; // force-disable the clock altogether

	/* set the desired clock divider and card option config */
	ctr_sdhc_set_clk_opt(host, clk_ctl, card_opt);
	mdelay(10);
}

static void ctr_sdhc_unmap_data(struct ctr_sdhc *host, struct mmc_data *data)
{
	if (!host->bounced)
		dma_unmap_sg(host->dma_chan->device->dev, data->sg,
			     data->sg_len, mmc_get_dma_dir(data));
}

static void ctr_sdhc_check_done(struct ctr_sdhc *host, int err)
{
	struct mmc_request *mrq;
	unsigned long flags;
	u32 stat, expected;

	/*
	 * The three DONE bits are raised from two contexts (threaded IRQ +
	 * DMA callback), so the check-and-complete has to be serialised: done
	 * under done_lock so a request is completed exactly once, never twice
	 * (which corrupts the MMC core) and never zero times.
	 */
	spin_lock_irqsave(&host->done_lock, flags);

	mrq = host->mrq;
	stat = atomic_read(&host->stat);
	if (!mrq || (stat & SDHC_FULL_DONE)) {
		spin_unlock_irqrestore(&host->done_lock, flags);
		return;
	}

	expected = SDHC_CMD_DONE |
		(mrq->data ? (SDHC_SD_DONE | SDHC_DMAC_DONE) : 0);

	/*
	 * Complete once all expected bits are set; tolerate extra bits. An exact
	 * match wrongly hangs if the controller raises a stray flag (e.g. it
	 * asserts DATA_END on long R2 responses like CMD2/CMD9, setting SD_DONE
	 * on a command with no data phase).
	 */
	if ((stat & expected) != expected && err >= 0) {
		spin_unlock_irqrestore(&host->done_lock, flags);
		return;
	}

	atomic_or(SDHC_FULL_DONE, &host->stat); // mark as fully processed

	if (err < 0 && mrq->cmd)
		mrq->cmd->error = err;

	host->mrq = NULL;

	spin_unlock_irqrestore(&host->done_lock, flags);

	/*
	 * Done outside done_lock and safe because we own the request
	 * (SDHC_FULL_DONE claimed above): on error a pending DMA may still be
	 * outstanding, tear it down; on a successful bounced read, copy the
	 * freshly DMA'd data into the request.
	 */
	if (mrq->data) {
		struct mmc_data *data = mrq->data;

		if (err < 0)
			dmaengine_terminate_async(host->dma_chan);

		ctr_sdhc_unmap_data(host, data);

		if (err >= 0 && host->bounced && (data->flags & MMC_DATA_READ))
			sg_copy_from_buffer(data->sg, data->sg_len,
					    host->bounce,
					    (size_t)data->blksz * data->blocks);
	}

	mmc_request_done(host->mmc, mrq);
}

static void ctr_sdhc_respend_irq(struct ctr_sdhc *host, u32 irqstat)
{
	struct mmc_request *mrq = host->mrq;
	struct mmc_command *cmd;

	if (!mrq)
		return;

	cmd = mrq->cmd;

	if (!(irqstat & SDHC_STAT_CMDRESPEND))
		return;

	if (!cmd) {
		dev_err(host->dev, "spurious CMD IRQ: got end of response "
			"but no command is active\n");
		return;
	}

	if (cmd->flags & MMC_RSP_PRESENT) {
		/* use the response captured in hard-IRQ context */
		u32 *respbuf = host->hardirq_resp;

		if (cmd->flags & MMC_RSP_136) { /* 136bit response, fill 32 */
			u32 *resp = cmd->resp;

			resp[0] = (respbuf[3] << 8) | (respbuf[2] >> 24);
			resp[1] = (respbuf[2] << 8) | (respbuf[1] >> 24);
			resp[2] = (respbuf[1] << 8) | (respbuf[0] >> 24);
			resp[3] = respbuf[0] << 8;
		} else { /* plain 32 bit response */
			cmd->resp[0] = respbuf[0];
		}
	}

	dev_dbg(host->dev, "command IRQ complete %d %d %x\n", cmd->opcode,
		cmd->error, cmd->flags);

	atomic_or(SDHC_CMD_DONE, &host->stat);
}

static int ctr_sdhc_card_hotplug_irq(struct ctr_sdhc *host, u32 irqstat)
{
	if (irqstat & SDHC_STAT_CARDREMOVE)
		dev_dbg(host->dev, "card removed\n");
	else if (irqstat & SDHC_STAT_CARDINSERT)
		dev_dbg(host->dev, "card inserted\n");
	else
		return 0;

	/* finish any pending requests and do a full hw reset */
	ctr_sdhc_reset(host);
	if (!(irqstat & SDHC_STAT_CARDPRESENT)) {
		ctr_sdhc_check_done(host, -ENOMEDIUM);
	}
	mmc_detect_change(host->mmc, 1);
	return 1;
}

static void ctr_sdhc_dataend_irq(struct ctr_sdhc *host, u32 irqstat)
{
	if (irqstat & SDHC_STAT_DATA_END) {
		// mark the SD data xfer as done
		atomic_or(SDHC_SD_DONE, &host->stat);
	}
}

/*
 * Hard-IRQ handler: runs immediately when the controller raises the IRQ, so it
 * captures the command response while it is still valid (the response
 * registers appear to only hold data briefly after the response arrives - a
 * delayed threaded read gets all zeroes). The heavy lifting stays in the
 * thread below.
 */
static irqreturn_t ctr_sdhc_irq_primary(int irq, void *data)
{
	struct ctr_sdhc *host = data;

	host->hardirq_resp[0] = ctr_sdhc_reg32_get(host, SDHC_CMD_RESPONSE);
	host->hardirq_resp[1] = ctr_sdhc_reg32_get(host, SDHC_CMD_RESPONSE + 4);
	host->hardirq_resp[2] = ctr_sdhc_reg32_get(host, SDHC_CMD_RESPONSE + 8);
	host->hardirq_resp[3] = ctr_sdhc_reg32_get(host, SDHC_CMD_RESPONSE + 12);

	return IRQ_WAKE_THREAD;
}

static irqreturn_t ctr_sdhc_irq_thread(int irq, void *data)
{
	struct ctr_sdhc *host = data;
	u32 irqstat;
	int loops = 0;

	mutex_lock(&host->lock);

	/*
	 * Drain the controller status in a loop. The IRQ line is level-style
	 * (asserted while any status bit is set) but wired as EDGE_RISING at
	 * the GIC, so a status bit that sets after we ack - without the line
	 * dipping low - raises no fresh edge and its event would be lost,
	 * hanging the request. Looping until the status reads clear catches
	 * bits that appear while we are still processing.
	 */
	while ((irqstat = (ctr_sdhc_irqstat_get(host) & SDHC_IRQMASK)) != 0) {
		int error = 0;

		dev_dbg(host->dev, "IRQ status: %x\n", irqstat);
		ctr_sdhc_irqstat_ack(host, irqstat);

		if (++loops > 64) {
			dev_err(host->dev, "stuck IRQ (status %08X), bailing\n",
				irqstat);
			break;
		}

		/* handle any pending hotplug events */
		if (ctr_sdhc_card_hotplug_irq(host, irqstat))
			continue;

		/* nothing else to do without an active request */
		if (host->mrq == NULL)
			continue;

		if (irqstat & SDHC_ERR_CMD_TIMEOUT) {
			/* timeouts are expected during probing (e.g. CMD5 on a
			 * non-SDIO card), so don't log them */
			error = -ETIMEDOUT;
		} else if (irqstat & SDHC_ERR_CRC_FAIL) {
			error = -EILSEQ;
		} else if (irqstat & SDHC_ERRMASK) {
			dev_err(host->dev, "buffer error: %08X\n",
				irqstat & SDHC_ERRMASK);
			error = -EIO;
		}

		if (error) {
			/*
			 * Complete with the error immediately instead of leaving
			 * the request pending until the MMC core's software
			 * timeout fires (check_done records the error).
			 */
			ctr_sdhc_check_done(host, error);
			continue;
		}

		ctr_sdhc_respend_irq(host, irqstat);
		ctr_sdhc_dataend_irq(host, irqstat);
		ctr_sdhc_check_done(host, 0);
	}

	mutex_unlock(&host->lock);
	return IRQ_HANDLED;
}


/** Set clock and power state */
static void ctr_sdhc_set_ios(struct mmc_host *mmc, struct mmc_ios *ios)
{
	struct ctr_sdhc *host = mmc_priv(mmc);
	mutex_lock(&host->lock);
	__ctr_sdhc_set_ios(host, ios);
	mutex_unlock(&host->lock);
}


/** Write-Protect & Card Detect handling */
static int ctr_sdhc_get_ro(struct mmc_host *mmc)
{
	struct ctr_sdhc *host = mmc_priv(mmc);
	return !(ctr_sdhc_irqstat_get(host) & SDHC_STAT_WRITEPROT);
}

static int ctr_sdhc_get_cd(struct mmc_host *mmc)
{
	struct ctr_sdhc *host = mmc_priv(mmc);
	u32 stat = ctr_sdhc_irqstat_get(host);
	int present = !!(stat &
		(SDHC_STAT_CARDPRESENT | SDHC_STAT_CARDPRESENT_A));

	dev_dbg(host->dev, "get_cd: IRQ_STAT=%08X present=%d\n",
		stat, present);
	return present;
}

static void ctr_sdhc_dma_callback(void *async_param)
{
	struct ctr_sdhc *host = async_param;
	struct mmc_data *data;
	unsigned long flags;

	/*
	 * Read the active request under done_lock - the threaded IRQ handler may
	 * be completing and clearing host->mrq concurrently. The callback only
	 * fires on completion, so treat the transfer as successful.
	 */
	spin_lock_irqsave(&host->done_lock, flags);
	data = host->mrq ? host->mrq->data : NULL;
	if (data) {
		data->bytes_xfered = data->blocks * data->blksz;
		data->error = 0;
	}
	spin_unlock_irqrestore(&host->done_lock, flags);

	if (!data)
		return;

	atomic_or(SDHC_DMAC_DONE, &host->stat);
	ctr_sdhc_check_done(host, 0);
}


/** Data and command request issuing */
static bool ctr_sdhc_needs_bounce(struct mmc_data *data)
{
	struct scatterlist *sg;
	int i;

	/* a partial cache line can't be safely shared with a DMA transfer */
	for_each_sg(data->sg, sg, data->sg_len, i)
		if (!IS_ALIGNED(sg->offset | sg->length, ARCH_DMA_MINALIGN))
			return true;

	return false;
}

static int ctr_sdhc_start_data(struct ctr_sdhc *host, struct mmc_data *data)
{
	struct dma_slave_config dmacfg = {};
	struct dma_chan *dma = host->dma_chan;
	size_t len = (size_t)data->blksz * data->blocks;
	int nents;

	if (len > CTR_SDHC_MAX_REQ_SIZE) {
		dev_err(host->dev, "transfer of %zu B is too large\n", len);
		return -EINVAL;
	}

	dmacfg.direction = (data->flags & MMC_DATA_WRITE) ?
			   DMA_MEM_TO_DEV : DMA_DEV_TO_MEM;
	dmacfg.src_addr_width = DMA_SLAVE_BUSWIDTH_4_BYTES;
	dmacfg.dst_addr_width = DMA_SLAVE_BUSWIDTH_4_BYTES;
	dmacfg.src_maxburst = 256 / 4;
	dmacfg.dst_maxburst = 256 / 4;
	dmacfg.src_addr = host->fifo_addr;
	dmacfg.dst_addr = host->fifo_addr;
	dmaengine_slave_config(dma, &dmacfg);

	host->bounced = ctr_sdhc_needs_bounce(data);
	if (host->bounced) {
		if (data->flags & MMC_DATA_WRITE)
			sg_copy_to_buffer(data->sg, data->sg_len,
					  host->bounce, len);

		host->txdesc = dmaengine_prep_slave_single(dma,
				host->bounce_dma, len, dmacfg.direction,
				DMA_PREP_INTERRUPT);
	} else {
		nents = dma_map_sg(dma->device->dev, data->sg, data->sg_len,
				   mmc_get_dma_dir(data));
		if (!nents)
			return -ENOMEM;

		host->txdesc = dmaengine_prep_slave_sg(dma, data->sg, nents,
				dmacfg.direction, DMA_PREP_INTERRUPT);
	}

	if (!host->txdesc) {
		dev_err(host->dev,
			"failed to create DMA transfer descriptor\n");
		ctr_sdhc_unmap_data(host, data);
		return -ENOMEM;
	}

	host->txdesc->callback = ctr_sdhc_dma_callback;
	host->txdesc->callback_param = host;

	ctr_sdhc_set_blk_len_cnt(host, data->blksz, data->blocks);

	host->dma_cookie = dmaengine_submit(host->txdesc);
	dma_async_issue_pending(dma);
	return 0;
}

static int ctr_sdhc_start_request(struct ctr_sdhc *host,
				struct mmc_request *mrq)
{
	u16 cmd_reg;
	int err, cmd_op;
	struct mmc_data *data = mrq->data;
	struct mmc_command *cmd = mrq->cmd;

	cmd_op = cmd->opcode;
	cmd_reg = cmd_op;

	atomic_set(&host->stat, 0);

	if (cmd_op == MMC_STOP_TRANSMISSION) {
		/*
		 * the hardware supports automatically issuing a
		 * STOP_TRANSMISSION command, so do it and
		 * fake the response to make it look fine
		 */
		unsigned long flags;

		ctr_sdhc_stop_internal_set(host, SDHC_STOP_INTERNAL_ISSUE);

		cmd->resp[0] = cmd->opcode;
		cmd->resp[1] = 0;
		cmd->resp[2] = 0;
		cmd->resp[3] = 0;

		/*
		 * Clear the active request before completing it - this path
		 * fakes the response and never reaches check_done, so without
		 * this host->mrq stays set and every later request gets -EBUSY.
		 */
		spin_lock_irqsave(&host->done_lock, flags);
		host->mrq = NULL;
		spin_unlock_irqrestore(&host->done_lock, flags);

		mmc_request_done(host->mmc, mrq);
		return 0;
	}

	switch (mmc_resp_type(cmd)) {
	case MMC_RSP_NONE:
		cmd_reg |= SDHC_CMDRSP_NONE;
		break;
	case MMC_RSP_R1:
		cmd_reg |= SDHC_CMDRSP_R1;
		break;
	case MMC_RSP_R1B:
		cmd_reg |= SDHC_CMDRSP_R1B;
		break;
	case MMC_RSP_R2:
		cmd_reg |= SDHC_CMDRSP_R2;
		break;
	case MMC_RSP_R3:
		cmd_reg |= SDHC_CMDRSP_R3;
		break;
	default:
		dev_err(host->dev, "Unknown response type %d\n",
			mmc_resp_type(cmd));
		break;
	}

	/* handle SDIO and APP_CMD cmd bits */
	switch(cmd_op) {
	case SD_IO_RW_DIRECT:
	case SD_IO_RW_EXTENDED:
		cmd_reg |= SDHC_CMD_SECURE;
		break;
	case MMC_APP_CMD:
		cmd_reg |= SDHC_CMDTYPE_APP;
		break;
	default:
		break;
	}

	/* start the data transfer if needed */
	if (data) {
		cmd_reg |= SDHC_CMD_DATA_XFER;

		if (data->blocks > 1) {
			err = ctr_sdhc_stop_internal_set(host,
				SDHC_STOP_INTERNAL_ENABLE);
			if (err)
				return err;

			cmd_reg |= SDHC_CMD_DATA_MULTI;
		}

		if (data->flags & MMC_DATA_READ)
			cmd_reg |= SDHC_CMD_DATA_READ;

		err = ctr_sdhc_start_data(host, data);
		if (err)
			return err;
	}

	dev_dbg(host->dev, "send cmd: %d arg %08X\n", cmd->opcode, cmd->arg);

	return ctr_sdhc_send_cmdarg(host, cmd_reg, cmd->arg);
}

static void ctr_sdhc_request(struct mmc_host *mmc, struct mmc_request *mrq)
{
	struct mmc_command *cmd = mrq->cmd;
	struct ctr_sdhc *host = mmc_priv(mmc);

	mutex_lock(&host->lock);
	/*
	 * A soldered, non-removable SDIO card (the AR6014 WiFi) may never assert
	 * the controller's card-present bit, so only gate on card-detect for
	 * genuinely removable hosts - otherwise every command is rejected with
	 * -ENOMEDIUM and the card never enumerates.
	 */
	if (!(mmc->caps & MMC_CAP_NONREMOVABLE) && ctr_sdhc_get_cd(mmc) <= 0) {
		/* card not present, immediately return an error */
		cmd->error = -ENOMEDIUM;
	} else if (host->mrq != NULL) {
		/* already another request in progrsss */
		cmd->error = -EBUSY;
	} else {
		host->mrq = mrq;
		cmd->error = ctr_sdhc_start_request(host, mrq);
		if (cmd->error)
			host->mrq = NULL;
	}

	if (cmd->error) {
		// finish early if there was an error during setup
		mmc_request_done(mmc, mrq);
	}
	mutex_unlock(&host->lock);
}


/*
 * In-band SDIO IRQ support (DAT1 card interrupt, the second GIC line).
 *
 * The card holds DAT1 low until the SDIO function driver (ath6kl) services
 * the interrupt, which the mmc core does asynchronously from sdio_irq_work.
 * If we left the controller IRQ enabled across that window it would fire
 * continuously (the storm that forced polling before), so this uses the
 * MMC_CAP2_SDIO_IRQ_NOTHREAD model: the hard handler masks the card IRQ and
 * signals the core, and ack_sdio_irq re-arms it once the function is serviced.
 */
static irqreturn_t ctr_sdhc_sdio_irq(int irq, void *data)
{
	struct ctr_sdhc *host = data;
	u16 stat;

	spin_lock(&host->sdio_lock);
	stat = ctr_sdhc_reg16_get(host, SDHC_CARD_IRQ_STAT);
	if (!(stat & 1)) {
		spin_unlock(&host->sdio_lock);
		return IRQ_NONE;
	}

	/* disarm before acking, or DAT1-still-low immediately re-triggers */
	ctr_sdhc_sdioirq_arm(host, false);
	ctr_sdhc_reg16_set(host, SDHC_CARD_IRQ_STAT, stat & ~1);
	spin_unlock(&host->sdio_lock);

	sdio_signal_irq(host->mmc);
	return IRQ_HANDLED;
}

static void ctr_sdhc_enable_sdio_irq(struct mmc_host *mmc, int enable)
{
	struct ctr_sdhc *host = mmc_priv(mmc);
	unsigned long flags;

	spin_lock_irqsave(&host->sdio_lock, flags);
	ctr_sdhc_sdioirq_arm(host, enable);
	spin_unlock_irqrestore(&host->sdio_lock, flags);
}

static void ctr_sdhc_ack_sdio_irq(struct mmc_host *mmc)
{
	struct ctr_sdhc *host = mmc_priv(mmc);
	unsigned long flags;

	/*
	 * Just re-arm. The card IRQ line is level-triggered, so if the card is
	 * still (or again) asserting DAT1 the interrupt simply re-fires once we
	 * unmask - no need to poll the status and re-signal by hand.
	 */
	spin_lock_irqsave(&host->sdio_lock, flags);
	ctr_sdhc_sdioirq_arm(host, true);
	spin_unlock_irqrestore(&host->sdio_lock, flags);
}

static const struct mmc_host_ops ctr_sdhc_ops = {
	.request	= ctr_sdhc_request,
	.set_ios	= ctr_sdhc_set_ios,
	.get_ro		= ctr_sdhc_get_ro,
	.get_cd		= ctr_sdhc_get_cd,
	.enable_sdio_irq = ctr_sdhc_enable_sdio_irq,
	.ack_sdio_irq	= ctr_sdhc_ack_sdio_irq,
};

static int ctr_sdhc_probe(struct platform_device *pdev)
{
	int err;
	struct clk *sdclk;
	struct device *dev;
	struct mmc_host *mmc;
	unsigned long clkrate;
	struct ctr_sdhc *host;

	dev = &pdev->dev;

	sdclk = devm_clk_get(dev, NULL);
	if (IS_ERR(sdclk)) {
		dev_err(dev, "no clock provided\n");
		return PTR_ERR(sdclk);
	}

	err = clk_prepare_enable(sdclk);
	if (err)
		return err;

	clkrate = clk_get_rate(sdclk);
	if (!clkrate)
		return -EINVAL;

	mmc = devm_mmc_alloc_host(dev, sizeof(struct ctr_sdhc));
	if (!mmc)
		return -ENOMEM;

	host = mmc_priv(mmc);
	platform_set_drvdata(pdev, host);

	/* set up host data */
	if (of_property_read_u32(dev->of_node, "fifo-addr", &host->fifo_addr))
		return -EINVAL;

	host->dev = dev;
	host->mmc = mmc;
	host->sdclk = sdclk;

	host->dma_chan = dma_request_chan(dev, "fifo");
	if (IS_ERR(host->dma_chan)) {
		dev_err(dev, "failed to get DMA channel\n");
		err = PTR_ERR(host->dma_chan);
		return err;
	}

	host->regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(host->regs)) {
		err = PTR_ERR(host->regs);
		goto free_dmachan;
	}

	/* uncached staging buffer for transfers that can't be DMA'd directly */
	host->bounce = dmam_alloc_coherent(dev, CTR_SDHC_MAX_REQ_SIZE,
					   &host->bounce_dma, GFP_KERNEL);
	if (!host->bounce) {
		dev_err(dev, "failed to allocate DMA bounce buffer\n");
		err = -ENOMEM;
		goto free_dmachan;
	}

	mmc->ops = &ctr_sdhc_ops;
	mmc->caps = MMC_CAP_4_BIT_DATA | MMC_CAP_MMC_HIGHSPEED |
		    MMC_CAP_SD_HIGHSPEED | MMC_CAP_SDIO_IRQ;
	/*
	 * The in-band SDIO IRQ is delivered on its own GIC line and serviced
	 * out of line by the mmc core; use the no-thread model so the hard
	 * handler can mask the card IRQ until ack_sdio_irq re-arms it, which
	 * is what keeps it from storming (see ctr_sdhc_sdio_irq).
	 */
	mmc->caps2 = MMC_CAP2_SDIO_IRQ_NOTHREAD;
	mmc->ocr_avail = MMC_VDD_32_33 | MMC_VDD_33_34;

	mmc->max_blk_size = 0x200;
	mmc->max_blk_count = CTR_SDHC_MAX_REQ_SIZE / mmc->max_blk_size;

	mmc->f_max = clkrate / 2;
	mmc->f_min = clkrate / 512;

	mmc->max_segs = CTR_SDHC_MAX_SEGS;
	mmc->max_seg_size = CTR_SDHC_MAX_REQ_SIZE;
	mmc->max_req_size = CTR_SDHC_MAX_REQ_SIZE;

	err = mmc_of_parse(mmc);
	if (err < 0)
		goto free_dmachan;

	mutex_init(&host->lock);
	spin_lock_init(&host->done_lock);
	spin_lock_init(&host->sdio_lock);

	ctr_sdhc_reset(host);

	err = devm_request_threaded_irq(dev, platform_get_irq(pdev, 0),
					ctr_sdhc_irq_primary, ctr_sdhc_irq_thread,
					IRQF_ONESHOT, dev_name(dev), host);
	if (err)
		return err;

	/*
	 * The DAT1 card interrupt (second GIC line): a light hard handler that
	 * masks and hands off to the mmc core (see ctr_sdhc_sdio_irq).
	 */
	err = devm_request_irq(dev, platform_get_irq(pdev, 1),
			       ctr_sdhc_sdio_irq, 0, dev_name(dev), host);
	if (err)
		return err;

	mmc_add_host(mmc);
	pm_suspend_ignore_children(&pdev->dev, 1);
	return 0;

free_dmachan:
	dma_release_channel(host->dma_chan);
	return err;
}

static const struct of_device_id ctr_sdhc_of_match[] = {
	{ .compatible = "nintendo," DRIVER_NAME },
	{},
};
MODULE_DEVICE_TABLE(of, ctr_sdhc_of_match);

static struct platform_driver ctr_sdhc_driver = {
	.probe = ctr_sdhc_probe,

	.driver = {
		.name = DRIVER_NAME,
		.owner = THIS_MODULE,
		.of_match_table = of_match_ptr(ctr_sdhc_of_match),
	},
};

module_platform_driver(ctr_sdhc_driver);

MODULE_DESCRIPTION("Nintendo 3DS SDHC driver");
MODULE_AUTHOR("Santiago Herrera");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:" DRIVER_NAME);
