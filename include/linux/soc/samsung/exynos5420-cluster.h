/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Exynos5420 A15 <-> A7 (KFC) cluster migration without CCI: all online CPUs
 * run on one cluster at a time (arch/arm/mach-exynos/cluster-switch.c).
 */
#ifndef __LINUX_SOC_SAMSUNG_EXYNOS5420_CLUSTER_H
#define __LINUX_SOC_SAMSUNG_EXYNOS5420_CLUSTER_H

#include <linux/errno.h>
#include <linux/of.h>

#define EXYNOS5420_CLUSTER_A15	0
#define EXYNOS5420_CLUSTER_KFC	1

#if defined(CONFIG_ARM) && IS_ENABLED(CONFIG_ARCH_EXYNOS) && IS_ENABLED(CONFIG_PM_SLEEP)
unsigned int exynos5420_cluster_current(void);
int exynos5420_cluster_migrate(unsigned int target);
#else
static inline unsigned int exynos5420_cluster_current(void) { return 0; }
static inline int exynos5420_cluster_migrate(unsigned int target) { return -ENODEV; }
#endif

/*
 * Exynos5420 board whose CCI is disabled (stock Samsung firmware, e.g. the
 * Galaxy Tab S): CPUs can only run on one cluster at a time, so cpufreq has to
 * be the cluster-migrating exynos5420-bl-cpufreq, not cpufreq-dt.
 */
static inline bool exynos5420_bl_cpufreq_wanted(void)
{
	struct device_node *cci;
	bool no_cci;

	if (!of_machine_is_compatible("samsung,exynos5420"))
		return false;
	cci = of_find_compatible_node(NULL, NULL, "arm,cci-400");
	no_cci = cci && !of_device_is_available(cci);
	of_node_put(cci);
	return no_cci;
}

#endif
