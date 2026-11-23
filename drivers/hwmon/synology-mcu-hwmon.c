// SPDX-License-Identifier: GPL-2.0-only
/*
 * Fan control through the Synology NAS board microcontroller
 */

#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/hwmon.h>
#include <linux/math.h>
#include <linux/minmax.h>
#include <linux/mfd/synology-mcu.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/thermal.h>

#define SYNOLOGY_MCU_DUTY_MAX	99
#define SYNOLOGY_MCU_PWM_MAX	255

struct synology_mcu_hwmon {
	struct synology_mcu *mcu;
	struct mutex lock; /* guards user_duty and state */
	unsigned int user_duty;
	unsigned int state;
	unsigned int max_state;
	u32 *levels;
	struct fwnode_handle *fan_node;
};

/* The fan runs at the higher of pwm1 and the cooling state's level. */
static int synology_mcu_hwmon_update(struct synology_mcu_hwmon *hwm)
{
	unsigned int duty = hwm->user_duty;
	char cmd[] = "W20V00";

	lockdep_assert_held(&hwm->lock);

	if (hwm->levels)
		duty = max(duty, hwm->levels[hwm->state]);

	cmd[4] = '0' + duty / 10;
	cmd[5] = '0' + duty % 10;

	return synology_mcu_write(hwm->mcu, cmd);
}

static int synology_mcu_hwmon_read(struct device *dev,
				   enum hwmon_sensor_types type,
				   u32 attr, int channel, long *val)
{
	struct synology_mcu_hwmon *hwm = dev_get_drvdata(dev);

	if (type != hwmon_pwm || attr != hwmon_pwm_input)
		return -EOPNOTSUPP;

	guard(mutex)(&hwm->lock);

	*val = DIV_ROUND_CLOSEST(hwm->user_duty * SYNOLOGY_MCU_PWM_MAX,
				 SYNOLOGY_MCU_DUTY_MAX);

	return 0;
}

static int synology_mcu_hwmon_write(struct device *dev,
				    enum hwmon_sensor_types type,
				    u32 attr, int channel, long val)
{
	struct synology_mcu_hwmon *hwm = dev_get_drvdata(dev);
	unsigned int old;
	int ret;

	if (type != hwmon_pwm || attr != hwmon_pwm_input)
		return -EOPNOTSUPP;

	if (val < 0 || val > SYNOLOGY_MCU_PWM_MAX)
		return -EINVAL;

	guard(mutex)(&hwm->lock);

	old = hwm->user_duty;
	hwm->user_duty = DIV_ROUND_CLOSEST(val * SYNOLOGY_MCU_DUTY_MAX,
					   SYNOLOGY_MCU_PWM_MAX);

	ret = synology_mcu_hwmon_update(hwm);
	if (ret)
		hwm->user_duty = old;

	return ret;
}

static umode_t synology_mcu_hwmon_is_visible(const void *data,
					     enum hwmon_sensor_types type,
					     u32 attr, int channel)
{
	if (type == hwmon_pwm && attr == hwmon_pwm_input)
		return 0644;

	return 0;
}

static const struct hwmon_ops synology_mcu_hwmon_ops = {
	.is_visible = synology_mcu_hwmon_is_visible,
	.read = synology_mcu_hwmon_read,
	.write = synology_mcu_hwmon_write,
};

static const struct hwmon_channel_info * const synology_mcu_hwmon_info[] = {
	HWMON_CHANNEL_INFO(pwm, HWMON_PWM_INPUT),
	NULL
};

static const struct hwmon_chip_info synology_mcu_hwmon_chip_info = {
	.ops = &synology_mcu_hwmon_ops,
	.info = synology_mcu_hwmon_info,
};

static int synology_mcu_hwmon_get_max_state(struct thermal_cooling_device *cdev,
					    unsigned long *state)
{
	struct synology_mcu_hwmon *hwm = cdev->devdata;

	*state = hwm->max_state;

	return 0;
}

static int synology_mcu_hwmon_get_cur_state(struct thermal_cooling_device *cdev,
					    unsigned long *state)
{
	struct synology_mcu_hwmon *hwm = cdev->devdata;

	guard(mutex)(&hwm->lock);

	*state = hwm->state;

	return 0;
}

