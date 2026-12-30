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
  system voltage 3.6 V, input threshold 4.3 V, battery current 2.2 A, full at
  250 mA plus the chip's 30 minute top-off timer.
- The MAX77888 encodes the charge voltage as 3.725 V + n * 25 mV, without the
  4.34 V step of the MAX77693: 4350 mV is 0x19 in ``CNFG_04`` bits 4:0, 4200 mV
  is 0x13. With the MAX77693 codes the battery was charged towards 4.45 V.
- Battery temperature: with ``operating-range-celsius`` in the battery node
  (0 to 53 degrees here) the driver reads the gauge every 30 s while a supply
  is connected. It stops charging outside the range, lowers the current
  towards the limits, and charges to 4.20 V only when the battery is warm
  (from 45 degrees) or cold (10 and below). In system sleep the gauge's
  temperature alerts wake the system.
- One full charge on a wall charger, 45 % to full: 161 minutes, 1.6 A at most
  (the 1.8 A input limit is reached first), 4343 mV and 35 degrees at most.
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
- The fuel gauge alert pin is a wake source in suspend, for a low battery and
  the temperature limits. The interrupt is edge triggered, so an alert left
  set in the gauge would block all later ones; the driver clears them before
  suspend.
