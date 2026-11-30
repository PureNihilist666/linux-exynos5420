// SPDX-License-Identifier: GPL-2.0
/*
 * Exynos5420 Adaptive Supply Voltage (ASV) for the G3D (Mali) domain.
 *
 * The chip's ASV group comes from the CHIPID fuses: a fused speed group
 * if the chip has one, otherwise the IDS (leakage) and HPM (speed) values
 * matched against reference tables. Each group has its own G3D voltage per
 * frequency (tables from the vendor kernel, asv-exynos5420.h, "evt1"); the
 * fuses also carry 0/25/50/75 mV lock offsets above and below 1 V.
 *
 * The GPU's OPP table only exists once its driver has bound, so the
 * voltages are applied from a platform bus notifier, and again on every
 * rebind. Voltages are never raised above the DT values, and OPPs the
 * table doesn't list use the next higher frequency row.
 *
 * debugfs (exynos5420-asv/): group, g3d (per-OPP DT -> applied voltage),
 * g3d_offset_uv (signed extra offset for testing, +-100 mV, re-applied
 * at once).
 */

#include <linux/array_size.h>
#include <linux/debugfs.h>
#include <linux/device.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_opp.h>
#include <linux/regmap.h>
#include <linux/seq_file.h>
#include <linux/slab.h>

#include "exynos5420-asv.h"

#define CHIPID_ID3		0x04
#define CHIPID_ID4		0x1c

#define ID3_IDS(v)		(((v) >> 24) & 0xff)
#define ID3_USESG(v)		(((v) >> 3) & 0x1)
#define ID3_SG_A(v)		(((v) >> 17) & 0xf)
#define ID3_SG_B(v)		(((v) >> 21) & 0x3)
#define ID3_SG_BSIGN(v)		(((v) >> 23) & 0x1)
#define ID4_HPM(v)		((v) & 0x7f)
#define ID4_G3DLOCK_UP(v)	(((v) >> 24) & 0x3)
#define ID4_G3DLOCK_DN(v)	(((v) >> 26) & 0x3)

#define ASV_GRP_NR		15
#define ASV_LOCK_STEP_UV	25000
#define ASV_LOCK_BASE_UV	1000000
#define ASV_TEST_OFFSET_MAX	100000
#define ASV_G3D_MIN_UV		700000
#define MHZ			1000000UL

/* IDS / HPM limits per group (group 0 = slowest chip, highest voltage) */
static const unsigned int asv_ids_limit[ASV_GRP_NR] = {
	0, 11, 15, 20, 24, 29, 36, 43, 52, 63, 76, 91, 100, 110, 999 };
static const unsigned int asv_hpm_limit[ASV_GRP_NR] = {
	0, 65, 69, 72, 74, 76, 78, 80, 82, 84, 87, 89, 91, 92, 999 };
/* only groups 1..12 are selected from IDS/HPM */
#define ASV_GRP_FIRST_MEASURED	1
#define ASV_GRP_LAST_MEASURED	12

/* G3D: MHz, then uV for groups 0..14 */
static const unsigned int g3d_asv_table[][ASV_GRP_NR + 1] = {
	{ 667, 1075000, 1075000, 1075000, 1037500, 1037500, 1025000, 1012500, 1000000,  987500,  975000,  962500,  950000,  937500,  925000,  925000 },
	{ 600, 1050000, 1062500, 1050000, 1012500, 1012500, 1000000,  987500,  975000,  962500,  950000,  937500,  925000,  912500,  900000,  900000 },
	{ 533, 1025000, 1012500, 1000000,  987500,  987500,  975000,  962500,  950000,  937500,  925000,  912500,  900000,  887500,  875000,  875000 },
	{ 480,  987500,  975000,  962500,  950000,  950000,  937500,  925000,  912500,  900000,  887500,  875000,  862500,  850000,  837500,  837500 },
	{ 420,  950000,  937500,  925000,  912500,  912500,  900000,  887500,  875000,  862500,  850000,  837500,  825000,  812500,  800000,  800000 },
	{ 350,  900000,  887500,  875000,  862500,  862500,  850000,  837500,  825000,  812500,  800000,  787500,  775000,  762500,  750000,  750000 },
	{ 266,  850000,  837500,  825000,  812500,  812500,  800000,  787500,  775000,  762500,  750000,  750000,  750000,  750000,  750000,  750000 },
	{ 177,  812500,  800000,  787500,  775000,  775000,  762500,  750000,  750000,  750000,  750000,  750000,  750000,  750000,  750000,  750000 },
	{ 100,  812500,  800000,  787500,  775000,  775000,  762500,  750000,  750000,  750000,  750000,  750000,  750000,  750000,  750000,  750000 },
};

