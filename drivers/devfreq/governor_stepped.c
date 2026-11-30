// SPDX-License-Identifier: GPL-2.0-only
/*
 * governor_stepped.c: step-wise devfreq governor with per-frequency
 * thresholds and an optional jump to a "high-speed" frequency.
 *
 * Modelled on the Exynos Mali vendor DVFS ("default" and "interactive"
 * governors): each OPP has its own up and down load thresholds; the
 * governor moves one OPP at a time, going down only after the load has
 * stayed below the down threshold for down_stay samples.  With
 * hispeed_freq set, a load above hispeed_load from below that frequency
 * jumps straight to it instead of climbing step by step.
 *
 * Tunables, per device, under /sys/class/devfreq/<dev>/stepped/:
 *   thresholds    one line per OPP: "<freq> <down> <up> <stay>";
 *                 write a line in the same format to change one OPP
 *   hispeed_freq  0 = off
 *   hispeed_load  percent
 */

#include <linux/devfreq.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/slab.h>
#include "governor.h"

#define DEVFREQ_GOV_STEPPED	"stepped"

struct stepped_level {
	unsigned int down;	/* step down when load < down ... */
	unsigned int up;	/* step up when load > up */
	unsigned int stay;	/* ... for this many samples in a row */
};

struct stepped_data {
	struct stepped_level *lvl;	/* indexed like devfreq->freq_table */
	unsigned int nr;
	unsigned long hispeed_freq;
	unsigned int hispeed_load;
	unsigned int below;		/* samples in a row below 'down' */
};

/*
 * Defaults: the Exynos5420 Mali vendor table (gpu_exynos5420.c), matched by
 * frequency in MHz; OPPs not listed get a generic 60/90.
 */
static const struct {
	unsigned int mhz, down, up, stay;
} stepped_defaults[] = {
	{ 177, 53,  90, 1 },
	{ 266, 60,  90, 1 },
	{ 350, 70,  90, 1 },
	{ 420, 78,  99, 1 },
	{ 480, 91,  95, 1 },
	{ 533, 96,  99, 1 },
	{ 543, 96,  99, 1 },
	{ 600, 98, 100, 1 },
};

static void stepped_set_defaults(struct devfreq *df, struct stepped_data *d)
{
	unsigned int i, j;

	for (i = 0; i < d->nr; i++) {
		unsigned int mhz = df->freq_table[i] / 1000000;

		d->lvl[i] = (struct stepped_level){ 60, 90, 1 };
		for (j = 0; j < ARRAY_SIZE(stepped_defaults); j++) {
			if (stepped_defaults[j].mhz == mhz) {
				d->lvl[i].down = stepped_defaults[j].down;
				d->lvl[i].up = stepped_defaults[j].up;
				d->lvl[i].stay = stepped_defaults[j].stay;
				break;
			}
		}
	}
	d->hispeed_freq = 0;
	d->hispeed_load = 95;
}

/* index of the highest table entry <= freq (table is ascending) */
static unsigned int stepped_index(struct devfreq *df, unsigned long freq)
{
	unsigned int i;

	for (i = df->max_state; i > 0; i--)
		if (df->freq_table[i - 1] <= freq)
			return i - 1;
	return 0;
}

static int stepped_get_target_freq(struct devfreq *df, unsigned long *freq)
{
	struct stepped_data *d = df->governor_data;
	struct devfreq_dev_status *stat;
	unsigned long long busy, total;
	unsigned int load, i;
	int err;

	err = devfreq_update_stats(df);
	if (err)
		return err;
	stat = &df->last_status;

	if (!d || !df->max_state || !stat->current_frequency) {
		*freq = DEVFREQ_MAX_FREQ;
		return 0;
	}
	i = stepped_index(df, stat->current_frequency);
	*freq = df->freq_table[i];

	total = stat->total_time;
	busy = stat->busy_time;
	if (!total)
		return 0;
	load = div64_u64(busy * 100, total);

	if (d->hispeed_freq && load > d->hispeed_load &&
	    df->freq_table[i] < d->hispeed_freq) {
		*freq = df->freq_table[stepped_index(df, d->hispeed_freq)];
		d->below = 0;
		return 0;
	}

	if (load > d->lvl[i].up && i + 1 < df->max_state) {
		*freq = df->freq_table[i + 1];
		d->below = 0;
	} else if (load < d->lvl[i].down && i > 0) {
		if (++d->below >= max(d->lvl[i].stay, 1U)) {
			*freq = df->freq_table[i - 1];
			d->below = 0;
		}
	} else {
		d->below = 0;
	}
	return 0;
}

static ssize_t thresholds_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct devfreq *df = to_devfreq(dev);
	struct stepped_data *d;
	ssize_t len = 0;
	unsigned int i;

	mutex_lock(&df->lock);
	d = df->governor_data;
	for (i = 0; d && i < d->nr; i++)
		len += sysfs_emit_at(buf, len, "%lu %u %u %u\n",
				     df->freq_table[i], d->lvl[i].down,
				     d->lvl[i].up, d->lvl[i].stay);
	mutex_unlock(&df->lock);
	return len;
}

