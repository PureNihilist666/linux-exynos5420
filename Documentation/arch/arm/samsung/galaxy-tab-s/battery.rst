.. SPDX-License-Identifier: GPL-2.0

==============================
Charger, MUIC and fuel gauge
==============================

MAX77888 (charger + MUIC)
=========================

- On ``hsi2c_9`` (GPB3(6)/(7), the same pins the vendor drives with i2c-gpio),
  address 0x66, interrupt GPX1(4) level low. The Tab Pro device tree has the
  same block. Driver: ``max77693`` MFD with ``TYPE_MAX77888``, the
  ``max77693-muic`` extcon and ``maxim,max77888-charger``.
- Vendor charging policy (klimt): float voltage 4350 mV (4200 mV in
  "swelling" mode), full at 95-97 % with VCELL >= 4250 mV, recharge at
  4280 mV, charging blocked above 53 C and below -5 C, input 1800 mA / charge
  2200 mA on a wall charger, 475/480 mA on a PC port.
- Mainline DT: ``simple-battery``, charger constant voltage 4350 mV, minimum
  system voltage 3.6 V, input threshold 4.3 V. Readback after probe:
  ``CNFG_04`` 0xdd (4350 mV), ``CNFG_02`` 0xad (1800 mA).
- Input limit by port type: PC port (SDP) 500 mA, charging downstream port
  (CDP) 1.5 A, wall charger (DCP) 1800 mA. A CDP also carries USB data (see
  :doc:`usb`).
- Cable changes wake the system (``wakeup-source`` on the MFD node).
- The charger and MUIC are child devices of the MFD: if modules are loaded by
  a single coldplug pass they appear after it; run coldplug again.
- USB role switching is not wired up ("USB role switch not found" is
  expected); DRD0 stays in peripheral mode.

MAX17050 fuel gauge
===================

- i2c-gpio on GPB0(3) (SDA) / GPB0(4) (SCL), address 0x36, alert GPX1(5),
  identical to the Tab Pro ``i2c_fuel`` node. Driver ``max17042_battery``.
- Works without a custom model: the gauge keeps its learned model across warm
  boots. On the reference unit it reported 551 cycles and 4538 of 5000 mAh
  design capacity. Battery temperature comes from the gauge and reads
  plausibly without the vendor's thermistor table.
- The coulomb counter (``QH``, register 0x4d) has 0.5 mAh resolution; it's
  useful for drain measurements of 10 minutes or more.
- The fuel gauge alert pin is a wake source in suspend.
