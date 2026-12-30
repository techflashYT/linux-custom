// SPDX-License-Identifier: GPL-2.0-only
/*
 * Clocksource and sched_clock for the Nintendo 3DS
 *
 * The ARM11 MPCore has no global timer, and the 3DS has no other one that the
 * ARM11 can use, so run CPU0's watchdog in timer mode as a free-running
 * counter. It has to be accessed through CPU0's alias of the private memory
 * region (PERIPHBASE + 0x720), so that all CPUs read the same counter.
 */

#include <linux/clk.h>
#include <linux/clocksource.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/sched_clock.h>

#define WDT_LOAD	0x00
#define WDT_COUNTER	0x04
#define WDT_CONTROL	0x08
#define WDT_DISABLE	0x14

#define WDT_CONTROL_ENABLE	BIT(0)
#define WDT_CONTROL_AUTORELOAD	BIT(1)

static void __iomem *ctr_counter;

static u64 notrace ctr_sched_clock_read(void)
{
	return ~readl_relaxed(ctr_counter);
}

static int __init ctr_timer_init(struct device_node *np)
{
	void __iomem *base;
	struct clk *clk;
	unsigned long rate;
	int ret;

	base = of_iomap(np, 0);
	if (!base)
		return -ENXIO;

	clk = of_clk_get(np, 0);
	if (IS_ERR(clk)) {
		ret = PTR_ERR(clk);
		goto err_unmap;
	}

	ret = clk_prepare_enable(clk);
	if (ret)
		goto err_put;

	rate = clk_get_rate(clk);

	/* leave watchdog mode, this can't be done through the control register */
	writel_relaxed(0x12345678, base + WDT_DISABLE);
	writel_relaxed(0x87654321, base + WDT_DISABLE);

	writel_relaxed(0, base + WDT_CONTROL);
	writel_relaxed(0xffffffff, base + WDT_LOAD);
	writel_relaxed(WDT_CONTROL_ENABLE | WDT_CONTROL_AUTORELOAD,
		       base + WDT_CONTROL);

	ctr_counter = base + WDT_COUNTER;

	ret = clocksource_mmio_init(ctr_counter, "3ds-wdt", rate, 300, 32,
				    clocksource_mmio_readl_down);
	if (ret)
		goto err_disable;

	sched_clock_register(ctr_sched_clock_read, 32, rate);

	return 0;

err_disable:
	writel_relaxed(0, base + WDT_CONTROL);
	clk_disable_unprepare(clk);
err_put:
	clk_put(clk);
err_unmap:
	iounmap(base);
	return ret;
}
TIMER_OF_DECLARE(ctr_timer, "nintendo,3ds-wdt-timer", ctr_timer_init);
