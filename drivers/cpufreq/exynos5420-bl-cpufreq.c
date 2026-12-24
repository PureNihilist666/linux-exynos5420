// SPDX-License-Identifier: GPL-2.0
/*
 * Exynos5420 big.LITTLE cpufreq for boards without CCI (Samsung firmware with
 * the coherency interconnect disabled, e.g. the Galaxy Tab S): all online
 * CPUs run on one cluster at a time, like the vendor "IKS cluster" mode.
 *
 * One policy for logical CPUs 0-3.  Its table lists the A7 (KFC) OPPs at
 * kfc_scale_pct of their clock below the A15 OPPs from a15_min_khz up.  The
 * vendor used 50 %; measured on the Tab S (pwbench, compute-bound, 4 threads)
 * an A7 at 1.3 GHz matches an A15 at ~830 MHz (64 %) for 30 % less power, and
 * the A15 at 700/800 MHz is slower and costlier than the A7 at 1.3 GHz, so the
 * defaults are 64 % and 900 MHz.  A request on the other
 * cluster parks the current one at its edge OPP and queues a migration
 * (exynos5420_cluster_migrate(): all online CPUs hand over in parallel, with
 * CPU hotplug as the fallback), after down_ms (to the A7s) or up_ms (to the
 * A15s), and never sooner than min_residency_ms after the last one.
 *
 * Each cluster's clock and supply are only changed while the CPUs run on it:
 * reprogramming the PLL of a powered-off cluster hangs.
 *
 * With the hotplug migration (200-400 ms) switching per burst only added
 * stalls; the parallel switch (1-4 ms) makes the A15s usable per interaction.
 * Replay tests on the Tab S (2026-12-20, screen off, whole-device current)
 * picked these defaults: the first input event of an interaction puts the
 * A15s at >= 1.6 GHz for 200 ms (boost_a15_*), then an 800 MHz A7 floor holds
 * for 1 s (boost_*); sustained load moves to the A15s after up_ms 300 and
 * back down_ms 1000 after it drops, at most every min_residency_ms 500.
 * Against A7 + floor only: app launch 313 -> 141 ms (A15-only: 137 ms), no
 * late scroll frames, the same current (89 mA idle, ~102-106 mA scrolling);
 * A15-only costs 9-22 mA more for the same latency.
 *
 * Parameters (/sys/module/exynos5420_bl_cpufreq/parameters/, also on the
 * kernel command line as exynos5420_bl_cpufreq.<name>=):
 *   enable		0 = A15 only (a min-frequency request keeps the policy on
 *			the A15 OPPs)
 *   down_ms, up_ms, min_residency_ms	migration delays
 *   boost_khz		A7 clock (real kHz) held as the floor on input, 0 = off
 *   boost_ms		how long after the last input event
 *   boost_a15_khz	A15 floor (kHz) at the first input event of an interaction
 *			(none for boost_ms), 0 = off; the migration then skips
 *			up_ms/min_residency_ms (a parallel switch takes ~2 ms)
 *   boost_a15_ms	how long that A15 floor holds; then the A7 floor applies
 *   boost_kick		write anything: boost as if an input event arrived
 *   mif_floor		DRAM (DMC) minimum clock per CPU clock, from the vendor
 *			table: A15 >= 1.6 GHz 732, >= 1.2 GHz 666, >= 1 GHz 532,
 *			else 400 MHz; A7 >= 1 GHz 266 MHz, else none
 *   read-only: kfc_scale_pct, a15_min_khz, boost_max_khz (load time) and
 *   counters
 *
 * A15 turbo-mode OPPs up to boost_max_khz are listed as boost frequencies:
 * cpufreq only uses them with /sys/devices/system/cpu/cpufreq/boost = 1
 * (default 0).
 *
 * The energy model (for the thermal power allocator) follows the table: each
 * entry gets the power of its own cluster's OPP (that CPU node's
 * dynamic-power-coefficient and the OPP voltage), rebuilt whenever an OPP
 * voltage changes (ASV, undervolt offsets).
 *
 * Built in, it takes over from cpufreq-dt on Exynos5420 boards whose CCI is
 * disabled in the device tree (cpufreq-dt-platdev skips them).
 */

#define pr_fmt(fmt) "bl-cpufreq: " fmt

#include <linux/clk.h>
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/energy_model.h>
#include <linux/err.h>
#include <linux/input.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/pm_opp.h>
#include <linux/platform_device.h>
#include <linux/pm_qos.h>
#include <linux/slab.h>
#include <linux/suspend.h>
#include <linux/workqueue.h>
#include <linux/soc/samsung/exynos5420-cluster.h>

#define BL_KFC		BIT(31)		/* freq table driver_data: A7 entry */
#define BL_KHZ(dd)	((dd) & ~BL_KFC)
#define BL_MAX_OPPS	24

