// SPDX-License-Identifier: GPL-2.0
/*
 * Exynos5420 cluster switch (A15 <-> A7/KFC), no CCI.
 *
 * exynos5420_switch_cluster() moves the only online CPU (logical cpu0) from
 * core 0 of one cluster to
 * core 0 of the other, following the stock 3.4 no-CCI protocol
 * (bL_control.c / bL_switcher.c): the inbound core is powered and released
 * through the secure firmware's NS SYSRAM dispatcher, the outbound core
 * saves its context with cpu_suspend(), flushes all caches and is shut down
 * by SMC_CMD_SHUTDOWN(CLUSTER, SWITCH), which also flushes the outbound L2.
 *
 * Used by suspend.c to sleep from KFC core 0 (the only way this SoC wakes on
 * Samsung firmware with CCI disabled), by exynos5420_cluster_migrate() and by
 * debugfs (/sys/kernel/debug/exynos/cluster_switch: read = state; write 1 =
 * CPU0 round trip, 2/3 = CPU0 to KFC/A15 (CPUs 1-3 must be offline), 4/5 =
 * migrate everything to KFC/A15 (cs_parallel decides how), 6/7 = parallel
 * only (no fallback), 8/9 = hotplug only).  cpufreq-dt only knows the A15
 * clock: changing it while the A15 cluster is off hangs, so pin it before 2/4.
 *
 * exynos5420_cluster_migrate() moves every online CPU to the other cluster.
 * Parallel (default, like the stock whole-cluster bL_switcher): under
 * stop_machine every online CPU n hands over to core n of the other cluster
 * at the same time, no hotplug: SMC save + inbound power-up + GIC-alive flag
 * one CPU at a time (stock serialised this with switch_gic_lock), a
 * rendezvous that aborts everyone if any inbound core failed, then every
 * outbound core saves its context, cleans its L1 and shuts down (CORE); the
 * last man (lowest online CPU) waits for the others to be off, cleans L1 + L2
 * and shuts down the cluster, then releases the inbound cores, which wait in
 * the stub until all outbound cores are off before touching cached memory.
 * The non-last cores keep ACTLR.SMP set for their SMC_CMD_SHUTDOWN(CORE), as
 * stock does: clearing it while the firmware shut a sibling down hung the
 * switch about once per 500-750 switches.  An inbound COMMON (L2) block left
 * on by the boot loader is power-cycled first, so the inbound L2 starts cold.
 * Hotplug (fallback, and the old method): CPUs 1-3 offline, CPU0 switched,
 * CPUs 1-3 remapped to the same cores of the new cluster and back online.
 *
 * Every step writes a breadcrumb to the sec_log scratch area (survives the
 * watchdog reset); the next boot prints the last state ("cs: previous boot").
 *
 * exynos5420_switch_cluster() caller contract: IRQs off, only cpu0 online,
 * cpu_pm/tick already saved.
 */

#define pr_fmt(fmt) "cs: " fmt

#include <linux/cpu.h>
#include <linux/cpu_pm.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/irqflags.h>
#include <linux/atomic.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/kernel.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/seq_file.h>
#include <linux/smp.h>
#include <linux/stop_machine.h>
#include <linux/irqchip/arm-gic.h>
#include <linux/tick.h>
#include <linux/uaccess.h>
#include <linux/soc/samsung/exynos-regs-pmu.h>

#include <asm/cacheflush.h>
#include <asm/cp15.h>
#include <asm/cputype.h>
#include <asm/smp_plat.h>
#include <asm/suspend.h>

#include <linux/soc/samsung/exynos5420-cluster.h>
#include <linux/soc/samsung/sec-log.h>

#include "common.h"
#include "smc.h"

#define CS_INFORM4		0x0810
#define CS_CRUMB(x)		(0x5c000000 | (x))
#define CS_GO_RELEASE		1
#define CS_GO_ABORT		0xdead
#define CS_GICD_ITARGETSR	0x800
#define CS_GICD_TYPER		0x004
#define CS_MAX_GIC_REGS		64	/* up to 256 SPIs+PPIs+SGIs / 4 */
#define CS_ALIVE_TMO_US		10000	/* inbound GIC-alive flag timeout */
/* stock (bL_control.c): switch, and wait for the outbound L2 flush */
#define CS_FLAGS		(EXYNOS_CPU_STATE_CORE_SWITCH | \
				 EXYNOS_CPU_STATE_WAIT_FOR_OB_L2FLUSH)

/* ---- params: /sys/module/cluster_switch/parameters/ ---- */
static bool cs_suspend = true;
module_param(cs_suspend, bool, 0644);
MODULE_PARM_DESC(cs_suspend, "switch to KFC core 0 for suspend");

bool exynos5420_cs_suspend_enabled(void) { return cs_suspend; }

static bool cs_parallel = true;
module_param(cs_parallel, bool, 0644);
MODULE_PARM_DESC(cs_parallel, "migrate all CPUs at once (no hotplug); hotplug stays the fallback");


/* ---- state / stats ---- */
static bool cs_ready;
static void __iomem *cs_gicd;
static unsigned int cs_gic_nregs;

struct cs_stats {
	int ret;
	unsigned int target;
	u32 mpidr_before, mpidr_after;
	u32 actlr_before, actlr_after;
	bool ob_off_tmo, ob_cluster_tmo;
	u32 inform4;
};

static struct cs_stats cs_last;		/* last switch */

/*
 * Crash breadcrumbs in the reserved page in front of the sec_log ring: they
 * survive a watchdog reset, and exynos5420_cs_init() prints the previous
 * boot's before the first switch.  Every word is (switch seq << 8) | stage:
 * cpu[n] = logical CPU n in a parallel switch (0x01..0x0f before and in
 * cpu_suspend, 0x20..0x2f after, 0x30.. abort), inb[n] = the inbound stub on
 * core n (0x10 entered, 0x11 released, 0x12 outbound off, 0x1d parked,
 * 0x1e an outbound core stayed on), lead = last man / leader steps,
 * single = the single-CPU switch (suspend path).
 */
#define CS_TRACE_MAGIC		0x43535452	/* "CSTR" */
struct cs_trace {
	u32 magic;
	u32 seq;
	u32 cpu[4];
	u32 inb[4];
	u32 lead;
	u32 single;
};
static struct cs_trace __iomem *cs_trace;
static phys_addr_t cs_trace_phys;
static u32 cs_seq;

static void cs_tr(u32 __iomem *w, u32 stage)
{
	if (!cs_trace)
		return;
	writel_relaxed(((cs_seq & 0xffffff) << 8) | stage, w);
	dsb(st);
}
#define CS_TR_CPU(n, x)	do { if (cs_trace) cs_tr(&cs_trace->cpu[(n) & 3], (x)); } while (0)
#define CS_TR_LEAD(x)	do { if (cs_trace) cs_tr(&cs_trace->lead, (x)); } while (0)
#define CS_TR_SINGLE(x)	do { if (cs_trace) cs_tr(&cs_trace->single, (x)); } while (0)

/* a new switch: bump the sequence, tell the inbound stub where to write */
static void cs_tr_begin(void)
{
	cs_seq++;
	if (!cs_trace)
		return;
	writel_relaxed(cs_seq, &cs_trace->seq);
	dsb(st);
	WRITE_ONCE((&cs_go)[3], cs_trace_phys + offsetof(struct cs_trace, inb));
	WRITE_ONCE((&cs_go)[4], cs_seq & 0xffffff);
}
static unsigned int cs_count, cs_fail;

