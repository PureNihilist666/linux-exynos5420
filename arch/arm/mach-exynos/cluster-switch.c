// SPDX-License-Identifier: GPL-2.0
/*
 * Exynos5420 single-CPU cluster switch (A15 <-> A7/KFC), no CCI.
 *
 * Moves the only online CPU (logical cpu0) from core 0 of one cluster to
 * core 0 of the other, following the stock 3.4 no-CCI protocol
 * (bL_control.c / bL_switcher.c): the inbound core is powered and released
 * through the secure firmware's NS SYSRAM dispatcher, the outbound core
 * saves its context with cpu_suspend(), flushes all caches and is shut down
 * by SMC_CMD_SHUTDOWN(CLUSTER, SWITCH), which also flushes the outbound L2.
 *
 * Used by suspend.c to sleep from KFC core 0 (the only way this SoC wakes on
 * Samsung firmware with CCI disabled), and by a debugfs round-trip test
 * (/sys/kernel/debug/exynos/cluster_switch: read = state, write = A15 -> KFC
 * -> A15).
 *
 * Caller contract: IRQs off, only cpu0 online, cpu_pm/tick already saved.
 */

#define pr_fmt(fmt) "cs: " fmt

#include <linux/cpu.h>
#include <linux/cpu_pm.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/irqflags.h>
#include <linux/kernel.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/seq_file.h>
#include <linux/smp.h>
#include <linux/irqchip/arm-gic.h>
#include <linux/tick.h>
#include <linux/uaccess.h>
#include <linux/soc/samsung/exynos-regs-pmu.h>

#include <asm/cacheflush.h>
#include <asm/cp15.h>
#include <asm/cputype.h>
#include <asm/smp_plat.h>
#include <asm/suspend.h>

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

	/* Phase B (committed) */
	ret = cs_swap_map(ib << 8);
	if (ret) {
		pr_err("no possible cpu with mpidr %#x\n", ib << 8);
		goto abort;
	}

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
	cs_set_go(0);

	ret = cpu_suspend(0, cs_finisher);

	/* now (normally) on the inbound core */
	st.mpidr_after = cs_mpidr();
	st.actlr_after = cs_read_actlr();
	if (ret || MPIDR_AFFINITY_LEVEL(st.mpidr_after, 1) != ib) {
		cs_dump("after cpu_suspend");
		pr_emerg("switch to %u failed: ret=%d mpidr=%#x\n", ib, ret,
			 st.mpidr_after);
		BUG();
	}

	cs_inbound_setup(ob, &st);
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

static int cs_show(struct seq_file *m, void *v)
{
	seq_printf(m, "ready=%d switches=%u failures=%u\n", cs_ready,
		   cs_count, cs_fail);
	seq_printf(m, "now: mpidr=%#x actlr=%#x nsacr=%#x\n",
		   cs_mpidr(), cs_read_actlr(), cs_read_nsacr());
	seq_printf(m, "logical map: cpu0=%#x cpu4=%#x\n",
		   cpu_logical_map(0),
		   nr_cpu_ids > 4 ? cpu_logical_map(4) : MPIDR_INVALID);
	cs_seq_stats(m, "last", &cs_last);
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

static ssize_t cs_write(struct file *file, const char __user *ubuf,
			size_t len, loff_t *ppos)
{
	unsigned int here, val;
	int ret;

	ret = kstrtouint_from_user(ubuf, len, 0, &val);
	if (ret)
		return ret;
	if (!cs_ready)
		return -ENODEV;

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
	cs_rt.ret = exynos5420_switch_cluster(!here, false);
	cs_rt.there = cs_last;
	cs_rt.mpidr_mid = cs_mpidr();
	cs_rt.actlr_kfc = cs_read_actlr();
	if (!cs_rt.ret) {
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

	cs_ready = true;
	cpu_pm_register_notifier(&cs_gic_pm_nb);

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