struct bl_cluster {
	const char *name;
	struct device *dev;		/* cpu0 (A15) / cpu4 (A7): owns clock + supply */
	struct clk *clk;
	int opp_token;
	bool have_table;
	unsigned int nr;		/* listed OPPs, boost ones included */
	unsigned int nr_boost;		/* turbo OPPs at the top of khz[] */
	unsigned int khz[BL_MAX_OPPS];	/* real kHz, ascending */
	unsigned int cur_khz;		/* last rate set through bl_set_rate() */
};

static struct bl_cluster bl[2] = {
	[EXYNOS5420_CLUSTER_A15] = { .name = "A15" },
	[EXYNOS5420_CLUSTER_KFC] = { .name = "A7" },
};

static struct cpufreq_frequency_table *bl_table;
static struct cpufreq_policy *bl_policy;
static struct freq_qos_request bl_min_req, bl_boost_req;
static bool bl_min_req_added, bl_boost_req_added;

/*
 * DRAM (DMC) floor per CPU clock, from the vendor cpufreq tables
 * (exynos5420_bus_table_CA15/CA7, rounded to the mainline DMC OPPs): the
 * DMC governor follows bandwidth, but CPU work that waits on memory latency
 * at a low bus load still needs a fast DRAM clock.
 */
static struct dev_pm_qos_request bl_mif_req;
static struct device *bl_mif_dev;
static unsigned int bl_mif_cl;		/* cluster of the last floor update */
static bool mif_floor = true;
static const struct { unsigned int cpu_khz, mif_khz; } bl_mif_a15[] = {
	{ 1600000, 732000 }, { 1200000, 666000 }, { 1000000, 532000 }, { 0, 400000 },
}, bl_mif_kfc[] = {
	{ 1000000, 266000 }, { 0, 0 },
};

static DEFINE_MUTEX(bl_mutex);		/* rate changes + migrations */
static struct delayed_work bl_work;
static unsigned int bl_want;		/* last requested table index */
static bool bl_frozen;			/* suspend: no migrations */
static unsigned long bl_last_switch;	/* jiffies */

static bool enable = true;
static unsigned int down_ms = 1000;
static unsigned int up_ms = 300;
static unsigned int min_residency_ms = 500;
static unsigned int boost_khz = 800000;
static unsigned int boost_ms = 1000;
static unsigned int boost_a15_khz = 1600000;	/* 0 = touch never moves to the A15s */
static unsigned int boost_a15_ms = 200;
static unsigned long bl_a15_until;	/* jiffies: A15 touch boost active before this */
static unsigned int kfc_scale_pct = 64;
static unsigned int a15_min_khz = 900000;
static unsigned int boost_max_khz = 1900000;
static unsigned int switches_down, switches_up, switch_failures;
static unsigned int last_switch_us, max_switch_us;

static int bl_enable_set(const char *val, const struct kernel_param *kp);
static const struct kernel_param_ops bl_enable_ops = {
	.set = bl_enable_set,
	.get = param_get_bool,
};
module_param_cb(enable, &bl_enable_ops, &enable, 0644);
MODULE_PARM_DESC(enable, "use the A7 cluster (0: A15 OPPs only)");
module_param(down_ms, uint, 0644);
MODULE_PARM_DESC(down_ms, "delay before moving to the A7s");
module_param(up_ms, uint, 0644);
MODULE_PARM_DESC(up_ms, "delay before moving to the A15s");
module_param(min_residency_ms, uint, 0644);
MODULE_PARM_DESC(min_residency_ms, "minimum time between two migrations");
module_param(boost_khz, uint, 0644);
MODULE_PARM_DESC(boost_khz, "A7 floor (real kHz) while the user interacts, 0 = off");
module_param(boost_ms, uint, 0644);
MODULE_PARM_DESC(boost_ms, "boost hold time after the last input event");
module_param(boost_a15_khz, uint, 0644);
MODULE_PARM_DESC(boost_a15_khz, "A15 floor (kHz) at the start of an interaction, 0 = off");
module_param(boost_a15_ms, uint, 0644);
module_param(mif_floor, bool, 0644);
MODULE_PARM_DESC(mif_floor, "DRAM clock floor per CPU clock (vendor table), applied on the next rate change");
MODULE_PARM_DESC(boost_a15_ms, "how long the A15 floor holds after the first input event");
static int bl_kick_set(const char *val, const struct kernel_param *kp);
static const struct kernel_param_ops bl_kick_ops = { .set = bl_kick_set };
module_param_cb(boost_kick, &bl_kick_ops, NULL, 0200);
MODULE_PARM_DESC(boost_kick, "write: boost as if an input event arrived");
module_param(kfc_scale_pct, uint, 0444);
MODULE_PARM_DESC(kfc_scale_pct, "A7 OPPs listed at this % of their clock (load time)");
module_param(a15_min_khz, uint, 0444);
MODULE_PARM_DESC(a15_min_khz, "lowest A15 OPP listed (load time)");
module_param(boost_max_khz, uint, 0444);
MODULE_PARM_DESC(boost_max_khz, "highest A15 turbo OPP listed as a boost frequency (load time, 0 = none)");
module_param(switches_down, uint, 0444);
module_param(switches_up, uint, 0444);
module_param(switch_failures, uint, 0444);
module_param(last_switch_us, uint, 0444);
module_param(max_switch_us, uint, 0444);