/* debugfs round-trip results */
static struct {
	int ret, ret_back;
	bool done;
	u32 mpidr_mid, mpidr_final;
	u32 actlr_cpu0_start, actlr_kfc, actlr_final;
	struct cs_stats there, back;
} cs_rt;

static inline u32 cs_read_actlr(void)
{
	u32 v;

	asm volatile("mrc p15, 0, %0, c1, c0, 1" : "=r" (v));
	return v;
}

static inline u32 cs_read_nsacr(void)
{
	u32 v;

	asm volatile("mrc p15, 0, %0, c1, c1, 2" : "=r" (v));
	return v;
}

/* MPIDR without the MP/U bits: 0x0 = A15 core 0, 0x100 = KFC core 0 */
static inline u32 cs_mpidr(void)
{
	u32 v;

	/*
	 * Not read_cpuid_mpidr(): it is __attribute_const__, so the compiler
	 * reuses a value read before cpu_suspend() -- but across a cluster
	 * switch the MPIDR does change.
	 */
	asm volatile("mrc p15, 0, %0, c0, c0, 5" : "=r" (v) : : "memory");
	return v & MPIDR_HWID_BITMASK;
}

static inline void cs_crumb(u32 v)
{
	pmu_raw_writel(v, CS_INFORM4);
	dsb();
}

static inline u32 cs_ns_read(u32 off)
{
	return readl_relaxed(sysram_ns_base_addr + off);
}

static inline void cs_ns_write(u32 v, u32 off)
{
	writel_relaxed(v, sysram_ns_base_addr + off);
}

static void cs_set_go(u32 v)
{
	WRITE_ONCE(cs_go, v);
	/* the inbound core reads it with the MMU (and caches) off */
	sync_cache_w(&cs_go);
	dsb();
}

static void cs_dump(const char *why)
{
	int i;

	pr_err("dump (%s): mpidr=%#x\n", why, cs_mpidr());
	for (i = 0; i < 8; i++)
		pr_err("  %s core%d config=%#x status=%#x\n",
		       i < 4 ? "A15" : "KFC", i & 3,
		       pmu_raw_readl(EXYNOS_ARM_CORE_CONFIGURATION(i)),
		       pmu_raw_readl(EXYNOS_ARM_CORE_STATUS(i)));
	for (i = 0; i < 2; i++)
		pr_err("  common%d config=%#x status=%#x l2status=%#x\n", i,
		       pmu_raw_readl(EXYNOS_COMMON_CONFIGURATION(i)),
		       pmu_raw_readl(EXYNOS_COMMON_STATUS(i)),
		       pmu_raw_readl(EXYNOS_L2_STATUS(i)));
	if (sysram_ns_base_addr) {
		pr_err("  ns+0x18=%#x\n", cs_ns_read(EXYNOS_NS_SWITCH_ADDR));
		for (i = 0; i < 8; i++)
			pr_err("  ns+%#x=%#x\n", 0x28 + 4 * i,
			       cs_ns_read(0x28 + 4 * i));
	}
	pr_err("  inform4=%#x spare2=%#x spare3=%#x cs_go=%#x\n",
	       pmu_raw_readl(CS_INFORM4), pmu_raw_readl(S5P_PMU_SPARE2),
	       pmu_raw_readl(S5P_PMU_SPARE3), READ_ONCE(cs_go));
}

static void cs_seq_dump(struct seq_file *m)
{
	int i;

	for (i = 0; i < 8; i++)
		seq_printf(m, "%s core%d: config=%#x status=%#x\n",
			   i < 4 ? "A15" : "KFC", i & 3,
			   pmu_raw_readl(EXYNOS_ARM_CORE_CONFIGURATION(i)),
			   pmu_raw_readl(EXYNOS_ARM_CORE_STATUS(i)));
	for (i = 0; i < 2; i++)
		seq_printf(m, "common%d: config=%#x status=%#x l2status=%#x\n",
			   i, pmu_raw_readl(EXYNOS_COMMON_CONFIGURATION(i)),
			   pmu_raw_readl(EXYNOS_COMMON_STATUS(i)),
			   pmu_raw_readl(EXYNOS_L2_STATUS(i)));
	if (sysram_ns_base_addr) {
		seq_printf(m, "ns+0x18: %#x\n",
			   cs_ns_read(EXYNOS_NS_SWITCH_ADDR));
		for (i = 0; i < 8; i++)
			seq_printf(m, "ns+%#x: %#x\n", 0x28 + 4 * i,
				   cs_ns_read(0x28 + 4 * i));
	}
	seq_printf(m, "inform4: %#x\nspare2: %#x\nspare3: %#x\ncs_go: %#x\n",
		   pmu_raw_readl(CS_INFORM4), pmu_raw_readl(S5P_PMU_SPARE2),
		   pmu_raw_readl(S5P_PMU_SPARE3), READ_ONCE(cs_go));
}

/* PMU poll with udelay; works with IRQs off (MCT delay timer). */
static bool cs_poll(u32 off, u32 mask, u32 want, unsigned int us)
{
	do {
		if ((pmu_raw_readl(off) & mask) == want)
			return true;
		udelay(1);
	} while (us--);
	return (pmu_raw_readl(off) & mask) == want;
}

static void cs_cluster_cfg_off(unsigned int cluster)
{
	int i;

	for (i = 0; i < 4; i++)
		pmu_raw_writel(0, EXYNOS_ARM_CORE_CONFIGURATION(4 * cluster + i));
}

static bool cs_cores_off(unsigned int cluster)
{
	int i;

	for (i = 0; i < 4; i++)
		if (pmu_raw_readl(EXYNOS_ARM_CORE_STATUS(4 * cluster + i)) &
		    S5P_CORE_LOCAL_PWR_EN)
			return false;
	return true;
}

/* Swap logical cpu0's MPIDR with the possible CPU that has @mpidr. */
static int cs_swap_map(u32 mpidr)
{
	unsigned int cpu = smp_processor_id();
	unsigned int j;
	u32 tmp;

	for_each_possible_cpu(j) {
		if (j == cpu || cpu_logical_map(j) != mpidr)
			continue;
		tmp = cpu_logical_map(cpu);
		cpu_logical_map(cpu) = mpidr;
		cpu_logical_map(j) = tmp;
		return 0;
	}
	return -ENOENT;
}

/* ---- switch helpers ---- */

/* Returns true if this call powered the cluster (so abort powers it off). */
static int cs_power_up_inbound(unsigned int ib, bool *cluster_powered)
{
	*cluster_powered = false;

	if ((pmu_raw_readl(EXYNOS_COMMON_STATUS(ib)) & S5P_CORE_LOCAL_PWR_EN) !=
	    S5P_CORE_LOCAL_PWR_EN) {
		pmu_raw_writel(S5P_CORE_LOCAL_PWR_EN,
			       EXYNOS_COMMON_CONFIGURATION(ib));
		*cluster_powered = true;
		if (!cs_poll(EXYNOS_COMMON_STATUS(ib), S5P_CORE_LOCAL_PWR_EN,
			     S5P_CORE_LOCAL_PWR_EN, 10000)) {
			pr_err("cluster %u power-up timeout\n", ib);
			return -ETIMEDOUT;
		}
	}

	pmu_raw_writel(S5P_CORE_LOCAL_PWR_EN, EXYNOS_ARM_CORE_CONFIGURATION(4 * ib));
	if (!cs_poll(EXYNOS_ARM_CORE_STATUS(4 * ib), S5P_CORE_LOCAL_PWR_EN,
		     S5P_CORE_LOCAL_PWR_EN, 1000)) {
		pr_err("cluster %u core 0 power-up timeout\n", ib);
		return -ETIMEDOUT;
	}

	return 0;
}