#define G3D_MAX_OPPS	16

struct exynos5420_asv {
	struct device *dev;
	unsigned int group;
	bool speed_group;
	unsigned int ids, hpm;
	unsigned int lock_up, lock_dn;	/* 25 mV steps */
	struct notifier_block nb;
	struct mutex lock;		/* gpu, opps, offset */
	struct device *gpu;
	unsigned int nr_opps;
	unsigned long freq[G3D_MAX_OPPS];
	unsigned long dt_uv[G3D_MAX_OPPS];
	unsigned long uv[G3D_MAX_OPPS];
	int offset_uv;
};

static unsigned int exynos5420_asv_group(struct exynos5420_asv *asv, u32 id3,
					 u32 id4)
{
	unsigned int i;
	int sg;

	if (ID3_USESG(id3)) {
		sg = ID3_SG_A(id3);
		sg += ID3_SG_BSIGN(id3) ? ID3_SG_B(id3) : -(int)ID3_SG_B(id3);
		asv->speed_group = true;
		return clamp(sg, 0, ASV_GRP_NR - 1);
	}

	asv->ids = ID3_IDS(id3);
	asv->hpm = ID4_HPM(id4);
	for (i = ASV_GRP_FIRST_MEASURED; i <= ASV_GRP_LAST_MEASURED; i++)
		if (asv->ids <= asv_ids_limit[i] || asv->hpm <= asv_hpm_limit[i])
			return i;
	return 0;
}

/* table voltage for freq: the row with the lowest frequency >= freq */
static unsigned long exynos5420_g3d_table_uv(struct exynos5420_asv *asv,
					     unsigned long freq)
{
	unsigned long uv = 0, best = ULONG_MAX;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(g3d_asv_table); i++) {
		unsigned long f = g3d_asv_table[i][0] * MHZ;

		if (f >= freq && f < best) {
			best = f;
			uv = g3d_asv_table[i][asv->group + 1];
		}
	}
	if (!uv)
		return 0;

	/* only speed-grouped chips carry lock offsets */
	if (asv->speed_group)
		uv += (uv > ASV_LOCK_BASE_UV ? asv->lock_up : asv->lock_dn) *
		      ASV_LOCK_STEP_UV;
	return uv;
}

/* call with asv->lock held and asv->gpu bound */
static void exynos5420_asv_apply(struct exynos5420_asv *asv)
{
	unsigned int i;

	for (i = 0; i < asv->nr_opps; i++) {
		long uv = exynos5420_g3d_table_uv(asv, asv->freq[i]);
		int ret;

		if (!uv || uv > (long)asv->dt_uv[i])
			uv = asv->dt_uv[i];
		uv += asv->offset_uv;
		if (uv > (long)asv->dt_uv[i])
			uv = asv->dt_uv[i];
		if (uv < ASV_G3D_MIN_UV)
			uv = ASV_G3D_MIN_UV;

		ret = dev_pm_opp_adjust_voltage(asv->gpu, asv->freq[i], uv, uv, uv);
		if (ret) {
			dev_warn(asv->dev, "g3d %lu MHz: adjust to %ld uV failed: %d\n",
				 asv->freq[i] / MHZ, uv, ret);
			continue;
		}
		asv->uv[i] = uv;
	}
}

/* record the GPU's DT voltages, then apply the table (asv->lock held) */
static void exynos5420_asv_gpu_bound(struct exynos5420_asv *asv,
				     struct device *gpu)
{
	unsigned long freq = 0;
	unsigned int n = 0, i;

	while (n < G3D_MAX_OPPS) {
		struct dev_pm_opp *opp = dev_pm_opp_find_freq_ceil(gpu, &freq);

		if (IS_ERR(opp))
			break;
		asv->freq[n] = freq;
		asv->dt_uv[n] = dev_pm_opp_get_voltage(opp);
		asv->uv[n] = asv->dt_uv[n];
		dev_pm_opp_put(opp);
		n++;
		freq++;
	}
	if (!n)
		return;

	asv->gpu = get_device(gpu);
	asv->nr_opps = n;
	exynos5420_asv_apply(asv);
	for (i = 0; i < n; i++)
		dev_info(asv->dev, "g3d %lu MHz: %lu -> %lu uV\n",
			 asv->freq[i] / MHZ, asv->dt_uv[i], asv->uv[i]);
}

