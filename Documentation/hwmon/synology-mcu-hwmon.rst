.. SPDX-License-Identifier: GPL-2.0-only

Kernel driver synology-mcu-hwmon
================================

Supported systems:

  * Synology DS1817

Description
-----------

The board microcontroller of some Synology NAS devices drives the fans
with one duty cycle, set in whole percent from 0 to 99 at a 20 Hz PWM
frequency. The microcontroller cannot be read back and has no tachometer,
so the driver reports only what it last requested.

If the device tree gives the microcontroller a ``fan-0`` node with
``cooling-levels``, the driver also registers a thermal cooling device
whose states select those duty cycles. The fan then runs at the higher of
``pwm1`` and the duty cycle of the current cooling state, so a userspace
policy and the kernel's thermal zones can raise the fan speed but never
lower it below the other's request.

At probe both ``pwm1`` and the cooling state start at full speed; writing
``pwm1`` lowers the userspace request, and the thermal core sets the
cooling state from its trip points.

Sysfs entries
-------------

=============== ======= =======================================================
pwm1		rw	userspace fan request, 0-255, rounded to whole percent
=============== ======= =======================================================
