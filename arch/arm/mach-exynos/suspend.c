// SPDX-License-Identifier: GPL-2.0
//
// Copyright (c) 2011-2014 Samsung Electronics Co., Ltd.
//		http://www.samsung.com
//
// Exynos - Suspend support
//
// Based on arch/arm/mach-s3c2410/pm.c
// Copyright (c) 2006 Simtec Electronics
//	Ben Dooks <ben@simtec.co.uk>

#include <linux/init.h>
#include <linux/delay.h>
#include <linux/suspend.h>
#include <linux/syscore_ops.h>
#include <linux/cpu_pm.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/irqchip.h>
#include <linux/irqdomain.h>
#include <linux/of_address.h>
#include <linux/err.h>
#include <linux/regulator/machine.h>
#include <linux/soc/samsung/exynos-pmu.h>
#include <linux/soc/samsung/exynos-regs-pmu.h>

#include <asm/cacheflush.h>
#include <asm/hardware/cache-l2x0.h>
#include <asm/firmware.h>
#include <asm/mcpm.h>
#include <asm/smp_scu.h>
#include <asm/suspend.h>

#include "common.h"
#include "smc.h"

/*
 * Fresh MPIDR read.  read_cpuid_mpidr() is __attribute_const__, so within a
 * function the compiler may reuse a value from before a cluster switch.
 */
static inline unsigned int exynos_mpidr_now(void)
{
	unsigned int v;

	asm volatile("mrc p15, 0, %0, c0, c0, 5" : "=r" (v) : : "memory");
	return v;
}

#define REG_TABLE_END (-1U)

#define EXYNOS5420_CPU_STATE	0x28

/**
 * struct exynos_wkup_irq - PMU IRQ to mask mapping
 * @hwirq: Hardware IRQ signal of the PMU
 * @mask: Mask in PMU wake-up mask register
 */
struct exynos_wkup_irq {
	unsigned int hwirq;
	u32 mask;
};

struct exynos_pm_data {
	const struct exynos_wkup_irq *wkup_irq;
	unsigned int wake_disable_mask;

	void (*pm_prepare)(void);
	void (*pm_resume_prepare)(void);
	int (*cpu_suspend)(unsigned long);

	const struct syscore_ops *syscore_ops;
};

/* Used only on Exynos542x/5800 */
struct exynos_pm_state {
	int cpu_state;
	unsigned int pmu_spare3;
	void __iomem *sysram_base;
	phys_addr_t sysram_phys;
	bool secure_firmware;
};

static const struct exynos_pm_data *pm_data __ro_after_init;
static struct exynos_pm_state pm_state;

/*
 * GIC wake-up support
 */

static u32 exynos_irqwake_intmask = 0xffffffff;

static const struct exynos_wkup_irq exynos3250_wkup_irq[] = {
	{ 73, BIT(1) }, /* RTC alarm */
	{ 74, BIT(2) }, /* RTC tick */
	{ /* sentinel */ },
};

static const struct exynos_wkup_irq exynos4_wkup_irq[] = {
	{ 44, BIT(1) }, /* RTC alarm */
	{ 45, BIT(2) }, /* RTC tick */
	{ /* sentinel */ },
};

static const struct exynos_wkup_irq exynos5250_wkup_irq[] = {
	{ 43, BIT(1) }, /* RTC alarm */
	{ 44, BIT(2) }, /* RTC tick */
	{ /* sentinel */ },
};

static u32 exynos_read_eint_wakeup_mask(void)
{
	return pmu_raw_readl(EXYNOS_EINT_WAKEUP_MASK);
}

static int exynos_irq_set_wake(struct irq_data *data, unsigned int state)
{
	const struct exynos_wkup_irq *wkup_irq;

	if (!pm_data->wkup_irq)
		return -ENOENT;
	wkup_irq = pm_data->wkup_irq;

	while (wkup_irq->mask) {
		if (wkup_irq->hwirq == data->hwirq) {
			if (!state)
				exynos_irqwake_intmask |= wkup_irq->mask;
			else
				exynos_irqwake_intmask &= ~wkup_irq->mask;
			return 0;
		}
		++wkup_irq;
	}

	return -ENOENT;
}

static struct irq_chip exynos_pmu_chip = {
	.name			= "PMU",
	.irq_eoi		= irq_chip_eoi_parent,
	.irq_mask		= irq_chip_mask_parent,
	.irq_unmask		= irq_chip_unmask_parent,
	.irq_retrigger		= irq_chip_retrigger_hierarchy,
	.irq_set_wake		= exynos_irq_set_wake,
#ifdef CONFIG_SMP
	.irq_set_affinity	= irq_chip_set_affinity_parent,
#endif
};

static int exynos_pmu_domain_translate(struct irq_domain *d,
				       struct irq_fwspec *fwspec,
				       unsigned long *hwirq,
				       unsigned int *type)
{
	if (is_of_node(fwspec->fwnode)) {
		if (fwspec->param_count != 3)
			return -EINVAL;

		/* No PPI should point to this domain */
		if (fwspec->param[0] != 0)
			return -EINVAL;

		*hwirq = fwspec->param[1];
		*type = fwspec->param[2];
		return 0;
	}

	return -EINVAL;
}

