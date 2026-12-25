.. SPDX-License-Identifier: GPL-2.0

=======
Display
=======

Pipeline
========

FIMD1 (0x14400000) -> MIC (0x145a0000) -> DSIM1 (0x14500000, 4 lanes) ->
Samsung S6E3HA1 panel, DSI **video mode** with panel self refresh.

- The MIC (mobile image compressor) is mandatory: 4 lanes at 1024 Mbit/s
  carry 4.1 Gbit/s, 1600x2560 at 60 Hz needs ~6 Gbit/s. The MIC halves the
  line payload (bit stream 800 pixels per line).
- Mode: 1600x2560, HFP 10, HBP 10, HSW 5, VFP 11, VBP 4, VSW 1; pixel clock
  251.16 MHz (FIMD runs from 532/2 = 266 MHz, ~63.5 Hz of frames into a
  ~59.7 Hz panel; harmless with self refresh).
- Panel flags: video, burst, no HFP, no EOT packet.
- SBOOT shows the logo and then switches the scan-out and the DISP power
  domain off; the panel keeps the logo in its own frame memory. A
  ``simple-framebuffer`` on the bootloader framebuffer therefore shows
  nothing: the full DRM driver chain is needed for any output.

Driver changes (exynos DRM, samsung-dsim, panel)
================================================

- ``drivers/gpu/drm/panel/panel-samsung-s6e3ha1*.c``: new panel driver.
  Power-up order LDO28 -> LDO17 -> 5 ms -> LDO29 -> 30 ms, reset high-low-high
  (1 ms each) then 10 ms; init sequence from the vendor driver (MIC on, PSR
  on, pentile setup, POC, TE on).
- Brightness uses Samsung's "dynamic AID" algorithm, ported from the vendor
  ``dynamic_aid.c`` and checked byte for byte against the vendor code for all
  63 levels, fed with the panel's own calibration (MTP 0xC8, 87 bytes; ELVSS
  0xB6). Brightness 0-255 follows the vendor table below 30 nit and is
  linear from 30 to 300 nit above it (default 135 = 162 nit).
- DT: the 5420 DSI node is **DSIM1**, so its PHY is ``<&mipi_phy 3>`` (PMU
  0x718). The SoC dtsi had ``<&mipi_phy 1>`` (DSIM0, the 5250 layout).
- samsung-dsim ``DSIM_TYPE_EXYNOS5420``: 12-bit vertical resolution field,
  MIC registers (MIC_CTRL 0x88, MIC_ON_H 0x90, MIC_ON_HFP 0x9c), porches in
  pixels and no HFP rounding in MIC mode, fixed vendor D-PHY timings at
  512 MHz (the computed ones put TLPX under spec).
- **HS clock order**: on a freshly powered D-PHY the HS clock must be
  requested *after* the lanes are enabled (``hsclk_after_lanes``). Requesting
  it first makes the first bring-up after a power cycle fail silently: the
  controller "sends" commands that never reach the panel.
- ``exynos_drm_mic``: Exynos 5420 variant (no DSD mux, no clocks, fixed
  CORE_PARA values). FIMD clears the MIC bypass bit in DISP1BLK_CFG when a
  MIC is in the path.
- FIMD in RGB mode must clear all trigger bits; mainline set TRGMODE for RGB
  too, leaving FIMD waiting for a software trigger that never came (black
  screen).
- A failed DCS read (BTA) leaves the TX engine stalled behind it; set the
  maximum return packet size before reading the panel ID.

Panel self refresh (PSR)
========================

The vendor kernel runs the panel in video mode with frames gated by TE
("VIDEO_PSR", ``CONFIG_FB_HW_TRIGGER``): FIMD's per-TE hardware trigger
releases one frame per TE pulse, and masking the trigger stops scan-out while
the panel refreshes itself from its RAM. Mainline does the same
(``samsung,te-self-refresh`` on the FIMD node, GPJ4(0) in TE function):

- any atomic flush, vblank enable or vblank wait unmasks the trigger;
- 100 ms after the last update (vblank off delay with PSR) it is masked again
  and the DSI lanes drop out of HS.
- fbcon needs ``vt.global_cursor_default=0`` or the blinking cursor keeps
  the link busy; fbdev damage goes through ``drm_atomic_helper_dirtyfb``.
- Never combine ``drm.debug`` with a console on the panel: every debug line
  is a damage update, which logs another line.
- 50 ms after the trigger is masked FIMD also gates its bus clock and pixel
  clock (``exynosdrm.psr_clk_gate``, default on); every FIMD entry point
  ungates them first. A static screen drops from ~210 to ~197 mA. Gating in
  the same instant as the mask raced the last frame (garbage, 551 mA), hence
  the two stages. Don't peek FIMD registers while gated: the bus hangs and
  the watchdog resets the SoC.
- Measured and left alone: gating DSIM or the SMMUs, the display buses at
  100 MHz (no gain) and switching the DISP1 power domain off (breaks the
  display until a reboot).

Power with the screen on
========================

Static black screen at brightness 135: ~197 mA, of which the panel takes
~95 mA (display-off DCS: 205 mA, sleep-in: 113 mA) and the display path on
the SoC ~30 mA. A white screen costs ~535 mA.

The panel's ACL (automatic current limiting, DCS 55h with the ACL ELVSS
row) is a module parameter, ``panel_samsung_s6e3ha1.acl`` (default off, as
it dims bright content): white at 135 drops to ~490 mA; grey and black are
unchanged. It is not used in HBM.

Blanking through fbdev
======================

``drm_fb_helper`` remembers a DPMS state set through ``FBIOBLANK``: a
restore of the fbdev configuration (the last DRM file closing, also a
render-only client) and fbcon's pan on resume keep a blanked display off
instead of lighting the panel with stale contents.

Display bus clocks at power-up
==============================

The display buses (``bus-disp1`` = ACLK400_DISP1, ``bus-disp1-fimd`` =
ACLK300_DISP1) follow WCORE through the passive devfreq governor. With the
screen blanked for more than a few seconds they drop to the lowest level, and
a pipeline that powers up with them at 200 MHz never starts: no frame leaves
FIMD (DSIM sees no FRAME_DONE), and every commit times out until a reboot.
Once running, 200 MHz is fine; only the power-up fails. System resume never
hit it because the suspend OPP of both buses is the top level. The vendor
FIMD driver raises an INT/MIF QoS floor before unblanking; here the two OPP
tables simply have no 200 MHz level (floor 300 MHz).

GPU clock artefacts
===================

Thin grey/black bands in the top part of the screen during GPU load are not
tearing: the GPU clock (``mout_aclk_g3d``) runs straight off VPLL, and
devfreq reprogrammed VPLL while the GPU was running. The clock driver now
moves G3D to DPLL (with a matching divider) during VPLL rate changes, like
the vendor GPU driver. See :doc:`gpu`.

Other notes
===========

- "DSI Error Report: 0x8000" (protocol violation) once at boot comes from the
  panel and is harmless.
- Resetting the panel while the HS clock runs makes it stop answering until a
  full re-init.
- Live DCS access for experiments: DSIM packet header 0x14500034, payload
  0x14500038.
