.. SPDX-License-Identifier: GPL-2.0

=================
Hardware overview
=================

Parts of the SM-T700 (klimtwifi) and where they are wired, taken from the
vendor 3.4 board files (``arch/arm/mach-exynos/board-klimt-*.c``) and checked
on the running tablet. Chagall (SM-T800) shares the SoC, PMIC, charger, fuel
gauge and Wi-Fi wiring but has a different panel, touch controller and
battery.

SoC and memory
==============

- Exynos 5420: cluster 0 = 4x Cortex-A15 ("ARM", MPIDR 0x80000000-3),
  cluster 1 = 4x Cortex-A7 ("KFC", MPIDR 0x80000100-3). The CCI-400 is
  disabled at board level, so only one cluster can run at a time
  (see :doc:`cpu`).
- 3 GiB LPDDR3 at up to 800 MHz (BPLL), two 32-bit DREX channels with two
  chip selects each. Mode registers (read with an MRR through DIRECTCMD):
  Samsung (MR5 01h), revision 03h/00h; CS0 is two 4 Gbit x16 dies, CS1 one
  4 Gbit x32 die (MR8 5Bh / 1Bh), 12 Gbit per channel.
- Chip fuses: ``CHIPID+0x4`` holds the ASV speed group (``0x1e08802a`` = group
  4 on the reference unit), ``CHIPID+0x1c`` the HPM value. See :doc:`dvfs`.

Power
=====

.. list-table::
   :header-rows: 1

   * - Chip
     - Bus / address
     - Interrupt
     - Notes
   * - Samsung S2MPS11 PMIC + RTC
     - hsi2c_7 (0x12cd0000), 0x66
     - GPX3(0) (EINT24), level low
     - 10 bucks, 38 LDOs, 32 kHz clocks. The upstream common dtsi used to
       say GPX3(2), which is GPIO_BT_WAKE and caused an interrupt storm.
   * - Maxim MAX77888 (MAX77803-style MFD): MUIC, charger
     - hsi2c_9, 0x66
     - GPX1(4), level low
     - Same driver as MAX77693 (``maxim,max77888``). No flash LED on klimt.
   * - Maxim MAX17050 fuel gauge
     - i2c-gpio SDA GPB0(3) / SCL GPB0(4), 0x36
     - ALRT GPX1(5)
     - ``max17042_battery``. Battery temperature comes from the gauge.

Main rails (S2MPS11): BUCK1 MIF, BUCK2 A15 (ARM), BUCK3 INT, BUCK4 G3D (GPU),
BUCK5 DRAM 1.2 V, BUCK6 A7 (KFC), BUCK7-9 LDO input rails, LDO23 MIF SRAM,
LDO27 G3D SRAM, LDO3 eMMC I/O 1.8 V, LDO13 SD I/O, LDO19 SD card (via TF_EN).
Which rails must stay on in sleep is in :doc:`suspend`.

Display and input
=================

.. list-table::
   :header-rows: 1

   * - Part
     - Connection
     - Notes
   * - Samsung S6E3HA1 AMOLED, 1600x2560 portrait, 113x180 mm
     - FIMD1 -> MIC -> DSIM1 (0x14500000), 4 lanes, video mode
     - Supplies LDO28 (VDD3 1.8 V), LDO17 (VCI 3.0 V), LDO29 (VDDR 1.6 V);
       reset GPG1(2); TE GPJ4(0) (function 2 = TE input to FIMD);
       ERR_FG GPG1(5) unused. DSI PHY: LDO6 1.0 V, LDO7 1.8 V. Panel ID
       ``41 11 03`` (SBOOT passes it as ``lcdtype=0x411103``).
   * - Synaptics S5707 touchscreen (RMI4, F01/F12/F34/F51/F54/F55)
     - I2C0 (GPB3(0)/(1)), 0x20
     - INT GPX1(6) level low, reset GPG1(1), AVDD LDO24 3.3 V, VDD LDO32
       1.8 V. Panel revision 0 units use an Atmel mXT1664T instead (selected
       by ``(lcdtype >> 12) & 0xf``).
   * - Cypress touch keys (Recent, Back) + key LED
     - i2c-gpio SDA GPD1(4) / SCL GPD1(5), 0x20
     - INT GPX0(0) falling, VCC LDO30, LED LDO38. Driver
       ``tm2-touchkey`` (``cypress,midas-touchkey``).
   * - Buttons
     - gpio-keys
     - Power GPX2(2), Home GPX0(5), Volume up GPX0(2), Volume down GPX0(3)

Connectivity and storage
========================

.. list-table::
   :header-rows: 1

   * - Part
     - Connection
     - Notes
   * - Broadcom BCM4354 (A1) Wi-Fi + Bluetooth
     - Wi-Fi: SDIO mmc_1 (GPC1); BT: UART
     - WLAN_EN GPY7(7) (mmc-pwrseq), HOST_WAKE GPX2(0) level high, 32 kHz
       from the PMIC (S2MPS11_CLK_BT). Real MAC address in EFS. See
       :doc:`wifi`.
   * - eMMC, 16 GB (product name 016GE2, eMMC 5.0)
     - mmc_0, 8 bit, HS400 Enhanced Strobe
     - VCCQ LDO3. See :doc:`storage`.
   * - microSD slot
     - mmc_2, UHS-I SDR104
     - Card power switch TF_EN = GPY2(0); card detect on the controller.
   * - USB 2.0 micro-B
     - DWC3 DRD0 (0x12000000)
     - Runs in peripheral mode. The MUIC routes the port; a 619 kOhm ID jig
       switches it to the SoC UART (UART and USB are exclusive).

Not supported yet
=================

- Audio: Wolfson/Cirrus WM5102 ("Arizona") over SPI, Samsung I2S. Mainline
  has drivers for both; the board glue (DT, machine driver, mixer paths) is
  missing.
- Bluetooth: same BCM4354, UART + ``hci_bcm``, needs the BCM4354A2 patchram
  from the vendor tree. The SDIO function 3 that ``btsdio`` binds to is not
  Bluetooth on this board; blacklist ``btsdio``.
- Sensors (accelerometer, gyroscope, magnetometer, light), hall sensor.
- Cameras: Exynos5 FIMC-IS with closed firmware; mainline has no Exynos5
  FIMC-IS pipeline (FIMC-LITE + CSIS raw capture is the realistic start).
- MFC v7 video codec: ``s5p-mfc`` probes with ``s5p-mfc-v7.fw``; it does
  H.264/H.263/MPEG-4/VP8, no VP9.
- Infrared: an iCE40 FPGA emulating IR remotes, not a plain LED.
- GPS: Broadcom BCM47531 on a UART, driven by a proprietary daemon.
- Fingerprint (swipe sensor on SPI1): matching runs in the Trustonic TEE,
  which mainline does not support.
