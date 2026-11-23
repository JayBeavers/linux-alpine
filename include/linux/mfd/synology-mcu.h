/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Core definitions for the Synology NAS board microcontroller.
 */

#ifndef _LINUX_MFD_SYNOLOGY_MCU_H_
#define _LINUX_MFD_SYNOLOGY_MCU_H_

#include <linux/types.h>

struct device;
struct notifier_block;
struct synology_mcu;

/* Bytes the MCU sends on its own, passed to notifiers as the action */
#define SYNOLOGY_MCU_EVENT_POWER_BUTTON	'0'
#define SYNOLOGY_MCU_EVENT_RESET_BUTTON	'a'

int synology_mcu_write(struct synology_mcu *mcu, const char *cmd);
int devm_synology_mcu_register_notifier(struct device *dev,
					struct synology_mcu *mcu,
					struct notifier_block *nb);

#endif /* _LINUX_MFD_SYNOLOGY_MCU_H_ */