static void cs_clear_dispatch(void)
{
	u32 f = cs_ns_read(EXYNOS_NS_CPU_STATE(0));

	cs_ns_write(f & ~(EXYNOS_CPU_STATE_CORE_SWITCH |
			  EXYNOS_CPU_STATE_WAIT_FOR_OB_L2FLUSH),
		    EXYNOS_NS_CPU_STATE(0));
	cs_ns_write(0, EXYNOS_NS_SWITCH_ADDR);
}

static void cs_abort(unsigned int ib, bool cluster_powered)
{
	cs_set_go(CS_GO_ABORT);
	sev();
	pmu_raw_writel(0, EXYNOS_ARM_CORE_CONFIGURATION(4 * ib));
	if (cluster_powered)
		pmu_raw_writel(0, EXYNOS_COMMON_CONFIGURATION(ib));
	cs_clear_dispatch();
	cs_ns_write(0, EXYNOS_NS_GIC_FLAG(0));
}

static unsigned int cs_ob_cfg_off;

static int cs_finisher(unsigned long arg)
{
	/*
	 * Context saved.  Caches off, flush all levels (incl. our L2), leave
	 * coherency.  Erratum 799270: dummy device load before the ACTLR
	 * write, as in mcpm-exynos.c.
	 */
	asm volatile(
	"mrc	p15, 0, r0, c1, c0, 0	@ get SCTLR\n\t"
	"bic	r0, r0, #" __stringify(CR_C) "\n\t"
	"mcr	p15, 0, r0, c1, c0, 0	@ set SCTLR\n\t"
	"isb\n\t"
	"bl	v7_flush_dcache_all\n\t"
	"mrc	p15, 0, r0, c1, c0, 1	@ get ACTLR\n\t"
	"bic	r0, r0, #(1 << 6)	@ disable local coherency\n\t"
	"ldr	r4, [%0]\n\t"
	"and	r4, r4, #0\n\t"
	"orr	r0, r0, r4\n\t"
	"mcr	p15, 0, r0, c1, c0, 1	@ set ACTLR\n\t"
	"isb\n\t"
	"dsb\n\t"
	:
	: "Ir" (pmu_base_addr + S5P_INFORM0)
	: "r0", "r1", "r2", "r3", "r4", "r5", "r6",
	  "r9", "r10", "ip", "lr", "memory");

	/*
	 * From here on only registers.  The tail writes the ..03 crumb,
	 * powers off our core config, does cpu_proc_fin, releases the
	 * inbound (cs_go = 1, uncached store) and issues the SMC.
	 */
	exynos_cs_finish_tail(&cs_go, pmu_base_addr, cs_ob_cfg_off, 1);
}

static void cs_inbound_setup(unsigned int ob, struct cs_stats *st)
{
	unsigned int us;

	cs_clear_dispatch();

	/*
	 * Clear the outbound cores' power configuration explicitly. A core
	 * that powered itself down in WFI with its CONFIGURATION still 3 gets
	 * powered back up by the PMU later (seen after a real wake: KFC core 0
	 * and the KFC COMMON block on again, blocking the next switch).
	 */
	cs_cluster_cfg_off(ob);
	for (us = 0; us < 10000 && !cs_cores_off(ob); us++)
		udelay(1);
	st->ob_off_tmo = !cs_cores_off(ob);

	pmu_raw_writel(0, EXYNOS_COMMON_CONFIGURATION(ob));
	st->ob_cluster_tmo = !cs_poll(EXYNOS_COMMON_STATUS(ob),
				      S5P_CORE_LOCAL_PWR_EN, 0, 10000);

	cs_crumb(CS_CRUMB(0x04 | (cs_mpidr() & 0xf00)));
}

/*
 * Logical CPUs 1-3 run on cores 1-3 of the cluster CPU0 is on, CPUs 5-7 (never
 * online) name the same cores of the other cluster.  Rewrite them after CPU0
 * switched (every path: suspend, migration, debugfs), while they are all
 * offline, so hotplug boots them on the cluster CPU0 is on.
 */
static bool cs_map_ok;

static void cs_remap_secondaries(unsigned int cluster)
{
	unsigned int j;

	for (j = 1; j < 8; j++) {
		if (j == 4)
			continue;
		cpu_logical_map(j) = ((j < 4 ? cluster : !cluster) << 8) | (j & 3);
	}
}

/**
 * exynos5420_switch_cluster() - move logical cpu0 to core 0 of @target
 * @target: 0 = A15, 1 = KFC (A7)
 * @in_suspend: called from the suspend path (logging only)
 *
 * IRQs must be off and cpu0 the only online CPU.  Returns 0 on success
 * (now running on @target) or a negative error with the CPU still on the
 * original cluster.
 */