static int synology_mcu_hwmon_set_cur_state(struct thermal_cooling_device *cdev,
					    unsigned long state)
{
	struct synology_mcu_hwmon *hwm = cdev->devdata;
	unsigned int old;
	int ret;

	if (state > hwm->max_state)
		return -EINVAL;

	guard(mutex)(&hwm->lock);

	if (state == hwm->state)
		return 0;

	old = hwm->state;
	hwm->state = state;

	ret = synology_mcu_hwmon_update(hwm);
	if (ret)
		hwm->state = old;

	return ret;
}

static const struct thermal_cooling_device_ops synology_mcu_hwmon_cooling_ops = {
	.get_max_state = synology_mcu_hwmon_get_max_state,
	.get_cur_state = synology_mcu_hwmon_get_cur_state,
	.set_cur_state = synology_mcu_hwmon_set_cur_state,
};

static void synology_mcu_hwmon_put_fan_node(void *data)
{
	fwnode_handle_put(data);
}

static int synology_mcu_hwmon_get_levels(struct device *dev,
					 struct synology_mcu_hwmon *hwm)
{
	struct fwnode_handle *fwnode;
	int num, i, ret;

	fwnode = device_get_named_child_node(dev->parent, "fan-0");
	if (!fwnode)
		return 0;

	ret = devm_add_action_or_reset(dev, synology_mcu_hwmon_put_fan_node, fwnode);
	if (ret)
		return ret;

	hwm->fan_node = fwnode;

	num = fwnode_property_count_u32(fwnode, "cooling-levels");
	if (num <= 0)
		return dev_err_probe(dev, num ? : -EINVAL,
				     "failed to count 'cooling-levels'\n");

	hwm->levels = devm_kcalloc(dev, num, sizeof(*hwm->levels), GFP_KERNEL);
	if (!hwm->levels)
		return -ENOMEM;

	ret = fwnode_property_read_u32_array(fwnode, "cooling-levels",
					     hwm->levels, num);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read 'cooling-levels'\n");

	for (i = 0; i < num; i++) {
		if (hwm->levels[i] > SYNOLOGY_MCU_DUTY_MAX)
			return dev_err_probe(dev, -EINVAL,
					     "cooling level %d above %d %%\n",
					     i, SYNOLOGY_MCU_DUTY_MAX);
	}

	hwm->max_state = num - 1;

	return 0;
}

static int synology_mcu_hwmon_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct thermal_cooling_device *cdev;
	struct synology_mcu_hwmon *hwm;
	struct device *hwmon;
	int ret;

	hwm = devm_kzalloc(dev, sizeof(*hwm), GFP_KERNEL);
	if (!hwm)
		return -ENOMEM;

	hwm->mcu = dev_get_drvdata(dev->parent);

	ret = devm_mutex_init(dev, &hwm->lock);
	if (ret)
		return ret;

	ret = synology_mcu_hwmon_get_levels(dev, hwm);
	if (ret)
		return ret;

	/* Full speed until userspace or the thermal core asks for less */
	hwm->user_duty = SYNOLOGY_MCU_DUTY_MAX;
	hwm->state = hwm->max_state;

	scoped_guard(mutex, &hwm->lock) {
		ret = synology_mcu_hwmon_update(hwm);
		if (ret)
			return dev_err_probe(dev, ret, "failed to set the fan duty\n");
	}

	hwmon = devm_hwmon_device_register_with_info(dev, "synology_mcu", hwm,
						     &synology_mcu_hwmon_chip_info,
						     NULL);
	if (IS_ERR(hwmon))
		return dev_err_probe(dev, PTR_ERR(hwmon),
				     "failed to register hwmon device\n");

	if (!IS_ENABLED(CONFIG_THERMAL) || !hwm->levels)
		return 0;

	cdev = devm_thermal_of_cooling_device_register(dev, to_of_node(hwm->fan_node),
						       "synology-mcu-fan", hwm,
						       &synology_mcu_hwmon_cooling_ops);
	if (IS_ERR(cdev))
		return dev_err_probe(dev, PTR_ERR(cdev),
				     "failed to register cooling device\n");

	return 0;
}

static const struct platform_device_id synology_mcu_hwmon_id[] = {
	{ "synology-mcu-hwmon" },
	{ }
};
MODULE_DEVICE_TABLE(platform, synology_mcu_hwmon_id);

static struct platform_driver synology_mcu_hwmon_driver = {
	.probe = synology_mcu_hwmon_probe,
	.id_table = synology_mcu_hwmon_id,
	.driver = {
		.name = "synology-mcu-hwmon",
	},
};
module_platform_driver(synology_mcu_hwmon_driver);

MODULE_DESCRIPTION("Synology board microcontroller fan driver");
MODULE_LICENSE("GPL");