static int exynos_pmu_domain_alloc(struct irq_domain *domain,
				   unsigned int virq,
				   unsigned int nr_irqs, void *data)
{
	struct irq_fwspec *fwspec = data;
	struct irq_fwspec parent_fwspec;
	irq_hw_number_t hwirq;
	int i;

	if (fwspec->param_count != 3)
		return -EINVAL;	/* Not GIC compliant */
	if (fwspec->param[0] != 0)
		return -EINVAL;	/* No PPI should point to this domain */

	hwirq = fwspec->param[1];

	for (i = 0; i < nr_irqs; i++)
		irq_domain_set_hwirq_and_chip(domain, virq + i, hwirq + i,
					      &exynos_pmu_chip, NULL);

	parent_fwspec = *fwspec;
	parent_fwspec.fwnode = domain->parent->fwnode;
	return irq_domain_alloc_irqs_parent(domain, virq, nr_irqs,
					    &parent_fwspec);
}

static const struct irq_domain_ops exynos_pmu_domain_ops = {
	.translate	= exynos_pmu_domain_translate,
	.alloc		= exynos_pmu_domain_alloc,
	.free		= irq_domain_free_irqs_common,
};

static int __init exynos_pmu_irq_init(struct device_node *node,
				      struct device_node *parent)
{
	struct irq_domain *parent_domain, *domain;

	if (!parent) {
		pr_err("%pOF: no parent, giving up\n", node);
		return -ENODEV;
	}

	parent_domain = irq_find_host(parent);
	if (!parent_domain) {
		pr_err("%pOF: unable to obtain parent domain\n", node);
		return -ENXIO;
	}

	pmu_base_addr = of_iomap(node, 0);

	if (!pmu_base_addr) {
		pr_err("%pOF: failed to find exynos pmu register\n", node);
		return -ENOMEM;
	}

	domain = irq_domain_create_hierarchy(parent_domain, 0, 0, of_fwnode_handle(node),
					     &exynos_pmu_domain_ops, NULL);
	if (!domain) {
		iounmap(pmu_base_addr);
		pmu_base_addr = NULL;
		return -ENOMEM;
	}

	/*
	 * Clear the OF_POPULATED flag set in of_irq_init so that
	 * later the Exynos PMU platform device won't be skipped.
	 */
	of_node_clear_flag(node, OF_POPULATED);

	return 0;
}

#define EXYNOS_PMU_IRQ(symbol, name)	IRQCHIP_DECLARE(symbol, name, exynos_pmu_irq_init)

EXYNOS_PMU_IRQ(exynos3250_pmu_irq, "samsung,exynos3250-pmu");
EXYNOS_PMU_IRQ(exynos4210_pmu_irq, "samsung,exynos4210-pmu");
EXYNOS_PMU_IRQ(exynos4212_pmu_irq, "samsung,exynos4212-pmu");
EXYNOS_PMU_IRQ(exynos4412_pmu_irq, "samsung,exynos4412-pmu");
EXYNOS_PMU_IRQ(exynos5250_pmu_irq, "samsung,exynos5250-pmu");
EXYNOS_PMU_IRQ(exynos5420_pmu_irq, "samsung,exynos5420-pmu");

static int exynos_cpu_do_idle(void)
{
	/* issue the standby signal into the pm unit. */
	cpu_do_idle();

	pr_info("Failed to suspend the system\n");
	return 1; /* Aborting suspend */
}
static void exynos_flush_cache_all(void)
{
	flush_cache_all();
	outer_flush_all();
}

static int exynos_cpu_suspend(unsigned long arg)
{
	exynos_flush_cache_all();
	return exynos_cpu_do_idle();
}

static int exynos3250_cpu_suspend(unsigned long arg)
{
	flush_cache_all();
	return exynos_cpu_do_idle();
}

static int exynos5420_cpu_suspend(unsigned long arg)
{
	/* MCPM works with HW CPU identifiers */
	unsigned int mpidr = exynos_mpidr_now();
	unsigned int cluster = MPIDR_AFFINITY_LEVEL(mpidr, 1);
	unsigned int cpu = MPIDR_AFFINITY_LEVEL(mpidr, 0);

	if (IS_ENABLED(CONFIG_EXYNOS_MCPM)) {
		mcpm_set_entry_vector(cpu, cluster, exynos_cpu_resume);
		mcpm_cpu_suspend();
	}

	pr_info("Failed to suspend the system\n");

	/* return value != 0 means failure */
	return 1;
}

static void exynos_pm_set_wakeup_mask(void)
{
	/*
	 * Set wake-up mask registers
	 * EXYNOS_EINT_WAKEUP_MASK is set by pinctrl driver in late suspend.
	 */
	pmu_raw_writel(exynos_irqwake_intmask & ~BIT(31), S5P_WAKEUP_MASK);
}

static void exynos_pm_enter_sleep_mode(void)
{
	/* Set value of power down register for sleep mode */
	exynos_sys_powerdown_conf(SYS_SLEEP);
	/*
	 * With secure firmware the sleep magic goes to non-secure SYSRAM
	 * (firmware.c); the vendor kernel leaves PMU INFORM1 alone there.
	 */
	if (!pm_state.secure_firmware)
		pmu_raw_writel(EXYNOS_SLEEP_MAGIC, S5P_INFORM1);
}

static void exynos_pm_prepare(void)
{
	exynos_set_delayed_reset_assertion(false);

	/* Set wake-up mask registers */
	exynos_pm_set_wakeup_mask();

	exynos_pm_enter_sleep_mode();

	/* ensure at least INFORM0 has the resume address */
	pmu_raw_writel(__pa_symbol(exynos_cpu_resume), S5P_INFORM0);
}

