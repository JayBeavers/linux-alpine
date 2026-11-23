// SPDX-License-Identifier: GPL-2.0-only
/*
 * Core driver for the board microcontroller of Synology NAS devices,
 * which takes single-character commands on a UART and never replies.
 */

#include <linux/cleanup.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/export.h>
#include <linux/mfd/core.h>
#include <linux/mfd/synology-mcu.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/property.h>
#include <linux/reboot.h>
#include <linux/serdev.h>
#include <linux/string.h>

#define SYNOLOGY_MCU_BAUD_RATE		9600
#define SYNOLOGY_MCU_TIMEOUT		HZ
#define SYNOLOGY_MCU_POWER_OFF_WAIT_MS	5000

#define SYNOLOGY_MCU_CMD_POWER_OFF	"1"

/**
 * struct synology_mcu - Synology board microcontroller
 *
 * @serdev:	Underlying serdev device
 * @lock:	Serialises writes against power-off
 * @notifier:	Chain told about the bytes the MCU sends on its own
 * @off:	The power-off command has been sent; no further writes
 */
struct synology_mcu {
	struct serdev_device *serdev;
	struct mutex lock; /* serialises writes and power-off */
	struct blocking_notifier_head notifier;
	bool off;
};

static int __synology_mcu_write(struct synology_mcu *mcu, const char *cmd)
{
	size_t len = strlen(cmd);
	ssize_t ret;

	lockdep_assert_held(&mcu->lock);

	if (mcu->off)
		return -ESHUTDOWN;

	ret = serdev_device_write(mcu->serdev, (const u8 *)cmd, len,
				  SYNOLOGY_MCU_TIMEOUT);
	if (ret < 0)
		return ret;

	return ret == len ? 0 : -EIO;
}

/**
 * synology_mcu_write - Send a command to the MCU
 * @mcu:	MCU handle
 * @cmd:	NUL-terminated command string
 *
 * Return: 0 on success, a negative errno otherwise.
 */
int synology_mcu_write(struct synology_mcu *mcu, const char *cmd)
{
	guard(mutex)(&mcu->lock);

	return __synology_mcu_write(mcu, cmd);
}
EXPORT_SYMBOL_GPL(synology_mcu_write);

struct synology_mcu_notifier {
	struct synology_mcu *mcu;
	struct notifier_block *nb;
};

static void synology_mcu_notifier_release(struct device *dev, void *res)
{
	struct synology_mcu_notifier *n = res;

	blocking_notifier_chain_unregister(&n->mcu->notifier, n->nb);
}

/**
 * devm_synology_mcu_register_notifier - Receive the MCU's event bytes
 * @dev:	Device whose lifetime bounds the registration
 * @mcu:	MCU handle
 * @nb:		Notifier, called in process context with the byte as action
 *
 * Return: 0 on success, a negative errno otherwise.
 */
int devm_synology_mcu_register_notifier(struct device *dev,
					struct synology_mcu *mcu,
					struct notifier_block *nb)
{
	struct synology_mcu_notifier *n;
	int ret;

	n = devres_alloc(synology_mcu_notifier_release, sizeof(*n), GFP_KERNEL);
	if (!n)
		return -ENOMEM;

	ret = blocking_notifier_chain_register(&mcu->notifier, nb);
	if (ret) {
		devres_free(n);
		return ret;
	}

	n->mcu = mcu;
	n->nb = nb;
	devres_add(dev, n);

	return 0;
}
EXPORT_SYMBOL_GPL(devm_synology_mcu_register_notifier);

static size_t synology_mcu_receive_buf(struct serdev_device *serdev,
				       const u8 *buf, size_t size)
{
	struct synology_mcu *mcu = serdev_device_get_drvdata(serdev);
	struct device *dev = &serdev->dev;
	size_t i;

	for (i = 0; i < size; i++) {
		switch (buf[i]) {
		case SYNOLOGY_MCU_EVENT_POWER_BUTTON:
		case SYNOLOGY_MCU_EVENT_RESET_BUTTON:
			blocking_notifier_call_chain(&mcu->notifier, buf[i], NULL);
			break;
		case 'f':
			dev_warn(dev, "event 'f', possibly a fan fault\n");
			break;
		case 'g':
			dev_notice(dev, "event 'g', meaning unknown\n");
			break;
		default:
			dev_warn_ratelimited(dev, "unexpected byte 0x%02x\n", buf[i]);
			break;
		}
	}

	return size;
}

