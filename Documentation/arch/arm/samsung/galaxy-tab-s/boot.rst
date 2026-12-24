.. SPDX-License-Identifier: GPL-2.0

=====================================
Booting from the stock bootloader
=====================================

The tablets keep Samsung's signed bootloader (SBOOT, with the boot ROM, BL1
and the TrustZone monitor in front of it). It cannot be replaced: the chain is
signature checked and rollback protected. Mainline has to boot the way SBOOT
expects a 2014 Android kernel to boot.

Partitions
==========

The eMMC has 21 partitions. The relevant ones on the SM-T700:

========  =======================  =======================================
Name      Device                   Use
========  =======================  =======================================
EFS       mmcblk0p3                calibration, Wi-Fi MAC. Back it up, never
                                   write it.
PARAM     mmcblk0p8                boot logos and bootloader settings
BOOT      mmcblk0p9                kernel boot.img, **8 MiB**
RECOVERY  mmcblk0p10               recovery boot.img (10 MiB)
SYSTEM    mmcblk0p18               2.4 GiB
CACHE     mmcblk0p19               200 MiB
HIDDEN    mmcblk0p20               330 MiB, expendable (/preload)
USERDATA  mmcblk0p21               11.7 GiB
========  =======================  =======================================

Keep a recovery (TWRP) in RECOVERY as the rescue system and put test kernels
in BOOT. Vol Up + Home + Power starts recovery.

boot.img
========

- Standard Android boot image v0, page size 2048. SBOOT ignores the absolute
  addresses in the header and applies the offsets to the RAM base
  0x20000000: kernel at 0x20008000, ramdisk at 0x21000000, tags at 0x20000100.
- The ramdisk lands inside a decompressed mainline image (~20 MB), so either
  keep the kernel small or build the initramfs into the kernel
  (``CONFIG_INITRAMFS_SOURCE``) and pass an empty ramdisk.
- SBOOT passes ATAGs, not a device tree: build with ``ARM_APPENDED_DTB`` and
  ``ARM_ATAG_DTB_COMPAT`` and append ``exynos5420-klimt-wifi.dtb`` to the
  zImage.
- The boot.img must fit the 8 MiB BOOT partition. A trimmed kernel (XZ) is
  ~4.7 MB; an Android ramdisk adds 1.5-2.5 MB. XZ is also the smallest
  choice: the same image is ~5.8 MB with ZSTD, ~7.0 MB with gzip and
  ~8.1 MB with LZ4.
- Kernel configuration: ``exynos5_defconfig`` plus the board fragment::

    make ARCH=arm LLVM=1 exynos5_defconfig galaxy-tab-s.config

  ``galaxy-tab-s-dev.config`` on top adds the development extras (test
  command line, sec_log console, suspend debugging, USB networking for a
  built-in test initramfs). Keep it out of release builds.
- SBOOT needs a TLB flush + ISB after loading TTBR0 in the decompressor
  (``__common_mmu_cache_on`` in ``arch/arm/boot/compressed/head.S``), the
  same hack as on the Exynos 4412 i9300. Without it the kernel never starts.

Command line
============

SBOOT builds the command line itself from PARAM (it always starts with
``console=ram loglevel=4``) and appends, among others,
``sec_log=0x200000@0x26000000``, ``sec_tima_log=0x200000@0x26202000``,
``sec_avc_log=0x40000@0x26404000``, ``lcdtype=``, ``hw_rev=``,
``bootmode=`` and ``oops=panic``. The command line in the boot.img header
is **not** passed to the kernel. Use ``CONFIG_CMDLINE_EXTEND`` for anything
the kernel needs.

Memory SBOOT and the secure world keep using
============================================

- The ``sec_log`` ring at 0x26000000 (2 MiB) is SBOOT's log buffer; SBOOT also
  writes its own log of every boot into it.
- The secure world (TIMA) keeps writing ``sec_tima_log`` (0x26202000) and
  ``sec_avc_log`` while Linux runs. If that memory is ordinary RAM, the kernel
  sees random slab corruption minutes after boot. Reserve it as ``no-map``
  (``reserved-memory`` in ``exynos5420-galaxy-tab-common.dtsi``).
- The secure OS (t-base) lives in the 6 MiB above 0xdf9fffff, outside the
  RAM SBOOT reports.

Reboot modes
============

SBOOT reads PMU ``INFORM3`` (0x1004080c) at boot: ``0x12345670 | mode`` with
mode 0 = normal, 1 = download, 4 = recovery. The DT uses
``syscon-reboot-mode`` so ``reboot recovery`` / ``reboot download`` work.
Without a normal-mode value SBOOT may boot into charging mode when a cable is
attached.

Reset methods and what they keep
================================

This matters for any debugging that relies on RAM contents:

- ``reboot`` / watchdog / PMU software reset: DRAM and ``INFORM5`` survive.
- Holding the power key combination until a plain reset (no download mode):
  DRAM survives, the PMU ``INFORM`` registers are cleared (PMIC manual reset,
  ``RST_STAT`` 0x100).
- Vol Down + Home + Power into download mode, then reboot: **DRAM is wiped.**
- ``RST_STAT`` (0x10040404) on this chip: 0x800 software reset, 0x200
  watchdog, 0x100 PMIC manual reset.

Known boot-time issues
======================

- The eMMC could come up with I/O errors after a warm reboot when the DRAM and
  bus devfreq had lowered the bus clocks: SBOOT does not re-initialise them.
  The DMC and every bus devfreq now go to their ``opp-suspend`` (top) OPP on
  suspend and shutdown, like the vendor kernel. See :doc:`storage`.
- A cold boot with the USB cable attached goes to SBOOT's charging mode; boot
  through recovery or with the cable out.
- Only CPUs 0-3 (the A15s) come up; the A7 cores fail with -110 because
  MCPM needs the CCI. Boot with ``maxcpus=4`` to skip the timeouts.