static void exynos3250_pm_prepare(void)
{
	unsigned int tmp;

	/* Set wake-up mask registers */
	exynos_pm_set_wakeup_mask();

	tmp = pmu_raw_readl(EXYNOS3_ARM_L2_OPTION);
	tmp &= ~EXYNOS5_OPTION_USE_RETENTION;
	pmu_raw_writel(tmp, EXYNOS3_ARM_L2_OPTION);

	exynos_pm_enter_sleep_mode();

	/* ensure at least INFORM0 has the resume address */
	pmu_raw_writel(__pa_symbol(exynos_cpu_resume), S5P_INFORM0);
}

#define EXYNOS5420_ACE_KFC	BIT(14)
#define EXYNOS5420_ACE_EAGLE	BIT(15)
#define EXYNOS_PMU_DEBUG	0x0a00	/* bit 0: XXTI (24 MHz oscillator) enable */

/*
 * cores 1-3 of @cluster (0 = A15, 1 = KFC; PMU core index 4 * cluster + i):
 * local power on/off, wait up to 5 ms
 */
static void exynos5420_secondary_power(unsigned int cluster, bool on)
{
	unsigned int i, n, core;

	for (i = 1; i < 4; i++) {
		core = 4 * cluster + i;
		pmu_raw_writel(on ? S5P_CORE_LOCAL_PWR_EN : 0,
			       EXYNOS_ARM_CORE_CONFIGURATION(core));
		for (n = 0; n < 5000; n++) {
			u32 st = pmu_raw_readl(EXYNOS_ARM_CORE_STATUS(core)) &
				 S5P_CORE_LOCAL_PWR_EN;

			if (on ? st == S5P_CORE_LOCAL_PWR_EN : !st)
				break;
			udelay(1);
		}
		if (n == 5000)
			pr_warn("%s: core %u did not power %s\n", __func__, core,
				on ? "up" : "down");
	}
}

static unsigned int exynos5420_this_cluster(void)
{
	return MPIDR_AFFINITY_LEVEL(exynos_mpidr_now(), 1);
}

/*
 * Point the secure firmware's NS SYSRAM dispatcher for cores 1-3 at the WFI
 * park stub (@park) or back to nothing: a core it releases then parks itself
 * instead of entering the kernel, so the PMU can power it down again.
 */
static void exynos5420_ns_park_cores(void __iomem *ns, bool park)
{
	int i;

	writel_relaxed(park ? __pa_symbol(exynos_cs_park) : 0,
		       ns + EXYNOS_NS_SWITCH_ADDR);
	for (i = 1; i < 4; i++) {
		u32 v = readl_relaxed(ns + EXYNOS_NS_CPU_STATE(i)) &
			~EXYNOS_CPU_STATE_SWITCH_MASK;

		if (park)
			v |= EXYNOS_CPU_STATE_CORE_SWITCH;
		writel_relaxed(v, ns + EXYNOS_NS_CPU_STATE(i));
	}
	dsb();
}

static void exynos5420_park_secondaries(void)
{
	void __iomem *ns = sysram_ns_base_addr;
	int t;

	if (!ns)
		return;
	exynos5420_ns_park_cores(ns, true);
	exynos5420_secondary_power(1, true);
	/* wait for STANDBYWFI (status bit 16... use a fixed settle time) */
	for (t = 0; t < 100; t++)
		udelay(10);
	pr_debug("sleep: KFC cores 1-3 parked: status %08x %08x %08x\n",
		pmu_raw_readl(EXYNOS_ARM_CORE_STATUS(5)),
		pmu_raw_readl(EXYNOS_ARM_CORE_STATUS(6)),
		pmu_raw_readl(EXYNOS_ARM_CORE_STATUS(7)));
	exynos5420_ns_park_cores(ns, false);
}