static unsigned int bl_cluster_of(unsigned int idx)
{
	return bl_table[idx].driver_data & BL_KFC ? EXYNOS5420_CLUSTER_KFC :
						    EXYNOS5420_CLUSTER_A15;
}

static void bl_mif_update(unsigned int cl, unsigned int khz)
{
	unsigned int i, mif = 0;

	if (!bl_mif_dev)
		return;
	if (READ_ONCE(mif_floor)) {
		if (cl == EXYNOS5420_CLUSTER_A15) {
			for (i = 0; khz < bl_mif_a15[i].cpu_khz; i++)
				;
			mif = bl_mif_a15[i].mif_khz;
		} else {
			for (i = 0; khz < bl_mif_kfc[i].cpu_khz; i++)
				;
			mif = bl_mif_kfc[i].mif_khz;
		}
	}
	dev_pm_qos_update_request(&bl_mif_req, mif);
}

/* bl_mutex held, CPUs on @cl */
static int bl_set_rate(unsigned int cl, unsigned int khz)
{
	int ret;

	/* raise the DRAM floor before the CPU speeds up, lower it after */
	if (khz > bl[cl].cur_khz || cl != bl_mif_cl)
		bl_mif_update(cl, khz);
	ret = dev_pm_opp_set_rate(bl[cl].dev, khz * 1000UL);
	if (ret) {
		pr_err("%s: %u kHz: %d\n", bl[cl].name, khz, ret);
		return ret;
	}
	bl_mif_update(cl, khz);
	bl[cl].cur_khz = khz;
	bl_mif_cl = cl;
	return 0;
}

static unsigned int bl_a15_lo;	/* first listed A15 OPP index */

static unsigned int bl_a15_min(void)
{
	return bl[EXYNOS5420_CLUSTER_A15].khz[bl_a15_lo];
}

static void bl_queue(unsigned int target)
{
	unsigned long delay = msecs_to_jiffies(target == EXYNOS5420_CLUSTER_KFC ?
					       down_ms : up_ms);
	unsigned long earliest = bl_last_switch + msecs_to_jiffies(min_residency_ms);

	if (time_before(jiffies + delay, earliest))
		delay = earliest - jiffies;
	/* touch boost to the A15s: now (a parallel switch takes ~2 ms) */
	if (target == EXYNOS5420_CLUSTER_A15 &&
	    time_before(jiffies, READ_ONCE(bl_a15_until)))
		delay = 0;
	/*
	 * An up-switch must not wait behind a queued (longer) down-switch; a
	 * down-switch keeps a pending one unless its own delay is shorter
	 * (e.g. down_ms was just lowered).
	 */
	if (target == EXYNOS5420_CLUSTER_A15 ||
	    (delayed_work_pending(&bl_work) &&
	     time_before(jiffies + delay, bl_work.timer.expires)))
		mod_delayed_work(system_unbound_wq, &bl_work, delay);
	else
		queue_delayed_work(system_unbound_wq, &bl_work, delay);
}

static int bl_target_index(struct cpufreq_policy *policy, unsigned int idx)
{
	unsigned int cl = bl_cluster_of(idx), here;
	int ret;

	WRITE_ONCE(bl_want, idx);

	/*
	 * Never wait for a migration here: it takes CPUs offline, which stops
	 * the governor and waits for this very call to return.  The migration
	 * work applies bl_want when it is done.
	 */
	if (!mutex_trylock(&bl_mutex))
		return 0;

	here = exynos5420_cluster_current();
	if (cl == here) {
		cancel_delayed_work(&bl_work);
		ret = bl_set_rate(here, BL_KHZ(bl_table[idx].driver_data));
	} else {
		/* park at the edge towards the wanted cluster, then switch */
		ret = bl_set_rate(here, cl == EXYNOS5420_CLUSTER_KFC ?
				  bl_a15_min() : bl[here].khz[bl[here].nr - 1]);
		if (!READ_ONCE(bl_frozen))
			bl_queue(cl);
	}
	mutex_unlock(&bl_mutex);
	return ret;
}

