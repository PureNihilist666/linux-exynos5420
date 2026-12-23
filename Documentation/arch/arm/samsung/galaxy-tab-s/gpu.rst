.. SPDX-License-Identifier: GPL-2.0

=====================
GPU (Mali-T628 MP6)
=====================

``panfrost`` drives the GPU (``samsung,exynos5420-mali``). Mesa reports it as
"Mali-T620 (Panfrost)" with **OpenGL ES 2.0** only; there is no Vulkan for
Midgard GPUs.

Requirements and fixes
======================

- **LDO27 (G3D SRAM) must stay on.** Panfrost only handles ``mali-supply``
  (BUCK4); with LDO27 off the GPU ID reads as garbage (0x1614 instead of
  0x620) and power transitions time out. LDO27 is ``regulator-always-on``.
- BUCK4 must stay on as well, or the G3D power domain fails to switch off
  ("Power domain G3D disable failed").
- Runtime PM unprepares the GPU clock on Exynos 5420
  (``GPU_PM_RT_UNPREPARE``), so the G3D sub-CMU and the G3D power domain
  really switch off when the GPU is idle.
- Upstream bug fixed along the way: ``panfrost_remove()`` took a runtime PM
  reference it never dropped, so after a module reload the GPU never
  suspended again.
- **VPLL changes under load**: ``mout_aclk_g3d`` runs from VPLL, and changing
  VPLL's rate relocks the PLL under a running GPU, which corrupts its output
  (dark/grey bands on screen). A clock notifier now parks G3D on DPLL with a
  matching divider for the duration of the change, as the vendor driver does.
- All six cores are used for fragment shading (see "Core groups" below).

Core groups
===========

MP6 is two core groups, 4 + 2 shader cores, each with its own L2 cache; the
L2s aren't coherent with each other. The tiler lives in group 0, so vertex,
tiler and compute jobs must run there. Fragment jobs shade independent tiles
and need no coherency between threads: like the vendor driver, Panfrost now
powers both groups and gives fragment jobs (job slot 0) all six cores, while
the other slots stay on group 0. Every job already cleans and invalidates
the caches at its start and end, which covers the hand-off between groups.
Upstream used group 0 only, because running *all* jobs on all cores broke
rendering. Mesa exposes OpenGL ES 2.0 on the T628 (no SSBOs, image stores or
atomics), so no fragment job can depend on cross-core coherency.
``panfrost.all_core_groups=0`` restores the old behaviour (applied at the
next GPU power-on).

On one SM-T700, GPU pinned, results bit-identical in both modes:

=============================  ===============  ===============
Test                           group 0 (4)      both groups (6)
=============================  ===============  ===============
glmark2 subset, 1280x800       64               74-76
glmark2 phong / jellyfish      88 / 46 fps      107-110 / 66-67
gpucheck 256 px, frames/30 s   270              360
battery mA per frame/s, avg    42               40
same speed: 4 @ 600 MHz vs     11.5 fps,        11.9 fps,
6 @ 420 MHz                    554 mA           462 mA
=============================  ===============  ===============

Texture-bound scenes are limited by memory bandwidth and don't gain.
Panfrost's job watchdog is a fixed 500 ms: a single huge fragment job
(gpucheck at 1024 px from a low devfreq step) can still exceed it; with four
cores this happened even at 600 MHz.

Frequencies and voltages
========================

OPPs 177, 266, 350, 420, 480, 543 and 600 MHz. Voltages come from the chip's
ASV group (see :doc:`dvfs`); on group 4 the top OPP runs at 1012.5 mV instead
of the generic 1150 mV.

Governor
========

``simple_ondemand`` jumps straight to the top OPP above 45 % load. A new
``stepped`` devfreq governor (per-OPP up/down thresholds, like the vendor
Mali DVFS table) is the default for Exynos 5420:

=================  =====  ===========  ===========  ==========
Governor           Score  Average MHz  Transitions  Max temp C
=================  =====  ===========  ===========  ==========
simple_ondemand    144    580          144          70
stepped (tuned)    144    566          111          72
performance        144    600          0            73
=================  =====  ===========  ===========  ==========