static void exynos5420_pm_prepare(void)
{
	bool secure = pm_state.secure_firmware;
	unsigned int cluster = exynos5420_this_cluster();
	unsigned int tmp;
	int t;

	/* Set wake-up mask registers */
	exynos_pm_set_wakeup_mask();

	pm_state.pmu_spare3 = pmu_raw_readl(S5P_PMU_SPARE3);
	/*
	 * The cpu state needs to be saved and restored so that the
	 * secondary CPUs will enter low power start. Though the U-Boot
	 * is setting the cpu state with low power flag, the kernel
	 * needs to restore it back in case, the primary cpu fails to
	 * suspend for any reason.
	 */
	pm_state.cpu_state = readl_relaxed(pm_state.sysram_base +
					   EXYNOS5420_CPU_STATE);
	if (secure)
		/*
		 * The CPU state lives in secure SYSRAM; the vendor kernel
		 * zeroes it there and never writes the non-secure copy.
		 */
		exynos_smc(SMC_CMD_REG, SMC_REG_ID_SFR_W(pm_state.sysram_phys +
							 EXYNOS5420_CPU_STATE),
			   0, 0);
	else
		writel_relaxed(0x0, pm_state.sysram_base + EXYNOS5420_CPU_STATE);

	/*
	 * On KFC (cluster switch), power cores 1-3 now - before
	 * enter_sleep_mode (INFORM1) and the NS "direct go" word arm the
	 * firmware wake path - and park them in WFI through the dispatcher,
	 * so they neither run into the kernel resume path nor block their
	 * own power-down later.
	 */
	if (secure && cluster)
		exynos5420_park_secondaries();

	exynos_pm_enter_sleep_mode();

	if (secure) {
		/*
		 * Vendor sleep state that mainline does not reach on its own
		 * (compared register by register with the stock kernel at the
		 * SMC_CMD_SLEEP call; the clock side - EPLL/RPLL/VPLL and their
		 * muxes, idle clock-down - is done by the clock driver):
		 * - MAU (audio) domain off: on mainline the audss clock
		 *   controller, audio DMA and the gpz pinctrl keep it on, and
		 *   all of them are suspended by now;
		 * - CPU/KFC/FSYS2 clock-stop sleep values (CMU_CPU_ACLKSTOP,
		 *   CMU_CPU_SCLKSTOP, CMU_KFC_ACLKSTOP, CMU_CLKSTOP_FSYS2) = 0;
		 * - only the sleeping cluster's COMMON domain on.
		 */
		pmu_raw_writel(0, EXYNOS5420_MAU_CONFIGURATION);
		for (t = 0; t < 1000 &&
		     (pmu_raw_readl(EXYNOS5420_MAU_STATUS) & 0x7); t++)
			udelay(10);

		pmu_raw_writel(0, EXYNOS5420_CMU_CPU_ACLKSTOP_SYS_PWR_REG);
		pmu_raw_writel(0, EXYNOS5420_CMU_CPU_SCLKSTOP_SYS_PWR_REG);
		pmu_raw_writel(0, EXYNOS5420_CMU_KFC_ACLKSTOP_SYS_PWR_REG);
		pmu_raw_writel(0, EXYNOS5420_CMU_CLKSTOP_FSYS2_SYS_PWR_REG);

		pmu_raw_writel(0, EXYNOS_COMMON_CONFIGURATION(!cluster));
		for (t = 0; t < 1000 &&
		     (pmu_raw_readl(EXYNOS_COMMON_STATUS(!cluster)) & 0x3); t++)
			udelay(10);
	}

	if (secure && sysram_ns_base_addr) {
		/*
		 * Secure firmware (SBOOT) bookkeeping in non-secure SYSRAM,
		 * as the vendor kernel leaves it: per-CPU boot-mode flags at
		 * +0x28 cleared (cold boot leaves RESET=1/SECONDARY_RESET=2
		 * there, and RESET on cpu0 can make the firmware take its
		 * cold-boot path on wake-up), and the "direct go" flag and
		 * address at +0x20/+0x24.
		 */
		void __iomem *ns = sysram_ns_base_addr;
		int c;

		for (c = 0; c < 8; c++)
			writel_relaxed(readl_relaxed(ns + EXYNOS_NS_CPU_STATE(c)) &
				       ~EXYNOS_CPU_STATE_BOOT_MASK,
				       ns + EXYNOS_NS_CPU_STATE(c));
		writel_relaxed(EXYNOS_AFTR_MAGIC, ns + EXYNOS_NS_DIRECT_GO_FLAG);
		writel_relaxed(__pa_symbol(exynos_cpu_resume_ns),
			       ns + EXYNOS_NS_DIRECT_GO_ADDR);
	}

	/*
	 * Ensure at least INFORM0 has the resume address (MCPM boards only:
	 * with secure firmware the resume address is in non-secure SYSRAM).
	 */
	if (IS_ENABLED(CONFIG_EXYNOS_MCPM) && !secure)
		pmu_raw_writel(__pa_symbol(mcpm_entry_point), S5P_INFORM0);

	if (secure) {
		/*
		 * Vendor kernel: when sleeping from the A15s, turn the local
		 * power of the (unplugged) other A15 cores back on first - its
		 * sleep sequence expects it; keep XXTI on in sleep.
		 */
		if (!cluster)
			exynos5420_secondary_power(0, true);
		if (!(pmu_raw_readl(EXYNOS_PMU_DEBUG) & 0x1))
			pmu_raw_writel(0x1, EXYNOS5_XXTI_SYS_PWR_REG);
	}

	tmp = pmu_raw_readl(EXYNOS_L2_OPTION(0));
	tmp &= ~EXYNOS_L2_USE_RETENTION;
	pmu_raw_writel(tmp, EXYNOS_L2_OPTION(0));

	tmp = pmu_raw_readl(EXYNOS5420_SFR_AXI_CGDIS1);
	tmp |= EXYNOS5420_UFS;
	if (secure)
		tmp |= EXYNOS5420_ACE_KFC | EXYNOS5420_ACE_EAGLE;
	pmu_raw_writel(tmp, EXYNOS5420_SFR_AXI_CGDIS1);

	tmp = pmu_raw_readl(EXYNOS5420_ARM_COMMON_OPTION);
	tmp &= ~EXYNOS5420_L2RSTDISABLE_VALUE;
	pmu_raw_writel(tmp, EXYNOS5420_ARM_COMMON_OPTION);

	tmp = pmu_raw_readl(EXYNOS5420_FSYS2_OPTION);
	tmp |= EXYNOS5420_EMULATION;
	pmu_raw_writel(tmp, EXYNOS5420_FSYS2_OPTION);

	tmp = pmu_raw_readl(EXYNOS5420_PSGEN_OPTION);
	tmp |= EXYNOS5420_EMULATION;
	pmu_raw_writel(tmp, EXYNOS5420_PSGEN_OPTION);
}

