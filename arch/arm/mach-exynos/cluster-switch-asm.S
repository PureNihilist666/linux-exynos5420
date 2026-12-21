/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Exynos5420 single-CPU cluster switch: low-level parts.
 *
 * exynos_cs_inbound runs on the inbound core with the MMU off, entered in
 * SVC mode from the secure firmware's NS SYSRAM boot dispatcher (CPU_STATE
 * CORE_SWITCH flag, entry address in NS+0x18).  It is gated on cs_go, which
 * the outbound core sets after its context is saved and all caches are
 * flushed.
 *
 * exynos_cs_finish_tail is the outbound core's last stretch.  It runs on the
 * stack the inbound core will resume on, so after releasing the inbound core
 * it must not touch memory except through registers: no stack, no calls.
 *
 * exynos_cs_par_down is the outbound side of the parallel (whole-cluster)
 * switch: caches off, flush (L1 only, or L1 + L2 for the last man), leave
 * coherency, then the tail.  Everything it needs comes in registers, because
 * after an L1-only flush a load with the D-cache off may miss data that is
 * still dirty in the shared L2.
 *
 * cs_go layout (own cache line, read by the inbound stub with the MMU off):
 *   +0 go: 0 wait, CS_GO_RELEASE run, CS_GO_ABORT park
 *   +4 physical address of CORE_STATUS of the outbound cluster's core 0
 *      (0: do not wait)
 *   +8 mask of outbound cores (bit n = core n) that must be powered off
 *      before any inbound core touches cached memory: the last of them
 *      cleans the outbound L2 in SMC_CMD_SHUTDOWN(CLUSTER)
 *   +12 physical address of the inbound crumb words (one per core, 0 = none):
 *      the stub stores (cs_go+16 sequence << 8) | 0x10 on entry, | 0x11 when
 *      released, | 0x12 when the outbound cores are off (| 0x1e if one never
 *      went off, | 0x1d on abort/timeout)
 */

#include <linux/linkage.h>
#include <asm/assembler.h>
#include "smc.h"

#define CS_PMU_PHYS		0x10040000
#define CS_INFORM4		0x0810
#define CS_GO_RELEASE		1
#define CS_GO_ABORT		0xdead
/* ~1 s of uncached loads on a freshly reset A7/A15 */
#define CS_SPIN_LOOPS		0x00800000
#define S5P_INFORM0_OFF		0x0800

	.arch	armv7-a
	.arch_extension sec

	.text
	.arm
	.align	5
/*
 * exynos_cs_park: parking stub for the sleeping cluster's cores 1-3, which
 * the vendor sleep sequence wants locally powered. Entered from the NS SYSRAM
 * dispatcher (flags 0x10 -> NS+0x18) with the MMU off; never returns, so the
 * PMU can power the core down again (needs STANDBYWFI).
 */
ENTRY(exynos_cs_park)
	dsb
1:	wfi
	b	1b
ENDPROC(exynos_cs_park)

	.align	5
