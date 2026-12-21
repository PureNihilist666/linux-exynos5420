/* SPDX-License-Identifier: GPL-2.0 */
/*
 *  Copyright (c) 2012 Samsung Electronics.
 *
 * Exynos - SMC Call
 */

#ifndef __ASM_ARCH_EXYNOS_SMC_H
#define __ASM_ARCH_EXYNOS_SMC_H

#define SMC_CMD_INIT		(-1)
#define SMC_CMD_INFO		(-2)
/* For Power Management */
#define SMC_CMD_SLEEP		(-3)
#define SMC_CMD_CPU1BOOT	(-4)
#define SMC_CMD_CPU0AFTR	(-5)
#define SMC_CMD_SAVE		(-6)
#define SMC_CMD_SHUTDOWN	(-7)
/* For CP15 Access */
#define SMC_CMD_C15RESUME	(-11)
/* For L2 Cache Access */
#define SMC_CMD_L2X0CTRL	(-21)
#define SMC_CMD_L2X0SETUP1	(-22)
#define SMC_CMD_L2X0SETUP2	(-23)
#define SMC_CMD_L2X0INVALL	(-24)
#define SMC_CMD_L2X0DEBUG	(-25)

/* For Accessing CP15/SFR (General) */
#define SMC_CMD_REG		(-101)

/* defines for SMC_CMD_REG */
#define SMC_REG_CLASS_SFR_W	(0x1 << 30)
#define SMC_REG_ID_SFR_W(addr)	(SMC_REG_CLASS_SFR_W | ((addr) >> 2))

#ifndef __ASSEMBLY__

extern void exynos_smc(u32 cmd, u32 arg1, u32 arg2, u32 arg3);

#endif /* __ASSEMBLY__ */

/* op type for SMC_CMD_SAVE and SMC_CMD_SHUTDOWN */
#define OP_TYPE_CORE		0x0
#define OP_TYPE_CLUSTER		0x1

/* Power State required for SMC_CMD_SAVE and SMC_CMD_SHUTDOWN */
#define SMC_POWERSTATE_IDLE	0x1
#define SMC_POWERSTATE_SWITCH	0x2

/*
 * Exynos5420 non-secure SYSRAM (0x02073000) layout used by the secure
 * firmware's boot dispatcher for cluster switching (stock 3.4 bL_control.c).
 */
#define EXYNOS_NS_SWITCH_ADDR		0x18	/* inbound entry (phys) */
#define EXYNOS_NS_CPU_STATE(n)		(0x28 + 4 * (n))	/* boot flags */
#define EXYNOS_NS_GIC_FLAG(n)		(0x38 + 4 * (n))	/* fw "alive" */
#define EXYNOS_NS_DIRECT_GO_FLAG	0x20	/* AFTR magic: wake into ... */
#define EXYNOS_NS_DIRECT_GO_ADDR	0x24	/* ... this address (phys) */

/* CPU_STATE boot flag bits */
#define EXYNOS_CPU_STATE_BOOT_MASK		0x1f	/* reset/hotplug/... modes */
#define EXYNOS_CPU_STATE_CORE_SWITCH		(1 << 4)
#define EXYNOS_CPU_STATE_WAIT_FOR_OB_L2FLUSH	(1 << 5)
#define EXYNOS_CPU_STATE_SWITCH_MASK		0x3f

/* exynos_cs_finish_tail() / exynos_cs_par_down() flags (cluster-switch) */
#define CS_TAIL_SMC		0x001	/* SMC_CMD_SHUTDOWN, else WFI */
#define CS_TAIL_NORELEASE	0x002	/* don't release the inbound cores */
#define CS_TAIL_CORE		0x004	/* OP_TYPE_CORE, else OP_TYPE_CLUSTER */
#define CS_DOWN_FLUSH_ALL	0x100	/* flush L1 + L2, else L1 only */
#define CS_DOWN_KEEP_SMP	0x200	/* stay in coherency (ACTLR.SMP) for the SMC */

#endif