int exynos5420_switch_cluster(unsigned int target, bool in_suspend)
{
	struct cs_stats st = { .target = target };
	unsigned int ob, ib;
	bool cluster_powered = false;
	u32 mpidr, f;
	unsigned int us;
	int ret, i;

	if (!cs_ready || target > 1)
		return -ENODEV;
	if (WARN_ON(!irqs_disabled()) || WARN_ON(num_online_cpus() != 1) ||
	    WARN_ON(smp_processor_id() != 0))
		return -EINVAL;

	mpidr = cs_mpidr();
	ob = MPIDR_AFFINITY_LEVEL(mpidr, 1);
	if (ob == target)
		return 0;
	if (ob > 1 || MPIDR_AFFINITY_LEVEL(mpidr, 0) != 0) {
		pr_err("unexpected mpidr %#x\n", mpidr);
		return -EINVAL;
	}
	ib = target;

	st.mpidr_before = mpidr;
	st.actlr_before = cs_read_actlr();

	/* Phase A (abortable) */
	cs_crumb(CS_CRUMB(0x01));
	cs_tr_begin();
	CS_TR_SINGLE(0x41);

	/*
	 * Linux only ever runs logical cpu0 here, so a powered core in the
	 * target cluster can only be one the firmware (re)powered, idle in
	 * WFI: power it off instead of refusing the switch.
	 */
	if (!cs_cores_off(ib)) {
		pr_warn("cluster %u cores powered before switch (%08x %08x %08x %08x), powering off\n",
			ib, pmu_raw_readl(EXYNOS_ARM_CORE_STATUS(4 * ib)),
			pmu_raw_readl(EXYNOS_ARM_CORE_STATUS(4 * ib + 1)),
			pmu_raw_readl(EXYNOS_ARM_CORE_STATUS(4 * ib + 2)),
			pmu_raw_readl(EXYNOS_ARM_CORE_STATUS(4 * ib + 3)));
		cs_cluster_cfg_off(ib);
		cs_poll(EXYNOS_ARM_CORE_STATUS(4 * ib), S5P_CORE_LOCAL_PWR_EN, 0, 1000);
		for (i = 1; i < 4; i++)
			cs_poll(EXYNOS_ARM_CORE_STATUS(4 * ib + i),
				S5P_CORE_LOCAL_PWR_EN, 0, 1000);
	}

	for (i = 0; i < 8; i++) {
		if (i == 4 * ob)
			continue;
		if (pmu_raw_readl(EXYNOS_ARM_CORE_STATUS(i)) &
		    S5P_CORE_LOCAL_PWR_EN) {
			pr_err("core %d (%s%d) still powered, refusing\n", i,
			       i < 4 ? "A15-" : "KFC-", i & 3);
			cs_dump("busy");
			ret = -EBUSY;
			goto fail;
		}
	}

	cs_set_go(0);
	cs_ns_write(0, EXYNOS_NS_GIC_FLAG(0));
	cs_ns_write(__pa_symbol(exynos_cs_inbound), EXYNOS_NS_SWITCH_ADDR);
	f = cs_ns_read(EXYNOS_NS_CPU_STATE(0));
	f = (f & ~EXYNOS_CPU_STATE_SWITCH_MASK) |
	    (CS_FLAGS & EXYNOS_CPU_STATE_SWITCH_MASK);
	cs_ns_write(f, EXYNOS_NS_CPU_STATE(0));
	/* dispatcher words visible before the firmware sees the save/power-up */
	wmb();

	exynos_smc(SMC_CMD_SAVE, OP_TYPE_CORE, SMC_POWERSTATE_SWITCH, 0);

	ret = cs_power_up_inbound(ib, &cluster_powered);
	if (ret)
		goto abort;

	for (us = 0; us <= CS_ALIVE_TMO_US; us++) {
		if (cs_ns_read(EXYNOS_NS_GIC_FLAG(0)) == 1)
			break;
		udelay(1);
	}
	if (cs_ns_read(EXYNOS_NS_GIC_FLAG(0)) != 1) {
		pr_err("inbound cluster %u: no GIC-alive flag after %u us\n",
		       ib, CS_ALIVE_TMO_US);
		ret = -ETIMEDOUT;
		goto abort;
	}
	cs_ns_write(0, EXYNOS_NS_GIC_FLAG(0));
	cs_crumb(CS_CRUMB(0x02));
	CS_TR_SINGLE(0x42);

	/* Phase B (committed) */
	ret = cs_swap_map(ib << 8);
	if (ret) {
		pr_err("no possible cpu with mpidr %#x\n", ib << 8);
		goto abort;
	}
	if (cs_map_ok)
		cs_remap_secondaries(ib);

	/*
	 * Like the vendor bL switcher (bL_switch_to): move every SPI and
	 * pending SGI from the outbound to the inbound CPU interface and
	 * update the GIC driver's cpu map, so the tick (MCT), IPIs and later
	 * affinity changes reach the core we're about to run on.  GIC CPU
	 * interface ids: A15 core n = n, KFC core n = 4 + n.
	 */
	gic_migrate_target(4 * ib);

	cs_ob_cfg_off = EXYNOS_ARM_CORE_CONFIGURATION(4 * ob);
	/*
	 * The inbound stub waits for the outbound core to be powered off
	 * before cpu_resume: physical address of its status at cs_go + 4.
	 */
	WRITE_ONCE((&cs_go)[1], 0x10040000 + EXYNOS_ARM_CORE_STATUS(4 * ob));
	WRITE_ONCE((&cs_go)[2], 1);
	cs_set_go(0);

	CS_TR_SINGLE(0x43);
	ret = cpu_suspend(0, cs_finisher);

	/* now (normally) on the inbound core */
	CS_TR_SINGLE(0x44);
	st.mpidr_after = cs_mpidr();
	st.actlr_after = cs_read_actlr();
	if (ret || MPIDR_AFFINITY_LEVEL(st.mpidr_after, 1) != ib) {
		cs_dump("after cpu_suspend");
		pr_emerg("switch to %u failed: ret=%d mpidr=%#x\n", ib, ret,
			 st.mpidr_after);
		BUG();
	}

	cs_inbound_setup(ob, &st);
	CS_TR_SINGLE(0x4f);
	st.inform4 = pmu_raw_readl(CS_INFORM4);
	st.ret = 0;
	cs_last = st;
	cs_count++;

	if (st.ob_off_tmo || st.ob_cluster_tmo)
		pr_warn("outbound cluster %u: cores_off_tmo=%d cluster_off_tmo=%d\n",
			ob, st.ob_off_tmo, st.ob_cluster_tmo);
	if (in_suspend)
		pr_debug("suspend: on cluster %u mpidr=%#x actlr=%#x\n",
			ib, st.mpidr_after, st.actlr_after);
	return 0;

abort:
	cs_abort(ib, cluster_powered);
	cs_dump("abort");
fail:
	st.ret = ret;
	st.inform4 = pmu_raw_readl(CS_INFORM4);
	cs_last = st;
	cs_fail++;
	return ret;
}


/* ---- parallel whole-cluster switch ---- */

#define CS_PAR_BARRIERS		8
#define CS_PAR_TMO_US		10000

struct cs_par {
	unsigned int ob, ib, leader, ncpus;
	unsigned long cpus;		/* online CPUs: logical n = core n */
	atomic_t bar[CS_PAR_BARRIERS];
	atomic_t fail;
	bool cluster_powered;
	int err[4];
	u32 down_tmo;			/* outbound cores the last man gave up on */
	u32 mpidr_after[4], actlr_after[4];
	u64 t_in, t_alive, t_resumed, t_done;
	bool ob_off_tmo, ob_cluster_tmo, ib_common_on;
};

static struct cs_par cs_par;
static DEFINE_RAW_SPINLOCK(cs_par_lock);

/* stats (debugfs) */
static unsigned int cs_par_ok, cs_par_abort, cs_fallback, cs_hp_ok;
static u32 cs_par_last_us, cs_par_max_us, cs_hp_last_us, cs_hp_max_us;
static struct cs_par cs_par_last;	/* copy of the last parallel attempt */
static unsigned long cs_lost;	/* CPUs a hotplug migration lost: retried */
static u32 cs_par_last_total_us;
static unsigned int cs_ib_common_on, cs_ob_tmo;	/* warnings */
/* maxima: stop_machine entry, inbound alive, all resumed, outbound off */
static u32 cs_par_max_entry_us, cs_par_max_alive_us, cs_par_max_res_us, cs_par_max_done_us;

static void cs_par_sync(struct cs_par *p, unsigned int i)
{
	atomic_inc(&p->bar[i]);
	while (atomic_read(&p->bar[i]) < p->ncpus)
		cpu_relax();
}

/* every CPU on the logical map layout of @cluster (cs_map_ok) */
static void cs_set_map(unsigned int cluster)
{
	unsigned int j;

	for (j = 0; j < 8; j++)
		cpu_logical_map(j) = ((j < 4 ? cluster : !cluster) << 8) | (j & 3);
}

static int cs_par_finisher(unsigned long n)
{
	struct cs_par *p = &cs_par;
	u32 cfg = EXYNOS_ARM_CORE_CONFIGURATION(4 * p->ob + n);
	unsigned int i;

	CS_TR_CPU(n, 0x08);
	if (n != p->leader)
		exynos_cs_par_down(&cs_go, pmu_base_addr, cfg, CS_TAIL_SMC |
				   CS_TAIL_NORELEASE | CS_TAIL_CORE |
				   CS_DOWN_KEEP_SMP);

	/*
	 * Last man.  The others cleaned their L1 into our L2 and are on their
	 * way down; wait until they are off (stock: "check for L1 flush of
	 * non last cores"), then clean everything and take the cluster down.
	 */
	for (i = 0; i < 4; i++) {
		if (i == n || !(p->cpus & BIT(i)))
			continue;
		CS_TR_LEAD(0x0a + i);	/* waiting for core i */
		if (!cs_poll(EXYNOS_ARM_CORE_STATUS(4 * p->ob + i),
			     S5P_CORE_LOCAL_PWR_EN, 0, CS_PAR_TMO_US))
			p->down_tmo |= BIT(i);
	}
	CS_TR_LEAD(0x09);
	exynos_cs_par_down(&cs_go, pmu_base_addr, cfg,
			   CS_DOWN_FLUSH_ALL | CS_TAIL_SMC);
}

