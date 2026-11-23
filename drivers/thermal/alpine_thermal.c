// SPDX-License-Identifier: GPL-2.0-only
/*
 * Annapurna Labs Alpine (V1) SoC thermal sensor
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/math.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/thermal.h>

#include "thermal_hwmon.h"

#define ALPINE_THERMAL_STATIC_CONFIG		0x0
#define ALPINE_THERMAL_POWER_DOWN		BIT(4)
#define ALPINE_THERMAL_ENABLE			BIT(5)

#define ALPINE_THERMAL_DYNAMIC_CONFIG		0x8
#define ALPINE_THERMAL_KEEP_RUNNING		BIT(1)

#define ALPINE_THERMAL_STATUS			0xc
#define ALPINE_THERMAL_RESULT			GENMASK(11, 0)
#define ALPINE_THERMAL_VALID			BIT(15)
#define ALPINE_THERMAL_INIT_DONE		BIT(29)
#define ALPINE_THERMAL_PWR_OK			BIT(30)

/* mC = RESULT * 352300 / 4096 - 115400, from the vendor V1 constants */
#define ALPINE_THERMAL_SLOPE_MC			352300
#define ALPINE_THERMAL_OFFSET_MC		115400

#define ALPINE_THERMAL_READY_TIMEOUT_US		1000
#define ALPINE_THERMAL_VALID_POLL_US		1000
#define ALPINE_THERMAL_VALID_TIMEOUT_US		50000

struct alpine_thermal {
	void __iomem *base;
};

static int alpine_thermal_raw_to_mc(u32 raw)
{
	return (int)DIV_ROUND_CLOSEST(raw * ALPINE_THERMAL_SLOPE_MC, 4096) -
	       ALPINE_THERMAL_OFFSET_MC;
}

static int alpine_thermal_get_temp(struct thermal_zone_device *tz, int *temp)
{
	struct alpine_thermal *priv = thermal_zone_device_priv(tz);
	u32 status;
	int ret;

	/* VALID clears on read, so RESULT is taken from the read that saw it */
	ret = readl_poll_timeout(priv->base + ALPINE_THERMAL_STATUS, status,
				 status & ALPINE_THERMAL_VALID,
				 ALPINE_THERMAL_VALID_POLL_US,
				 ALPINE_THERMAL_VALID_TIMEOUT_US);
	if (ret)
		return ret;

	*temp = alpine_thermal_raw_to_mc(FIELD_GET(ALPINE_THERMAL_RESULT, status));

	return 0;
}

static const struct thermal_zone_device_ops alpine_thermal_ops = {
	.get_temp = alpine_thermal_get_temp,
};

static void alpine_thermal_update(void __iomem *base, u32 clear, u32 set)
{
	u32 val = readl(base + ALPINE_THERMAL_STATIC_CONFIG);

	writel((val & ~clear) | set, base + ALPINE_THERMAL_STATIC_CONFIG);
}

static void alpine_thermal_power_down(void *data)
{
	struct alpine_thermal *priv = data;
	void __iomem *base = priv->base;

	writel(0, base + ALPINE_THERMAL_DYNAMIC_CONFIG);
	alpine_thermal_update(base, ALPINE_THERMAL_ENABLE,
			      ALPINE_THERMAL_POWER_DOWN);
}

static int alpine_thermal_power_up(struct device *dev, void __iomem *base)
{
	u32 ready = ALPINE_THERMAL_PWR_OK | ALPINE_THERMAL_INIT_DONE;
	u32 status;
	int ret;

	alpine_thermal_update(base, ALPINE_THERMAL_POWER_DOWN, 0);
	alpine_thermal_update(base, 0, ALPINE_THERMAL_ENABLE);

	ret = readl_poll_timeout(base + ALPINE_THERMAL_STATUS, status,
				 (status & ready) == ready, 5,
				 ALPINE_THERMAL_READY_TIMEOUT_US);
	if (ret)
		return dev_err_probe(dev, ret, "sensor did not power up\n");

	writel(ALPINE_THERMAL_KEEP_RUNNING, base + ALPINE_THERMAL_DYNAMIC_CONFIG);

	return 0;
}

static int alpine_thermal_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct alpine_thermal *priv;
	struct thermal_zone_device *tz;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(priv->base))
		return PTR_ERR(priv->base);

	ret = alpine_thermal_power_up(dev, priv->base);
	if (ret)
		return ret;

	ret = devm_add_action_or_reset(dev, alpine_thermal_power_down, priv);
	if (ret)
		return ret;

	tz = devm_thermal_of_zone_register(dev, 0, priv, &alpine_thermal_ops);
	if (IS_ERR(tz))
		return dev_err_probe(dev, PTR_ERR(tz),
				     "failed to register thermal zone\n");

	devm_thermal_add_hwmon_sysfs(dev, tz);

	return 0;
}

static const struct of_device_id alpine_thermal_of_match[] = {
	{ .compatible = "al,alpine-thermal" },
	{ }
};
MODULE_DEVICE_TABLE(of, alpine_thermal_of_match);

static struct platform_driver alpine_thermal_driver = {
	.probe = alpine_thermal_probe,
	.driver = {
		.name = "alpine-thermal",
		.of_match_table = alpine_thermal_of_match,
	},
};
module_platform_driver(alpine_thermal_driver);

MODULE_DESCRIPTION("Annapurna Labs Alpine thermal sensor driver");
MODULE_LICENSE("GPL");
