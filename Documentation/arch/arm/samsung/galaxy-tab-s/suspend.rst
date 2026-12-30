.. SPDX-License-Identifier: GPL-2.0

===============================
Suspend to RAM (deep sleep)
===============================

Suspend to RAM works on mainline, but only because the kernel follows the
vendor sleep path closely. Every point below was required; each one alone
leaves the tablet asleep forever (or stuck half-way into sleep).

How the vendor kernel sleeps
============================

The SoC can't sleep on its own: Linux calls the secure firmware
(``SMC_CMD_SLEEP``), which saves the secure state, arms the PMU and executes
WFI. On a wake event the boot ROM and BL1 run again, see ``INFORM1 = 0xBAD``
(sleep magic), restore DRAM and enter the TrustZone monitor, which jumps to
the resume address the kernel left in the non-secure SYSRAM page
(0x02073000, ``+0x08`` resume address, ``+0x0c`` 0xBAD).

**The firmware only wakes when the sleep call was made on the A7 (KFC)
cluster.** Samsung's cpufreq driver (``exynos-ikcs-cpufreq.c``) vetoes
suspend with ``NOTIFY_BAD`` until the CPU has switched to the A7 cluster. A
stock kernel forced to sleep from the A15 cluster never wakes, exactly like
mainline did. Mainline runs on either cluster (see :doc:`cpu`); at
``PM_SUSPEND_PREPARE`` the cpufreq driver moves all CPUs to the A15s, devices
suspend there, and CPU0 alone switches to A7 core 0 at the last moment.

The mainline sleep path
=======================

1. Devices suspend normally on the A15 cluster.
2. syscore suspend:

   - the clock driver (``clk-exynos5420.c``, only with
     ``samsung,secure-firmware`` in DT) moves ``mout_sclk_epll``, ``_rpll``
     and ``_vpll`` (``SRC_TOP6`` bits 4/16/20) to FIN_PLL, **then** stops
     EPLL, RPLL and VPLL, and turns idle clock-down off in both cluster CMUs.
     A mux left on a stopped PLL is what kept the SoC from waking (found by
     transplanting mainline register values into a working stock sleep one
     register at a time; ``SRC_TOP6`` alone broke it);
   - the clock gates of the three dw_mmc controllers (``GATE_IP_FSYS``,
     ``GATE_TOP_SCLK_FSYS``) and the ``seckey`` gate (``GATE_BUS_PERIS1``)
     are forced on, like the vendor; gating any one of them stalls the sleep
     sequence;
   - the PMU central sequencer is configured last.

3. ``exynos_suspend_enter()`` switches from A15 core 0 to A7 core 0
   (``cluster-switch.c``, the vendor no-CCI protocol):

   - the outbound core sets the A7 core 0 dispatcher flags in NS SYSRAM
     (``0x30`` = core switch, wait for outbound L2 flush, ``+0x18`` = inbound
     entry), calls ``SMC_CMD_SAVE(OP_TYPE_CORE, SMC_POWERSTATE_SWITCH)`` and
     powers the KFC cluster and core 0 on through the PMU;
   - the inbound A7 core restores the outbound context with ``cpu_resume``,
     waits until the outbound core is really off, and the GIC distributor
     targets are migrated (``gic_migrate_target``);
   - the central sequencer is disarmed during the switch: when armed, the
     outbound core's WFI starts a partial system power-down and the PMU
     then refuses every local power-up;
   - the outbound cores' ``CORE_CONFIGURATION`` is cleared, otherwise the
     PMU powers them up again.

4. On the A7, ``exynos5420_pm_prepare()`` sets up the vendor sleep state:
   wake masks, secure ``CPU_STATE`` = 0 (``SMC_CMD_REG``), A7 cores 1-3
   parked in a WFI loop through the dispatcher, the PMU sleep table, MAU
   domain off, CPU/KFC clock-stop registers 0, the A15 common domain off,
   ``CENTRAL_SEQ_OPTION`` = 0x00f00f00 and ``IROM_DATA2`` = 1 (wake on the
   KFC cluster), the NS boot flags and resume address, L2/ACE options,
   XXTI kept on.
5. ``SMC_CMD_SLEEP``. The SoC powers down.
6. On a wake the firmware resumes the A7 core at ``exynos_cpu_resume_ns``.
   The MCT stopped during sleep and is restarted first (the return path's
   ``udelay()`` uses it). The secure ``CPU_STATE`` is set back to the AFTR
   magic before anything powers a core on: with ``CPU_STATE`` = 0 the
   firmware parks any core it resets.
7. Switch back to A15 core 0, power the A7 cluster down, fix up the GIC
   targets that syscore resume restored for the wrong cluster, resume
   devices.