static int exynos_pm_suspend(void *data)
{
	exynos_pm_central_suspend();

	/* Setting SEQ_OPTION register */
	pmu_raw_writel(S5P_USE_STANDBY_WFI0 | S5P_USE_STANDBY_WFE0,
		       S5P_CENTRAL_SEQ_OPTION);

	if (read_cpuid_part() == ARM_CPU_PART_CORTEX_A9)
		exynos_cpu_save_register();

	return 0;
}

/* CENTRAL_SEQ_OPTION for a system sleep entered from core 0 of @cluster */
static void exynos5420_set_seq_option(unsigned int cluster)
{
	if (pm_state.secure_firmware)
		/* vendor value: wait for STANDBYWFI of all cores of the cluster */
		pmu_raw_writel(cluster ? 0x00f00f00 : 0x000f00f0,
			       S5P_CENTRAL_SEQ_OPTION);
	else if (!cluster)
		pmu_raw_writel(EXYNOS5420_ARM_USE_STANDBY_WFI0,
				S5P_CENTRAL_SEQ_OPTION);
	else
		pmu_raw_writel(EXYNOS5420_KFC_USE_STANDBY_WFI0,
				S5P_CENTRAL_SEQ_OPTION);
}

static int exynos5420_pm_suspend(void *data)
{
	exynos_pm_central_suspend();

	/* Setting SEQ_OPTION register */
	exynos5420_set_seq_option(exynos5420_this_cluster());
	return 0;
}

static void exynos_pm_resume(void *data)
{
	u32 cpuid = read_cpuid_part();

	if (exynos_pm_central_resume())
		goto early_wakeup;

	if (cpuid == ARM_CPU_PART_CORTEX_A9)
		exynos_scu_enable();

	if (call_firmware_op(resume) == -ENOSYS
	    && cpuid == ARM_CPU_PART_CORTEX_A9)
		exynos_cpu_restore_register();

early_wakeup:

	/* Clear SLEEP mode set in INFORM1 */
	pmu_raw_writel(0x0, S5P_INFORM1);
	exynos_set_delayed_reset_assertion(true);
}

static void exynos3250_pm_resume(void *data)
{
	u32 cpuid = read_cpuid_part();

	if (exynos_pm_central_resume())
		goto early_wakeup;

	pmu_raw_writel(S5P_USE_STANDBY_WFI_ALL, S5P_CENTRAL_SEQ_OPTION);

	if (call_firmware_op(resume) == -ENOSYS
	    && cpuid == ARM_CPU_PART_CORTEX_A9)
		exynos_cpu_restore_register();

early_wakeup:

	/* Clear SLEEP mode set in INFORM1 */
	pmu_raw_writel(0x0, S5P_INFORM1);
}

static void exynos5420_prepare_pm_resume(void)
{
	unsigned int mpidr, cluster;

	pr_debug("resume: WAKEUP_STAT %08x\n", pmu_raw_readl(S5P_WAKEUP_STAT));

	mpidr = exynos_mpidr_now();
	cluster = MPIDR_AFFINITY_LEVEL(mpidr, 1);

	if (IS_ENABLED(CONFIG_EXYNOS_MCPM) && !pm_state.secure_firmware)
		WARN_ON(mcpm_cpu_powered_up());

	if (IS_ENABLED(CONFIG_HW_PERF_EVENTS) && cluster != 0) {
		/*
		 * When system is resumed on the LITTLE/KFC core (cluster 1),
		 * the DSCR is not properly updated until the power is turned
		 * on also for the cluster 0. Enable it for a while to
		 * propagate the SPNIDEN and SPIDEN signals from Secure JTAG
		 * block and avoid undefined instruction issue on CP14 reset.
		 */
		pmu_raw_writel(S5P_CORE_LOCAL_PWR_EN,
				EXYNOS_COMMON_CONFIGURATION(0));
		pmu_raw_writel(0,
				EXYNOS_COMMON_CONFIGURATION(0));
	}
}

static void exynos5420_pm_resume(void *data)
{
	unsigned long tmp;

	/* back to off: CPU hotplug powers them up the normal way */
	if (pm_state.secure_firmware)
		exynos5420_secondary_power(exynos5420_this_cluster(), false);

	/* Restore the CPU0 low power state register */
	tmp = pmu_raw_readl(EXYNOS5_ARM_CORE0_SYS_PWR_REG);
	pmu_raw_writel(tmp | S5P_CORE_LOCAL_PWR_EN,
		       EXYNOS5_ARM_CORE0_SYS_PWR_REG);

	/* Restore the sysram cpu state register */
	writel_relaxed(pm_state.cpu_state,
		       pm_state.sysram_base + EXYNOS5420_CPU_STATE);
	if (pm_state.secure_firmware)
		exynos_smc(SMC_CMD_REG,
			   SMC_REG_ID_SFR_W(pm_state.sysram_phys +
					    EXYNOS5420_CPU_STATE),
			   EXYNOS_AFTR_MAGIC, 0);

	pmu_raw_writel(EXYNOS5420_USE_STANDBY_WFI_ALL,
			S5P_CENTRAL_SEQ_OPTION);

	if (exynos_pm_central_resume())
		goto early_wakeup;

	pmu_raw_writel(pm_state.pmu_spare3, S5P_PMU_SPARE3);

early_wakeup:

	tmp = pmu_raw_readl(EXYNOS5420_SFR_AXI_CGDIS1);
	tmp &= ~EXYNOS5420_UFS;
	pmu_raw_writel(tmp, EXYNOS5420_SFR_AXI_CGDIS1);

	tmp = pmu_raw_readl(EXYNOS5420_FSYS2_OPTION);
	tmp &= ~EXYNOS5420_EMULATION;
	pmu_raw_writel(tmp, EXYNOS5420_FSYS2_OPTION);

	tmp = pmu_raw_readl(EXYNOS5420_PSGEN_OPTION);
	tmp &= ~EXYNOS5420_EMULATION;
	pmu_raw_writel(tmp, EXYNOS5420_PSGEN_OPTION);

	/* Clear SLEEP mode set in INFORM1 */
	pmu_raw_writel(0x0, S5P_INFORM1);
}