static void bl_work_fn(struct work_struct *work)
{
	unsigned int idx, cl, here;
	ktime_t t0;
	int ret;

	mutex_lock(&bl_mutex);
	if (READ_ONCE(bl_frozen))
		goto out;

	idx = READ_ONCE(bl_want);
	cl = bl_cluster_of(idx);
	here = exynos5420_cluster_current();
	if (cl != here) {
		t0 = ktime_get();
		ret = exynos5420_cluster_migrate(cl);
		last_switch_us = ktime_us_delta(ktime_get(), t0);
		max_switch_us = max(max_switch_us, last_switch_us);
		bl_last_switch = jiffies;
		if (ret) {
			switch_failures++;
			pr_err("migration to %s failed: %d\n", bl[cl].name, ret);
			goto out;
		}
		if (cl == EXYNOS5420_CLUSTER_KFC)
			switches_down++;
		else
			switches_up++;
		pr_debug("on %s after %u us\n", bl[cl].name, last_switch_us);
	}

	/* the latest request, if it is for the cluster we are on now */
	idx = READ_ONCE(bl_want);
	here = exynos5420_cluster_current();
	if (bl_cluster_of(idx) == here)
		bl_set_rate(here, BL_KHZ(bl_table[idx].driver_data));
	else
		bl_queue(bl_cluster_of(idx));
out:
	mutex_unlock(&bl_mutex);
}

/* Back on the A15s (suspend, unload, disable); bl_mutex not held. */
static int bl_to_a15(void)
{
	int ret = 0;

	cancel_delayed_work_sync(&bl_work);
	mutex_lock(&bl_mutex);
	if (exynos5420_cluster_current() != EXYNOS5420_CLUSTER_A15) {
		bl_set_rate(EXYNOS5420_CLUSTER_KFC,
			    bl[EXYNOS5420_CLUSTER_KFC].khz[bl[EXYNOS5420_CLUSTER_KFC].nr - 1]);
		ret = exynos5420_cluster_migrate(EXYNOS5420_CLUSTER_A15);
		bl_last_switch = jiffies;
		if (ret) {
			switch_failures++;
			pr_err("migration to A15 failed: %d\n", ret);
		} else {
			switches_up++;
		}
	}
	mutex_unlock(&bl_mutex);
	return ret;
}

static unsigned int bl_get(unsigned int cpu)
{
	unsigned int cl = exynos5420_cluster_current();
	unsigned int khz = clk_get_rate(bl[cl].clk) / 1000;

	return cl == EXYNOS5420_CLUSTER_KFC ? khz / 100 * kfc_scale_pct : khz;
}

static int bl_init(struct cpufreq_policy *policy)
{
	unsigned int cpu;

	if (policy->cpu > 3)
		return -ENODEV;
	for (cpu = 0; cpu < 4; cpu++)
		cpumask_set_cpu(cpu, policy->cpus);
	policy->freq_table = bl_table;
	policy->cpuinfo.transition_latency = 140 * NSEC_PER_USEC;
	policy->dvfs_possible_from_any_cpu = true;
	bl_policy = policy;
	return 0;
}

static void bl_exit(struct cpufreq_policy *policy)
{
	bl_policy = NULL;
}

/*
 * Energy model over the whole table: the A7 entries at their listed
 * (scaled) frequency with the A7 power, the A15 entries with the A15 power,
 * per CPU, in uW.  The cpufreq cooling device needs one EM state per table
 * entry to act as a power actor for the thermal power allocator.
 */
static int bl_em_power(struct device *dev, unsigned long *uw,
		       unsigned long *khz)
{
	unsigned int i;

	for (i = 0; bl_table[i].frequency != CPUFREQ_TABLE_END; i++) {
		unsigned int dd = bl_table[i].driver_data;
		unsigned long real = BL_KHZ(dd);
		int ret;

		if (bl_table[i].frequency < *khz)
			continue;
		ret = dev_pm_opp_calc_power(bl[dd & BL_KFC ? EXYNOS5420_CLUSTER_KFC :
					       EXYNOS5420_CLUSTER_A15].dev, uw, &real);
		if (ret)
			return ret;
		*khz = bl_table[i].frequency;
		return 0;
	}
	return -EINVAL;
}

/*
 * The EM marks OPPs that cost as much per cycle as a faster one (same
 * voltage) inefficient, in its table and the cpufreq one, at registration
 * and at every update; schedutil would then skip them.  The profiles were
 * tuned on every OPP: keep the cpufreq table as it is.
 */
static void bl_clear_inefficient(struct cpufreq_policy *policy)
{
	struct cpufreq_frequency_table *pos;

	cpufreq_for_each_entry(pos, policy->freq_table)
		pos->flags &= ~CPUFREQ_INEFFICIENT_FREQ;
	policy->efficiencies_available = false;
}

static void bl_register_em(struct cpufreq_policy *policy)
{
	struct em_data_callback cb = EM_DATA_CB(bl_em_power);

	if (em_dev_register_perf_domain(get_cpu_device(policy->cpu),
					cpufreq_table_count_valid_entries(policy),
					&cb, policy->related_cpus, true))
		return;
	bl_clear_inefficient(policy);
}

/*
 * OPP voltage changes (ASV at boot, undervolt offsets at runtime) change the
 * power of the A15 or A7 entries: recompute them all with bl_em_power().
 * The generic em_dev_update_chip_binning() can't: it would use cpu0's A15
 * OPPs at the listed frequency of the A7 entries too.
 */
