.. SPDX-License-Identifier: GPL-2.0

==========================
Debugging on these tablets
==========================

Getting a shell
===============

- UART is on the micro-USB port behind a 619 kOhm ID jig (``ttySAC2``,
  115200), so serial and USB networking exclude each other.
- USB networking: a configfs gadget with NCM (ECM and RNDIS as fallbacks) and
  an SSH server in the initramfs is the most practical console. Disable USB
  2.0 LPM on the gadget (``snps,usb2-gadget-lpm-disable``): with LPM the host
  puts the link into L1 and single packets sit in the gadget until the next
  one arrives (3 s pings, stalling SSH).

Reading logs after a crash without a UART
=========================================

- SBOOT passes ``sec_log=0x200000@0x26000000``: a 2 MiB RAM ring that SBOOT
  writes its own boot log to. A small console driver that appends kernel
  messages to it (header magic "LOGM" at base-8, write pointer at base-4)
  makes the last kernel messages readable after a reset.
- From TWRP (Samsung 3.4 kernel), the whole ring is ``/proc/sec_log``;
  ``/proc/last_kmsg`` is TWRP's own ram_console and only shows TWRP. Find a
  boot by its "Linux version" line, not by position: the ring wraps.
- SBOOT's own entries ("Samsung S-Boot 4.0" blocks) show ``RST_STAT``,
  ``PMIC_PWRON``, ``INFORM3`` and its charger/download decisions for every
  boot, which tells how the previous run ended.
- The reset method decides what survives (see :doc:`boot`): avoid the
  download-mode combination when the RAM log matters.
- PMU ``INFORM5``/``INFORM7`` survive software and watchdog resets and can
  hold breadcrumbs; a PMIC manual reset clears them.

Register access
===============

- ``/dev/mem`` with ``mmap`` (``read()`` refuses non-RAM on ARM) works for
  single registers.
- Some regions abort and reset the SoC when read: the whole CCI block, the
  PMU page read as a block (it has holes; read single registers), CMU windows
  beyond the defined registers, blocks in powered-off domains (audio GPIO bank
  0x03860000 with MAU off), the boot ROM at 0x02000000. Never walk the PMU
  regmap in debugfs: it faults and reboots.
- For I2C chips with a bound driver, use ``I2C_RDWR`` with a combined
  write+read message; separate write and read calls interleave with the
  driver.

Tracing
=======

- kprobe events with register arguments (ARM: ``%r0``..``%r3``, 64-bit
  arguments in register pairs, the next argument at ``+0(%sp)``) and
  ``dynamic_debug`` cover most needs; mount tracefs first.
- ``rpm`` tracepoints show runtime PM usage counts without
  ``PM_ADVANCED_DEBUG``.
- ``pm_print_times`` + ``printk.console_suspend=N`` for suspend hangs.
- ``/sys/power/pm_wakeup_irq`` names the interrupt that woke the system.

Sleep tests
===========

- Test unplugged; log to a file on the eMMC and read it after replugging.
- Use the SoC RTC alarm (``rtc-s3c``) as the timed wake; RTC device numbers
  change between boots, so look them up by name.
- Measure drain with the fuel gauge coulomb counter over 10 minutes or more.
- A hung sleep is told apart from a sleep without wake by current: ~10 mA
  asleep versus 100+ mA stuck awake.