static const struct serdev_device_ops synology_mcu_serdev_ops = {
	.receive_buf = synology_mcu_receive_buf,
	.write_wakeup = serdev_device_write_wakeup,
};

/* Runs after device_shutdown() with interrupts still on, so serdev works. */
static int synology_mcu_power_off_prepare(struct sys_off_data *data)
{
	struct synology_mcu *mcu = data->cb_data;
	int ret;

	guard(mutex)(&mcu->lock);

	ret = __synology_mcu_write(mcu, SYNOLOGY_MCU_CMD_POWER_OFF);
	if (ret) {
		dev_err(&mcu->serdev->dev, "power-off command failed: %d\n", ret);
		return NOTIFY_DONE;
	}

	serdev_device_wait_until_sent(mcu->serdev, SYNOLOGY_MCU_TIMEOUT);
	WRITE_ONCE(mcu->off, true);

	return NOTIFY_DONE;
}

/* Atomic stage: give the MCU time to cut the power before the CPU halts. */
static int synology_mcu_power_off(struct sys_off_data *data)
{
	struct synology_mcu *mcu = data->cb_data;

	if (READ_ONCE(mcu->off))
		mdelay(SYNOLOGY_MCU_POWER_OFF_WAIT_MS);

	dev_emerg(&mcu->serdev->dev, "MCU did not cut the power\n");

	return NOTIFY_DONE;
}

static const struct mfd_cell synology_mcu_cells[] = {
	MFD_CELL_NAME("synology-mcu-hwmon"),
	MFD_CELL_NAME("synology-mcu-input"),
	MFD_CELL_NAME("synology-mcu-leds"),
};

static int synology_mcu_probe(struct serdev_device *serdev)
{
	struct device *dev = &serdev->dev;
	struct synology_mcu *mcu;
	u32 speed = SYNOLOGY_MCU_BAUD_RATE;
	unsigned int actual;
	int ret;

	mcu = devm_kzalloc(dev, sizeof(*mcu), GFP_KERNEL);
	if (!mcu)
		return -ENOMEM;

	mcu->serdev = serdev;
	BLOCKING_INIT_NOTIFIER_HEAD(&mcu->notifier);

	ret = devm_mutex_init(dev, &mcu->lock);
	if (ret)
		return ret;

	serdev_device_set_drvdata(serdev, mcu);
	serdev_device_set_client_ops(serdev, &synology_mcu_serdev_ops);

	ret = devm_serdev_device_open(dev, serdev);
	if (ret)
		return dev_err_probe(dev, ret, "failed to open serial port\n");

	device_property_read_u32(dev, "current-speed", &speed);
	actual = serdev_device_set_baudrate(serdev, speed);
	if (actual != speed)
		dev_warn(dev, "baud rate %u instead of %u\n", actual, speed);

	serdev_device_set_flow_control(serdev, false);

	ret = serdev_device_set_parity(serdev, SERDEV_PARITY_NONE);
	if (ret)
		return dev_err_probe(dev, ret, "failed to set parity\n");

	ret = devm_register_sys_off_handler(dev, SYS_OFF_MODE_POWER_OFF_PREPARE,
					    SYS_OFF_PRIO_DEFAULT,
					    synology_mcu_power_off_prepare, mcu);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register power-off prepare handler\n");

	ret = devm_register_sys_off_handler(dev, SYS_OFF_MODE_POWER_OFF,
					    SYS_OFF_PRIO_DEFAULT,
					    synology_mcu_power_off, mcu);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register power-off handler\n");

	ret = devm_mfd_add_devices(dev, PLATFORM_DEVID_AUTO, synology_mcu_cells,
				   ARRAY_SIZE(synology_mcu_cells), NULL, 0, NULL);
	if (ret)
		return dev_err_probe(dev, ret, "failed to add child devices\n");

	return 0;
}

static const struct of_device_id synology_mcu_of_match[] = {
	{ .compatible = "synology,ds1817-mcu" },
	{ }
};
MODULE_DEVICE_TABLE(of, synology_mcu_of_match);

static struct serdev_device_driver synology_mcu_driver = {
	.probe = synology_mcu_probe,
	.driver = {
		.name = "synology-mcu",
		.of_match_table = synology_mcu_of_match,
	},
};
module_serdev_device_driver(synology_mcu_driver);

MODULE_DESCRIPTION("Synology board microcontroller core driver");
MODULE_LICENSE("GPL");