static int cs_par_fn(void *data)
{
	struct cs_par *p = data;
	unsigned int n = smp_processor_id();
	bool lead = n == p->leader, pm_in = false, tick_in = false;
	unsigned int us, i;
	u32 f;
	int ret;

	CS_TR_CPU(n, 0x01);
	if (n > 3 || cs_mpidr() != ((p->ob << 8) | n)) {
		p->err[n & 3] = -EINVAL;
		atomic_inc(&p->fail);
	}
	cs_par_sync(p, 0);
	CS_TR_CPU(n, 0x02);

	if (lead) {
		p->t_in = ktime_get_mono_fast_ns();
		/* a powered core in the target cluster can only be firmware's */
		if (!atomic_read(&p->fail) && !cs_cores_off(p->ib)) {
			cs_cluster_cfg_off(p->ib);
			for (i = 0; i < 4; i++)
				cs_poll(EXYNOS_ARM_CORE_STATUS(4 * p->ib + i),
					S5P_CORE_LOCAL_PWR_EN, 0, 1000);
			if (!cs_cores_off(p->ib)) {
				p->err[n] = -EBUSY;
				atomic_inc(&p->fail);
			}
		}
		/*
		 * The inbound L2 must start cold: its COMMON block should have
		 * gone off when we left that cluster.  If something (firmware)
		 * powered it again, its L2 may hold lines from our last stay
		 * there; power-cycle it so the hardware invalidates it.
		 */
		if (!atomic_read(&p->fail) &&
		    (pmu_raw_readl(EXYNOS_COMMON_STATUS(p->ib)) &
		     S5P_CORE_LOCAL_PWR_EN)) {
			p->ib_common_on = true;
			pmu_raw_writel(0, EXYNOS_COMMON_CONFIGURATION(p->ib));
			if (!cs_poll(EXYNOS_COMMON_STATUS(p->ib),
				     S5P_CORE_LOCAL_PWR_EN, 0, 10000)) {
				p->err[n] = -EBUSY;
				atomic_inc(&p->fail);
			}
		}
		if (!atomic_read(&p->fail)) {
			WRITE_ONCE((&cs_go)[1], 0x10040000 +
				   EXYNOS_ARM_CORE_STATUS(4 * p->ob));
			WRITE_ONCE((&cs_go)[2], p->cpus);
			cs_set_go(0);
			cs_ns_write(__pa_symbol(exynos_cs_inbound),
				    EXYNOS_NS_SWITCH_ADDR);
			if ((pmu_raw_readl(EXYNOS_COMMON_STATUS(p->ib)) &
			     S5P_CORE_LOCAL_PWR_EN) != S5P_CORE_LOCAL_PWR_EN) {
				pmu_raw_writel(S5P_CORE_LOCAL_PWR_EN,
					       EXYNOS_COMMON_CONFIGURATION(p->ib));
				p->cluster_powered = true;
				if (!cs_poll(EXYNOS_COMMON_STATUS(p->ib),
					     S5P_CORE_LOCAL_PWR_EN,
					     S5P_CORE_LOCAL_PWR_EN, 10000)) {
					p->err[n] = -ETIMEDOUT;
					atomic_inc(&p->fail);
				}
			}
		}
	}
	cs_par_sync(p, 1);
	CS_TR_CPU(n, 0x03);
	if (atomic_read(&p->fail))
		goto abort;

	tick_suspend_local();
	tick_in = true;
	ret = cpu_pm_enter();
	if (ret) {
		p->err[n] = ret;
		atomic_inc(&p->fail);
	} else {
		pm_in = true;
		/* SMC save, inbound power-up, GIC-alive: one CPU at a time */
		raw_spin_lock(&cs_par_lock);
		cs_ns_write(0, EXYNOS_NS_GIC_FLAG(n));
		f = cs_ns_read(EXYNOS_NS_CPU_STATE(n));
		f = (f & ~EXYNOS_CPU_STATE_SWITCH_MASK) |
		    (CS_FLAGS & EXYNOS_CPU_STATE_SWITCH_MASK);
		cs_ns_write(f, EXYNOS_NS_CPU_STATE(n));
		wmb();
		exynos_smc(SMC_CMD_SAVE, OP_TYPE_CORE, SMC_POWERSTATE_SWITCH, 0);
		pmu_raw_writel(S5P_CORE_LOCAL_PWR_EN,
			       EXYNOS_ARM_CORE_CONFIGURATION(4 * p->ib + n));
		for (us = 0; us <= CS_ALIVE_TMO_US; us++) {
			if (cs_ns_read(EXYNOS_NS_GIC_FLAG(n)) == 1)
				break;
			udelay(1);
		}
		if (cs_ns_read(EXYNOS_NS_GIC_FLAG(n)) == 1) {
			cs_ns_write(0, EXYNOS_NS_GIC_FLAG(n));
		} else {
			p->err[n] = -ETIMEDOUT;
			atomic_inc(&p->fail);
		}
		raw_spin_unlock(&cs_par_lock);
		CS_TR_CPU(n, 0x04);
	}
	cs_par_sync(p, 2);
	CS_TR_CPU(n, 0x05);
	if (atomic_read(&p->fail))
		goto abort;

	/* committed: every inbound core is alive and gated in the stub */
	if (lead) {
		p->t_alive = ktime_get_mono_fast_ns();
		/* cpu_suspend() saves under cpu_logical_map(n): the inbound MPIDR */
		cs_set_map(p->ib);
	}
	raw_spin_lock(&cs_par_lock);
	gic_migrate_target(4 * p->ib + n);
	raw_spin_unlock(&cs_par_lock);
	CS_TR_CPU(n, 0x06);
	cs_par_sync(p, 3);
	CS_TR_CPU(n, 0x07);

	ret = cpu_suspend(n, cs_par_finisher);

	/* on the inbound core */
	CS_TR_CPU(n, 0x20);
	p->mpidr_after[n] = cs_mpidr();
	p->actlr_after[n] = cs_read_actlr();
	if (ret || p->mpidr_after[n] != ((p->ib << 8) | n)) {
		cs_dump("parallel: after cpu_suspend");
		pr_emerg("CPU%u: parallel switch to %u failed: ret=%d mpidr=%#x\n",
			 n, p->ib, ret, p->mpidr_after[n]);
		BUG();
	}
	f = cs_ns_read(EXYNOS_NS_CPU_STATE(n));
	cs_ns_write(f & ~(EXYNOS_CPU_STATE_CORE_SWITCH |
			  EXYNOS_CPU_STATE_WAIT_FOR_OB_L2FLUSH),
		    EXYNOS_NS_CPU_STATE(n));
	cpu_pm_exit();
	tick_resume_local();
	CS_TR_CPU(n, 0x21);
	cs_par_sync(p, 4);
	CS_TR_CPU(n, 0x22);

	if (lead) {
		p->t_resumed = ktime_get_mono_fast_ns();
		cs_ns_write(0, EXYNOS_NS_SWITCH_ADDR);
		/* as cs_inbound_setup(): outbound cores and cluster off */
		cs_cluster_cfg_off(p->ob);
		for (us = 0; us < 10000 && !cs_cores_off(p->ob); us++)
			udelay(1);
		p->ob_off_tmo = !cs_cores_off(p->ob);
		pmu_raw_writel(0, EXYNOS_COMMON_CONFIGURATION(p->ob));
		p->ob_cluster_tmo = !cs_poll(EXYNOS_COMMON_STATUS(p->ob),
					     S5P_CORE_LOCAL_PWR_EN, 0, 10000);
		cs_crumb(CS_CRUMB(0x44 | (cs_mpidr() & 0xf00)));
		p->t_done = ktime_get_mono_fast_ns();
		CS_TR_LEAD(0x2f);
	}
	CS_TR_CPU(n, 0x2f);
	return 0;

abort:
	/* nobody committed: park the inbound cores, undo the power-ups */
	CS_TR_CPU(n, 0x30);
	if (lead) {
		cs_set_go(CS_GO_ABORT);
		sev();
	}
	cs_par_sync(p, 5);
	if (n < 4) {
		pmu_raw_writel(0, EXYNOS_ARM_CORE_CONFIGURATION(4 * p->ib + n));
		f = cs_ns_read(EXYNOS_NS_CPU_STATE(n));
		cs_ns_write(f & ~(EXYNOS_CPU_STATE_CORE_SWITCH |
				  EXYNOS_CPU_STATE_WAIT_FOR_OB_L2FLUSH),
			    EXYNOS_NS_CPU_STATE(n));
		cs_ns_write(0, EXYNOS_NS_GIC_FLAG(n));
	}
	if (pm_in)
		cpu_pm_exit();
	if (tick_in)
		tick_resume_local();
	cs_par_sync(p, 6);
	if (lead) {
		if (p->cluster_powered) {
			for (us = 0; us < 1000 && !cs_cores_off(p->ib); us++)
				udelay(1);
			pmu_raw_writel(0, EXYNOS_COMMON_CONFIGURATION(p->ib));
		}
		cs_ns_write(0, EXYNOS_NS_SWITCH_ADDR);
	}
	CS_TR_CPU(n, 0x3f);
	return p->err[n & 3] ? p->err[n & 3] : -EAGAIN;
}

