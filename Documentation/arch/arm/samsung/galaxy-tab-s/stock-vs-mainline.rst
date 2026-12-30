.. SPDX-License-Identifier: GPL-2.0

==========================================
Differences between stock 3.4 and mainline
==========================================

"Stock" is Samsung's 3.4 kernel (board files, no device tree) as shipped and
as used by the LineageOS 18.1/21 builds for these tablets. The table lists
the places where mainline behaved differently and what was done about it.

.. list-table::
   :header-rows: 1
   :widths: 20 35 45

   * - Area
     - Stock
     - Mainline
   * - Hardware description
     - board files, SBOOT passes ATAGs
     - device tree appended to the zImage (``ARM_APPENDED_DTB`` +
       ``ARM_ATAG_DTB_COMPAT``)
   * - Clusters
     - IKS cluster switcher, one cluster at a time, A7 at low load
     - the same scheme, one cluster at a time (:doc:`cpu`)
   * - Timer
     - MCT
     - arch timer disabled in DT (A7 ``CNTVOFF`` not set by the firmware),
       MCT for everything
   * - Idle
     - WFI only on the A15s (C2 disabled for 5420), cluster switch +
       hotplug + LPA on the A7s, idle clock-down on
     - WFI, idle clock-down on
   * - cpufreq
     - exynos-ikcs-cpufreq, vendor ASV tables, vetoes suspend from the A15s
     - cpufreq-dt + exynos5420-asv (same tables), schedutil with a
       time-based iowait boost
   * - Display
     - s3c-fb + s5p_mipi_dsi + s5p_mic, video-mode PSR with per-TE trigger
     - exynos DRM (FIMD, MIC 5420 variant, samsung-dsim 5420 type), new
       S6E3HA1 panel driver, the same PSR scheme
   * - GPU
     - Mali kbase (r5p0), vendor DVFS table
     - Panfrost (GLES 2.0), stepped devfreq governor, G3D moved to DPLL
       during VPLL changes (the vendor GPU driver does the same)
   * - Touch
     - Synaptics DSX driver, separate Samsung touch key driver
     - RMI4 with F12 fixes, kernel tracking and palm filter; tm2-touchkey
   * - Wi-Fi
     - bcmdhd, Samsung firmware 7.26
     - brcmfmac, Cypress firmware 7.35, Samsung NVRAM, SDR104
   * - eMMC
     - HS400 Enhanced Strobe, 166.5 MHz
     - same (``hs400_enhanced_strobe`` op added to dw_mmc)
   * - Buses / DRAM
     - vendor bus_mif/bus_int devfreq, MIF 800 / INT 400 MHz on suspend
       and reboot
     - exynos5422-dmc + exynos-bus with ASV, opp-suspend on the top OPP
   * - Thermal
     - vendor TMU driver with frequency tables
     - DT trips + power allocator with an energy model
   * - Sleep
     - switches to the A7 in a PM notifier, then ``SMC_CMD_SLEEP``
     - switches to the A7 inside ``exynos_suspend_enter``; same firmware
       call, same register state (see :doc:`suspend`)
   * - Clocks in sleep
     - PLLs EPLL/RPLL/VPLL off with their muxes on FIN; mmc and seckey gates
       on
     - same (clock driver syscore hook, suspend gate table)
   * - USB DRD0 in sleep
     - PHY suspended, clocks gated
     - clocks kept on (gating freezes the SoC; cause unknown)
   * - PMIC rails in sleep
     - vendor op modes (PWREN on most rails)
     - DT ``regulator-state-mem``, matched to the vendor modes
   * - Secure OS
     - Trustonic t-base driver and daemon (fingerprint, DRM)
     - none; not needed for sleep (tested on stock with the driver removed)
   * - Logging
     - sec_log ring in RAM, readable from recovery as ``/proc/sec_log``
     - optional sec-log console writer (dev only), ``reserved-memory`` for
       the rings the secure world keeps writing

Measured
========

One SM-T700 with the same battery, brightness 135 of 255, mainline 6.18.63 at
the factory (ASV) voltages against LineageOS 21 on the 3.4 kernel. Average
battery current from the fuel gauge's charge counter, 10 to 15 minutes per
row, one hour for deep sleep.

.. list-table::
   :header-rows: 1
   :widths: 50 25 25

   * - State
     - Stock
     - Mainline
   * - Deep sleep, Wi-Fi off
     - 5.0 mA
     - 8.0 mA
   * - Deep sleep, Wi-Fi associated
     - 10.0 mA
     - 11.9 mA
   * - Awake, screen off, Wi-Fi off
     - 37 mA
     - 83 mA
   * - Black screen
     - 181 mA
     - 205 mA
   * - White screen
     - 525 mA
     - 526 mA
   * - White screen, panel power saving (ACL)
     - 477 mA
     - 489 mA
   * - Video-like CPU load, screen off
     - 81 mA, 0.1 % of the frames late
     - 98 mA, 1.7 % late
   * - Game-like load (60 fps wanted, one busy CPU thread)
     - 1853 mA, 58 fps, up to 95 C
     - 1604 mA, 40 fps, up to 89 C

The systems differ too: stock runs Android with its own governors and CPU
hotplug, mainline a small Alpine system. Video playback is not compared yet.
In the game-like load the GPU runs at its top clock on mainline (600 MHz) and
is the limit; the shaders are the same, the user-space driver is not (Mesa
instead of ARM's).

Things found broken in the upstream device tree
===============================================

- DSI PHY index for DSIM1 (``<&mipi_phy 3>``, was 1).
- S2MPS11 interrupt on GPX3(0), not GPX3(2) (interrupt storm, "nobody cared").
- BUCK5 (DRAM) ``regulator-off-in-suspend``: RAM loses power in sleep.
- No ``reserved-memory`` for the SBOOT/TIMA log rings: random memory
  corruption.
- No thermal cooling maps: the SoC reached 138 C without throttling.