glmark2 (flat-out load) can't separate them further. At 60 fps (vsync),
``stepped`` held the same frame rate at a 26 % lower average clock than
``simple_ondemand`` with a ninth of the transitions. The vendor thresholds
(99 %) don't work with Panfrost's busy time, which includes gaps between jobs;
the tuned table uses 90 %.

With all six cores the default thresholds made a steady load bounce between
neighbouring OPPs (420/480/543 MHz, or 543/600 MHz up to 750 times in ten
minutes), with longer worst-case frames, and 420 MHz turned out to give the
most frames per mA. The Exynos 5420 policy (``panfrost_compatible``) is now:
step up above 90 % load, but at 420 and 480 MHz only above 97 %; step down
after 4 samples (200 ms) below the lower OPP's level.

Game-like load (``gpucheck`` paced at a fixed frame rate, CPU one frame
ahead, every frame on time in all runs), battery current:

=====================  =====================  ======================
Load                   one-sample step-down   new policy
=====================  =====================  ======================
30 fps, mid            609 mA, 229 changes,   545-549 mA, 2-4 changes,
                       worst frame 42.6 ms    steady 420, 37.7-39.7 ms
30 fps, heavy          759 mA, 163 changes,   747 mA, 5 changes,
                       worst frame 47.5 ms    36.6 ms
=====================  =====================  ======================

Skipping 266 MHz (same voltage as 350 MHz with the daily undervolt) saved
nothing. Thresholds stay adjustable under ``/sys/class/devfreq/*.gpu/stepped/``.
Raising an OPP's up threshold also re-derives the step-down threshold of the
OPP above it (543 MHz: 81 % instead of 75 %), so a heavy load settles on the
held 480 MHz instead of stopping at 543 MHz (same battery current).

DRAM floor
==========

The DRAM (DMC) governor follows bandwidth utilisation, which stays low under
fragment shading, so DRAM idled at 200 MHz while the GPU clocked up to make
up for the memory latency. Panfrost now holds a DRAM floor through a
``DEV_PM_QOS_MIN_FREQUENCY`` request on the DMC: 400 MHz from GPU 350 MHz,
800 MHz from 480 MHz, falling back to 400 only at 350 MHz (so the two don't
chase each other), and none below 350 MHz or while the GPU is suspended.
``panfrost.mif_floor=0`` turns it off (applied at the next GPU clock change).

Paced load, screen off, two runs each, all frames on time:

==================  ======================  ======================
Load                no floor                floor
==================  ======================  ======================
30 fps, mid         499-564 mA, GPU 420-480  437-471 mA, GPU 350
30 fps, heavy       730-759 mA, GPU 600      729-734 mA, GPU 543
60 fps, light       408-413 mA (GPU 266, no floor either way)
==================  ======================  ======================

A fixed 800 MHz floor let the heavy load run at GPU 480 MHz (637 mA); with
the GPU starting at 600 MHz it stops at 543 MHz, whose step-down threshold
isn't reached. With the screen on the floor helps as much: 656 mA without,
557-605 mA with it (GPU 420 -> 350 MHz).

Other measurements
==================

- Runtime-PM autosuspend delay (default 50 ms): 20, 50, 100 and 200 ms gave
  the same current at 10 and 30 fps (within +-7 mA). Left at 50 ms.
- CPU-heavy frames (many draw calls) on the daily A7 profile keep the frame
  rate, but the worst frame-to-frame interval is 46 ms at 30 fps against
  34 ms on the A15s, for 34 mA (10 %) less. That trade-off belongs to a game
  mode in the user-space power policy, not to a kernel default.

Testing tips
============

- ``kmscube`` exits when stdin is readable; over SSH run
  ``sleep 20 | kmscube -D /dev/dri/card0``.
- glmark2 is not packaged for armv7 Alpine; build ``glmark2-es2-drm``.
- ``glmark2 --validate`` references assume an 800x600 window; at 1600x2560
  they are only good as a before/after comparison.