/* every online CPU to @target at once; cpus_read_lock held */
static int cs_migrate_parallel(unsigned int target)
{
	struct cs_par *p = &cs_par;
	unsigned int cpu;
	ktime_t t0;
	int ret;

	memset(p, 0, sizeof(*p));
	p->ob = exynos5420_cluster_current();
	p->ib = target;
	if (p->ob == target)
		return 0;
	for_each_online_cpu(cpu) {
		if (cpu > 3 || cpu_logical_map(cpu) != ((p->ob << 8) | cpu))
			return -EINVAL;
		p->cpus |= BIT(cpu);
		p->ncpus++;
	}
	p->leader = __ffs(p->cpus);
	cs_tr_begin();

	t0 = ktime_get();
	ret = stop_machine_cpuslocked(cs_par_fn, p, cpu_online_mask);
	cs_par_last_total_us = ktime_us_delta(ktime_get(), t0);
	cs_par_last = *p;
	if (ret) {
		cs_par_abort++;
		pr_warn("parallel switch to %u aborted (%d): err %d %d %d %d\n",
			target, ret, p->err[0], p->err[1], p->err[2], p->err[3]);
		return ret;
	}
	cs_par_ok++;
	cs_count++;
	cs_par_last_us = cs_par_last_total_us;
	cs_par_max_us = max(cs_par_max_us, cs_par_last_us);
	cs_par_max_entry_us = max_t(u32, cs_par_max_entry_us,
				    div_u64(p->t_in - ktime_to_ns(t0), 1000));
	cs_par_max_alive_us = max_t(u32, cs_par_max_alive_us,
				    div_u64(p->t_alive - p->t_in, 1000));
	cs_par_max_res_us = max_t(u32, cs_par_max_res_us,
				  div_u64(p->t_resumed - p->t_in, 1000));
	cs_par_max_done_us = max_t(u32, cs_par_max_done_us,
				   div_u64(p->t_done - p->t_in, 1000));
	if (p->ib_common_on) {
		cs_ib_common_on++;
		pr_warn("warning: inbound cluster %u COMMON was still on, power-cycled it (L2 cold)\n",
			p->ib);
	}
	if (p->down_tmo || p->ob_off_tmo || p->ob_cluster_tmo) {
		cs_ob_tmo++;
		pr_warn("warning: parallel switch: down_tmo=%#x ob_off_tmo=%d ob_cluster_tmo=%d\n",
			p->down_tmo, p->ob_off_tmo, p->ob_cluster_tmo);
	}
	for (cpu = 0; cpu < 4; cpu++)
		if ((p->cpus & BIT(cpu)) && !(p->actlr_after[cpu] & BIT(6)))
			pr_warn("CPU%u: ACTLR.SMP clear after switch (%#x)\n",
				cpu, p->actlr_after[cpu]);
	return 0;
}

/* ---- debugfs: exynos/cluster_switch ---- */

static void cs_seq_stats(struct seq_file *m, const char *name,
			 const struct cs_stats *s)
{
	seq_printf(m, "%s: ret=%d target=%u mpidr %#x -> %#x actlr %#x -> %#x\n",
		   name, s->ret, s->target, s->mpidr_before, s->mpidr_after,
		   s->actlr_before, s->actlr_after);
	if (s->ret)
		return;
	seq_printf(m, "%s: ob_off_tmo=%d ob_cluster_tmo=%d inform4=%#x\n",
		   name, s->ob_off_tmo, s->ob_cluster_tmo, s->inform4);
}

static void cs_read_core(void *info)
{
	((u32 *)info)[smp_processor_id()] = cs_mpidr();
}