/*
 * Suspend Ops
 */

/*
 * Cluster-switch suspend (klimt, secure firmware, no CCI): the SoC only wakes
 * from SMC_CMD_SLEEP when the sleep was entered from KFC (A7) core 0, so hand
 * logical CPU0 over to KFC core 0 for the sleep and back to the A15s after it
 * (cluster-switch.c). Only CPU0 is online and IRQs are off here, and
 * syscore_suspend() has already run (cpu_pm, tick, timekeeping are saved).
 */
/*
 * A real wake resets the PMU sequencer itself; an aborted sleep leaves it
 * armed and local power-ups (the A15 cluster for the return switch) then
 * time out. Disarm it before switching.
 */
static void exynos5420_cs_seq_disarm(void)
{
	u32 cfg = pmu_raw_readl(S5P_CENTRAL_SEQ_CONFIGURATION);

	if (!(cfg & S5P_CENTRAL_LOWPWR_CFG))
		pmu_raw_writel(cfg | S5P_CENTRAL_LOWPWR_CFG,
			       S5P_CENTRAL_SEQ_CONFIGURATION);
	pmu_raw_writel(EXYNOS5420_USE_STANDBY_WFI_ALL, S5P_CENTRAL_SEQ_OPTION);
}

/*
 * Secure SYSRAM CPU_STATE back to the AFTR magic (its normal value) before
 * the return switch: pm_prepare zeroed it, and with 0 there the firmware never
 * boots a reset core (no GIC-alive flag). Stock writes 0 right before
 * SMC_CMD_SLEEP and the magic when it returns; pm_resume does it again later.
 * (The NS read of this secure word returns 0, so the saved pm_state.cpu_state
 * is no use here.)
 */
static void exynos5420_cs_restore_cpu_state(void)
{
	if (pm_state.secure_firmware)
		exynos_smc(SMC_CMD_REG, SMC_REG_ID_SFR_W(pm_state.sysram_phys +
							 EXYNOS5420_CPU_STATE),
			   EXYNOS_AFTR_MAGIC, 0);
}

/*
 * The kernel's delay timer, sched_clock and clocksource are the MCT (the arch
 * timer is disabled: uninitialised CNTVOFF on the A7s). A real sleep powers
 * the MCT down and the clocksource only restarts it in syscore resume, after
 * the return switch - whose udelay()s would then spin forever on a stopped
 * counter. Restart the free-running counter first (like exynos4_mct_frc_start).
 */
#define MCT_G_CNT_L		0x100
#define MCT_G_TCON		0x240
#define MCT_G_TCON_START	BIT(8)
#define MCT_G_WSTAT		0x24c
#define MCT_G_WSTAT_TCON	BIT(16)

static void __iomem *cs_mct;

static void exynos5420_cs_mct_restart(void)
{
	u32 tcon;
	int i;

	if (!cs_mct)
		return;
	tcon = readl_relaxed(cs_mct + MCT_G_TCON);
	if (tcon & MCT_G_TCON_START)
		return;
	writel_relaxed(tcon | MCT_G_TCON_START, cs_mct + MCT_G_TCON);
	for (i = 0; i < 1000000; i++)
		if (readl_relaxed(cs_mct + MCT_G_WSTAT) & MCT_G_WSTAT_TCON) {
			writel_relaxed(MCT_G_WSTAT_TCON, cs_mct + MCT_G_WSTAT);
			break;
		}
	pr_debug("cs: MCT was stopped (G_TCON %08x), restarted (wstat polls %d, cnt %08x)\n",
		 tcon, i, readl_relaxed(cs_mct + MCT_G_CNT_L));
}

