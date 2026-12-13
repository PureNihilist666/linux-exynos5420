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
	dsb
4:	wfi
	b	4b

	/*
	 * Released.  Like stock (WAIT_FOR_OB_L2FLUSH), do not touch cached
	 * kernel data until the outbound core is really powered off: the
	 * firmware cleans the outbound L2 in SMC_CMD_SHUTDOWN, and a NS
	 * set/way flush alone was not enough (stale stack seen on KFC).
	 * cs_go+4 holds the physical address of the outbound CORE_STATUS.
	 */
3:	ldr	r6, [r3, #4]
	cmp	r6, #0
	beq	6f
	ldr	r4, =CS_SPIN_LOOPS
5:	ldr	r2, [r6]
	tst	r2, #3
	beq	7f
	subs	r4, r4, #1
	bne	5b
	ldr	r2, =0x5c0000e0			@ outbound never went off
	b	8f
7:	ldr	r2, =0x5c000020			@ outbound off, go
8:	orr	r2, r2, r0
	str	r2, [r1]
	dsb
6:	b	cpu_resume_arm
ENDPROC(exynos_cs_inbound)
	.ltorg

/*
 * void exynos_cs_finish_tail(u32 *go, void __iomem *pmu, u32 core_cfg_off,
 *			      u32 shutdown)
 *
 * Called with the D-cache already disabled and flushed (SCTLR.C = 0) and
 * local coherency off.  MMU still on, so @go and @pmu are virtual.
 * Never returns.
 */
	.align	5
ENTRY(exynos_cs_finish_tail)
	mov	r4, r0				@ go
	mov	r5, r1				@ pmu
	mov	r7, r3				@ shutdown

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

	/* release the inbound core */
	mov	r6, #CS_GO_RELEASE
	str	r6, [r4]
	dsb
	sev

	cmp	r7, #0
	beq	2f

	mov	r0, #SMC_CMD_SHUTDOWN
	mov	r1, #OP_TYPE_CLUSTER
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

	.data
	.align	6				@ own cache line
	.globl	cs_go
	.type	cs_go, #object
cs_go:
	.long	0
	.space	60
	.size	cs_go, 64
