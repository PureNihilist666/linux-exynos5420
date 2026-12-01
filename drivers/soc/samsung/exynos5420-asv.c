// SPDX-License-Identifier: GPL-2.0
/*
 * Exynos5420 Adaptive Supply Voltage (ASV) for the CPU clusters (A15
 * "arm", A7 "kfc") and the G3D (Mali) domain.
 *
 * The chip's ASV group comes from the CHIPID fuses: a fused speed group
 * if the chip has one, otherwise the IDS (leakage) and HPM (speed) values
 * matched against reference tables. Each group has its own voltage per
 * frequency and domain (tables from the vendor kernel, asv-exynos5420.h,
 * "evt1"); the fuses also carry per-domain 0/25/50/75 mV lock offsets
 * above and below 1 V.
 *
 * The CPU OPP tables are created by cpufreq-dt, so probing defers until
 * they exist. The GPU's OPP table only exists once its driver has bound,
 * so G3D voltages are applied from a platform bus notifier, and again on
 * every rebind. Voltages are never raised above the DT values, and OPPs
 * the table doesn't list use the next higher frequency row.
 *
 * Before any voltage is lowered, the SRAM EMA (extra margin adjustment)
 * fields in SYSREG are set to the values the vendor kernel uses.
 *
 * debugfs (exynos5420-asv/): group; per domain (arm, kfc, g3d) a table of
 * DT -> applied voltages and <domain>_offset_uv, a signed extra offset
 * for testing (+-200 mV, re-applied at once).
 */

#include <linux/array_size.h>
#include <linux/cpu.h>
#include <linux/debugfs.h>
#include <linux/device.h>
#include <linux/energy_model.h>
#include <linux/mfd/syscon.h>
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
/* lock offsets: 2 bits up (> 1 V), then 2 bits down, per domain */
#define ID4_LOCK_UP(v, s)	(((v) >> (s)) & 0x3)
#define ID4_LOCK_DN(v, s)	(((v) >> ((s) + 2)) & 0x3)
#define ID4_ARM_LOCK		8
#define ID4_KFC_LOCK		12
#define ID4_G3D_LOCK		24

/* SYSREG SRAM EMA, as set by the vendor kernel (asv-exynos5420.c) */
#define SYSREG_EMA0		0x400
#define SYSREG_EMA0_MASK	(0x7 << 21)
#define SYSREG_EMA0_VAL		(0x5 << 21)
#define SYSREG_EMA1		0x404
#define SYSREG_EMA1_MASK	(0xfff << 9)
#define SYSREG_EMA1_VAL		((0x5 << 18) | (0x5 << 15) | (0x5 << 12) | (0x5 << 9))

#define ASV_GRP_NR		15
#define ASV_LOCK_STEP_UV	25000
#define ASV_LOCK_BASE_UV	1000000
#define ASV_TEST_OFFSET_MAX	200000
#define MHZ			1000000UL

/* IDS / HPM limits per group (group 0 = slowest chip, highest voltage) */
static const unsigned int asv_ids_limit[ASV_GRP_NR] = {
	0, 11, 15, 20, 24, 29, 36, 43, 52, 63, 76, 91, 100, 110, 999 };
static const unsigned int asv_hpm_limit[ASV_GRP_NR] = {
	0, 65, 69, 72, 74, 76, 78, 80, 82, 84, 87, 89, 91, 92, 999 };
/* only groups 1..12 are selected from IDS/HPM */
#define ASV_GRP_FIRST_MEASURED	1
#define ASV_GRP_LAST_MEASURED	12