static struct work_struct bl_em_work;
static struct notifier_block bl_opp_nb[2];
static bool bl_opp_nb_added[2];

static void bl_em_update_fn(struct work_struct *work)
{
	struct device *dev = bl[EXYNOS5420_CLUSTER_A15].dev;
	struct em_perf_domain *pd = em_pd_get(dev);
	struct cpufreq_policy *policy;
	struct em_perf_table *t;
	int i, ret = 0;

	if (!pd || !bl_table)
		return;
	t = em_table_alloc(pd);
	if (!t)
		return;
	rcu_read_lock();
	memcpy(t->state, em_perf_state_from_pd(pd),
	       sizeof(*t->state) * pd->nr_perf_states);
	rcu_read_unlock();
	for (i = 0; i < pd->nr_perf_states && !ret; i++) {
		unsigned long khz = t->state[i].frequency;

		ret = bl_em_power(dev, &t->state[i].power, &khz);
	}
	if (!ret)
		ret = em_dev_compute_costs(dev, t->state, pd->nr_perf_states);
	if (!ret)
		ret = em_dev_update_perf_domain(dev, t);
	em_table_free(t);
	if (ret) {
		pr_warn("energy model update failed: %d\n", ret);
		return;
	}
	policy = cpufreq_cpu_get(0);
	if (policy) {
		bl_clear_inefficient(policy);
		cpufreq_cpu_put(policy);
	}
}

static int bl_opp_notify(struct notifier_block *nb, unsigned long event,
			 void *data)
{
	if (event == OPP_EVENT_ADJUST_VOLTAGE)
		schedule_work(&bl_em_work);
	return NOTIFY_OK;
}

static void bl_opp_nb_remove(void)
{
	unsigned int i;

	for (i = 0; i < 2; i++)
		if (bl_opp_nb_added[i])
			dev_pm_opp_unregister_notifier(bl[i].dev, &bl_opp_nb[i]);
	bl_opp_nb_added[0] = bl_opp_nb_added[1] = false;
	if (bl_em_work.func)
		cancel_work_sync(&bl_em_work);
}

static struct cpufreq_driver bl_driver = {
	.name		= "exynos5420-bl",
	.flags		= CPUFREQ_NEED_INITIAL_FREQ_CHECK |
			  CPUFREQ_IS_COOLING_DEV,
	.verify		= cpufreq_generic_frequency_table_verify,
	.target_index	= bl_target_index,
	.get		= bl_get,
	.init		= bl_init,
	.exit		= bl_exit,
	.set_boost	= cpufreq_boost_set_sw,
	.register_em	= bl_register_em,
};

static int bl_enable_set(const char *val, const struct kernel_param *kp)
{
	int ret = param_set_bool(val, kp);

	if (ret || !bl_min_req_added)
		return ret;
	ret = freq_qos_update_request(&bl_min_req, enable ? 0 : bl_a15_min());
	return ret < 0 ? ret : 0;
}

/*
 * Input boost: a freq QoS floor at the listed frequency of the A7 OPP
 * boost_khz (A7 range only, so it never forces a migration), dropped
 * boost_ms after the last event.  Events arrive in atomic context; the QoS
 * update sleeps, so it runs from a work item, at most every 50 ms.
 */
static struct work_struct bl_boost_work;
static struct delayed_work bl_unboost_work, bl_a15_end_work;
static unsigned long bl_last_kick;
static bool bl_boosting, bl_new_touch;

/* listed frequency of the lowest A15 OPP >= boost_a15_khz, 0 if none */
static unsigned int bl_boost_a15_listed(void)
{
	unsigned int i;

	if (!boost_a15_khz || !bl_table || !enable)
		return 0;
	for (i = 0; bl_table[i].frequency != CPUFREQ_TABLE_END; i++)
		if (!(bl_table[i].driver_data & BL_KFC) &&
		    BL_KHZ(bl_table[i].driver_data) >= boost_a15_khz)
			return bl_table[i].frequency;
	return 0;
}

static unsigned int bl_boost_listed(void)
{
	unsigned int i;

	if (!boost_khz || !bl_table)
		return 0;
	for (i = 0; bl_table[i].frequency != CPUFREQ_TABLE_END; i++)
		if (bl_table[i].driver_data & BL_KFC &&
		    BL_KHZ(bl_table[i].driver_data) >= boost_khz)
			return bl_table[i].frequency;
	return 0;
}

/*
 * The first input event of an interaction (none for boost_ms) may raise the
 * floor onto the A15s for boost_a15_ms (Samsung's touch booster did 1.6 GHz
 * for 130 ms, then the A7 at 1.3 GHz); later events of the same interaction
 * only hold the A7 floor, so a long scroll does not pin the A15s.
 */