static int exynos5420_asv_bus_notify(struct notifier_block *nb,
				     unsigned long action, void *data)
{
	struct exynos5420_asv *asv = container_of(nb, struct exynos5420_asv, nb);
	struct device *dev = data;

	if (!of_device_is_compatible(dev->of_node, "samsung,exynos5420-mali"))
		return NOTIFY_DONE;

	mutex_lock(&asv->lock);
	switch (action) {
	case BUS_NOTIFY_BOUND_DRIVER:
		if (!asv->gpu)
			exynos5420_asv_gpu_bound(asv, dev);
		break;
	case BUS_NOTIFY_UNBIND_DRIVER:
		if (asv->gpu == dev) {
			put_device(asv->gpu);
			asv->gpu = NULL;
			asv->nr_opps = 0;
		}
		break;
	}
	mutex_unlock(&asv->lock);
	return NOTIFY_DONE;
}

static int exynos5420_asv_g3d_show(struct seq_file *s, void *unused)
{
	struct exynos5420_asv *asv = s->private;
	unsigned int i;

	mutex_lock(&asv->lock);
	seq_printf(s, "group %u (%s), lock up %u dn %u, offset %d uV%s\n",
		   asv->group, asv->speed_group ? "fused speed group" : "IDS/HPM",
		   asv->lock_up, asv->lock_dn, asv->offset_uv,
		   asv->gpu ? "" : ", GPU not bound");
	for (i = 0; i < asv->nr_opps; i++)
		seq_printf(s, "%4lu MHz  dt %7lu  applied %7lu uV\n",
			   asv->freq[i] / MHZ, asv->dt_uv[i], asv->uv[i]);
	mutex_unlock(&asv->lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(exynos5420_asv_g3d);

static int exynos5420_asv_offset_get(void *data, u64 *val)
{
	struct exynos5420_asv *asv = data;

	*val = (s64)asv->offset_uv;
	return 0;
}

static int exynos5420_asv_offset_set(void *data, u64 val)
{
	struct exynos5420_asv *asv = data;
	s64 off = (s64)val;

	if (off < -ASV_TEST_OFFSET_MAX || off > ASV_TEST_OFFSET_MAX)
		return -EINVAL;

	mutex_lock(&asv->lock);
	asv->offset_uv = off;
	if (asv->gpu)
		exynos5420_asv_apply(asv);
	mutex_unlock(&asv->lock);
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(exynos5420_asv_offset_fops, exynos5420_asv_offset_get,
			 exynos5420_asv_offset_set, "%lld\n");

static int exynos5420_asv_find_bound(struct device *dev, const void *data)
{
	return dev->driver &&
	       of_device_is_compatible(dev->of_node, "samsung,exynos5420-mali");
}

int exynos5420_asv_init(struct device *dev, struct regmap *regmap)
{
	struct exynos5420_asv *asv;
	struct dentry *dir;
	struct device *gpu;
	u32 id3, id4;
	int ret;

	ret = regmap_read(regmap, CHIPID_ID3, &id3);
	if (!ret)
		ret = regmap_read(regmap, CHIPID_ID4, &id4);
	if (ret)
		return ret;

	asv = devm_kzalloc(dev, sizeof(*asv), GFP_KERNEL);
	if (!asv)
		return -ENOMEM;
	asv->dev = dev;
	mutex_init(&asv->lock);
	asv->group = exynos5420_asv_group(asv, id3, id4);
	asv->lock_up = ID4_G3DLOCK_UP(id4);
	asv->lock_dn = ID4_G3DLOCK_DN(id4);

	if (asv->speed_group)
		dev_info(dev, "ASV group %u (fused speed group), g3d lock %u/%u\n",
			 asv->group, asv->lock_up, asv->lock_dn);
	else
		dev_info(dev, "ASV group %u (IDS %u, HPM %u)\n",
			 asv->group, asv->ids, asv->hpm);

	asv->nb.notifier_call = exynos5420_asv_bus_notify;
	ret = bus_register_notifier(&platform_bus_type, &asv->nb);
	if (ret)
		return ret;

	/* the GPU driver may already be bound */
	gpu = bus_find_device(&platform_bus_type, NULL, NULL,
			      exynos5420_asv_find_bound);
	if (gpu) {
		mutex_lock(&asv->lock);
		if (!asv->gpu)
			exynos5420_asv_gpu_bound(asv, gpu);
		mutex_unlock(&asv->lock);
		put_device(gpu);
	}

	dir = debugfs_create_dir("exynos5420-asv", NULL);
	debugfs_create_u32("group", 0444, dir, &asv->group);
	debugfs_create_file("g3d", 0444, dir, asv, &exynos5420_asv_g3d_fops);
	debugfs_create_file_unsafe("g3d_offset_uv", 0644, dir, asv,
				   &exynos5420_asv_offset_fops);
	return 0;
}
