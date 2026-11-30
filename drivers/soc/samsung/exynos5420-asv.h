/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __LINUX_SOC_EXYNOS5420_ASV_H
#define __LINUX_SOC_EXYNOS5420_ASV_H

#include <linux/errno.h>

struct device;
struct regmap;

#ifdef CONFIG_EXYNOS_ASV_ARM
int exynos5420_asv_init(struct device *dev, struct regmap *regmap);
#else
static inline int exynos5420_asv_init(struct device *dev, struct regmap *regmap)
{
	return -ENOTSUPP;
}
#endif

#endif /* __LINUX_SOC_EXYNOS5420_ASV_H */
