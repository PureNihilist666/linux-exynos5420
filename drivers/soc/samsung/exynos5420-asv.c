// SPDX-License-Identifier: GPL-2.0
/*
 * Exynos5420 Adaptive Supply Voltage (ASV) for the CPU clusters (A15
 * "arm", A7 "kfc"), the G3D (Mali) domain, the memory controller (MIF,
 * exynos5422-dmc) and the internal bus (INT, the WCORE exynos-bus).
 *
 * The chip's ASV group comes from the CHIPID fuses: a fused speed group
 * if the chip has one, otherwise the IDS (leakage) and HPM (speed) values
 * matched against reference tables. Each group has its own voltage per
 * frequency and domain (tables from the vendor kernel, asv-exynos5420.h,
 * "evt1"); the fuses also carry per-domain 0/25/50/75 mV lock offsets
 * above and below 1 V.
 *
 * The CPU OPP tables are created by cpufreq-dt, so probing defers until
 * they exist. The GPU, DMC and bus OPP tables only exist once their drivers
 * have bound, so those voltages are applied from a platform bus notifier,
 * and again on every rebind. Voltages are never raised above the DT values, and OPPs
 * the table doesn't list use the next higher frequency row.
 *
 * Before any voltage is lowered, the SRAM EMA (extra margin adjustment)
 * fields in SYSREG are set to the values the vendor kernel uses.
 *
 * Adaptive body bias (PMU BIAS_CON_*): the vendor kernel writes only ARM
 * (bypass) and MIF (x1.30) for every ASV group; its KFC/G3D/INT tables are
 * never applied. The ratio is relative to the supply: above x1.00 is reverse
 * bias (slower transistors, less leakage), below is forward bias (faster,
 * leakier) - on the Exynos4 the vendor gives slow chips x0.70 and fast,
 * leaky chips x1.30. The vendor state is set at probe.
 *
 * debugfs (exynos5420-asv/): group; per domain (arm, kfc, g3d) a table of
 * DT -> applied voltages and <domain>_offset_uv, a signed extra offset
 * for testing (+-300 mV, re-applied at once); abb_<arm|int|mif|kfc|g3d>,
 * the body bias in percent (60..160 in steps of 5, 0 = bypass), for testing.
 *
 * Boot parameters exynos5420_asv.{arm,kfc,g3d,mif,int}_offset_uv set a per-device
 * undervolt (or overvolt) for chips whose margins were measured; they are
 * opt-in (default 0) and limited to -150..+100 mV.
 * exynos5420_asv.<domain>_opp_offsets="MHz:uV[,MHz:uV...]" replaces the
 * domain offset for single OPPs (-300..+100 mV: per-chip measured values);
 * debugfs <domain>_opp_offsets
 * does the same at runtime (+-300 mV, for testing). A runtime change takes
 * effect at once (the device steps to a neighbouring OPP and back).
 * exynos5420_asv.g3ds_uv / debugfs g3ds_uv: the GPU SRAM rail (800-1000 mV).
 */

#include <linux/array_size.h>
#include <linux/bitfield.h>
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/debugfs.h>
#include <linux/device.h>
#include <linux/devfreq.h>
#include <linux/energy_model.h>
#include <linux/mfd/syscon.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/soc/samsung/exynos5420-cluster.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_opp.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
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

/* PMU adaptive body bias, as set by the vendor kernel (asv-exynos.h set_abb) */
#define PMU_BIAS_CON(i)		(0x780 + 4 * (i))	/* arm, int, mif, kfc, g3d */
#define ABB_ENABLE		BIT(31)
#define ABB_BIAS_ON		BIT(7)
#define ABB_RATIO		GENMASK(4, 0)		/* x0.60 + 0.05 per step */
#define ABB_BYPASS		0
#define ABB_PCT_MIN		60
#define ABB_PCT_MAX		160
#define ABB_NR			5