static ssize_t thresholds_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct devfreq *df = to_devfreq(dev);
	struct stepped_data *d;
	unsigned int down, up, stay, i;
	unsigned long freq;
	int ret = -EINVAL;

	if (sscanf(buf, "%lu %u %u %u", &freq, &down, &up, &stay) != 4 ||
	    down > up || up > 100 || !stay)
		return -EINVAL;

	mutex_lock(&df->lock);
	d = df->governor_data;
	for (i = 0; d && i < d->nr; i++) {
		if (df->freq_table[i] == freq) {
			d->lvl[i] = (struct stepped_level){ down, up, stay };
			ret = count;
			break;
		}
	}
	mutex_unlock(&df->lock);
	return ret;
}
static DEVICE_ATTR_RW(thresholds);

#define STEPPED_ATTR(name, max)						\
static ssize_t name##_show(struct device *dev,				\
			   struct device_attribute *attr, char *buf)	\
{									\
	struct devfreq *df = to_devfreq(dev);				\
	struct stepped_data *d;						\
	ssize_t ret = -EINVAL;						\
									\
	mutex_lock(&df->lock);						\
	d = df->governor_data;						\
	if (d)								\
		ret = sysfs_emit(buf, "%lu\n", (unsigned long)d->name);	\
	mutex_unlock(&df->lock);					\
	return ret;							\
}									\
static ssize_t name##_store(struct device *dev,				\
			    struct device_attribute *attr,		\
			    const char *buf, size_t count)		\
{									\
	struct devfreq *df = to_devfreq(dev);				\
	struct stepped_data *d;						\
	unsigned long val;						\
	ssize_t ret = -EINVAL;						\
									\
	if (kstrtoul(buf, 0, &val) || val > (max))			\
		return -EINVAL;						\
	mutex_lock(&df->lock);						\
	d = df->governor_data;						\
	if (d) {							\
		d->name = val;						\
		ret = count;						\
	}								\
	mutex_unlock(&df->lock);					\
	return ret;							\
}									\
static DEVICE_ATTR_RW(name)

STEPPED_ATTR(hispeed_freq, ULONG_MAX);
STEPPED_ATTR(hispeed_load, 100);

static struct attribute *stepped_attrs[] = {
	&dev_attr_thresholds.attr,
	&dev_attr_hispeed_freq.attr,
	&dev_attr_hispeed_load.attr,
	NULL,
};

static const struct attribute_group stepped_attr_group = {
	.name = DEVFREQ_GOV_STEPPED,
	.attrs = stepped_attrs,
};

static int stepped_init(struct devfreq *df)
{
	struct stepped_data *d;
	int err;

	if (!df->max_state)
		return -EINVAL;

	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;
	d->nr = df->max_state;
	d->lvl = kcalloc(d->nr, sizeof(*d->lvl), GFP_KERNEL);
	if (!d->lvl) {
		kfree(d);
		return -ENOMEM;
	}
	stepped_set_defaults(df, d);

	mutex_lock(&df->lock);
	df->governor_data = d;
	mutex_unlock(&df->lock);

	err = sysfs_create_group(&df->dev.kobj, &stepped_attr_group);
	if (err) {
		mutex_lock(&df->lock);
		df->governor_data = NULL;
		mutex_unlock(&df->lock);
		kfree(d->lvl);
		kfree(d);
	}
	return err;
}

static void stepped_exit(struct devfreq *df)
{
	struct stepped_data *d;

	sysfs_remove_group(&df->dev.kobj, &stepped_attr_group);
	mutex_lock(&df->lock);
	d = df->governor_data;
	df->governor_data = NULL;
	mutex_unlock(&df->lock);
	if (d) {
		kfree(d->lvl);
		kfree(d);
	}
}

static int stepped_handler(struct devfreq *df, unsigned int event, void *data)
{
	int err;

	switch (event) {
	case DEVFREQ_GOV_START:
		err = stepped_init(df);
		if (err)
			return err;
		devfreq_monitor_start(df);
		break;
	case DEVFREQ_GOV_STOP:
		devfreq_monitor_stop(df);
		stepped_exit(df);
		break;
	case DEVFREQ_GOV_UPDATE_INTERVAL:
		devfreq_update_interval(df, (unsigned int *)data);
		break;
	case DEVFREQ_GOV_SUSPEND:
		devfreq_monitor_suspend(df);
		break;
	case DEVFREQ_GOV_RESUME:
		devfreq_monitor_resume(df);
		break;
	}
	return 0;
}

static struct devfreq_governor devfreq_stepped = {
	.name = DEVFREQ_GOV_STEPPED,
	.attrs = DEVFREQ_GOV_ATTR_POLLING_INTERVAL | DEVFREQ_GOV_ATTR_TIMER,
	.get_target_freq = stepped_get_target_freq,
	.event_handler = stepped_handler,
};

static int __init devfreq_stepped_init(void)
{
	return devfreq_add_governor(&devfreq_stepped);
}
subsys_initcall(devfreq_stepped_init);

static void __exit devfreq_stepped_exit(void)
{
	int ret = devfreq_remove_governor(&devfreq_stepped);

	if (ret)
		pr_err("%s: failed to remove governor %d\n", __func__, ret);
}
module_exit(devfreq_stepped_exit);

MODULE_DESCRIPTION("DEVFREQ step-wise governor with per-OPP thresholds");
MODULE_LICENSE("GPL");
