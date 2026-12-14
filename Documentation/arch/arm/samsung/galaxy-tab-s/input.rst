.. SPDX-License-Identifier: GPL-2.0

=====================
Touchscreen and keys
=====================

Touchscreen (Synaptics S5707, RMI4)
===================================

- Mainline ``rmi4`` (I2C, F01 + F12) works with a few additions:

  - ``rmi_i2c``: optional ``reset-gpios`` (GPG1(1)).
  - F12 control 28 (report enable mask) is written as 0xff. The firmware
    default omits Z, which makes each object 7 bytes while mainline assumes 8:
    every finger after the first came out as garbage.
  - F12 control 23 (object types) also enables palm and hand edge (vendor
    value 0x85), so palms are reported as ``MT_TOOL_PALM``.
  - Kernel contact tracking (``syna,kernel-tracking``,
    ``syna,tracking-dmax``) with ``INPUT_MT_DROP_UNUSED``: the firmware swaps
    objects between slots, so slot numbers can't be trusted on their own.
  - A palm filter (``syna,palm-min-size``, ``syna,palm-radius``): a contact
    that is big, or close to a palm, stays a palm until it lifts.
  - Optional double tap to wake: ``/sys/bus/rmi4/devices/rmi4-00.fn12/
    double_tap_wake`` (default 0). When on, the device stays powered and
    wake-enabled in suspend and two taps send ``KEY_WAKEUP``.

- Sensor 1600x2560, ~67 reports/s, 10 slots, real pressure (Z) after the
  control 28 fix.
- Units with panel revision 0 use an Atmel mXT1664T (``atmel_mxt_ts``)
  instead; not tested.
- The vendor touch firmware file is not needed: RMI4 runs the firmware in
  the chip's flash.

Touch keys and LED
==================

- Recent and Back are a separate Cypress touch key chip (not RMI4 F1A),
  driven by ``tm2-touchkey`` with ``cypress,midas-touchkey`` and the keycodes
  ``KEY_APPSELECT`` and ``KEY_BACK``.
- The key backlight (LDO38) is a LED class device. ``tm2-touchkey`` takes its
  default trigger from DT; ``input-events`` (Linux 6.12+) turns the LED on
  with any input and off after 5 s, like the vendor behaviour.
- The driver switches LDO38 off in suspend itself (the PMIC can't put LDO38
  under PWREN control).

Buttons
=======

``gpio-keys``: Power GPX2(2), Home GPX0(5) (``KEY_HOME``), Volume up GPX0(2),
Volume down GPX0(3). Power and Home are wake sources; build
``CONFIG_KEYBOARD_GPIO`` in if there are no modules in the initramfs.

Sensors
=======

All on I2C 3 (GPA1(2)/(3)), on always-on rails; the bootloader leaves them in
their lowest-power mode, and their drivers keep them there while unused.

- BMI055 accelerometer (0x18, ``bmc150_accel``): data ready on INT1 =
  GPX1(3). BMI055 gyroscope (0x68, ``bmg160``): only its INT2 reaches the SoC
  (GPX3(4), named ``GYRO_DRDY`` in the vendor tree); its INT1 never showed up
  on ``GYRO_INT`` = GPX3(1). The DT names the interrupt ``INT2`` and the driver
  routes data ready and any-motion there. The vendor drivers poll and never
  used these lines.
- Mount matrices from the vendor axis remap (``axis_table`` in
  ``sensors_core.c``): accel and gyro at position 4 (x' = -x, y' = y,
  z' = -z), verified with a tilt test in the Android/IIO frame.
- CM3323 colour/light sensor (0x10): the driver shuts it down when it has not
  been read for 2 s (runtime PM) instead of leaving it on from probe.
- AK09911C magnetometer (0x0c): its reset (GPG2(0)) is shared with the IR
  FPGA, so it stays in reset and the node is disabled.
