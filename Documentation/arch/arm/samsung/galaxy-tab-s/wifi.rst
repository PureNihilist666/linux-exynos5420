.. SPDX-License-Identifier: GPL-2.0

=================
Wi-Fi (BCM4354)
=================

The vendor kernel uses Broadcom's ``bcmdhd``; mainline uses ``brcmfmac``
over SDIO. The chip identifies as BCM4354/1.

Device tree
===========

- ``mmc_1``: ``non-removable``, ``keep-power-in-suspend``, ``mmc-pwrseq``
  (WLAN_EN GPY7(7) + the PMIC's 32 kHz BT clock), ``sd-uhs-sdr104``,
  ``max-frequency = <200000000>``, ``samsung,dw-mshc-sdr-timing = <0 2>``
  (vendor CLKSEL 0x01020000).
- Child node ``wifi@1``, ``brcm,bcm4329-fmac``, host wake on GPX2(0),
  ``IRQ_TYPE_LEVEL_HIGH``, pin function F with pull-down (vendor:
  ``IORESOURCE_IRQ_HIGHLEVEL``).
- No ``cap-power-off-card``: the chip keeps power in suspend, so it doesn't
  have to be re-probed (and the firmware reloaded) on every resume.

Firmware files
==============

``brcmfmac`` looks for ``brcm/brcmfmac4354-sdio.<board>.bin`` and falls back
to ``brcm/brcmfmac4354-sdio.bin``:

- Firmware: the Cypress/Infineon ``brcmfmac4354-sdio.bin`` (7.35.349.104) and
  ``brcmfmac4354-sdio.clm_blob`` from linux-firmware. Distributions get these
  automatically.
- NVRAM (board calibration):
  ``brcm/brcmfmac4354-sdio.samsung,klimt-wifi.txt`` = Samsung's
  ``nvram_net.txt`` from the stock system image (``/system/etc/wifi/``).
  It is device specific and not redistributable; extract it from the
  tablet's own stock ROM.
- Samsung's own firmware (``bcmdhd_sta.bin``, 7.26) also loads, but only with
  **no** ``clm_blob`` present (it rejects the Cypress one). It reports a
  bogus link rate and is ~30 % slower downstream; use the Cypress firmware.
- With ``brcmfmac`` as a module, ``brcmfmac-wcc`` must be loadable
  (``request_module``); the kernel's usermode modprobe path has to exist.

MAC address
===========

The nvram file carries a Broadcom placeholder (00:90:4c:16:70:01); the chip's
OTP holds the real address, which matches EFS ``/wifi/.mac.info`` (Samsung
OUI). On this unit ``wlan0`` comes up with the right address without help;
mounting EFS read-only (``ro,noload``) to read it is safe if needed.

Performance
===========

======================  =====================  ====================
SDIO bus                Download               Upload
======================  =====================  ====================
High speed, 50 MHz      ~87 Mbit/s             ~80 Mbit/s
UHS SDR104, 200 MHz     ~147 Mbit/s            ~153 Mbit/s
======================  =====================  ====================

Measured next to an access point (VHT80, 2 streams). The 50 MHz bus is the
limit at short range; SDR104 tuning passes reliably.

Quirks
======

- The RSSI that ``brcmfmac`` reports for the current link (``iw link``) is
  heavily averaged and can stay stuck while moving; an active scan shows the
  real beacon signal.
- The firmware's own roaming trigger is around -75 dBm, so the tablet stays
  on a far access point. ``wpa_supplicant`` background scanning
  (``bgscan="simple:30:-65:300"``) fixes that.
- ``power_save`` is on by default when associated (PM2): gateway ping ~43 ms
  instead of ~8 ms; bulk throughput is unaffected.

Suspend and WoWLAN
==================

- The host wake line is an enabled wake source (EINT GPX2(0)).
- **Not associated + WoWLAN configured**: upstream ``brcmfmac`` still arms
  firmware WoWL (in "unassociated" mode). Nothing that can be configured
  (magic packet, disconnect) can fire without a connection, yet the firmware
  woke the SoC every ~4.6 minutes, and the radio stayed on: ~130 mA average
  in "sleep". ``brcmf_cfg80211_suspend`` now treats this case like "no
  WoWLAN": no wake IRQ, radio in MPC (minimum power consumption) mode. The
  drain is then the same as with Wi-Fi down (~9 mA).
- When associated, WoWLAN works as upstream (keep-alive every 30 s).