/* back from the sleep (woken or aborted) on KFC core 0: return to the A15s */
static void exynos5420_cs_return(void)
{
	bool sec = pm_state.secure_firmware && exynos5420_this_cluster();
	void __iomem *ns = sysram_ns_base_addr;
	int ret;

	exynos5420_cs_mct_restart();

	/*
	 * Firmware-held cores 1-3 (powered while CPU_STATE was 0) are released
	 * by the CPU_STATE restore below. Point them at the WFI park first and
	 * drop the NS "direct go", so they park instead of jumping into
	 * exynos_cpu_resume_ns; then they can be powered off (stock: AFTR
	 * magic first, then cores off within 5 ms).
	 */
	if (ns) {
		writel_relaxed(0, ns + EXYNOS_NS_DIRECT_GO_FLAG);
		writel_relaxed(0, ns + EXYNOS_NS_DIRECT_GO_ADDR);
		dsb();
		if (sec)
			exynos5420_ns_park_cores(ns, true);
	}
	exynos5420_cs_restore_cpu_state();
	if (sec) {
		udelay(200);
		exynos5420_secondary_power(1, false);
		if (ns)
			exynos5420_ns_park_cores(ns, false);
	}
	/* never switch with the sequencer armed (see exynos_suspend_enter) */
	exynos5420_cs_seq_disarm();
	/*
	 * pm_prepare left the firmware wake-up path armed: NS SYSRAM "direct
	 * go" (+0x20 AFTR magic, +0x24 resume address), INFORM1 sleep magic and
	 * IROM_DATA2 = KFC. A core reset (the inbound A15 core) would then take
	 * the wake-from-sleep path into exynos_cpu_resume_ns instead of the
	 * switch stub. Disarm all of it before switching back.
	 */
	if (sysram_ns_base_addr) {
		writel_relaxed(0, sysram_ns_base_addr + EXYNOS_NS_DIRECT_GO_FLAG);
		writel_relaxed(0, sysram_ns_base_addr + EXYNOS_NS_DIRECT_GO_ADDR);
	}
	pmu_raw_writel(0, S5P_INFORM1);
	pmu_raw_writel(0, EXYNOS_IROM_DATA2);
	dsb();

	ret = exynos5420_switch_cluster(0, true);
	if (ret) {
		pr_err("cs: return switch failed: INFORM5 %08x INFORM1 %08x cpu_state %08x\n",
		       pmu_raw_readl(S5P_INFORM5), pmu_raw_readl(S5P_INFORM1), pm_state.cpu_state);
		pr_err("cs: return switch failed: SEQ_CFG %08x SEQ_OPT %08x A15 COMMON %08x/%08x\n",
		       pmu_raw_readl(S5P_CENTRAL_SEQ_CONFIGURATION),
		       pmu_raw_readl(S5P_CENTRAL_SEQ_OPTION),
		       pmu_raw_readl(EXYNOS_COMMON_CONFIGURATION(0)),
		       pmu_raw_readl(EXYNOS_COMMON_STATUS(0)));
		panic("cs: return switch failed (%d)", ret);
	}

	/*
	 * Drop the KFC-specific sleep settings. syscore resume then writes
	 * CENTRAL_SEQ_OPTION = USE_STANDBY_WFI_ALL as usual; IROM_DATA2 (boot
	 * ROM wake-up cluster) is otherwise only rewritten by the next
	 * powerdown_conf, so point it back at the A15s now.
	 */
	exynos5420_set_seq_option(0);
	pmu_raw_writel(exynos5420_this_cluster(), EXYNOS_IROM_DATA2);
	pr_debug("cs: back on A15, mpidr %08x\n", exynos_mpidr_now());
}

static int exynos_suspend_enter(suspend_state_t state)
{
	u32 eint_wakeup_mask = exynos_read_eint_wakeup_mask();
	bool cs_switched = false;
	int ret;

	pr_debug("%s: suspending the system...\n", __func__);

	pr_debug("%s: wakeup masks: %08x,%08x\n", __func__,
		  exynos_irqwake_intmask, eint_wakeup_mask);

	if (exynos_irqwake_intmask == -1U
	    && eint_wakeup_mask == EXYNOS_EINT_WAKEUP_MASK_DISABLED) {
		pr_err("%s: No wake-up sources!\n", __func__);
		pr_err("%s: Aborting sleep\n", __func__);
		return -EINVAL;
	}

	if (soc_is_exynos5420() && exynos5420_cs_suspend_enabled()) {
		/*
		 * syscore suspend already armed the central sequencer
		 * (LOWPWR_CFG cleared) for the A15 cores. With it armed, the
		 * outbound A15 core entering WFI during the switch starts a
		 * partial system sleep and the PMU then refuses all local
		 * power-ups. Stock switches before arming: disarm, switch,
		 * re-arm for the KFC cluster.
		 */
		exynos5420_cs_seq_disarm();
		ret = exynos5420_switch_cluster(1, true);
		exynos_pm_central_suspend();
		if (ret) {
			/* the firmware never wakes a sleep entered from the A15s */
			pr_err("cs: switch to KFC failed (%d), aborting suspend\n", ret);
			return -EBUSY;
		}
		cs_switched = true;
		/* syscore suspend wrote the A15 value; sleep is from KFC now */
		exynos5420_set_seq_option(1);
	}

	/* IROM_DATA2 follows the caller's cluster (powerdown_conf) */
	if (pm_data->pm_prepare)
		pm_data->pm_prepare();

	flush_cache_all();

	ret = call_firmware_op(suspend);
	if (ret == -ENOSYS)
		ret = cpu_suspend(0, pm_data->cpu_suspend);

	if (!ret && pm_data->pm_resume_prepare)
		pm_data->pm_resume_prepare();

	if (cs_switched)
		exynos5420_cs_return();

	if (ret)
		return ret;

	pr_debug("%s: wakeup stat: %08x\n", __func__,
			pmu_raw_readl(S5P_WAKEUP_STAT));

	pr_debug("%s: resuming the system...\n", __func__);

	return 0;
}