ENTRY(exynos_cs_inbound)
	mrc	p15, 0, r0, c0, c0, 5		@ MPIDR
	ubfx	r0, r0, #8, #4			@ aff1 (cluster)
	ldr	r1, =(CS_PMU_PHYS + CS_INFORM4)
	ldr	r2, =0x5c000010
	orr	r2, r2, r0
	str	r2, [r1]			@ breadcrumb: stub entry
	dsb

	adr_l	r3, cs_go			@ phys address (MMU off)
	mrc	p15, 0, r10, c0, c0, 5
	and	r10, r10, #3			@ core within the cluster
	ldr	r9, [r3, #12]			@ inbound crumbs (phys) or 0
	cmp	r9, #0
	addne	r9, r9, r10, lsl #2
	ldr	r11, [r3, #16]			@ switch sequence
	lsl	r11, r11, #8
	orr	r2, r11, #0x10
	cmp	r9, #0
	strne	r2, [r9]
	dsb
	ldr	r4, =CS_SPIN_LOOPS
	ldr	r5, =CS_GO_ABORT
1:	ldr	r2, [r3]
	cmp	r2, #CS_GO_RELEASE
	beq	3f
	cmp	r2, r5
	beq	2f
	subs	r4, r4, #1
	bne	1b

	/* abort or timeout: leave a crumb and park */
2:	ldr	r2, =0x5c0000d0
	orr	r2, r2, r0
	str	r2, [r1]
	orr	r2, r11, #0x1d
	cmp	r9, #0
	strne	r2, [r9]
	dsb
4:	wfi
	b	4b

	/*
	 * Released.  Like stock (WAIT_FOR_OB_L2FLUSH), do not touch cached
	 * kernel data until the outbound cores are really powered off: the
	 * firmware cleans the outbound L2 in SMC_CMD_SHUTDOWN, and a NS
	 * set/way flush alone was not enough (stale stack seen on KFC).
	 * cs_go+4: physical CORE_STATUS of outbound core 0, cs_go+8: mask of
	 * the outbound cores to wait for (registers 0x80 apart).
	 */
3:	orr	r2, r11, #0x11
	cmp	r9, #0
	strne	r2, [r9]
	dsb
	ldr	r6, [r3, #4]
	cmp	r6, #0
	beq	6f
	ldr	r7, [r3, #8]
	ldr	r8, =0x5c000020			@ crumb: outbound off, go
9:	tst	r7, #1
	beq	10f
	ldr	r4, =CS_SPIN_LOOPS
5:	ldr	r2, [r6]
	tst	r2, #3
	beq	10f
	subs	r4, r4, #1
	bne	5b
	ldr	r8, =0x5c0000e0			@ an outbound core never went off
10:	add	r6, r6, #0x80
	lsrs	r7, r7, #1
	bne	9b
	orr	r2, r8, r0
	str	r2, [r1]
	and	r2, r8, #0xff			@ 0x20 ok / 0xe0 an outbound core stayed on
	cmp	r2, #0x20
	orreq	r2, r11, #0x12
	orrne	r2, r11, #0x1e
	cmp	r9, #0
	strne	r2, [r9]
	dsb
6:	b	cpu_resume_arm
ENDPROC(exynos_cs_inbound)
	.ltorg

/*
 * void exynos_cs_finish_tail(u32 *go, void __iomem *pmu, u32 core_cfg_off,
 *			      u32 flags)
 *
 * Called with the D-cache already disabled and flushed (SCTLR.C = 0) and
 * local coherency off.  MMU still on, so @go and @pmu are virtual.
 * @flags: CS_TAIL_SMC issue SMC_CMD_SHUTDOWN (else just WFI),
 * CS_TAIL_NORELEASE leave @go alone (a non-last core of a parallel switch),
 * CS_TAIL_CORE shut down the core only (else the cluster: L2 clean).
 * Never returns.
 */
	.align	5
ENTRY(exynos_cs_finish_tail)
	mov	r4, r0				@ go
	mov	r5, r1				@ pmu
	mov	r7, r3				@ flags

	ldr	r6, =0x5c000003
	str	r6, [r5, #CS_INFORM4]		@ breadcrumb: finisher done
	mov	r6, #0
	str	r6, [r5, r2]			@ CORE_CONFIGURATION(ob) = 0
	dsb

	/* cpu_proc_fin equivalent (cpu_v7_proc_fin), inline: no stack */
	mrc	p15, 0, r6, c1, c0, 0
	bic	r6, r6, #0x1000			@ I
	bic	r6, r6, #0x0006			@ C, A
	mcr	p15, 0, r6, c1, c0, 0
	isb

	/* release the inbound core(s) */
	tst	r7, #CS_TAIL_NORELEASE
	bne	1f
	mov	r6, #CS_GO_RELEASE
	str	r6, [r4]
	dsb
	sev

1:	tst	r7, #CS_TAIL_SMC
	beq	2f

	mov	r0, #SMC_CMD_SHUTDOWN
	tst	r7, #CS_TAIL_CORE
	moveq	r1, #OP_TYPE_CLUSTER
	movne	r1, #OP_TYPE_CORE
	mov	r2, #SMC_POWERSTATE_SWITCH
	mov	r3, #0
	dsb
	smc	#0

	/* the shutdown SMC returned: registers may be clobbered */
	ldr	r0, =pmu_base_addr
	ldr	r0, [r0]
	ldr	r1, =0x5c0000ee
	str	r1, [r0, #CS_INFORM4]
	dsb
2:	dsb
	wfi
	b	2b
ENDPROC(exynos_cs_finish_tail)
	.ltorg

/*
 * void exynos_cs_par_down(u32 *go, void __iomem *pmu, u32 core_cfg_off,
 *			   u32 flags)
 *
 * Outbound core of a parallel switch, from its cpu_suspend() finisher:
 * D-cache off, clean+invalidate L1 (CS_DOWN_FLUSH_ALL: all levels, the last
 * man), leave coherency (erratum 799270: dummy device load before the ACTLR
 * write, as in mcpm-exynos.c), then exynos_cs_finish_tail(@flags).
 * CS_DOWN_KEEP_SMP (the non-last cores) skips the ACTLR.SMP clear: ACTLR is
 * not banked, so the secure firmware would run SMC_CMD_SHUTDOWN outside
 * coherency, and with several cores in it at once that hung the switch
 * (b173 trace: all four cores in the finisher, the last man stopped while
 * waiting for the others).  Stock left SMP set too (cpu_proc_fin only).
 * v7_flush_dcache_* corrupt r0-r6, r9, r10 and use no stack, so the
 * arguments live in r7, r8, r11 and ip.  Never returns.
 */
	.align	5
ENTRY(exynos_cs_par_down)
	mov	r7, r0				@ go
	mov	r8, r1				@ pmu
	mov	r11, r2				@ core_cfg_off
	mov	ip, r3				@ flags
	mrc	p15, 0, r0, c1, c0, 0
	bic	r0, r0, #0x4			@ SCTLR.C
	mcr	p15, 0, r0, c1, c0, 0
	isb
	tst	ip, #CS_DOWN_FLUSH_ALL
	bne	1f
	bl	v7_flush_dcache_louis
	b	2f
1:	bl	v7_flush_dcache_all
2:	tst	ip, #CS_DOWN_KEEP_SMP
	bne	3f
	mrc	p15, 0, r0, c1, c0, 1
	bic	r0, r0, #(1 << 6)		@ ACTLR.SMP: leave coherency
	ldr	r4, [r8, #S5P_INFORM0_OFF]
	and	r4, r4, #0
	orr	r0, r0, r4
	mcr	p15, 0, r0, c1, c0, 1
3:	isb
	dsb
	mov	r0, r7
	mov	r1, r8
	mov	r2, r11
	mov	r3, ip
	b	exynos_cs_finish_tail
ENDPROC(exynos_cs_par_down)

	.data
	.align	6				@ own cache line
	.globl	cs_go
	.type	cs_go, #object
cs_go:
	.long	0
	.space	60
	.size	cs_go, 64
