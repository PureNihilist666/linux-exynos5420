.. SPDX-License-Identifier: GPL-2.0

=====================
USB and cable power
=====================

Controllers
===========

The Exynos 5420 has two USB 3.0 DRD controllers (DWC3 cores with the
``exynos-dwc3`` glue and an ``exynos5_usb3drd_phy`` each). The tablet has a
single USB 2.0 micro-B port, wired through the MAX77888 MUIC to DRD 0
(``usb@12000000``). DRD 1 (``usb@12400000``) isn't connected to anything:
the vendor kernel builds it as a dummy (``CONFIG_USB_EXYNOS5_USB3_DRD_CH1``
off) and shuts both PHYs down at boot until a driver needs one.

- DRD 0 runs in peripheral mode (``dr_mode = "peripheral"``); USB 2.0 LPM is
  disabled for gadget latency (see :doc:`quirks`). Host/OTG isn't set up.
- DRD 1 and its PHY are disabled in the device tree. Enabled and idle they
  cost ~15 mA.

Runtime PM follows the cable
============================

The DWC3 core probes with runtime PM forbidden, so with nothing done the
controller and its PHY stay powered and clocked with no cable attached, and
a runtime-suspended core doesn't notice a cable on its own (it saw none in
60 s of waiting). The glue therefore takes the cable state from the MUIC:

- ``samsung,usb-cable-extcon = <&muic>`` on ``usbdrd3_0``. The glue allows
  runtime PM on the core and holds a reference while a data cable is
  attached: ``EXTCON_USB`` (standard PC port) or ``EXTCON_CHG_USB_CDP``
  (charging downstream port). Without a data cable (unplugged, or a wall
  charger) the core suspends after its 5 s autosuspend delay and powers the
  PHY down.
- The property is deliberately not ``extcon``: fw_devlink parses that name
  and makes the MUIC a probe supplier of the glue. The MUIC is part of the
  ``max77693`` MFD, a module loaded from the root file system, so USB would
  only appear when that loads (on the test system 20 s after boot, too late
  for USB networking set up from the initramfs).
- The MUIC is looked up lazily (retried every second for two minutes); until
  it's there the core simply stays powered, as before.
- The MUIC reports "no cable" until its first detection, 20 s after it
  probes. A "detached" first reading therefore only takes effect after 30 s
  (or at the first real cable event), so USB isn't dropped at boot.
- Cable events are handled on the freezable workqueue and re-checked on
  system resume: a cable plugged in during suspend entry is picked up after
  the thaw.

Measured on one SM-T700 (screen off, awake, Wi-Fi loaded, A7 cluster idle):

=====================================  ==========
State                                  Battery
=====================================  ==========
both controllers always on (before)    100-105 mA
DRD 1 runtime-suspended                88 mA
DRD 0 and DRD 1 suspended              72 mA
DRD 1 disabled in DT, DRD 0 follows    68-70 mA
the cable (final)
=====================================  ==========

USB networking returns within a second of plugging in (10 of 10 replugs),
and deep sleep is unchanged (8 mA over an hour).

Still on while DRD 0 is suspended: the glue clock ``usbd300`` (kept for
system suspend, see :doc:`suspend`) and the PHY supplies LDO9/LDO11.

Unplug emulation for tests
==========================

``dwc3_exynos.cable_detached=1`` (writable at runtime under
``/sys/module/dwc3_exynos/parameters/``) makes the glue treat the cable as
unplugged whatever the MUIC reports: it drops its runtime PM reference, the
core suspends and the PHY powers off. The core only suspends once the gadget
is disconnected, so soft-disconnect it first
(``echo disconnect > /sys/class/udc/*/soft_connect``). Writing ``0`` and
reconnecting the gadget brings USB back. Together with the charger's input
switched off (MAX77888 ``CHG_CNFG_00`` = 0) the tablet then runs from its
battery with the cable in place, which is how battery-powered measurements
are taken without touching the cable. It is a development aid: with the
override set, a real plug-in is ignored until it is cleared.

Wake on cable changes
=====================

The ``max77888`` node is a ``wakeup-source``: its interrupt (GPX1(4), shared
by MUIC, charger and topsys) wakes the system when a cable is plugged in or
pulled, as on the vendor kernel. The charger driver then sets the input
limit for the new cable and USB comes up at once. An hour of suspend showed
no spurious wake-ups from it.

Charger types
=============

The MUIC detects the BC1.2 port type on D+/D-:

=========================  ==============  ===========  =================
Port                       MUIC type       Input limit  USB data
=========================  ==============  ===========  =================
PC port (SDP)              0x1, USB + SDP  500 mA       yes
Charging PC port (CDP)     0x2, CDP        1500 mA      yes
Wall charger (DCP)         0x3, DCP        1800 mA      no (DRD 0 stays
                                                        suspended)
=========================  ==============  ===========  =================

- CDP: the upstream MUIC driver only reported ``EXTCON_CHG_USB_CDP`` and
  didn't route D+/D- to the AP or enable SAFEOUT1, so a CDP gave no USB
  data. It now does the same as for a standard port; ``EXTCON_USB`` stays
  clear so the charger still picks the CDP limit. The vendor kernel used
  1000 mA input on a CDP; mainline uses the BC1.2 maximum of 1.5 A.
- Measured (screen off): PC port +430 mA into the battery; a bus-powered USB
  hub's CDP port +1150 mA, with the charger's input-voltage regulation (AICL)
  active the whole time (the hub and cable can't hold 5 V at 1.5 A); wall
  charger +1450 mA.
- A USB-C port through a C-to-micro-B adapter is seen as an SDP: the USB-C
  current advertisement on CC doesn't reach a micro-B device.
