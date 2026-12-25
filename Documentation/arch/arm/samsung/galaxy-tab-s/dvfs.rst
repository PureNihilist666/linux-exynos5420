.. SPDX-License-Identifier: GPL-2.0

================================
Voltages (ASV) and bus scaling
================================

ASV: per-chip voltages
======================

Exynos 5420 chips are binned at the factory. The speed group is fused into
``CHIPID+0x4`` (USESG, SG_A/SG_B, sign) with the HPM value at ``CHIPID+0x1c``.
The vendor kernel picks a voltage per OPP and group from tables
(``asv-exynos5420.h``); mainline's generic DT voltages are those of the
slowest chips.

``drivers/soc/samsung/exynos5420-asv.c`` reads the fuses and adjusts the OPP
tables of the A15 and A7 CPUs, the GPU, MIF (DRAM) and INT once their
drivers bind (``dev_pm_opp_adjust_voltage``, never above the DT value). It
also programs the SRAM EMA settings in SYSREG that the vendor sets per group.
The A7 OPPs go down to 200 MHz (``BUCK6`` and ``BUCK2`` floors 700 mV). Examples for group 4:

============  ============  ===========
OPP           DT (generic)  ASV group 4
============  ============  ===========
A15 1.8 GHz   1250 mV       1175 mV
A15 700 MHz   912.5 mV      900 mV
GPU 600 MHz   1150 mV       1012.5 mV
MIF 800 MHz   1050 mV       962.5 mV
============  ============  ===========

Debugfs ``exynos5420-asv/`` shows the group and allows test offsets
(``arm_offset_uv``, ``g3d_offset_uv`` ...). Boot parameters
``exynos5420_asv.*_opp_offsets=`` / ``*_offset_uv=`` apply per-OPP offsets
before scaling starts. Note that an OPP voltage change only reaches the
regulator on the next OPP change; the driver steps through a neighbour OPP
to apply runtime offsets at once. That step is skipped for the CPU cluster
not in use: it is powered down, its dividers can't settle, and the next
switch to it sets the voltage through the OPP core anyway.

Adaptive body bias (ABB)
========================

PMU ``BIAS_CON`` registers (ARM 0x780, INT 0x784, MIF 0x788, KFC 0x78c, G3D
0x790): 0x80000000 = bypass, ``0x80000080 | ratio`` with ratio 0-20 =
x0.60-x1.60. Above x1.00 is reverse bias (slower, less leakage). The vendor
kernel only writes ARM = bypass and MIF = x1.30; the driver applies exactly
that. Forward bias bought 12-25 mV of margin for +250 mA at load (a large net
loss); reverse bias made no measurable difference at stock voltage.

Undervolt margins (reference unit)
==================================

Measured with self-checking CPU/GPU/memory stress, 30 min mixed real-use
soaks, a charged battery. **Not** defaults; every chip differs.

- A15: ~131-150 mV below the group 4 table at each OPP when tested one OPP at
  a time; all OPPs at their edge together crash, so a guardband of ~25 mV is
  needed. Daily-use proposal: -75 mV (low OPPs) to -125 mV (1.9 GHz).
- A7 (KFC): the lowest passing voltage (4 threads, self-checking) was
  1075 mV at 1.3 GHz, 950 mV at 1 GHz, 831 mV at 700 MHz and 737.5 mV at
  500 MHz; 400 MHz failed silently at 700 mV (wrong results, no crash), and
  200-300 MHz pass at the 700 mV regulator floor. Daily use at those values
  plus 25 mV (-112.5 mV at 1.3 GHz to -175 mV at 200-300 MHz from the group 4
  table) passed 30 min soaks with hundreds of cluster switches.
- GPU: pinned single-OPP sweeps passed -300 mV, but real use (power domain
  cycling, DVFS at low voltage) fails beyond -100 to -125 mV. GPU tests must
  include idle gaps.
- GPU SRAM (LDO27): no usable margin below 975 mV.
- MIF: -87.5 mV edge (memory errors at -100), INT: fine down to its 800 mV
  floor.
- Low-voltage SRAM failures can be silent. The vendor never runs the CPUs
  below 900 mV.

MIF (DRAM) devfreq
==================

``exynos5422-dmc`` works on the 5420 with LPDDR3 timings in DT derived from
the vendor DREX values (``exynos5420_bus_mif.c``; SBOOT programs the same
800 MHz row). A separate BPLL rate table is needed. OPPs 200-800 MHz
(160 MHz left out); idles at 200 MHz. 600 s of random switching with a memory
checker: 0 errors. The driver runs in polling mode here (100 ms, PPMU
counters); its load is proportional to bandwidth.

Policy:

- **Stepped governor** (``devfreq_stepped_tune()``: step up one OPP above
  70 % load, down after 3 samples below what the next lower OPP would read,
  straight to the lowest OPP the load fits). Upstream's ``simple_ondemand``
  with upthreshold 10 jumps to 800 MHz as soon as anything streams: a
  full-screen 60 fps GPU animation sat at 800 MHz with 31 % load.
  ``exynos5422_dmc.stepped=0`` restores it; its thresholds are in debugfs
  (``10c20000.memory-controller/``).
- **CPU-driven floor** from ``exynos5420-bl-cpufreq`` (vendor table): A15 at
  1.6 GHz and up 732 MHz, 1.2 GHz 666, 1 GHz 532, below 400 MHz; A7 at 1 GHz
  and up 266 MHz. Work that waits on memory latency shows a low bus load but
  runs 2.4x faster at 800 than at 266 MHz.
- An updating display needs at least 266 MHz: at 200 MHz a 60 fps animation
  drops a frame every ~20 s and continuous fbdev updates went black. A static
  (self-refreshing) panel is fine at 200 MHz. Too low a DRAM clock also makes
  the GPU raise its own clock, which costs more than it saves.

Measured on one SM-T700 (battery current, brightness 135): a full-screen
60 fps GPU animation settles at 400 MHz instead of 800 for 35-59 mA less
(~7-10 %) at the same frame rate; touch-driven CPU replays and light screen
updates are unchanged; DRAM at 800 instead of 200 MHz costs ~26 mA at idle.

Fixed along the way: in polling mode the driver never reported its current
frequency to devfreq, so every governor worked from a stale value
(``simple_ondemand`` could only ever pick 200 or 800 MHz).

INT devfreq
===========

On this board ``aclk400_wcore`` runs from SPLL via the switch mux
``mout_sw_aclk400_wcore``, not from the divider that ``exynos-bus`` scales.
The switch muxes (wcore, mscl, disp1) must be ``nMUX_F`` with
``CLK_SET_RATE_PARENT`` (Samsung's ``MUX()`` adds
``CLK_SET_RATE_NO_REPARENT``) so a rate request can pick SPLL 400 MHz or the
CPLL divider. With that, 16 bus devfreq devices scale and get ASV voltages.

Suspend and reboot
==================

The vendor kernel moves MIF to 800 MHz and INT to 400 MHz on suspend and on
reboot. Mainline must do the same (``opp-suspend`` on the top OPP of the DMC
and every bus table, and a DMC shutdown hook): SBOOT does not reprogram the
buses on a warm reboot, and the eMMC failed with I/O errors when they were
left at their lowest OPP.