/* Tables: MHz, then uV for groups 0..14 */
static const unsigned int arm_asv_table[][ASV_GRP_NR + 1] = {
	{ 2100, 1362500, 1362500, 1362500, 1337500, 1325000, 1312500, 1300000, 1287500, 1275000, 1262500, 1250000, 1237500, 1225000, 1212500, 1212500 },
	{ 2000, 1350000, 1337500, 1312500, 1287500, 1275000, 1262500, 1250000, 1237500, 1225000, 1212500, 1200000, 1187500, 1175000, 1162500, 1162500 },
	{ 1900, 1300000, 1287500, 1262500, 1237500, 1225000, 1212500, 1200000, 1187500, 1175000, 1162500, 1150000, 1137500, 1125000, 1112500, 1112500 },
	{ 1800, 1225000, 1212500, 1200000, 1187500, 1175000, 1162500, 1150000, 1137500, 1125000, 1112500, 1100000, 1087500, 1075000, 1062500, 1062500 },
	{ 1700, 1187500, 1175000, 1162500, 1150000, 1137500, 1125000, 1112500, 1100000, 1087500, 1075000, 1062500, 1050000, 1037500, 1025000, 1025000 },
	{ 1600, 1150000, 1137500, 1125000, 1112500, 1100000, 1087500, 1075000, 1062500, 1050000, 1037500, 1025000, 1012500, 1000000,  987500,  987500 },
	{ 1500, 1112500, 1100000, 1087500, 1075000, 1062500, 1050000, 1037500, 1025000, 1012500, 1000000,  987500,  975000,  962500,  950000,  950000 },
	{ 1400, 1087500, 1075000, 1062500, 1050000, 1037500, 1025000, 1012500, 1000000,  987500,  975000,  962500,  950000,  937500,  925000,  925000 },
	{ 1300, 1062500, 1050000, 1037500, 1025000, 1012500, 1000000,  987500,  975000,  962500,  950000,  937500,  925000,  912500,  900000,  900000 },
	{ 1200, 1037500, 1025000, 1012500, 1000000,  987500,  975000,  962500,  950000,  937500,  925000,  912500,  900000,  900000,  900000,  900000 },
	{ 1100, 1012500, 1000000,  987500,  975000,  962500,  950000,  937500,  925000,  912500,  900000,  900000,  900000,  900000,  900000,  900000 },
	{ 1000,  987500,  975000,  962500,  950000,  937500,  925000,  912500,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000 },
	{  900,  962500,  950000,  937500,  925000,  912500,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000 },
	{  800,  937500,  925000,  912500,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000 },
	{  700,  912500,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000 },
	{  600,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000 },
	{  200,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000 },
};

static const unsigned int kfc_asv_table[][ASV_GRP_NR + 1] = {
	{ 1300, 1250000, 1237500, 1225000, 1212500, 1212500, 1200000, 1187500, 1175000, 1162500, 1150000, 1137500, 1125000, 1112500, 1100000, 1100000 },
	{ 1200, 1187500, 1175000, 1162500, 1150000, 1150000, 1137500, 1125000, 1112500, 1100000, 1087500, 1075000, 1062500, 1050000, 1050000, 1050000 },
	{ 1100, 1137500, 1125000, 1112500, 1100000, 1100000, 1087500, 1075000, 1062500, 1050000, 1037500, 1025000, 1012500, 1000000, 1000000, 1000000 },
	{ 1000, 1087500, 1075000, 1062500, 1050000, 1050000, 1037500, 1025000, 1012500, 1000000,  987500,  975000,  962500,  950000,  950000,  950000 },
	{  900, 1050000, 1037500, 1025000, 1012500, 1012500, 1000000,  987500,  975000,  962500,  950000,  937500,  925000,  912500,  912500,  912500 },
	{  800, 1012500, 1000000,  987500,  975000,  975000,  962500,  950000,  937500,  925000,  912500,  900000,  900000,  900000,  900000,  900000 },
	{  700,  975000,  962500,  950000,  937500,  937500,  925000,  912500,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000 },
	{  600,  937500,  925000,  912500,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000 },
	{  200,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000 },
};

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

#define ASV_MAX_OPPS	24

enum { ASV_ARM, ASV_KFC, ASV_G3D, ASV_NR_DOMAINS };

struct exynos5420_asv;

