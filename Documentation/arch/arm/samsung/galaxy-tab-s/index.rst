.. SPDX-License-Identifier: GPL-2.0

=====================================================
Samsung Galaxy Tab S (Exynos 5420) on mainline Linux
=====================================================

These notes describe how the 2014 Samsung Galaxy Tab S family runs on a
mainline kernel (6.18 LTS), what had to change compared with Samsung's 3.4
vendor kernel, and the quirks of the hardware and the bootloader that anyone
working on these tablets will run into. They are written from the bring-up of
the Tab S 8.4 Wi-Fi (SM-T700, "klimtwifi"); the other models share most of it.

Each page covers one component. Measured numbers are from one SM-T700 (ASV
speed group 4, bootloader T700XXS1CRI2) and will differ somewhat between units.

.. toctree::
   :maxdepth: 1

   hardware
   boot
   display
   input
   wifi
   gpu
   cpu
   dvfs
   thermal
   suspend
   storage
   usb
   battery
   firmware
   stock-vs-mainline
   debugging
   quirks

Models
======

========================  ===========  =========================================
Model                     Codename     Notes
========================  ===========  =========================================
SM-T700 Tab S 8.4 Wi-Fi   klimtwifi    exynos5420-klimt-wifi.dts, main target
SM-T705 Tab S 8.4 LTE     klimtlte     LTE modem; no mainline modem support
SM-T800 Tab S 10.5 Wi-Fi  chagallwifi  exynos5420-chagall-wifi.dts; other panel,
                                       touch controller and battery
SM-T805 Tab S 10.5 LTE    chagalllte   LTE modem
========================  ===========  =========================================

All four use the Exynos 5420 (4x Cortex-A15 + 4x Cortex-A7, ARMv7,
32-bit), Mali-T628 MP6, 3 GiB LPDDR3, a 2560x1600 Super AMOLED panel over
MIPI DSI, the Samsung S2MPS11 PMIC, a Maxim MAX77888 charger/MUIC, a MAX17050
fuel gauge and a Broadcom BCM4354 Wi-Fi/Bluetooth combo chip.

Status on the SM-T700 (kernel 6.18.63)
======================================

============================  ===========================================================
Area                          State
============================  ===========================================================
Boot (stock SBOOT)            works (appended DTB, TLB-flush hack, 8 MiB BOOT limit)
Display                       works: S6E3HA1 panel, MIC, panel self refresh, brightness
Touchscreen                   works: Synaptics S5707 (RMI4), multi-touch, palm, DT2W
Touch keys, buttons           works: Cypress touch keys + LED, gpio-keys
Wi-Fi                         works: brcmfmac SDIO SDR104 (~150 Mbit/s), OOB IRQ, WoWLAN
GPU                           works: Panfrost, OpenGL ES 2.0 (one core group of two)
CPU DVFS                      works: A15 cluster 0.7-1.8 GHz (+boost), per-chip ASV voltages
Bus DVFS                      works: MIF (DRAM) and INT devfreq with ASV voltages
Thermal                       works: CPU/GPU throttling, power allocator (IPA)
eMMC / SD                     works: HS400 Enhanced Strobe / UHS-I SDR104
Charger, fuel gauge           works: MAX77888 charger + MUIC, MAX17050
USB                           works: peripheral (gadget) mode, runtime PM follows the cable,
                              wake on plug, CDP 1.5 A; host/OTG not set up
Suspend to RAM                works (needs the A7-cluster hand-off, see :doc:`suspend`)
A7 (LITTLE) cluster           only used inside suspend; CCI is disabled on the board
Sensors                       works: BMI055 accel + gyro (IRQs, mount matrices), CM3323 light
Audio, Bluetooth              not done yet
Camera, GPS, IR, fingerprint  not done (notes in :doc:`hardware`)
============================  ===========================================================

Sources and credits
===================

- Mainline device trees for klimt/chagall: Henrik Grimler (2022).
- postmarketOS ``linux-postmarketos-exynos5`` (6.18.63-exynos5-lts) is the
  base of this work: SBOOT TLB hack, MAX77888 support, Tab Pro device trees.
- The exynos5420-legacy project (LineageOS 24 on mainline for SM-T805/P900)
  found several of the same board bugs independently.
- The vendor 3.4 kernel (Samsung open source release, LineageOS 18.1/21
  forks) is the reference for every register value quoted here.
