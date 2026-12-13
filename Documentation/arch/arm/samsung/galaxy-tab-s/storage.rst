.. SPDX-License-Identifier: GPL-2.0

=================
eMMC and SD card
=================

eMMC
====

- 16 GB part "016GE2", EXT_CSD revision 7 (eMMC 5.0), 4 MB write cache on,
  supports HS200 and HS400 at 1.8 V. No command queueing. BKOPS is supported
  but only as manual BKOPS, and enabling it is a one-time (OTP) write; the
  vendor never enabled it, so neither do we.
- **HS400 Enhanced Strobe**, as the vendor runs it: ``dw_mmc`` gained a
  ``hs400_enhanced_strobe`` op, ``dw_mmc-exynos`` sets ``RESP_RCLK_MODE``
  and a FIFO clock delay of 2 for enhanced strobe, read strobe delay 100
  (klimt; chagall uses 110). DT: ``mmc-hs400-enhanced-strobe``. Plain HS400
  with tuning gave intermittent read errors right after the mode switch on
  some boots; HS400ES passed 20 of 20 reboot loops.
- Clock: ``sclk_mmc0`` from CPLL 666 MHz (the clock driver exposes the mux),
  CIU divider 2 -> 166.5 MHz DDR on 8 bits, the same as the vendor
  (``bus_hz`` 666/4). The ceiling is 333 MB/s; 200 MHz would need an 800 MHz
  source, which only BPLL (the DRAM clock) offers.

Measured (raw block device, direct I/O unless noted):

======================================  ====================
Test                                    Result
======================================  ====================
HS200 at 100 MHz (before), seq read     89 MB/s
HS400ES 166.5 MHz, 512 KiB / 1 MiB      193 / 202 MB/s
HS400ES, 4 MiB                          209 MB/s
4 KiB random read                       ~3400 IOPS
Sequential write (chip limited)         35-37 MB/s
4 KiB direct write                      10.2 MB/s
Buffered 64 KiB reads, readahead 128K   153 MB/s
Buffered 64 KiB reads, readahead 512K   215 MB/s
======================================  ====================

The read and 4 KiB write numbers depend on the CPU clock during I/O (the
completion path runs on the CPU); see the schedutil iowait boost fix in
:doc:`cpu`.

Userspace settings worth having (init.rc / udev):

- I/O scheduler ``none`` for ``mmcblk0``: +3-7 % IOPS and better tail latency
  than ``mq-deadline``.
- ``read_ahead_kb`` 512 for ``mmcblk0`` (Android sets its own value during
  boot, so set it after boot completes).

Warm reboot and suspend
=======================

SBOOT does not reprogram the DRAM/bus clocks on a warm reboot. With the buses
left at low OPPs by devfreq the eMMC came up with I/O errors on every read.
The DMC and all bus devfreq tables go to their ``opp-suspend`` (top) OPP on
suspend and shutdown, as the vendor kernel does.

LDO3 (eMMC VCCQ) must stay on in suspend.

SD card
=======

- ``mmc_2``, UHS-I SDR104 at 166.5 MHz (CPLL), ~60 MB/s from a class 10 card
  (card limited; the bus allows ~83 MB/s).
- The card supply is switched by TF_EN = GPY2(0), now modelled as a fixed
  regulator (``vmmc-supply``) so powering the card off really resets it,
  like the vendor kernel. Before, the pin was never driven and a wedged UHS
  card could not be recovered.
- ``dw_mmc`` uses a 100 ms data read timeout (the SD spec value); a slow or
  worn card that stalls longer gets reset repeatedly.
