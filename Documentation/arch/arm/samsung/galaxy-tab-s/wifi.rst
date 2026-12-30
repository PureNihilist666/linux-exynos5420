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
- ``power_save`` is on by default when associated (PM2, ``PM_FAST``): the
  first packet after a quiet spell costs ~10 ms (gateway ping 14-23 instead
  of ~9 ms); ongoing traffic keeps the radio awake, so bulk throughput is
  unaffected.

Associated idle power
=====================

Upstream ``brcmfmac`` set ``pm2_sleep_ret`` (how long the firmware stays awake
after the last frame in PM2) to its 2 s maximum whenever user space hadn't set
a power-save timeout, which is always: cfg80211 passes -1. With the
broadcasts of an ordinary home network the radio then never slept. The driver
now leaves the firmware default (200 ms) in that case.

Screen-off awake idle on one SM-T700, 5 GHz, -39 dBm, DTIM 1 (Wi-Fi down:
66-68 mA):

===================================  ==========  ===================
Firmware power-save setting          Battery     First-packet ping
===================================  ==========  ===================
PM2, pm2_sleep_ret 2 s (before)      161-246 mA  ~9 ms
PM2, firmware default 200 ms (now)   68-84 mA    14-23 ms
PM_MAX (PM1)                         70 mA       65-100 ms
PM_MAX + bcn_li_dtim 3               69 mA       65 ms
===================================  ==========  ===================

The vendor driver switches to ``PM_MAX`` with ``bcn_li_dtim 3`` and a
unicast-only packet filter when the screen is off. That would save only
another ~5-10 mA here and makes every exchange wait for a beacon; it needs a
screen-state hint from user space (an Android power HAL), which mainline
``brcmfmac`` doesn't take.

For that hint, two ``brcmfmac`` module parameters (writable at runtime,
applied whenever power save is switched on again) select the setting:

- ``pm_mode``: 2 = ``PM_FAST`` (default), 1 = ``PM_MAX``;
- ``bcn_li_dtim``: listen to every Nth DTIM beacon (0 = firmware default).

At a weak signal (about -80 dBm, screen off, awake) ``PM_FAST`` drew
106-117 mA and ``PM_MAX`` 88 mA; ``bcn_li_dtim`` added nothing measurable
on that network. Power save off: 244 mA.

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
- **Associated + WoWLAN**: below the roam trigger the firmware keeps
  looking for a better access point and reports every attempt with a
  ``BRCMF_E_ROAM`` event, which raises host wake. At about -80 dBm that
  woke the SoC every ~7 s (asleep 79 % of the time, ~93 mA). The driver now
  sets ``roam_off`` for the duration of the suspend (when firmware roaming
  is in use) and restores it at resume: a 15 minute suspend then ran
  uninterrupted at ~15 mA, still associated afterwards. Keep-alive stays at
  30 s.
- **Resume order**: the wiphy hangs off SDIO function 1, but function 2 brings
  the bus up. Resuming in parallel, the wiphy could run first and leave the
  firmware in WoWL mode: connected, but deaf. Function 1 now waits for
  function 2.
- In suspend the firmware listens to every third DTIM beacon
  (``suspend_bcn_li_dtim``, 0 = as while awake). Listening to every beacon cost
  28.9 mA instead of 18.4 in one-hour runs that woke on any unicast frame.
  Every ninth, the vendor's choice on the same network, saved nothing more in
  short runs and delays messages by up to 0.9 s.
- **What to wake on** is up to user space (``iw phy ... wowlan enable
  patterns``). With "any unicast frame", name lookups of other hosts in the
  network wake the tablet. Patterns for TCP over IPv4 and IPv6 and for UDP from
  port 443 (QUIC) let it sleep through those: one hour associated then took
  11.9 mA without a single wakeup, and a TCP connection was answered after
  about a second.
- The firmware answers ARP by itself in suspend, but not IPv6 neighbour
  solicitations: without a wake pattern for them (ICMPv6 type 135, to
  33:33:ff:xx:xx:xx or the own address) no IPv6 connection reaches a sleeping
  tablet.
- Bringing Wi-Fi back costs ~1.3 s to associate and ~1.4 s for DHCP, so
  switching it off in long sleeps (~8 mA instead of ~12 mA) is a policy
  choice for user space: no push messages arrive while it is off.