#define ASV_GRP_NR		15
#define ASV_LOCK_STEP_UV	25000
#define ASV_LOCK_BASE_UV	1000000
#define ASV_TEST_OFFSET_MAX	300000
#define ASV_BOOT_OFFSET_MIN	(-150000)
#define ASV_BOOT_OFFSET_MAX	100000
#define MHZ			1000000UL

#undef MODULE_PARAM_PREFIX
#define MODULE_PARAM_PREFIX "exynos5420_asv."
static int arm_offset_uv, kfc_offset_uv, g3d_offset_uv, mif_offset_uv, int_offset_uv;
module_param(mif_offset_uv, int, 0444);
/* per-OPP overrides, "MHz:uV[,MHz:uV...]" */
static char arm_opp_offsets[256], kfc_opp_offsets[256], g3d_opp_offsets[256],
	    mif_opp_offsets[256], int_opp_offsets[256];
module_param_string(arm_opp_offsets, arm_opp_offsets, sizeof(arm_opp_offsets), 0444);
module_param_string(kfc_opp_offsets, kfc_opp_offsets, sizeof(kfc_opp_offsets), 0444);
module_param_string(g3d_opp_offsets, g3d_opp_offsets, sizeof(g3d_opp_offsets), 0444);
module_param_string(mif_opp_offsets, mif_opp_offsets, sizeof(mif_opp_offsets), 0444);
module_param_string(int_opp_offsets, int_opp_offsets, sizeof(int_opp_offsets), 0444);
module_param(int_offset_uv, int, 0444);
module_param(arm_offset_uv, int, 0444);
module_param(kfc_offset_uv, int, 0444);
module_param(g3d_offset_uv, int, 0444);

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

/* MIF (memory controller, BUCK1); vendor mif_asv_volt_info_evt1 */
static const unsigned int mif_asv_table[][ASV_GRP_NR + 1] = {
	{  800, 1000000,  987500,  975000,  962500,  962500,  950000,  950000,  937500,  937500,  925000,  925000,  925000,  925000,  925000,  925000 },
	{  733, 1000000,  987500,  975000,  962500,  950000,  937500,  925000,  912500,  900000,  887500,  875000,  875000,  875000,  875000,  875000 },
	{  667,  962500,  950000,  937500,  925000,  912500,  900000,  887500,  875000,  862500,  850000,  837500,  837500,  837500,  837500,  837500 },
	{  533,  900000,  887500,  875000,  862500,  850000,  837500,  825000,  812500,  800000,  787500,  787500,  775000,  775000,  775000,  775000 },
	{  400,  837500,  825000,  812500,  800000,  787500,  775000,  775000,  775000,  775000,  775000,  775000,  775000,  775000,  775000,  775000 },
	{  266,  825000,  812500,  800000,  787500,  775000,  775000,  775000,  775000,  775000,  775000,  775000,  775000,  775000,  775000,  775000 },
	{  200,  825000,  812500,  800000,  787500,  775000,  775000,  775000,  775000,  775000,  775000,  775000,  775000,  775000,  775000,  775000 },
	{  160,  825000,  812500,  800000,  787500,  775000,  775000,  775000,  775000,  775000,  775000,  775000,  775000,  775000,  775000,  775000 },
	{  133,  825000,  812500,  800000,  787500,  775000,  775000,  775000,  775000,  775000,  775000,  775000,  775000,  775000,  775000,  775000 },
};

/* INT (bus, BUCK3); vendor int_asv_volt_info_evt1, WQXGA panels (both Tab S) */
static const unsigned int int_asv_table[][ASV_GRP_NR + 1] = {
	{  600, 1025000, 1012500, 1000000,  987500,  975000,  962500,  950000,  962500,  950000,  937500,  925000,  912500,  900000,  900000,  900000 },
	{  500, 1025000, 1012500, 1000000,  987500,  975000,  962500,  950000,  962500,  950000,  937500,  925000,  912500,  900000,  900000,  900000 },
	{  480,  950000,  937500,  925000,  912500,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000 },
	{  460,  950000,  937500,  925000,  912500,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000 },
	{  440,  950000,  937500,  925000,  912500,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000 },
	{  400,  950000,  937500,  925000,  912500,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000 },
	{  333,  950000,  937500,  925000,  912500,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000 },
	{  222,  925000,  912500,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000,  900000 },
	{  133,  887500,  875000,  862500,  862500,  862500,  862500,  862500,  875000,  875000,  875000,  875000,  875000,  875000,  875000,  875000 },
};