static void bl_boost_fn(struct work_struct *work)
{
	unsigned int a15;

	if (!bl_boost_req_added)
		return;
	if (xchg(&bl_new_touch, false) && (a15 = bl_boost_a15_listed())) {
		WRITE_ONCE(bl_a15_until, jiffies + msecs_to_jiffies(boost_a15_ms));
		freq_qos_update_request(&bl_boost_req, a15);
		mod_delayed_work(system_wq, &bl_a15_end_work,
				 msecs_to_jiffies(boost_a15_ms));
	} else if (!time_before(jiffies, READ_ONCE(bl_a15_until))) {
		freq_qos_update_request(&bl_boost_req, bl_boost_listed());
	}
	mod_delayed_work(system_wq, &bl_unboost_work,
			 msecs_to_jiffies(max(boost_ms, boost_a15_ms)));
}

static void bl_a15_end_fn(struct work_struct *work)
{
	if (bl_boost_req_added && READ_ONCE(bl_boosting))
		freq_qos_update_request(&bl_boost_req, bl_boost_listed());
}

static void bl_unboost_fn(struct work_struct *work)
{
	if (bl_boost_req_added)
		freq_qos_update_request(&bl_boost_req, 0);
	WRITE_ONCE(bl_boosting, false);
}

static void bl_kick(void)
{
	unsigned long now = jiffies;

	/* bl_last_kick 0 = never: jiffies start 5 min before 0 (INITIAL_JIFFIES) */
	if ((!boost_khz && !boost_a15_khz) || (READ_ONCE(bl_last_kick) &&
	    time_before(now, READ_ONCE(bl_last_kick) + msecs_to_jiffies(50))))
		return;
	WRITE_ONCE(bl_last_kick, now ? now : 1);
	if (!xchg(&bl_boosting, true))
		WRITE_ONCE(bl_new_touch, true);
	schedule_work(&bl_boost_work);
}

static int bl_kick_set(const char *val, const struct kernel_param *kp)
{
	bl_kick();
	return 0;
}

static void bl_input_event(struct input_handle *handle, unsigned int type,
			   unsigned int code, int value)
{
	if (type == EV_ABS || type == EV_KEY)
		bl_kick();
}

static int bl_input_connect(struct input_handler *handler,
			    struct input_dev *dev, const struct input_device_id *id)
{
	struct input_handle *handle;
	int ret;

	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle)
		return -ENOMEM;
	handle->dev = dev;
	handle->handler = handler;
	handle->name = "bl-cpufreq";
	ret = input_register_handle(handle);
	if (ret)
		goto free;
	ret = input_open_device(handle);
	if (ret)
		goto unreg;
	return 0;
unreg:
	input_unregister_handle(handle);
free:
	kfree(handle);
	return ret;
}

static void bl_input_disconnect(struct input_handle *handle)
{
	input_close_device(handle);
	input_unregister_handle(handle);
	kfree(handle);
}

/* touchscreens (multitouch) and keys/buttons */
static const struct input_device_id bl_input_ids[] = {
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT | INPUT_DEVICE_ID_MATCH_ABSBIT,
		.evbit = { BIT_MASK(EV_ABS) },
		.absbit = { [BIT_WORD(ABS_MT_POSITION_X)] = BIT_MASK(ABS_MT_POSITION_X) },
	},
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT,
		.evbit = { BIT_MASK(EV_KEY) },
	},
	{ }
};

static struct input_handler bl_input_handler = {
	.event		= bl_input_event,
	.connect	= bl_input_connect,
	.disconnect	= bl_input_disconnect,
	.name		= "exynos5420-bl-boost",
	.id_table	= bl_input_ids,
};
static bool bl_input_registered;

static int bl_pm_notify(struct notifier_block *nb, unsigned long ev, void *p)
{
	switch (ev) {
	case PM_SUSPEND_PREPARE:
		/* the suspend path switches CPU0 itself and resumes on the A15s */
		WRITE_ONCE(bl_frozen, true);
		if (bl_to_a15()) {
			/* no PM_POST_SUSPEND for the notifier that failed */
			WRITE_ONCE(bl_frozen, false);
			return NOTIFY_BAD;
		}
		break;
	case PM_POST_SUSPEND:
		WRITE_ONCE(bl_frozen, false);
		break;
	}
	return NOTIFY_OK;
}

/*
 * Before cpu_hotplug_pm_callback() (priority 0), which disables CPU hotplug
 * at PM_SUSPEND_PREPARE: the migration takes CPUs 1-3 offline.
 */
static struct notifier_block bl_pm_nb = {
	.notifier_call = bl_pm_notify,
	.priority = 1,
};

static void bl_put_cluster(struct bl_cluster *c, const struct cpumask *cpus)
{
	if (c->have_table)
		dev_pm_opp_of_cpumask_remove_table(cpus);
	if (c->opp_token > 0)
		dev_pm_opp_put_regulators(c->opp_token);
	if (!IS_ERR_OR_NULL(c->clk))
		clk_put(c->clk);
	c->have_table = false;
	c->opp_token = 0;
	c->clk = NULL;
}

