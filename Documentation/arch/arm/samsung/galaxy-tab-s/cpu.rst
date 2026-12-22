.. SPDX-License-Identifier: GPL-2.0

=================
CPU and clusters
=================

One cluster at a time
=====================

The CCI-400 (cache coherent interconnect, 0x10d20000) is disabled at board
level on these tablets: every access to it returns an external abort, and the
vendor kernel ships with ``CONFIG_EXYNOS5_CCI`` unset. Without the CCI:

- the two clusters can't run at the same time (no 8 cores, no HMP/EAS);
- mainline's MCPM backend (``mcpm-exynos``) refuses to initialise, so the A7
  cores 4-7 can't be brought up as extra CPUs; use ``maxcpus=4``;
- the mainline ``bL_switcher`` (MCPM based) is not available.

Samsung's kernel instead uses an in-kernel cluster switcher (IKS): exactly
one cluster runs at a time and the caches are flushed on each switch. The
switch goes through the secure firmware (``SMC_CMD_SAVE`` /
``SMC_CMD_SHUTDOWN``) and the NS SYSRAM dispatcher.

Mainline does the same in ``arch/arm/mach-exynos/cluster-switch.c``. The four
logical CPUs run either on the A15 cores 0-3 or on the A7 cores 0-3
(``cpu_logical_map`` is rewritten on each switch):

- **Parallel switch** (default, like the stock whole-cluster switcher): under
  ``stop_machine()`` every online CPU hands over to the same core number of
  the other cluster at once, without CPU hotplug. The inbound cores are
  powered and checked one at a time, any failure aborts the switch for
  everyone, then every outbound core saves its context and shuts down; the
  last one flushes the L2 and powers the cluster off. Measured on one SM-T700:
  ~1.2-2.2 ms typical, about 3 ms with idle CPUs, worst seen 10 ms (mostly
  ``stop_machine()`` entry).
- **Hotplug switch** (fallback, ``cluster_switch.cs_parallel=0``): CPUs 1-3
  offline, CPU0 switched alone, CPUs 1-3 back online on the new cluster:
  75-170 ms.
- Non-last outbound cores must stay coherent (``ACTLR.SMP`` set) while the
  firmware shuts them down: clearing it, as the single-core path does, hung
  the switch roughly once per 500-750 switches.
- SBOOT leaves the A7 COMMON (L2) block powered at boot; the first switch to
  the A7s power-cycles it so the inbound L2 starts clean.
- Every step leaves a breadcrumb in the spare page before the sec_log ring
  (survives a watchdog reset); the next boot prints ``cs: previous boot: ...``
  with each CPU's last stage.
- Debugfs ``exynos/cluster_switch``: state, per-CPU cores, switch counters,
  per-phase maxima; writing 4/5 migrates to the A7s/A15s.

Validation on b174 (one SM-T700): 1300+ switches in one boot without an
abort, 3 x 20 min random-burst soaks, suspend/resume (20 real sleeps), 1-3
CPUs online, 6000 IRQ/s of eMMC, Wi-Fi and USB traffic, and thermal-style
frequency caps forcing the A7s under load.

The system suspend path also switches: the firmware only wakes when the sleep
call was made on A7 core 0 (see :doc:`suspend`).

The ``SMC_CMD_REG`` "read SFR" variant hangs the calling CPU on this firmware
(T700XXS1CRI2). Only use the write variant.

Timers
======

The ARM architected timer can't be used: the firmware only programs
``CNTVOFF`` on the A15 cores, so on the A7s ``CNTVCT`` is ~380 years off and
``CNTFRQ`` reads 0. The DT disables ``&timer``; the Exynos MCT provides the
clocksource, ``sched_clock`` (32 bit), the delay timer and the per-CPU ticks.
The MCT stops during real sleep and has to be restarted before the return
path after a wake uses ``udelay()``.

cpufreq
=======

``exynos5420-bl-cpufreq`` (built in) replaces ``cpufreq-dt`` on boards whose
CCI node is disabled. One policy covers CPUs 0-3; its table lists the A7 OPPs
(200 MHz-1.3 GHz) at 64 % of their clock below the A15 OPPs from 900 MHz up
(an A7 at 1.3 GHz does the work of an A15 at ~830 MHz for 30 % less power,
and the A15 at 700/800 MHz is slower and costlier than that). A request for
the other cluster's OPPs migrates all CPUs. Each cluster's PLL and supply are
only touched while the CPUs run on it: reprogramming a powered-off cluster's
PLL hangs.