#define ASV_MAX_OPPS	24
#define ASV_NO_LOCK	UINT_MAX

enum { ASV_ARM, ASV_KFC, ASV_G3D, ASV_MIF, ASV_INT, ASV_NR_DOMAINS };

struct exynos5420_asv;

struct exynos5420_asv_domain {
	struct exynos5420_asv *asv;
	const char *name;
	const unsigned int (*table)[ASV_GRP_NR + 1];
	unsigned int rows;
	const char *compat;		/* CPU or device node compatible */
	const char *node;		/* device node name, if compat is shared */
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
	/* per-OPP overrides of offset_uv, matched by MHz */
	unsigned int nr_opp_off;
	unsigned int opp_off_mhz[ASV_MAX_OPPS];
	int opp_off_uv[ASV_MAX_OPPS];
};

struct exynos5420_asv {
	struct device *dev;
	unsigned int group;
	bool speed_group;
	unsigned int ids, hpm;
	struct notifier_block nb;
	struct mutex lock;		/* domain state */
	struct regmap *pmu;		/* body bias; NULL = not available */
	struct regulator *g3ds;		/* GPU SRAM rail (LDO27), got on first use */
	struct exynos5420_asv_abb {
		struct exynos5420_asv *asv;
		unsigned int idx;
	} abb[ABB_NR];
	struct exynos5420_asv_domain dom[ASV_NR_DOMAINS];
};