static int bl_get_cluster(struct bl_cluster *c, unsigned int first_cpu,
			  const struct cpumask *cpus, unsigned int max_boost_khz)
{
	const char *reg[] = { "cpu", NULL };
	unsigned long hz = 0;
	int ret;

	c->dev = get_cpu_device(first_cpu);
	if (!c->dev)
		return -ENODEV;
	c->clk = clk_get(c->dev, NULL);
	if (IS_ERR(c->clk))
		return PTR_ERR(c->clk);
	c->opp_token = dev_pm_opp_set_regulators(c->dev, reg);
	if (c->opp_token < 0)
		return c->opp_token;
	ret = dev_pm_opp_of_cpumask_add_table(cpus);
	if (ret)
		return ret;
	c->have_table = true;

	c->nr = 0;
	c->nr_boost = 0;
	while (c->nr < BL_MAX_OPPS) {
		struct dev_pm_opp *opp = dev_pm_opp_find_freq_ceil(c->dev, &hz);
		bool turbo;

		if (IS_ERR(opp))
			break;
		turbo = dev_pm_opp_is_turbo(opp);
		dev_pm_opp_put(opp);
		/* turbo OPPs only at the top, as boost entries */
		if (!turbo && !c->nr_boost) {
			c->khz[c->nr++] = hz / 1000;
		} else if (turbo && hz / 1000 <= max_boost_khz) {
			c->khz[c->nr++] = hz / 1000;
			c->nr_boost++;
		}
		hz++;
	}
	return c->nr > c->nr_boost ? 0 : -ENODEV;
}

static struct cpumask bl_cpus[2];