struct exynos5420_asv_domain {
	struct exynos5420_asv *asv;
	const char *name;
	const unsigned int (*table)[ASV_GRP_NR + 1];
	unsigned int rows;
	const char *compat;		/* CPU or GPU node compatible */
	unsigned int lock_shift;
	unsigned long min_uv;		/* floor for test offsets */
	bool cpu;
	unsigned int lock_up, lock_dn;	/* 25 mV steps */
	struct device *dev;		/* OPP table owner; NULL = not bound */
	unsigned int nr_opps;
	unsigned long freq[ASV_MAX_OPPS];
	unsigned long dt_uv[ASV_MAX_OPPS];
	unsigned long uv[ASV_MAX_OPPS];
	int offset_uv;
};

struct exynos5420_asv {
	struct device *dev;
	unsigned int group;
	bool speed_group;
	unsigned int ids, hpm;
	struct notifier_block nb;
	struct mutex lock;		/* domain state */
	struct exynos5420_asv_domain dom[ASV_NR_DOMAINS];
};

static const struct exynos5420_asv_domain exynos5420_asv_domains[ASV_NR_DOMAINS] = {
	[ASV_ARM] = {
		.name = "arm", .table = arm_asv_table,
		.rows = ARRAY_SIZE(arm_asv_table), .compat = "arm,cortex-a15",
		.lock_shift = ID4_ARM_LOCK, .min_uv = 850000, .cpu = true,
	},
	[ASV_KFC] = {
		.name = "kfc", .table = kfc_asv_table,
		.rows = ARRAY_SIZE(kfc_asv_table), .compat = "arm,cortex-a7",
		.lock_shift = ID4_KFC_LOCK, .min_uv = 850000, .cpu = true,
	},
	[ASV_G3D] = {
		.name = "g3d", .table = g3d_asv_table,
		.rows = ARRAY_SIZE(g3d_asv_table), .compat = "samsung,exynos5420-mali",
		.lock_shift = ID4_G3D_LOCK, .min_uv = 700000,
	},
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
static unsigned long exynos5420_asv_table_uv(struct exynos5420_asv_domain *d,
					     unsigned long freq)
{
	unsigned long uv = 0, best = ULONG_MAX;
	unsigned int i;

	for (i = 0; i < d->rows; i++) {
		unsigned long f = d->table[i][0] * MHZ;

		if (f >= freq && f < best) {
			best = f;
			uv = d->table[i][d->asv->group + 1];
		}
	}
	if (!uv)
		return 0;

	/* only speed-grouped chips carry lock offsets */
	if (d->asv->speed_group)
		uv += (uv > ASV_LOCK_BASE_UV ? d->lock_up : d->lock_dn) *
		      ASV_LOCK_STEP_UV;
	return uv;
}

/* call with asv->lock held and d->dev bound */
static void exynos5420_asv_apply(struct exynos5420_asv_domain *d)
{
	unsigned int i;

	for (i = 0; i < d->nr_opps; i++) {
		long uv = exynos5420_asv_table_uv(d, d->freq[i]);
		int ret;

		if (!uv || uv > (long)d->dt_uv[i])
			uv = d->dt_uv[i];
		uv += d->offset_uv;
		if (uv > (long)d->dt_uv[i])
			uv = d->dt_uv[i];
		if (uv < (long)d->min_uv)
			uv = d->min_uv;

		ret = dev_pm_opp_adjust_voltage(d->dev, d->freq[i], uv, uv, uv);
		if (ret) {
			dev_warn(d->asv->dev, "%s %lu MHz: adjust to %ld uV failed: %d\n",
				 d->name, d->freq[i] / MHZ, uv, ret);
			continue;
		}
		d->uv[i] = uv;
	}

	/* the energy model (CPU: cpufreq-dt, GPU: devfreq cooling) was built
	 * from the old voltages; -EINVAL just means there is none */
	em_dev_update_chip_binning(d->dev);
}

/* record the DT voltages of dev's OPPs, then apply the table (lock held) */
static void exynos5420_asv_bind(struct exynos5420_asv_domain *d,
				struct device *dev)
{
	unsigned long freq = 0;
	unsigned int n = 0, i;

	while (n < ASV_MAX_OPPS) {
		struct dev_pm_opp *opp = dev_pm_opp_find_freq_ceil(dev, &freq);

		if (IS_ERR(opp))
			break;
		d->freq[n] = freq;
		d->dt_uv[n] = dev_pm_opp_get_voltage(opp);
		d->uv[n] = d->dt_uv[n];
		dev_pm_opp_put(opp);
		n++;
		freq++;
	}
	if (!n)
		return;

	d->dev = get_device(dev);
	d->nr_opps = n;
	exynos5420_asv_apply(d);
	for (i = 0; i < n; i++)
		dev_info(d->asv->dev, "%s %lu MHz: %lu -> %lu uV\n", d->name,
			 d->freq[i] / MHZ, d->dt_uv[i], d->uv[i]);
}

/* first CPU of the cluster whose OPP table cpufreq-dt has created */
static struct device *exynos5420_asv_cpu_dev(const char *compat)
{
	struct device *cpu;
	int id;

	for_each_possible_cpu(id) {
		cpu = get_cpu_device(id);
		if (cpu && of_device_is_compatible(cpu->of_node, compat) &&
		    dev_pm_opp_get_opp_count(cpu) > 0)
			return cpu;
	}
	return NULL;
}

static int exynos5420_asv_bus_notify(struct notifier_block *nb,
				     unsigned long action, void *data)
{
	struct exynos5420_asv *asv = container_of(nb, struct exynos5420_asv, nb);
	struct exynos5420_asv_domain *d = &asv->dom[ASV_G3D];
	struct device *dev = data;

	if (!of_device_is_compatible(dev->of_node, d->compat))
		return NOTIFY_DONE;

	mutex_lock(&asv->lock);
	switch (action) {
	case BUS_NOTIFY_BOUND_DRIVER:
		if (!d->dev)
			exynos5420_asv_bind(d, dev);
		break;
	case BUS_NOTIFY_UNBIND_DRIVER:
		if (d->dev == dev) {
			put_device(d->dev);
			d->dev = NULL;
			d->nr_opps = 0;
		}
		break;
	}
	mutex_unlock(&asv->lock);
	return NOTIFY_DONE;
}

static int exynos5420_asv_dom_show(struct seq_file *s, void *unused)
{
	struct exynos5420_asv_domain *d = s->private;
	struct exynos5420_asv *asv = d->asv;
	unsigned int i;

	mutex_lock(&asv->lock);
	seq_printf(s, "%s: group %u (%s), lock up %u dn %u, offset %d uV%s\n",
		   d->name, asv->group,
		   asv->speed_group ? "fused speed group" : "IDS/HPM",
		   d->lock_up, d->lock_dn, d->offset_uv,
		   d->dev ? "" : ", not bound");
	for (i = 0; i < d->nr_opps; i++)
		seq_printf(s, "%4lu MHz  dt %7lu  applied %7lu uV\n",
			   d->freq[i] / MHZ, d->dt_uv[i], d->uv[i]);
	mutex_unlock(&asv->lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(exynos5420_asv_dom);

static int exynos5420_asv_offset_get(void *data, u64 *val)
{
	struct exynos5420_asv_domain *d = data;

	*val = (s64)d->offset_uv;
	return 0;
}

static int exynos5420_asv_offset_set(void *data, u64 val)
{
	struct exynos5420_asv_domain *d = data;
	s64 off = (s64)val;

	if (off < -ASV_TEST_OFFSET_MAX || off > ASV_TEST_OFFSET_MAX)
		return -EINVAL;

	mutex_lock(&d->asv->lock);
	d->offset_uv = off;
	if (d->dev)
		exynos5420_asv_apply(d);
	mutex_unlock(&d->asv->lock);
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE_SIGNED(exynos5420_asv_offset_fops, exynos5420_asv_offset_get,
				 exynos5420_asv_offset_set, "%lld\n");

static int exynos5420_asv_find_gpu(struct device *dev, const void *data)
{
	return dev->driver && of_device_is_compatible(dev->of_node, data);
}

/* SRAM read/write margins the vendor kernel sets before lowering voltages */
static void exynos5420_asv_set_ema(struct device *dev)
{
	struct regmap *sysreg;
	u32 ema0 = 0, ema1 = 0;

	sysreg = syscon_regmap_lookup_by_compatible("samsung,exynos5-sysreg");
	if (IS_ERR(sysreg)) {
		dev_warn(dev, "no sysreg, SRAM EMA left as is: %pe\n", sysreg);
		return;
	}
	regmap_update_bits(sysreg, SYSREG_EMA0, SYSREG_EMA0_MASK, SYSREG_EMA0_VAL);
	regmap_update_bits(sysreg, SYSREG_EMA1, SYSREG_EMA1_MASK, SYSREG_EMA1_VAL);
	regmap_read(sysreg, SYSREG_EMA0, &ema0);
	regmap_read(sysreg, SYSREG_EMA1, &ema1);
	dev_info(dev, "SRAM EMA %08x %08x\n", ema0, ema1);
}

int exynos5420_asv_init(struct device *dev, struct regmap *regmap)
{
	struct exynos5420_asv *asv;
	struct dentry *dir;
	struct device *gpu, *cpu;
	u32 id3, id4;
	int ret, i;

	/* cpufreq-dt creates the CPU OPP tables */
	if (!exynos5420_asv_cpu_dev(exynos5420_asv_domains[ASV_ARM].compat))
		return -EPROBE_DEFER;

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
	memcpy(asv->dom, exynos5420_asv_domains, sizeof(asv->dom));
	for (i = 0; i < ASV_NR_DOMAINS; i++) {
		asv->dom[i].asv = asv;
		asv->dom[i].lock_up = ID4_LOCK_UP(id4, asv->dom[i].lock_shift);
		asv->dom[i].lock_dn = ID4_LOCK_DN(id4, asv->dom[i].lock_shift);
	}

	if (asv->speed_group)
		dev_info(dev, "ASV group %u (fused speed group), lock arm %u/%u kfc %u/%u g3d %u/%u\n",
			 asv->group,
			 asv->dom[ASV_ARM].lock_up, asv->dom[ASV_ARM].lock_dn,
			 asv->dom[ASV_KFC].lock_up, asv->dom[ASV_KFC].lock_dn,
			 asv->dom[ASV_G3D].lock_up, asv->dom[ASV_G3D].lock_dn);
	else
		dev_info(dev, "ASV group %u (IDS %u, HPM %u)\n",
			 asv->group, asv->ids, asv->hpm);

	exynos5420_asv_set_ema(dev);

	mutex_lock(&asv->lock);
	for (i = 0; i < ASV_NR_DOMAINS; i++) {
		if (!asv->dom[i].cpu)
			continue;
		cpu = exynos5420_asv_cpu_dev(asv->dom[i].compat);
		if (cpu)
			exynos5420_asv_bind(&asv->dom[i], cpu);
	}
	mutex_unlock(&asv->lock);

	asv->nb.notifier_call = exynos5420_asv_bus_notify;
	ret = bus_register_notifier(&platform_bus_type, &asv->nb);
	if (ret)
		return ret;

	/* the GPU driver may already be bound */
	gpu = bus_find_device(&platform_bus_type, NULL,
			      asv->dom[ASV_G3D].compat, exynos5420_asv_find_gpu);
	if (gpu) {
		mutex_lock(&asv->lock);
		if (!asv->dom[ASV_G3D].dev)
			exynos5420_asv_bind(&asv->dom[ASV_G3D], gpu);
		mutex_unlock(&asv->lock);
		put_device(gpu);
	}

	dir = debugfs_create_dir("exynos5420-asv", NULL);
	debugfs_create_u32("group", 0444, dir, &asv->group);
	for (i = 0; i < ASV_NR_DOMAINS; i++) {
		char name[24];

		debugfs_create_file(asv->dom[i].name, 0444, dir, &asv->dom[i],
				    &exynos5420_asv_dom_fops);
		snprintf(name, sizeof(name), "%s_offset_uv", asv->dom[i].name);
		debugfs_create_file_unsafe(name, 0644, dir, &asv->dom[i],
					   &exynos5420_asv_offset_fops);
	}
	return 0;
}
