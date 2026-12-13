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
- Only the first core group (4 of 6 cores) is used: MP6 is a 4+2 design with
  non-coherent L2s, which Panfrost/Mesa don't split jobs across.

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

Testing tips
============

- ``kmscube`` exits when stdin is readable; over SSH run
  ``sleep 20 | kmscube -D /dev/dri/card0``.
- glmark2 is not packaged for armv7 Alpine; build ``glmark2-es2-drm``.
- ``glmark2 --validate`` references assume an 800x600 window; at 1600x2560
  they are only good as a before/after comparison.