static int cs_show(struct seq_file *m, void *v)
{
	u32 core[NR_CPUS];
	unsigned int cpu;

	seq_printf(m, "ready=%d switches=%u failures=%u\n", cs_ready,
		   cs_count, cs_fail);
	seq_printf(m, "now: mpidr=%#x actlr=%#x nsacr=%#x\n",
		   cs_mpidr(), cs_read_actlr(), cs_read_nsacr());
	seq_printf(m, "logical map: cpu0=%#x cpu4=%#x\n",
		   cpu_logical_map(0),
		   nr_cpu_ids > 4 ? cpu_logical_map(4) : MPIDR_INVALID);
	/* the core each online CPU really runs on (MPIDR read on that CPU) */
	cpus_read_lock();
	seq_puts(m, "cores:");
	for_each_online_cpu(cpu) {
		core[cpu] = MPIDR_INVALID;
		smp_call_function_single(cpu, cs_read_core, core, 1);
		seq_printf(m, " %u=%#x", cpu, core[cpu]);
	}
	seq_putc(m, '\n');
	cpus_read_unlock();
	cs_seq_stats(m, "last", &cs_last);
	seq_printf(m, "parallel=%d ok=%u aborts=%u fallbacks=%u last_us=%u max_us=%u | hotplug ok=%u last_us=%u max_us=%u lost=%#lx\n",
		   cs_parallel, cs_par_ok, cs_par_abort, cs_fallback,
		   cs_par_last_us, cs_par_max_us, cs_hp_ok, cs_hp_last_us,
		   cs_hp_max_us, cs_lost);
	if (cs_par_last.ncpus) {
		const struct cs_par *p = &cs_par_last;

		seq_printf(m, "par.last: %u->%u cpus=%#lx leader=%u total=%uus alive=%lluus resumed=%lluus done=%lluus err=%d,%d,%d,%d down_tmo=%#x ob_off_tmo=%d ob_cluster_tmo=%d\n",
			   p->ob, p->ib, p->cpus, p->leader, cs_par_last_total_us,
			   p->t_alive ? div_u64(p->t_alive - p->t_in, 1000) : 0,
			   p->t_resumed ? div_u64(p->t_resumed - p->t_in, 1000) : 0,
			   p->t_done ? div_u64(p->t_done - p->t_in, 1000) : 0,
			   p->err[0], p->err[1], p->err[2], p->err[3],
			   p->down_tmo, p->ob_off_tmo, p->ob_cluster_tmo);
		seq_printf(m, "par.warn: ib_common_on=%u ob_tmo=%u seq=%u\n",
			   cs_ib_common_on, cs_ob_tmo, cs_seq);
		seq_printf(m, "par.max: entry=%uus alive=%uus resumed=%uus done=%uus\n",
			   cs_par_max_entry_us, cs_par_max_alive_us,
			   cs_par_max_res_us, cs_par_max_done_us);
		seq_printf(m, "par.last: mpidr %#x %#x %#x %#x actlr %#x %#x %#x %#x\n",
			   p->mpidr_after[0], p->mpidr_after[1],
			   p->mpidr_after[2], p->mpidr_after[3],
			   p->actlr_after[0], p->actlr_after[1],
			   p->actlr_after[2], p->actlr_after[3]);
	}
	if (cs_rt.done) {
		seq_printf(m, "rt: ret=%d ret_back=%d mpidr_mid=%#x mpidr_final=%#x\n",
			   cs_rt.ret, cs_rt.ret_back, cs_rt.mpidr_mid,
			   cs_rt.mpidr_final);
		seq_printf(m, "rt: actlr cpu0_start=%#x kfc=%#x final=%#x\n",
			   cs_rt.actlr_cpu0_start, cs_rt.actlr_kfc,
			   cs_rt.actlr_final);
		cs_seq_stats(m, "rt.there", &cs_rt.there);
		cs_seq_stats(m, "rt.back", &cs_rt.back);
	}
	cs_seq_dump(m);
	return 0;
}

static int cs_open(struct inode *inode, struct file *file)
{
	return single_open(file, cs_show, NULL);
}

/* CPU0 to core 0 of @target; CPUs 1..7 must be offline. */
static int cs_move_boot_cpu(unsigned int target, bool roundtrip)
{
	unsigned int here;
	int ret;

	cpus_read_lock();
	if (num_online_cpus() != 1 || !cpu_online(0)) {
		cpus_read_unlock();
		return -EBUSY;
	}

	memset(&cs_rt, 0, sizeof(cs_rt));
	local_irq_disable();
	if (smp_processor_id() != 0) {
		ret = -EBUSY;
		goto out_irq;
	}
	ret = cpu_pm_enter();
	if (ret)
		goto out_irq;
	tick_suspend_local();

	cs_rt.actlr_cpu0_start = cs_read_actlr();
	here = MPIDR_AFFINITY_LEVEL(cs_mpidr(), 1);
	cs_rt.ret = exynos5420_switch_cluster(roundtrip ? !here : target, false);
	cs_rt.there = cs_last;
	cs_rt.mpidr_mid = cs_mpidr();
	cs_rt.actlr_kfc = cs_read_actlr();
	if (!cs_rt.ret && roundtrip) {
		cs_rt.ret_back = exynos5420_switch_cluster(here, false);
		cs_rt.back = cs_last;
	}
	ret = cs_rt.ret ? cs_rt.ret : cs_rt.ret_back;
	cs_rt.mpidr_final = cs_mpidr();
	cs_rt.actlr_final = cs_read_actlr();
	cs_rt.done = true;

	tick_resume_local();
	cpu_pm_exit();
out_irq:
	local_irq_enable();
	cpus_read_unlock();

	pr_info("rt: ret=%d mid mpidr=%#x actlr=%#x final mpidr=%#x actlr=%#x (start actlr=%#x)\n",
		ret, cs_rt.mpidr_mid, cs_rt.actlr_kfc, cs_rt.mpidr_final,
		cs_rt.actlr_final, cs_rt.actlr_cpu0_start);
	return ret;
}

/* cluster logical CPU0 runs on: 0 = A15, 1 = KFC */
unsigned int exynos5420_cluster_current(void)
{
	return MPIDR_AFFINITY_LEVEL(cpu_logical_map(0), 1);
}
EXPORT_SYMBOL_GPL(exynos5420_cluster_current);

/* hotplug method: CPUs 1-3 offline, CPU0 switched, CPUs 1-3 back */
static int cs_migrate_hotplug(unsigned int target)
{
	unsigned long was_online = cs_lost;
	unsigned int cpu;
	ktime_t t0 = ktime_get();
	int ret = 0, err;

	for (cpu = 1; cpu < 4; cpu++) {
		if (!cpu_online(cpu))
			continue;
		err = device_offline(get_cpu_device(cpu));
		if (err < 0) {
			pr_err("migrate: CPU%u offline failed (%d)\n", cpu, err);
			ret = err;
			break;
		}
		was_online |= BIT(cpu);
	}
	if (!ret)
		ret = cs_move_boot_cpu(target, false);

	cs_lost = 0;
	for (cpu = 1; cpu < 4; cpu++) {
		if (!(was_online & BIT(cpu)) || cpu_online(cpu))
			continue;
		err = device_online(get_cpu_device(cpu));
		if (err < 0) {
			cs_lost |= BIT(cpu);
			pr_err("migrate: CPU%u (core %#x) did not come back (%d)\n",
			       cpu, cpu_logical_map(cpu), err);
		}
	}
	if (!ret) {
		cs_hp_ok++;
		cs_hp_last_us = ktime_us_delta(ktime_get(), t0);
		cs_hp_max_us = max(cs_hp_max_us, cs_hp_last_us);
	}
	return ret;
}

#define CS_HOW_AUTO	0
#define CS_HOW_PAR	1
#define CS_HOW_HP	2

static int cs_migrate(unsigned int target, int how)
{
	unsigned int cpu;
	int ret = 0, err;

	if (!cs_ready || !cs_map_ok || target > 1)
		return -ENODEV;

	lock_device_hotplug();
	if (exynos5420_cluster_current() == target)
		goto out;

	if (how == CS_HOW_PAR || (how == CS_HOW_AUTO && cs_parallel)) {
		cpus_read_lock();
		ret = cs_migrate_parallel(target);
		cpus_read_unlock();
		if (!ret || how == CS_HOW_PAR)
			goto lost;
		cs_fallback++;
		pr_warn("falling back to the hotplug migration\n");
	}
	ret = cs_migrate_hotplug(target);
	goto out;

lost:
	/* CPUs an earlier hotplug migration lost: they boot on @target now */
	for (cpu = 1; cpu < 4; cpu++) {
		if (!(cs_lost & BIT(cpu)) || cpu_online(cpu))
			continue;
		err = device_online(get_cpu_device(cpu));
		if (err >= 0)
			cs_lost &= ~BIT(cpu);
	}
out:
	unlock_device_hotplug();
	return ret;
}

