// SPDX-License-Identifier: GPL-2.0-only
/*
 * Power and status LEDs on the Synology NAS board microcontroller
 */

#include <linux/cleanup.h>
#include <linux/container_of.h>
#include <linux/device.h>
#include <linux/leds.h>
#include <linux/mfd/synology-mcu.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>

/* Nominal hardware blink period; the MCU fixes it. */
#define SYNOLOGY_MCU_LED_BLINK_MS	500

enum synology_mcu_led_mode {
	SYNOLOGY_MCU_LED_OFF,
	SYNOLOGY_MCU_LED_ON,
	SYNOLOGY_MCU_LED_BLINK,
};

struct synology_mcu_leds;

struct synology_mcu_led {
	struct led_classdev cdev;
	struct synology_mcu_leds *leds;
	enum synology_mcu_led_mode mode;
};

struct synology_mcu_leds {
	struct synology_mcu *mcu;
	struct mutex lock; /* guards the LED modes */
	struct synology_mcu_led power;
	struct synology_mcu_led green;
	struct synology_mcu_led orange;
};

static struct synology_mcu_led *cdev_to_led(struct led_classdev *cdev)
{
	return container_of(cdev, struct synology_mcu_led, cdev);
}

static bool synology_mcu_led_blink_ok(unsigned long *delay_on,
				      unsigned long *delay_off)
{
	if ((*delay_on || *delay_off) &&
	    (*delay_on != SYNOLOGY_MCU_LED_BLINK_MS ||
	     *delay_off != SYNOLOGY_MCU_LED_BLINK_MS))
		return false;

	*delay_on = SYNOLOGY_MCU_LED_BLINK_MS;
	*delay_off = SYNOLOGY_MCU_LED_BLINK_MS;

	return true;
}

static int synology_mcu_power_led_update(struct synology_mcu_leds *leds)
{
	static const char * const cmd[] = {
		[SYNOLOGY_MCU_LED_OFF] = "6",
		[SYNOLOGY_MCU_LED_ON] = "4",
		[SYNOLOGY_MCU_LED_BLINK] = "5",
	};

	return synology_mcu_write(leds->mcu, cmd[leds->power.mode]);
}

/* Green and orange share one lamp; orange, the alert colour, wins. */
static int synology_mcu_status_led_update(struct synology_mcu_leds *leds)
{
	static const char * const orange[] = {
		[SYNOLOGY_MCU_LED_ON] = ":",
		[SYNOLOGY_MCU_LED_BLINK] = ";",
	};
	static const char * const green[] = {
		[SYNOLOGY_MCU_LED_OFF] = "7",
		[SYNOLOGY_MCU_LED_ON] = "8",
		[SYNOLOGY_MCU_LED_BLINK] = "9",
	};

	if (leds->orange.mode != SYNOLOGY_MCU_LED_OFF)
		return synology_mcu_write(leds->mcu, orange[leds->orange.mode]);

	return synology_mcu_write(leds->mcu, green[leds->green.mode]);
}

static int synology_mcu_led_update(struct synology_mcu_led *led)
{
	if (led == &led->leds->power)
		return synology_mcu_power_led_update(led->leds);

	return synology_mcu_status_led_update(led->leds);
}

static int synology_mcu_led_set(struct led_classdev *cdev,
				enum led_brightness brightness)
{
	struct synology_mcu_led *led = cdev_to_led(cdev);

	guard(mutex)(&led->leds->lock);

	/* Leave hardware blinking alone while the LED stays lit */
	if (brightness && led->mode == SYNOLOGY_MCU_LED_BLINK)
		return 0;

	led->mode = brightness ? SYNOLOGY_MCU_LED_ON : SYNOLOGY_MCU_LED_OFF;

	return synology_mcu_led_update(led);
}

static int synology_mcu_led_blink_set(struct led_classdev *cdev,
				      unsigned long *delay_on,
				      unsigned long *delay_off)
{
	struct synology_mcu_led *led = cdev_to_led(cdev);

	guard(mutex)(&led->leds->lock);

	if (!synology_mcu_led_blink_ok(delay_on, delay_off)) {
		/* The LED core blinks in software instead; end a hardware blink */
		if (led->mode == SYNOLOGY_MCU_LED_BLINK) {
			led->mode = SYNOLOGY_MCU_LED_ON;
			synology_mcu_led_update(led);
		}
		return -EINVAL;
	}

	led->mode = SYNOLOGY_MCU_LED_BLINK;

	return synology_mcu_led_update(led);
}

static int synology_mcu_led_register(struct device *dev,
				     struct synology_mcu_leds *leds,
				     struct synology_mcu_led *led,
				     const char *name,
				     enum synology_mcu_led_mode mode)
{
	led->leds = leds;
	led->mode = mode;
	led->cdev.name = name;
	led->cdev.max_brightness = 1;
	led->cdev.brightness = mode == SYNOLOGY_MCU_LED_ON;
	led->cdev.brightness_set_blocking = synology_mcu_led_set;
	led->cdev.blink_set = synology_mcu_led_blink_set;

	return devm_led_classdev_register(dev, &led->cdev);
}

static int synology_mcu_leds_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct synology_mcu_leds *leds;
	int ret;

	leds = devm_kzalloc(dev, sizeof(*leds), GFP_KERNEL);
	if (!leds)
		return -ENOMEM;

	leds->mcu = dev_get_drvdata(dev->parent);

	ret = devm_mutex_init(dev, &leds->lock);
	if (ret)
		return ret;

	ret = synology_mcu_led_register(dev, leds, &leds->power, "blue:power",
					SYNOLOGY_MCU_LED_ON);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register power LED\n");

	/* The status LED keeps the MCU's boot pattern until first set. */
	ret = synology_mcu_led_register(dev, leds, &leds->green, "green:status",
					SYNOLOGY_MCU_LED_OFF);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register green status LED\n");

	ret = synology_mcu_led_register(dev, leds, &leds->orange, "orange:status",
					SYNOLOGY_MCU_LED_OFF);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register orange status LED\n");

	guard(mutex)(&leds->lock);

	return synology_mcu_power_led_update(leds);
}

static const struct platform_device_id synology_mcu_leds_id[] = {
	{ "synology-mcu-leds" },
	{ }
};
MODULE_DEVICE_TABLE(platform, synology_mcu_leds_id);

static struct platform_driver synology_mcu_leds_driver = {
	.probe = synology_mcu_leds_probe,
	.id_table = synology_mcu_leds_id,
	.driver = {
		.name = "synology-mcu-leds",
	},
};
module_platform_driver(synology_mcu_leds_driver);

MODULE_DESCRIPTION("Synology board microcontroller LED driver");
MODULE_LICENSE("GPL");
