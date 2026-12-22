.. SPDX-License-Identifier: GPL-2.0

==================
Quirks at a glance
==================

A checklist of the non-obvious things, with the page that explains each.

Boot
====

- SBOOT needs the TLB flush hack in the decompressor (:doc:`boot`).
- The boot.img header command line is ignored; use ``CMDLINE_EXTEND``.
- BOOT is 8 MiB; the ramdisk address lands inside a large kernel image.
- Reserve the SBOOT/TIMA log rings at 0x26000000-0x26443fff.
- Cold boot with a cable attached enters charging mode.
- ``INFORM3`` = ``0x12345670 | mode`` selects normal/download/recovery.

CPU and firmware
================

- CCI is disabled on the board: one cluster at a time, A7s unusable without a
  cluster switcher, ``maxcpus=4`` (:doc:`cpu`).
- The arch timer is unusable on the A7 cluster; use the MCT.
- ``SMC_CMD_REG`` read requests hang the CPU.
- The firmware only wakes from sleep if the sleep call was made on the A7
  cluster (:doc:`suspend`).
- The secure world writes to RAM at 0x26202000 while Linux runs.

Clocks and power
================

- G3D must move off VPLL while VPLL changes rate (:doc:`gpu`).
- In sleep: EPLL/RPLL/VPLL muxes to FIN before the PLLs stop; mmc and seckey
  gates on (:doc:`suspend`).
- ``aclk400_wcore`` is fed from SPLL through a switch mux, not the divider
  ``exynos-bus`` scales (:doc:`dvfs`).
- Buses must be at their top OPP before a warm reboot or the eMMC fails
  (:doc:`storage`).
- LDO27 (GPU SRAM) and BUCK4 always on; BUCK5 (DRAM) and LDO3 (eMMC I/O) on
  in suspend.
- Gating DRD0's ``usbd300`` in suspend freezes the SoC; keep its clocks.

Peripherals
===========

- The S2MPS11 interrupt is GPX3(0).
- DSI is DSIM1, PHY index 3; request the HS clock after the lanes are up.
- FIMD in RGB mode must not set TRGMODE.
- RMI4 F12 needs control 28 = 0xff (else 7-byte objects) and control 23 for
  palms; the firmware swaps slots.
- ``brcmfmac``: Cypress firmware + the device's NVRAM; the Samsung firmware
  only without a CLM blob; stale RSSI; no wake-armed WoWLAN while not
  associated.
- ``btsdio`` binds to an SDIO function that isn't Bluetooth; blacklist it.
- The MAX77888 child devices appear after the MFD probes; coldplug twice.
- USB 2.0 LPM breaks gadget latency; disable it.
- A runtime-suspended DWC3 core doesn't see a cable: its runtime PM follows
  the MUIC (``samsung,usb-cable-extcon``). Don't use an ``extcon`` phandle
  for it: fw_devlink then holds USB back until the MUIC module loads.
- The MUIC reports "no cable" for 20 s after it probes.
- The upstream MUIC driver didn't route USB data for a CDP.
- The SD card supply is the TF_EN GPIO.
