.. SPDX-License-Identifier: GPL-2.0

=================
CPU and clusters
=================

Only the A15 cluster runs Linux
===============================

The CCI-400 (cache coherent interconnect, 0x10d20000) is disabled at board
level on these tablets: every access to it returns an external abort, and the
vendor kernel ships with ``CONFIG_EXYNOS5_CCI`` unset. Without the CCI:

- the two clusters can't run at the same time (no 8 cores, no HMP);
- mainline's MCPM backend (``mcpm-exynos``) refuses to initialise, so the A7
  cores 4-7 time out at boot ("failed to boot: -110"); use ``maxcpus=4``;
- the mainline ``bL_switcher`` (MCPM based) is not available.

Samsung's kernel instead uses an in-kernel *cluster switcher* (IKS): exactly
one cluster runs at a time and the caches are flushed on each switch. The
switch itself goes through the secure firmware (``SMC_CMD_SAVE`` /
``SMC_CMD_SHUTDOWN`` with ``OP_TYPE_CLUSTER``) and the NS SYSRAM dispatcher.

Mainline implements the same switch in ``arch/arm/mach-exynos/
cluster-switch.c``, but only uses it inside system suspend, because the
secure firmware can only wake from the A7 cluster (see :doc:`suspend`).
A runtime IKS mode (A7 for light load) would additionally need a cpufreq
driver that never touches the A15 clocks while that cluster is off.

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

``cpufreq-dt`` with the A15 OPPs 700 MHz-1.8 GHz and per-chip voltages from
the ASV fuses (see :doc:`dvfs`). The 700 MHz OPP shares the 800 MHz voltage,
so the energy model marks it inefficient and schedutil idles at 800 MHz;
that's intended.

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
- The unused A7 cluster: its cores are power-gated, but the KFC common/L2
  domain stays on (BUCK6 at 1.0 V). Gating it saves < 10 mW awake; the sleep
  code switches it off for suspend.

Other notes
===========

- ``exynos_cpu_kill`` is implemented (polls the core power state), which
  hotplug and kexec need.
- On the cluster switch path never use ``read_cpuid_mpidr()`` across the
  switch within one function: it's ``__attribute_const__`` and the compiler
  reuses the pre-switch value.
- 32-bit Android userspace needs ``VMSPLIT_3G``.