static int bl_probe(struct platform_device *pdev)
{
	struct bl_cluster *a15 = &bl[EXYNOS5420_CLUSTER_A15];
	struct bl_cluster *kfc = &bl[EXYNOS5420_CLUSTER_KFC];
	struct cpufreq_policy *policy;
	unsigned int i, n = 0;
	int ret;

	if (cpufreq_get_current_driver()) {
		pr_err("another cpufreq driver (%s) is bound: unbind cpufreq-dt first\n",
		       cpufreq_get_current_driver());
		return -EBUSY;
	}
	if (exynos5420_cluster_current() != EXYNOS5420_CLUSTER_A15)
		return -EBUSY;

	for (i = 0; i < 4; i++) {
		cpumask_set_cpu(i, &bl_cpus[0]);
		cpumask_set_cpu(i + 4, &bl_cpus[1]);
	}
	ret = bl_get_cluster(a15, 0, &bl_cpus[0], boost_max_khz);
	if (!ret)
		ret = bl_get_cluster(kfc, 4, &bl_cpus[1], 0);
	if (ret) {
		dev_err_probe(&pdev->dev, ret, "OPP setup failed\n");
		goto put;
	}

	bl_table = kcalloc(a15->nr + kfc->nr + 1, sizeof(*bl_table), GFP_KERNEL);
	if (!bl_table) {
		ret = -ENOMEM;
		goto put;
	}
	if (kfc_scale_pct < 10 || kfc_scale_pct > 100) {
		ret = -EINVAL;
		goto put;
	}
	for (i = 0; i < kfc->nr; i++, n++) {
		bl_table[n].frequency = kfc->khz[i] / 100 * kfc_scale_pct;
		bl_table[n].driver_data = kfc->khz[i] | BL_KFC;
	}
	for (bl_a15_lo = 0; bl_a15_lo < a15->nr - a15->nr_boost - 1 &&
	     a15->khz[bl_a15_lo] < a15_min_khz; bl_a15_lo++)
		;
	for (i = bl_a15_lo; i < a15->nr; i++, n++) {
		if (a15->khz[i] <= bl_table[n - 1].frequency) {
			pr_err("A15 %u kHz overlaps the A7 range\n", a15->khz[i]);
			ret = -EINVAL;
			goto put;
		}
		bl_table[n].frequency = a15->khz[i];
		bl_table[n].driver_data = a15->khz[i];
		if (i >= a15->nr - a15->nr_boost)
			bl_table[n].flags = CPUFREQ_BOOST_FREQ;
	}
	bl_table[n].frequency = CPUFREQ_TABLE_END;

	INIT_DELAYED_WORK(&bl_work, bl_work_fn);
	INIT_WORK(&bl_em_work, bl_em_update_fn);
	for (i = 0; i < 2; i++) {
		bl_opp_nb[i].notifier_call = bl_opp_notify;
		bl_opp_nb_added[i] = !dev_pm_opp_register_notifier(bl[i].dev, &bl_opp_nb[i]);
	}
	bl_last_switch = jiffies;
	ret = register_pm_notifier(&bl_pm_nb);
	if (ret)
		goto put;
	ret = cpufreq_register_driver(&bl_driver);
	if (ret) {
		unregister_pm_notifier(&bl_pm_nb);
		goto put;
	}

	policy = cpufreq_cpu_get(0);
	if (policy) {
		ret = freq_qos_add_request(&policy->constraints, &bl_min_req,
					   FREQ_QOS_MIN, enable ? 0 : bl_a15_min());
		bl_min_req_added = ret >= 0;
		ret = freq_qos_add_request(&policy->constraints, &bl_boost_req,
					   FREQ_QOS_MIN, 0);
		bl_boost_req_added = ret >= 0;
		cpufreq_cpu_put(policy);
	}
	{
		struct device_node *np = of_find_compatible_node(NULL, NULL,
							 "samsung,exynos5422-dmc");
		struct platform_device *mif = np ? of_find_device_by_node(np) : NULL;

		of_node_put(np);
		if (mif && dev_pm_qos_add_request(&mif->dev, &bl_mif_req,
						  DEV_PM_QOS_MIN_FREQUENCY, 0) >= 0)
			bl_mif_dev = &mif->dev;
		else if (mif)
			put_device(&mif->dev);
	}
	INIT_WORK(&bl_boost_work, bl_boost_fn);
	INIT_DELAYED_WORK(&bl_unboost_work, bl_unboost_fn);
	INIT_DELAYED_WORK(&bl_a15_end_work, bl_a15_end_fn);
	bl_input_registered = !input_register_handler(&bl_input_handler);
	pr_info("A7 %u-%u MHz (as %u-%u), A15 %u-%u MHz (boost %u), %s\n",
		kfc->khz[0] / 1000, kfc->khz[kfc->nr - 1] / 1000,
		kfc->khz[0] / 1000 * kfc_scale_pct / 100,
		kfc->khz[kfc->nr - 1] / 1000 * kfc_scale_pct / 100,
		bl_a15_min() / 1000, a15->khz[a15->nr - a15->nr_boost - 1] / 1000,
		a15->nr_boost ? a15->khz[a15->nr - 1] / 1000 : 0,
		enable ? "A7 enabled" : "A15 only (enable=1 for the A7s)");
	pr_info("migrate up %u ms / down %u ms / min %u ms, input boost %u MHz for %u ms\n",
		up_ms, down_ms, min_residency_ms, boost_khz / 1000, boost_ms);
	return 0;

put:
	bl_opp_nb_remove();
	kfree(bl_table);
	bl_table = NULL;
	bl_put_cluster(kfc, &bl_cpus[1]);
	bl_put_cluster(a15, &bl_cpus[0]);
	return ret;
}
static void bl_remove(struct platform_device *pdev)
{
	if (bl_input_registered)
		input_unregister_handler(&bl_input_handler);
	bl_input_registered = false;
	cancel_work_sync(&bl_boost_work);
	cancel_delayed_work_sync(&bl_unboost_work);
	cancel_delayed_work_sync(&bl_a15_end_work);
	WRITE_ONCE(bl_frozen, true);
	bl_to_a15();
	if (bl_boost_req_added)
		freq_qos_remove_request(&bl_boost_req);
	bl_boost_req_added = false;
	if (bl_min_req_added)
		freq_qos_remove_request(&bl_min_req);
	bl_min_req_added = false;
	if (bl_mif_dev) {
		dev_pm_qos_remove_request(&bl_mif_req);
		put_device(bl_mif_dev);
		bl_mif_dev = NULL;
	}
	cpufreq_unregister_driver(&bl_driver);
	unregister_pm_notifier(&bl_pm_nb);
	bl_opp_nb_remove();
	kfree(bl_table);
	bl_put_cluster(&bl[EXYNOS5420_CLUSTER_KFC], &bl_cpus[1]);
	bl_put_cluster(&bl[EXYNOS5420_CLUSTER_A15], &bl_cpus[0]);
	bl_table = NULL;
}

static struct platform_driver bl_platform_driver = {
	.probe	= bl_probe,
	.remove	= bl_remove,
	.driver	= { .name = "exynos5420-bl-cpufreq" },
};
static struct platform_device *bl_pdev;

static int __init bl_cpufreq_init(void)
{
	int ret;

	if (!exynos5420_bl_cpufreq_wanted())
		return -ENODEV;
	ret = platform_driver_register(&bl_platform_driver);
	if (ret)
		return ret;
	bl_pdev = platform_device_register_simple("exynos5420-bl-cpufreq", -1, NULL, 0);
	if (IS_ERR(bl_pdev)) {
		platform_driver_unregister(&bl_platform_driver);
		return PTR_ERR(bl_pdev);
	}
	return 0;
}
module_init(bl_cpufreq_init);

static void __exit bl_cpufreq_exit(void)
{
	platform_device_unregister(bl_pdev);
	platform_driver_unregister(&bl_platform_driver);
}
module_exit(bl_cpufreq_exit);

MODULE_DESCRIPTION("Exynos5420 A15/A7 cluster-migrating cpufreq (no CCI)");
MODULE_LICENSE("GPL");