static int exynos_suspend_prepare(void)
{
	int ret;

	/*
	 * REVISIT: It would be better if struct platform_suspend_ops
	 * .prepare handler get the suspend_state_t as a parameter to
	 * avoid hard-coding the suspend to mem state. It's safe to do
	 * it now only because the suspend_valid_only_mem function is
	 * used as the .valid callback used to check if a given state
	 * is supported by the platform anyways.
	 */
	ret = regulator_suspend_prepare(PM_SUSPEND_MEM);
	if (ret) {
		pr_err("Failed to prepare regulators for suspend (%d)\n", ret);
		return ret;
	}

	return 0;
}

static void exynos_suspend_finish(void)
{
	int ret;

	ret = regulator_suspend_finish();
	if (ret)
		pr_warn("Failed to resume regulators from suspend (%d)\n", ret);
}

static const struct platform_suspend_ops exynos_suspend_ops = {
	.enter		= exynos_suspend_enter,
	.prepare	= exynos_suspend_prepare,
	.finish		= exynos_suspend_finish,
	.valid		= suspend_valid_only_mem,
};

static const struct syscore_ops exynos3250_syscore_ops = {
	.suspend = exynos_pm_suspend,
	.resume = exynos3250_pm_resume,
};

static const struct exynos_pm_data exynos3250_pm_data = {
	.wkup_irq	= exynos3250_wkup_irq,
	.wake_disable_mask = ((0xFF << 8) | (0x1F << 1)),
	.pm_prepare	= exynos3250_pm_prepare,
	.cpu_suspend	= exynos3250_cpu_suspend,
	.syscore_ops	= &exynos3250_syscore_ops,
};

static const struct syscore_ops exynos_syscore_ops = {
	.suspend = exynos_pm_suspend,
	.resume = exynos_pm_resume,
};

static const struct exynos_pm_data exynos4_pm_data = {
	.wkup_irq	= exynos4_wkup_irq,
	.wake_disable_mask = ((0xFF << 8) | (0x1F << 1)),
	.pm_prepare	= exynos_pm_prepare,
	.cpu_suspend	= exynos_cpu_suspend,
	.syscore_ops	= &exynos_syscore_ops,
};

static const struct exynos_pm_data exynos5250_pm_data = {
	.wkup_irq	= exynos5250_wkup_irq,
	.wake_disable_mask = ((0xFF << 8) | (0x1F << 1)),
	.pm_prepare	= exynos_pm_prepare,
	.cpu_suspend	= exynos_cpu_suspend,
	.syscore_ops	= &exynos_syscore_ops,
};

static const struct syscore_ops exynos5420_syscore_ops = {
	.resume = exynos5420_pm_resume,
	.suspend = exynos5420_pm_suspend,
};

static const struct exynos_pm_data exynos5420_pm_data = {
	.wkup_irq	= exynos5250_wkup_irq,
	.wake_disable_mask = (0x7F << 7) | (0x1F << 1),
	.pm_resume_prepare = exynos5420_prepare_pm_resume,
	.pm_prepare	= exynos5420_pm_prepare,
	.cpu_suspend	= exynos5420_cpu_suspend,
	.syscore_ops	= &exynos5420_syscore_ops,
};

static const struct of_device_id exynos_pmu_of_device_ids[] __initconst = {
	{
		.compatible = "samsung,exynos3250-pmu",
		.data = &exynos3250_pm_data,
	}, {
		.compatible = "samsung,exynos4210-pmu",
		.data = &exynos4_pm_data,
	}, {
		.compatible = "samsung,exynos4212-pmu",
		.data = &exynos4_pm_data,
	}, {
		.compatible = "samsung,exynos4412-pmu",
		.data = &exynos4_pm_data,
	}, {
		.compatible = "samsung,exynos5250-pmu",
		.data = &exynos5250_pm_data,
	}, {
		.compatible = "samsung,exynos5420-pmu",
		.data = &exynos5420_pm_data,
	},
	{ /*sentinel*/ },
};

static struct syscore exynos_pm_syscore;

void __init exynos_pm_init(void)
{
	const struct of_device_id *match;
	struct device_node *np;
	u32 tmp;

	np = of_find_matching_node_and_match(NULL, exynos_pmu_of_device_ids, &match);
	if (!np) {
		pr_err("Failed to find PMU node\n");
		return;
	}

	if (WARN_ON(!of_property_read_bool(np, "interrupt-controller"))) {
		pr_warn("Outdated DT detected, suspend/resume will NOT work\n");
		of_node_put(np);
		return;
	}
	of_node_put(np);

	pm_data = (const struct exynos_pm_data *) match->data;

	/* All wakeup disable */
	tmp = pmu_raw_readl(S5P_WAKEUP_MASK);
	tmp |= pm_data->wake_disable_mask;
	pmu_raw_writel(tmp, S5P_WAKEUP_MASK);

	exynos_pm_syscore.ops = pm_data->syscore_ops;

	register_syscore(&exynos_pm_syscore);
	suspend_set_ops(&exynos_suspend_ops);

	/*
	 * Applicable as of now only to Exynos542x. If booted under secure
	 * firmware, the non-secure region of sysram should be used.
	 */
	if (exynos_secure_firmware_available()) {
		/* the delay timer (MCT) has to be restarted before the return switch */
		np = of_find_compatible_node(NULL, NULL, "samsung,exynos4210-mct");
		cs_mct = of_iomap(np, 0);
		of_node_put(np);
		pm_state.sysram_phys = sysram_base_phys;
		pm_state.sysram_base = sysram_ns_base_addr;
		pm_state.secure_firmware = true;
	} else {
		pm_state.sysram_base = sysram_base_addr;
	}
}