Defaults ("touch" profile), chosen with replay tests (screen off, whole
device current, BORE on):

- first input event of an interaction: A15 >= 1.6 GHz for 200 ms
  (``boost_a15_khz``/``boost_a15_ms``), then an A7 floor of 800 MHz for 1 s
  (``boost_khz``/``boost_ms``);
- sustained load moves to the A15s after ``up_ms`` = 300, back after
  ``down_ms`` = 1000 without it, at most every ``min_residency_ms`` = 500.

==============  ======  ===========  ==========  ============
profile         idle    app launch   scroll      game (A15)
==============  ======  ===========  ==========  ============
A7 + floor      87 mA   313 ms       0.7 % late  371-412 mA
touch           89 mA   141 ms       0 % late    375-423 mA
A15 only        98 mA   137 ms       0 % late    397 mA
==============  ======  ===========  ==========  ============

Variants (A15 window 130 ms, A15 floor 1.2 GHz, faster up/down, no A7 floor)
were within noise or worse. Capping the A15s at 1.4 GHz saves ~7 % in games
for +20 ms launch latency (a "battery saver" mode). Every A7 profile misses
1-2 % of video frames (schedutil ramp without input events).

Parameters: ``/sys/module/exynos5420_bl_cpufreq/parameters/`` (``enable=0``:
A15 only; ``boost_kick``: boost as if a touch arrived; counters
``switches_up/down``, ``max_switch_us``; ``mif_floor``: the DRAM clock floor
per CPU clock, see :doc:`dvfs`).

The A15 OPPs are 900 MHz-1.8 GHz with per-chip voltages from the ASV fuses
(see :doc:`dvfs`).

Boost OPPs (``cpufreq/boost``, off by default): 1.9 GHz is stable at its ASV
voltage on the reference unit and gives +5.6 % single-thread; 2.0 GHz is the
practical wall (2.1 GHz fails at its table voltage, 2.2-2.4 GHz crash).
Sustained multi-core load is throttled to ~1.2 GHz by thermal limits anyway.
The 1.9 GHz row needed a CPU clock divider row in ``clk-exynos5420.c``.

schedutil iowait boost
======================

All four A15s share one cpufreq policy. Upstream schedutil halves every CPU's
iowait boost on every policy update, and on a shared policy the boosted CPU's
boost is gone after a few updates from the other CPUs: a 512 KiB direct read
stayed at 700 MHz throughout. The boost is now time based: it holds while IO
wakeups keep coming (10 ms window since the last one) and resets after that.
eMMC 1 MiB reads went from 167 to 202 MB/s and 4 KiB writes from 6.9 to
10.2 MB/s; idle residency at the lowest OPP is unchanged.

Idle
====

- The vendor kernel never uses C2 (core power-down) on the 5420: its cpuidle
  returns WFI for any Exynos 5420 ("HACK: Disabling C2 on KFC"). Mainline's
  WFI-only idle is at parity. Measured: taking cores 1-3 fully offline saves
  nothing over idle WFI at the battery.
- Idle clock-down (CMU ``PWR_CTRL1/2`` and the KFC equivalents) lowers the
  core clock while all cores of a cluster are in WFI. The vendor enables it at
  boot on both clusters; ``clk-exynos5420.c`` does the same now (A15
  0x700703ff / 0x03010111, KFC 0x003f01ff / 0x01010101) and turns it off for
  system sleep.
- The unused cluster is powered off completely (cores and COMMON/L2) after
  each switch. On the A7s the idle state is still WFI only; a cluster
  power-down idle state for the A7s is not implemented yet.

Other notes
===========

- ``exynos_cpu_kill`` is implemented (polls the core power state), which
  hotplug and kexec need.
- On the cluster switch path never use ``read_cpuid_mpidr()`` across the
  switch within one function: it's ``__attribute_const__`` and the compiler
  reuses the pre-switch value.
- 32-bit Android userspace needs ``VMSPLIT_3G``.
