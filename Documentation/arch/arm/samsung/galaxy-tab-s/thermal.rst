.. SPDX-License-Identifier: GPL-2.0

=======
Thermal
=======

The SoC dtsi only had "active" trip points (85/103/110 C) and no cooling
maps on this board: a 4-thread CPU load plus a GPU benchmark reached 138 C in
28 s and nothing throttled. The 120 C critical trip fired "hardware
protection shutdown" but nothing powered off.

Board DT now has:

- passive trips at 75 C (power allocator switch-on) and 90 C (control
  temperature) for the CPU and GPU zones, critical at 115 C;
- ``CONFIG_THERMAL_EMERGENCY_POWEROFF_DELAY_MS`` set, so a critical trip
  really powers off (``syscon-poweroff`` via PS_HOLD);
- polling every 1000 ms, so a throttle is released when the temperature
  falls (with IRQ-only updates it stayed clipped);
- the power allocator (IPA) as default governor with an energy model for the
  A15s and the GPU. Coefficients are measured (battery current over idle at
  pinned OPPs, all cores busy): A15 470, A7 100, GPU 5500 uW/MHz/V^2 (the
  first estimates were 600/130/3300, the GPU with one core group).
  Sustainable power 4000 mW, GPU weight 3:1 over the CPU.

Results under combined CPU + GPU load (300 s, last 200 s averaged):

===================  ==========  ========  ========  =======
Governor             Temp C      CPU MHz   GPU MHz   fps
===================  ==========  ========  ========  =======
step_wise            87.7        1266      327       107
IPA, equal weights   86.4        1232      195       62
IPA, GPU 3:1         87.3        1009      527       143
===================  ==========  ========  ========  =======

With equal weights the GPU starves (its request is power x load at the current
OPP, which stays small at 177 MHz). This fanless body sustains roughly
1.2 GHz on all four A15s under long combined load; extra thermal pads between
the shields and the back cover are known to help by 12-17 C.

With the measured coefficients and all six GPU cores (b181, tablet flat on a
table, air-conditioned room), 8 minutes of four A15 threads plus the GPU flat
out peaked at 74 C (GPU weight 3:1: CPU average 1753 MHz, GPU 516 MHz) and
81 C (weight 1:1: 1734 / 553 MHz). Neither reached the 90 C control point,
so the weights couldn't be compared yet; that takes a 25-30 minute soak.
The earlier table above was measured in a warmer room.