/**
 * exynos5420_cluster_migrate() - move every online CPU to the other cluster
 * @target: 0 = A15, 1 = KFC (A7)
 *
 * With cs_parallel (default) all online CPUs switch at once under
 * stop_machine, no hotplug (a few ms); if that aborts before the point of no
 * return (an inbound core did not come up) it falls back to the hotplug
 * method: CPUs 1-3 offline, CPU0 moved to core 0 of @target, CPUs 1-3 pointed
 * at cores 1-3 of @target and brought back.  Must not be called with the CPU
 * hotplug lock or a cpufreq policy lock held.  Returns 0 (on @target; a
 * secondary that failed to come back is logged and left offline) or a
 * negative error (still on the old cluster, CPUs restored).
 */
int exynos5420_cluster_migrate(unsigned int target)
{
	return cs_migrate(target, CS_HOW_AUTO);
}
EXPORT_SYMBOL_GPL(exynos5420_cluster_migrate);

static ssize_t cs_write(struct file *file, const char __user *ubuf,
			size_t len, loff_t *ppos)
{
	unsigned int val;
	int ret;

	ret = kstrtouint_from_user(ubuf, len, 0, &val);
	if (ret)
		return ret;
	if (!cs_ready)
		return -ENODEV;

	switch (val) {
	case 1:
		ret = cs_move_boot_cpu(0, true);
		break;
	case 2:
	case 3:
		ret = cs_move_boot_cpu(3 - val, false);
		break;
	case 4:
	case 5:
		ret = exynos5420_cluster_migrate(5 - val);
		break;
	case 6:
	case 7:
		ret = cs_migrate(7 - val, CS_HOW_PAR);
		break;
	case 8:
	case 9:
		ret = cs_migrate(9 - val, CS_HOW_HP);
		break;
	default:
		return -EINVAL;
	}

	return ret ? ret : len;
}

static const struct file_operations cs_fops = {
	.owner		= THIS_MODULE,
	.open		= cs_open,
	.read		= seq_read,
	.write		= cs_write,
	.llseek		= seq_lseek,
	.release	= single_release,
};

/*
 * gic_dist_save() runs in syscore suspend (cpu_cluster_pm_enter) on whatever
 * cluster we are on then, and gic_dist_restore() writes those SPI targets back
 * in syscore resume - after the return switch.  If we suspended on KFC that
 * aims every SPI (MCT tick included) at the powered-off KFC cpu interfaces and
 * the first sleeping wait in resume never ends.  After the restore, move any
 * SPI target bit of the other cluster to the same core on this one.
 */
static int cs_gic_pm_notify(struct notifier_block *nb, unsigned long cmd,
			    void *v)
{
	unsigned int i, here, moved = 0;
	u32 val, nv;

	if (cmd != CPU_CLUSTER_PM_EXIT || !cs_gicd)
		return NOTIFY_OK;
	here = MPIDR_AFFINITY_LEVEL(cs_mpidr(), 1);
	for (i = 8; i < cs_gic_nregs; i++) {
		val = readl_relaxed(cs_gicd + CS_GICD_ITARGETSR + 4 * i);
		if (here == 0)	/* A15: ifaces 0-3; KFC bits 4-7 -> 0-3 */
			nv = (val & 0x0f0f0f0f) | ((val >> 4) & 0x0f0f0f0f);
		else
			nv = (val & 0xf0f0f0f0) | ((val << 4) & 0xf0f0f0f0);
		if (nv != val) {
			writel_relaxed(nv, cs_gicd + CS_GICD_ITARGETSR + 4 * i);
			moved++;
		}
	}
	dsb();
	if (moved)
		pr_debug("gic restore fixup: %u target regs moved to cluster %u\n",
			moved, here);
	return NOTIFY_OK;
}

static struct notifier_block cs_gic_pm_nb = {
	.notifier_call = cs_gic_pm_notify,
};

static int __init exynos5420_cs_init(void)
{
	struct device_node *np;
	struct dentry *dir;
	unsigned int i;

	if (!of_machine_is_compatible("samsung,exynos5420"))
		return 0;

	pr_debug("boot: mpidr=%#x actlr=%#x nsacr=%#x\n", cs_mpidr(),
		cs_read_actlr(), cs_read_nsacr());

	if (!sysram_ns_base_addr || !pmu_base_addr) {
		pr_err("no NS SYSRAM / PMU mapping, disabled\n");
		return 0;
	}

	np = of_find_compatible_node(NULL, NULL, "arm,cortex-a15-gic");
	if (np) {
		cs_gicd = of_iomap(np, 0);
		of_node_put(np);
	}
	if (cs_gicd) {
		cs_gic_nregs = ((readl_relaxed(cs_gicd + CS_GICD_TYPER) & 0x1f)
				+ 1) * 8;
		cs_gic_nregs = min_t(unsigned int, cs_gic_nregs,
				     CS_MAX_GIC_REGS);
	}

	{
		size_t len = 0;
		phys_addr_t ph = sec_log_scratch(&len);

		if (ph && len >= sizeof(struct cs_trace))
			cs_trace = ioremap_wc(ph, sizeof(struct cs_trace));
		if (cs_trace) {
			cs_trace_phys = ph;
			if (readl_relaxed(&cs_trace->magic) == CS_TRACE_MAGIC)
				pr_info("previous boot: seq=%u cpu %08x %08x %08x %08x inb %08x %08x %08x %08x lead %08x single %08x\n",
					readl_relaxed(&cs_trace->seq),
					readl_relaxed(&cs_trace->cpu[0]),
					readl_relaxed(&cs_trace->cpu[1]),
					readl_relaxed(&cs_trace->cpu[2]),
					readl_relaxed(&cs_trace->cpu[3]),
					readl_relaxed(&cs_trace->inb[0]),
					readl_relaxed(&cs_trace->inb[1]),
					readl_relaxed(&cs_trace->inb[2]),
					readl_relaxed(&cs_trace->inb[3]),
					readl_relaxed(&cs_trace->lead),
					readl_relaxed(&cs_trace->single));
			memset_io(cs_trace, 0, sizeof(struct cs_trace));
			writel_relaxed(CS_TRACE_MAGIC, &cs_trace->magic);
			dsb(st);
		}
	}

	cs_ready = true;
	cpu_pm_register_notifier(&cs_gic_pm_nb);

	/* the remap in cs_remap_secondaries() assumes the stock 8-CPU layout */
	cs_map_ok = nr_cpu_ids == 8;
	for (i = 0; cs_map_ok && i < 8; i++)
		cs_map_ok = cpu_logical_map(i) == ((i / 4) << 8 | (i & 3));
	if (!cs_map_ok)
		pr_warn("unexpected CPU map, cluster migration disabled\n");

	dir = debugfs_lookup("exynos", NULL);
	if (!dir)
		dir = debugfs_create_dir("exynos", NULL);
	else
		dput(dir);
	debugfs_create_file("cluster_switch", 0600, dir, NULL, &cs_fops);

	pr_info("ready: inbound stub at %pa, gic regs=%u\n",
		&(phys_addr_t){ __pa_symbol(exynos_cs_inbound) }, cs_gic_nregs);
	return 0;
}
late_initcall(exynos5420_cs_init);

