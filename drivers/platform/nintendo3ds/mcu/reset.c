// SPDX-License-Identifier: GPL-2.0
/*
 * ctr/reset.c
 *
 * Copyright (C) 2026 Michael "Techflash" Garofalo
 */

#define DRIVER_NAME "3dsmcu-reset"
#define pr_fmt(fmt) DRIVER_NAME ": " fmt

#include <linux/of.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/reboot.h>
#include <linux/regmap.h>
#include <linux/property.h>
#include <linux/mod_devicetable.h>
#include <linux/platform_device.h>

#define CTR_MCU_RESET_REBOOT	BIT(2)

struct ctr_reset {
	struct regmap *map;
	u32 io_addr;
};

static int ctr_reset_restart(struct sys_off_data *data)
{
	struct ctr_reset *reset = data->cb_data;
	int err;

	err = regmap_write(reset->map, reset->io_addr, CTR_MCU_RESET_REBOOT);
	if (err)
		pr_emerg("failed to request reboot: %d\n", err);

	return NOTIFY_DONE;
}

static int ctr_reset_probe(struct platform_device *pdev)
{
	struct device *dev;
	struct ctr_reset *reset;

	dev = &pdev->dev;
	if (!dev->parent)
		return -ENODEV;

	reset = devm_kzalloc(dev, sizeof(*reset), GFP_KERNEL);
	if (!reset)
		return -ENOMEM;

	reset->map = dev_get_regmap(dev->parent, NULL);
	if (!reset->map)
		return -ENODEV;

	if (of_property_read_u32(dev->of_node, "reg", &reset->io_addr))
		return -EINVAL;

	return devm_register_sys_off_handler(dev, SYS_OFF_MODE_RESTART,
					     SYS_OFF_PRIO_DEFAULT,
					     ctr_reset_restart, reset);
}

static const struct of_device_id ctr_reset_of_match[] = {
	{ .compatible = "nintendo," DRIVER_NAME },
	{}
};
MODULE_DEVICE_TABLE(of, ctr_reset_of_match);

static struct platform_driver ctr_reset_driver = {
	.probe = ctr_reset_probe,

	.driver = {
		.name = DRIVER_NAME,
		.of_match_table = ctr_reset_of_match,
	},
};
module_platform_driver(ctr_reset_driver);

MODULE_DESCRIPTION("Nintendo 3DS MCU reboot driver");
MODULE_AUTHOR("Michael \"Techflash\" Garofalo");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:" DRIVER_NAME);