Power rails in sleep
====================

S2MPS11 rails have three modes (control bits 7:6): on, PWREN (off while the
SoC is asleep) and off. ``regulator-off-in-suspend`` in DT selects PWREN.

===========================  ======================  =======================
Rail                         Sleep state             Why
===========================  ======================  =======================
BUCK5 (DRAM 1.2 V)           on                      the upstream DT had it
                                                     off in suspend: DRAM
                                                     lost power
LDO3 (eMMC I/O 1.8 V)        on                      vendor never touches it
LDO13 (SD I/O), LDO18,       on                      vendor state
BUCK10
BUCK1-4, BUCK6               PWREN                   vendor
LDO4, 9, 10, 11, 23, 27      PWREN                   vendor (ADC, USB PHY,
                                                     DDR pre-drive, SRAMs)
===========================  ======================  =======================

USB
===

Gating ``usbd300`` (the clock of DRD0, the port in use) during system suspend
freezes the SoC, with or without a cable and a bound gadget, in the normal or
the noirq phase. DRD1 gates fine. Until the cause is known DRD0 keeps its
clocks and supplies (``samsung,keep-clocks-in-suspend`` on ``usbdrd3_0``).
Peach Chromebooks (same SoC family) run both DRDs in host mode and don't hit
this.
DRD1 itself is disabled in the device tree, and DRD0 is usually already
runtime-suspended when unplugged (see :doc:`usb`). Plugging or pulling the
cable wakes the system (MAX77888 ``wakeup-source``).

Wake sources
============

``WAKEUP_STAT`` after resume: bit 1 = RTC alarm, bit 0 = external interrupt.
Enabled EINT wake pins: Power GPX2(2), Home GPX0(5), S2MPS11 GPX3(0) (PMIC
RTC alarm), fuel gauge alert GPX1(5), Wi-Fi host wake GPX2(0). The SoC RTC
alarm wakes directly.

Wi-Fi must be down or associated: see :doc:`wifi` for the unassociated
WoWLAN wakes.

Measured drain
==============

Fuel gauge coulomb counter over 600 s sleeps (0.5 mAh resolution), each
including ~6 s of suspend/resume:

.. list-table::
   :header-rows: 1

   * - Configuration
     - Average current
   * - Wi-Fi down, upstream rail settings (LDO4/9/10/11/23/27 on in sleep)
     - ~18 mA
   * - Wi-Fi down, vendor rail settings
     - ~9 mA
   * - Wi-Fi up, not associated, WoWLAN, upstream ``brcmfmac``
     - ~130 mA (woken every ~4.6 min)
   * - Wi-Fi up, not associated, WoWLAN, fixed ``brcmfmac``
     - ~9 mA
   * - Wi-Fi associated (-80 dBm), WoWLAN, firmware roaming on in suspend
     - ~93 mA (woken every ~7 s by roam events)
   * - Wi-Fi associated (-80 dBm), WoWLAN, roaming paused in suspend
     - ~15 mA (900 s, one continuous suspend)
   * - Wi-Fi associated, WoWLAN on TCP/QUIC only, every third beacon
     - 11.9 mA (1 h, one continuous suspend)

With the later power work (USB PHY off when unplugged, thermal zones on TMU
interrupts) the Wi-Fi-down floor is 8.0 mA on the reference unit (1 h).

The vendor kernel reaches 5.0 mA (Wi-Fi off) and 10.0 mA (associated) on the
same tablet. What the remaining 3 mA are is not known. Ruled out: PMU sleep
configuration, PMIC rail modes, pin states in sleep, the 24 MHz crystal, the
charger's ``CNFG_00``, the S2ABB01 eMMC supply chip, power to the Wi-Fi chip,
and the sensor, touch, touch key and SD host drivers (one hour with all of
them unbound: no change).

Testing pitfalls
================

- Test unplugged. With a cable attached the vendor kernel never suspends at
  all (``vbus_present`` wakeup source).
- Don't use the download-mode button combination to recover a hung sleep
  test if RAM contents matter: it wipes DRAM. A plain long-press reset keeps
  DRAM but clears the PMU ``INFORM`` registers.
- A watchdog kept running through suspend resets the SoC during the firmware
  sleep; let it stop.
- ``printk.console_suspend=N`` keeps suspend-time messages in the RAM log.
- ``pm_test`` bypasses the cluster switch path; don't use it with this code.
- The fuel gauge's 0.5 mAh steps make short runs meaningless for drain; use
  10 minutes or more per sample, an hour to tell 1 mA apart. The gauge's
  average current read after resume includes the resume itself.
- If deep sleep can't be used, ``s2idle`` works (devices suspend, CPUs idle in
  WFI) at a much higher drain.
