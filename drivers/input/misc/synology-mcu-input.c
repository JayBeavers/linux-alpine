// SPDX-License-Identifier: GPL-2.0-only
/*
 * Buttons and buzzer on the Synology NAS board microcontroller
 */

#include <linux/container_of.h>
#include <linux/device.h>
#include <linux/input.h>
#include <linux/mfd/synology-mcu.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/platform_device.h>
#include <linux/workqueue.h>

struct synology_mcu_input {
	struct synology_mcu *mcu;
	struct input_dev *input;
	struct notifier_block nb;
	struct work_struct beep_work;
	unsigned int beep_code;
};

/* The MCU reports a press as one byte, with no release. */
static int synology_mcu_input_notify(struct notifier_block *nb,
				     unsigned long event, void *data)
{
	struct synology_mcu_input *idev =
		container_of(nb, struct synology_mcu_input, nb);
	unsigned int code;

	switch (event) {
	case SYNOLOGY_MCU_EVENT_POWER_BUTTON:
		code = KEY_POWER;
		break;
	case SYNOLOGY_MCU_EVENT_RESET_BUTTON:
		code = KEY_RESTART;
		break;
	default:
		return NOTIFY_DONE;
	}

	input_report_key(idev->input, code, 1);
	input_sync(idev->input);
	input_report_key(idev->input, code, 0);
	input_sync(idev->input);

	return NOTIFY_OK;
}

static void synology_mcu_input_beep_work(struct work_struct *work)
{
	struct synology_mcu_input *idev =
		container_of(work, struct synology_mcu_input, beep_work);

	/* The MCU times the beep: '2' is short, '3' long. */
	synology_mcu_write(idev->mcu,
			   READ_ONCE(idev->beep_code) == SND_TONE ? "3" : "2");
}

static int synology_mcu_input_event(struct input_dev *input, unsigned int type,
				    unsigned int code, int value)
{
	struct synology_mcu_input *idev = input_get_drvdata(input);

	if (type != EV_SND || (code != SND_BELL && code != SND_TONE))
		return -EOPNOTSUPP;

	if (value < 0)
		return -EINVAL;

	if (!value)
		return 0;

	WRITE_ONCE(idev->beep_code, code);
	schedule_work(&idev->beep_work);

	return 0;
}

static void synology_mcu_input_close(struct input_dev *input)
{
	struct synology_mcu_input *idev = input_get_drvdata(input);

	cancel_work_sync(&idev->beep_work);
}

static int synology_mcu_input_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct synology_mcu_input *idev;
	struct input_dev *input;
	int ret;

	idev = devm_kzalloc(dev, sizeof(*idev), GFP_KERNEL);
	if (!idev)
		return -ENOMEM;

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;

	idev->mcu = dev_get_drvdata(dev->parent);
	idev->input = input;
	INIT_WORK(&idev->beep_work, synology_mcu_input_beep_work);

	input->name = "synology-mcu";
	input->phys = "synology-mcu/input0";
	input->id.bustype = BUS_HOST;
	input->event = synology_mcu_input_event;
	input->close = synology_mcu_input_close;
	input_set_drvdata(input, idev);

	input_set_capability(input, EV_KEY, KEY_POWER);
	input_set_capability(input, EV_KEY, KEY_RESTART);
	input_set_capability(input, EV_SND, SND_BELL);
	input_set_capability(input, EV_SND, SND_TONE);

	ret = input_register_device(input);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register input device\n");

	idev->nb.notifier_call = synology_mcu_input_notify;

	ret = devm_synology_mcu_register_notifier(dev, idev->mcu, &idev->nb);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register MCU notifier\n");

	return 0;
}

static const struct platform_device_id synology_mcu_input_id[] = {
	{ "synology-mcu-input" },
	{ }
};
MODULE_DEVICE_TABLE(platform, synology_mcu_input_id);

static struct platform_driver synology_mcu_input_driver = {
	.probe = synology_mcu_input_probe,
	.id_table = synology_mcu_input_id,
	.driver = {
		.name = "synology-mcu-input",
	},
};
module_platform_driver(synology_mcu_input_driver);

MODULE_DESCRIPTION("Synology board microcontroller input driver");
MODULE_LICENSE("GPL");