static const struct exynos5420_asv_domain exynos5420_asv_domains[ASV_NR_DOMAINS] = {
	[ASV_ARM] = {
		.name = "arm", .table = arm_asv_table,
		.rows = ARRAY_SIZE(arm_asv_table), .compat = "arm,cortex-a15",
		.lock_shift = ID4_ARM_LOCK, .min_uv = 700000, .cpu = true,
	},
	[ASV_KFC] = {
		.name = "kfc", .table = kfc_asv_table,
		.rows = ARRAY_SIZE(kfc_asv_table), .compat = "arm,cortex-a7",
		.lock_shift = ID4_KFC_LOCK, .min_uv = 700000, .cpu = true,
	},
	[ASV_G3D] = {
		.name = "g3d", .table = g3d_asv_table,
		.rows = ARRAY_SIZE(g3d_asv_table), .compat = "samsung,exynos5420-mali",
		.lock_shift = ID4_G3D_LOCK, .min_uv = 700000,
	},
	[ASV_MIF] = {
		.name = "mif", .table = mif_asv_table,
		.rows = ARRAY_SIZE(mif_asv_table), .compat = "samsung,exynos5422-dmc",
		.lock_shift = ASV_NO_LOCK, .min_uv = 750000,
	},
	[ASV_INT] = {
		/* the WCORE bus carries the INT voltage; the other buses follow it */
		.name = "int", .table = int_asv_table,
		.rows = ARRAY_SIZE(int_asv_table), .compat = "samsung,exynos-bus",
		.node = "bus-wcore", .lock_shift = ASV_NO_LOCK, .min_uv = 800000,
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

	/* compare whole MHz: bus/DRAM OPPs are exact PLL rates (133.2, 732 MHz) */
	freq /= MHZ;
	for (i = 0; i < d->rows; i++) {
		unsigned long f = d->table[i][0];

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
/* the per-OPP override for freq if there is one, else the domain offset */
static int exynos5420_asv_opp_offset(const struct exynos5420_asv_domain *d,
				     unsigned long freq)
{
	unsigned int i;

	for (i = 0; i < d->nr_opp_off; i++)
		if (d->opp_off_mhz[i] == freq / MHZ)
			return d->opp_off_uv[i];
	return d->offset_uv;
}

/*
 * Parse "MHz:uV[,MHz:uV...]" ("" or "none" clears) into d's per-OPP offsets.
 * Every offset must be within [min, max]. Nothing changes on error.
 */
static int exynos5420_asv_parse_opp_offsets(struct exynos5420_asv_domain *d,
					    const char *str, int min, int max)
{
	unsigned int mhz[ASV_MAX_OPPS], n = 0;
	int uv[ASV_MAX_OPPS];
	char *buf, *p, *tok;
	int ret = 0;

	buf = kstrdup(str, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	p = strim(buf);
	if (*p && strcmp(p, "none")) {
		while ((tok = strsep(&p, ", ;")) != NULL) {
			char *v;

			if (!*tok)
				continue;
			v = strchr(tok, ':');
			if (!v || n == ASV_MAX_OPPS) {
				ret = -EINVAL;
				break;
			}
			*v++ = 0;
			ret = kstrtouint(tok, 10, &mhz[n]);
			if (!ret)
				ret = kstrtoint(v, 10, &uv[n]);
			if (!ret && (uv[n] < min || uv[n] > max))
				ret = -ERANGE;
			if (ret)
				break;
			n++;
		}
	}
	kfree(buf);
	if (ret)
		return ret;
	memcpy(d->opp_off_mhz, mhz, n * sizeof(mhz[0]));
	memcpy(d->opp_off_uv, uv, n * sizeof(uv[0]));
	d->nr_opp_off = n;
	return 0;
}

static void exynos5420_asv_apply(struct exynos5420_asv_domain *d)
{
	unsigned int i;

	for (i = 0; i < d->nr_opps; i++) {
		long uv = exynos5420_asv_table_uv(d, d->freq[i]);
		int ret;

		if (!uv || uv > (long)d->dt_uv[i])
			uv = d->dt_uv[i];
		uv += exynos5420_asv_opp_offset(d, d->freq[i]);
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

	/*
	 * The energy model (CPU: cpufreq-dt, GPU: devfreq cooling) was built
	 * from the old voltages; -EINVAL just means there is none.  The
	 * generic update recomputes each state from this device's own OPPs,
	 * which only fits cpufreq-dt's CPU model: exynos5420-bl-cpufreq's
	 * spans both clusters and rebuilds itself on these voltage changes.
	 */
	if (d->dev->bus != &cpu_subsys ||
	    !strcmp(cpufreq_get_current_driver() ?: "", "cpufreq-dt"))
		em_dev_update_chip_binning(d->dev);
}

/* record the DT voltages of dev's OPPs, then apply the table (lock held) */
/*
 * GPU SRAM rail (VDD_G3DS, LDO27, the GPU node's sram-supply): not part of the
 * G3D OPPs, a fixed level (vendor 1.0 V). exynos5420_asv.g3ds_uv=N sets it at
 * boot, debugfs g3ds_uv at runtime; both G3DS_MIN_UV..G3DS_MAX_UV (the LDO's
 * DT range). 0 = leave it as the bootloader set it. Needs the GPU bound.
 */
#define G3DS_MIN_UV		800000
#define G3DS_MAX_UV		1000000
static unsigned int g3ds_uv;
module_param(g3ds_uv, uint, 0444);

/* asv->lock held */
static int exynos5420_asv_g3ds_set(struct exynos5420_asv *asv, u64 uv)
{
	if (uv < G3DS_MIN_UV || uv > G3DS_MAX_UV)
		return -EINVAL;
	if (IS_ERR_OR_NULL(asv->g3ds))
		return -ENODEV;
	return regulator_set_voltage(asv->g3ds, uv, G3DS_MAX_UV);
}

/* asv->lock held; dev = the GPU */
static void exynos5420_asv_g3ds_bind(struct exynos5420_asv *asv, struct device *dev)
{
	int ret;

	asv->g3ds = regulator_get_optional(dev, "sram");
	if (IS_ERR(asv->g3ds)) {
		if (PTR_ERR(asv->g3ds) != -ENODEV)
			dev_warn(asv->dev, "GPU SRAM rail: %pe\n", asv->g3ds);
		return;
	}
	if (!g3ds_uv)
		return;
	ret = exynos5420_asv_g3ds_set(asv, g3ds_uv);
	if (ret)
		dev_warn(asv->dev, "g3ds_uv %u: %d, ignored\n", g3ds_uv, ret);
	else
		dev_info(asv->dev, "GPU SRAM rail: %u uV (boot)\n", g3ds_uv);
}

static int exynos5420_asv_g3ds_get(void *data, u64 *val)
{
	struct exynos5420_asv *asv = data;
	int uv = -ENODEV;

	mutex_lock(&asv->lock);
	if (!IS_ERR_OR_NULL(asv->g3ds))
		uv = regulator_get_voltage(asv->g3ds);
	mutex_unlock(&asv->lock);
	if (uv < 0)
		return uv;
	*val = uv;
	return 0;
}

static int exynos5420_asv_g3ds_write(void *data, u64 val)
{
	struct exynos5420_asv *asv = data;
	int ret;

	mutex_lock(&asv->lock);
	ret = exynos5420_asv_g3ds_set(asv, val);
	mutex_unlock(&asv->lock);
	return ret;
}
DEFINE_DEBUGFS_ATTRIBUTE(exynos5420_asv_g3ds_fops, exynos5420_asv_g3ds_get,
			 exynos5420_asv_g3ds_write, "%llu\n");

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
	if (d == &d->asv->dom[ASV_G3D])
		exynos5420_asv_g3ds_bind(d->asv, dev);
	for (i = 0; i < n; i++)
		dev_dbg(d->asv->dev, "%s %lu MHz: %lu -> %lu uV\n", d->name,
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

static bool exynos5420_asv_match(const struct exynos5420_asv_domain *d,
				 const struct device *dev)
{
	return dev->of_node && of_device_is_compatible(dev->of_node, d->compat) &&
	       (!d->node || of_node_name_eq(dev->of_node, d->node));
}

static int exynos5420_asv_bus_notify(struct notifier_block *nb,
				     unsigned long action, void *data)
{
	struct exynos5420_asv *asv = container_of(nb, struct exynos5420_asv, nb);
	struct exynos5420_asv_domain *d = NULL;
	struct device *dev = data;
	int i;

	for (i = 0; i < ASV_NR_DOMAINS; i++)
		if (!asv->dom[i].cpu && exynos5420_asv_match(&asv->dom[i], dev))
			d = &asv->dom[i];
	if (!d)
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
		seq_printf(s, "%4lu MHz  dt %7lu  applied %7lu uV  offset %d\n",
			   d->freq[i] / MHZ, d->dt_uv[i], d->uv[i],
			   exynos5420_asv_opp_offset(d, d->freq[i]));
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

/*
 * dev_pm_opp_adjust_voltage() only changes the OPP table: the regulator is
 * programmed on the device's next OPP change, so a runtime change to the OPP
 * the device sits at (a pinned clock, say) would not take effect. Step to a
 * neighbouring OPP (the lower one; the next higher only from the lowest) and
 * back, through the owner's own serialisation so it cannot race a governor.
 */
static unsigned long exynos5420_asv_neighbour(const struct exynos5420_asv_domain *d,
					      unsigned long cur)
{
	unsigned int i;

	for (i = 0; i < d->nr_opps; i++)
		if (d->freq[i] / MHZ == cur / MHZ)
			return i ? d->freq[i - 1] :
				   (d->nr_opps > 1 ? d->freq[1] : 0);
	return 0;
}

static void exynos5420_asv_reapply_cpu(struct exynos5420_asv_domain *d)
{
	struct cpufreq_policy *policy = cpufreq_cpu_get(d->dev->id);
	struct cpufreq_freqs freqs;
	unsigned long cur, nb;

	if (!policy)
		return;
	/*
	 * With the cluster-migration driver one policy covers both clusters,
	 * and the one the CPUs are not on is powered down: its dividers can't
	 * settle without a clock (clk-cpu times out twice). Leave it; the next
	 * switch sets its rate, and so its voltage, through the OPP core again.
	 */
	if (exynos5420_cluster_current() !=
	    (d == &d->asv->dom[ASV_KFC] ? EXYNOS5420_CLUSTER_KFC : EXYNOS5420_CLUSTER_A15)) {
		cpufreq_cpu_put(policy);
		return;
	}
	down_write(&policy->rwsem);
	cur = policy->cur * 1000UL;
	nb = exynos5420_asv_neighbour(d, cur);
	if (nb && !policy_is_inactive(policy)) {
		/* holds off schedutil's transitions until both steps are done */
		freqs.old = freqs.new = policy->cur;
		cpufreq_freq_transition_begin(policy, &freqs);
		if (!dev_pm_opp_set_rate(d->dev, nb))
			dev_pm_opp_set_rate(d->dev, cur);
		cpufreq_freq_transition_end(policy, &freqs, 0);
	}
	up_write(&policy->rwsem);
	cpufreq_cpu_put(policy);
}

/* as devfreq_set_target(): passive devices (the INT buses) follow via notifiers */
static int exynos5420_asv_devfreq_step(struct devfreq *df, unsigned long f)
{
	struct devfreq_freqs freqs = { .old = df->previous_freq, .new = f };
	int ret;

	srcu_notifier_call_chain(&df->transition_notifier_list, DEVFREQ_PRECHANGE, &freqs);
	ret = df->profile->target(df->dev.parent, &f, 0);
	freqs.new = ret ? freqs.old : f;
	srcu_notifier_call_chain(&df->transition_notifier_list, DEVFREQ_POSTCHANGE, &freqs);
	if (!ret)
		df->previous_freq = f;
	return ret;
}

static void exynos5420_asv_reapply_devfreq(struct exynos5420_asv_domain *d)
{
	struct devfreq *df = devfreq_get_devfreq_by_node(d->dev->of_node);
	unsigned long cur, nb;

	if (IS_ERR_OR_NULL(df))
		return;
	mutex_lock(&df->lock);
	cur = df->previous_freq;
	nb = exynos5420_asv_neighbour(d, cur);
	if (nb && !exynos5420_asv_devfreq_step(df, nb))
		exynos5420_asv_devfreq_step(df, cur);
	mutex_unlock(&df->lock);
}

/* after a runtime offset change (not under asv->lock: takes cpufreq/devfreq locks) */
static void exynos5420_asv_reapply(struct exynos5420_asv_domain *d)
{
	if (!d->dev)
		return;
	if (d->cpu)
		exynos5420_asv_reapply_cpu(d);
	else
		exynos5420_asv_reapply_devfreq(d);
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
	exynos5420_asv_reapply(d);
	return 0;
}
static int exynos5420_asv_opp_off_show(struct seq_file *s, void *unused)
{
	struct exynos5420_asv_domain *d = s->private;
	unsigned int i;

	mutex_lock(&d->asv->lock);
	for (i = 0; i < d->nr_opp_off; i++)
		seq_printf(s, "%s%u:%d", i ? "," : "", d->opp_off_mhz[i], d->opp_off_uv[i]);
	seq_puts(s, d->nr_opp_off ? "\n" : "none\n");
	mutex_unlock(&d->asv->lock);
	return 0;
}

static int exynos5420_asv_opp_off_open(struct inode *inode, struct file *file)
{
	return single_open(file, exynos5420_asv_opp_off_show, inode->i_private);
}

static ssize_t exynos5420_asv_opp_off_write(struct file *file, const char __user *ubuf,
					    size_t len, loff_t *ppos)
{
	struct exynos5420_asv_domain *d = ((struct seq_file *)file->private_data)->private;
	char *str;
	int ret;

	if (len > 512)
		return -E2BIG;
	str = memdup_user_nul(ubuf, len);
	if (IS_ERR(str))
		return PTR_ERR(str);
	mutex_lock(&d->asv->lock);
	ret = exynos5420_asv_parse_opp_offsets(d, str, -ASV_TEST_OFFSET_MAX,
					       ASV_TEST_OFFSET_MAX);
	if (!ret && d->dev)
		exynos5420_asv_apply(d);
	mutex_unlock(&d->asv->lock);
	if (!ret)
		exynos5420_asv_reapply(d);
	kfree(str);
	return ret ? ret : len;
}

static const struct file_operations exynos5420_asv_opp_off_fops = {
	.owner = THIS_MODULE,
	.open = exynos5420_asv_opp_off_open,
	.read = seq_read,
	.write = exynos5420_asv_opp_off_write,
	.llseek = seq_lseek,
	.release = single_release,
};

DEFINE_DEBUGFS_ATTRIBUTE_SIGNED(exynos5420_asv_offset_fops, exynos5420_asv_offset_get,
				 exynos5420_asv_offset_set, "%lld\n");

static int exynos5420_asv_find_dev(struct device *dev, const void *data)
{
	return dev->driver && exynos5420_asv_match(data, dev);
}

static const char * const exynos5420_abb_names[ABB_NR] = { "arm", "int", "mif", "kfc", "g3d" };
/* vendor: ARM bypass, MIF x1.30 for every group; KFC/G3D/INT never written */
#define ABB_KEEP		(-1)
static const int exynos5420_abb_default[ABB_NR] = { ABB_BYPASS, ABB_KEEP, 130, ABB_KEEP, ABB_KEEP };

static int exynos5420_abb_write(struct exynos5420_asv *asv, unsigned int i, unsigned int pct)
{
	u32 val = ABB_ENABLE;

	if (pct && (pct < ABB_PCT_MIN || pct > ABB_PCT_MAX || pct % 5))
		return -EINVAL;
	if (pct)
		val |= ABB_BIAS_ON | FIELD_PREP(ABB_RATIO, (pct - ABB_PCT_MIN) / 5);
	return regmap_write(asv->pmu, PMU_BIAS_CON(i), val);
}

static int exynos5420_abb_get(void *data, u64 *val)
{
	struct exynos5420_asv_abb *a = data;
	u32 v;
	int ret = regmap_read(a->asv->pmu, PMU_BIAS_CON(a->idx), &v);

	if (ret)
		return ret;
	*val = (v & ABB_BIAS_ON) ? ABB_PCT_MIN + 5 * FIELD_GET(ABB_RATIO, v) : 0;
	return 0;
}

static int exynos5420_abb_set(void *data, u64 val)
{
	struct exynos5420_asv_abb *a = data;

	if (val > ABB_PCT_MAX)
		return -EINVAL;
	return exynos5420_abb_write(a->asv, a->idx, val);
}
DEFINE_DEBUGFS_ATTRIBUTE(exynos5420_abb_fops, exynos5420_abb_get, exynos5420_abb_set, "%llu\n");

/* the vendor's body bias, set once (only the domains the vendor writes) */
static void exynos5420_asv_set_abb(struct exynos5420_asv *asv)
{
	unsigned int i;

	asv->pmu = syscon_regmap_lookup_by_compatible("samsung,exynos5420-pmu");
	if (IS_ERR(asv->pmu)) {
		dev_warn(asv->dev, "no PMU, body bias left as is: %pe\n", asv->pmu);
		asv->pmu = NULL;
		return;
	}
	for (i = 0; i < ABB_NR; i++) {
		asv->abb[i].asv = asv;
		asv->abb[i].idx = i;
		if (exynos5420_abb_default[i] != ABB_KEEP)
			exynos5420_abb_write(asv, i, exynos5420_abb_default[i]);
	}
	dev_info(asv->dev, "body bias: arm bypass, mif x1.30\n");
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
	struct device *ddev, *cpu;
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
	{
		static const int *boot_off[ASV_NR_DOMAINS] = {
			[ASV_ARM] = &arm_offset_uv, [ASV_KFC] = &kfc_offset_uv,
			[ASV_G3D] = &g3d_offset_uv, [ASV_MIF] = &mif_offset_uv,
			[ASV_INT] = &int_offset_uv,
		};

		for (i = 0; i < ASV_NR_DOMAINS; i++) {
			int off = *boot_off[i];

			if (off < ASV_BOOT_OFFSET_MIN || off > ASV_BOOT_OFFSET_MAX) {
				dev_warn(dev, "%s_offset_uv %d out of range, ignored\n",
					 asv->dom[i].name, off);
				continue;
			}
			asv->dom[i].offset_uv = off;
			if (off)
				dev_info(dev, "%s: boot offset %d uV\n", asv->dom[i].name, off);
		}
	}
	{
		static const char *boot_opp_off[ASV_NR_DOMAINS] = {
			[ASV_ARM] = arm_opp_offsets, [ASV_KFC] = kfc_opp_offsets,
			[ASV_G3D] = g3d_opp_offsets, [ASV_MIF] = mif_opp_offsets,
			[ASV_INT] = int_opp_offsets,
		};

		for (i = 0; i < ASV_NR_DOMAINS; i++) {
			if (!*boot_opp_off[i])
				continue;
			/* per-OPP values are measured per chip: the full test range
			 * (each domain's min_uv floor still applies) */
			if (exynos5420_asv_parse_opp_offsets(&asv->dom[i], boot_opp_off[i],
							     -ASV_TEST_OFFSET_MAX,
							     ASV_BOOT_OFFSET_MAX))
				dev_warn(dev, "%s_opp_offsets \"%s\" invalid or out of range, ignored\n",
					 asv->dom[i].name, boot_opp_off[i]);
			else
				dev_info(dev, "%s: boot per-OPP offsets %s\n",
					 asv->dom[i].name, boot_opp_off[i]);
		}
	}
	for (i = 0; i < ASV_NR_DOMAINS; i++) {
		asv->dom[i].asv = asv;
		if (asv->dom[i].lock_shift == ASV_NO_LOCK)
			continue;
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
	exynos5420_asv_set_abb(asv);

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

	/* the GPU, DMC and bus drivers may already be bound */
	for (i = 0; i < ASV_NR_DOMAINS; i++) {
		if (asv->dom[i].cpu)
			continue;
		ddev = bus_find_device(&platform_bus_type, NULL, &asv->dom[i],
				      exynos5420_asv_find_dev);
		if (!ddev)
			continue;
		mutex_lock(&asv->lock);
		if (!asv->dom[i].dev)
			exynos5420_asv_bind(&asv->dom[i], ddev);
		mutex_unlock(&asv->lock);
		put_device(ddev);
	}

	dir = debugfs_create_dir("exynos5420-asv", NULL);
	debugfs_create_u32("group", 0444, dir, &asv->group);
	debugfs_create_file_unsafe("g3ds_uv", 0644, dir, asv, &exynos5420_asv_g3ds_fops);
	for (i = 0; i < ASV_NR_DOMAINS; i++) {
		char name[24];

		debugfs_create_file(asv->dom[i].name, 0444, dir, &asv->dom[i],
				    &exynos5420_asv_dom_fops);
		snprintf(name, sizeof(name), "%s_offset_uv", asv->dom[i].name);
		debugfs_create_file_unsafe(name, 0644, dir, &asv->dom[i],
					   &exynos5420_asv_offset_fops);
		snprintf(name, sizeof(name), "%s_opp_offsets", asv->dom[i].name);
		debugfs_create_file(name, 0644, dir, &asv->dom[i],
				    &exynos5420_asv_opp_off_fops);
	}
	for (i = 0; asv->pmu && i < ABB_NR; i++) {
		char name[16];

		snprintf(name, sizeof(name), "abb_%s", exynos5420_abb_names[i]);
		debugfs_create_file_unsafe(name, 0644, dir, &asv->abb[i], &exynos5420_abb_fops);
	}
	return 0;
}
