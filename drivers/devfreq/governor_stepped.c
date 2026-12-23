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
 * Default thresholds: step up above STEPPED_UP percent at every OPP; step
 * down below the load the next lower OPP would see at STEPPED_UP, less
 * STEPPED_MARGIN, so that a step down does not bounce straight back up.
 * (The vendor table, with up thresholds of 95-100 %, never reaches the top
 * OPPs with devfreq busy time, which counts the gaps between GPU jobs.)
 *
 * Tunables, per device, under /sys/class/devfreq/<dev>/stepped/:
 *   thresholds    one line per OPP: "<freq> <down> <up> <stay>";
 *                 write a line in the same format to change one OPP
 *   hispeed_freq  0 = off
 *   hispeed_load  percent
 *   fast_down     1 = step down straight to the lowest OPP that fits the load
 */

#include <linux/devfreq.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/string.h>
#include "governor.h"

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
	unsigned int fast_down;		/* step down to the lowest fitting OPP */
	unsigned int margin;		/* down = load at the OPP below at its up - margin */
	unsigned int below;		/* samples in a row below 'down' */
};

#define STEPPED_UP	90
#define STEPPED_MARGIN	5

static void stepped_set_defaults(struct devfreq *df, struct stepped_data *d,
				 unsigned int up, unsigned int margin,
				 unsigned int stay)
{
	unsigned int i, down;

	for (i = 0; i < d->nr; i++) {
		down = 0;
		if (i > 0 && df->freq_table[i]) {
			down = div64_u64((u64)up * df->freq_table[i - 1] +
					 df->freq_table[i] / 2, df->freq_table[i]);
			down = down > margin ? down - margin : 0;
		}
		d->lvl[i] = (struct stepped_level){ down, up, stay };
	}
	d->margin = margin;
	d->hispeed_freq = 0;
	d->hispeed_load = 95;
}

/**
 * devfreq_stepped_tune() - set every OPP's thresholds from one up threshold
 * @df:		devfreq device running the stepped governor
 * @up:		step up above this load (percent) at every OPP
 * @margin:	step down below the load the next lower OPP would see at @up,
 *		less @margin
 * @stay:	samples in a row below the down threshold before stepping down
 * @fast_down:	when stepping down, go straight to the lowest OPP at which the
 *		current load (scaled by the frequency ratio) stays at least
 *		STEPPED_MARGIN below that OPP's up threshold, not one OPP
 *
 * For drivers whose load measure differs from the GPU's (the defaults).
 * Return: 0, or -EINVAL if @df isn't running the stepped governor.
 */
int devfreq_stepped_tune(struct devfreq *df, unsigned int up,
			 unsigned int margin, unsigned int stay, bool fast_down)
{
	struct stepped_data *d;
	int ret = -EINVAL;

	if (!up || up > 100 || !stay)
		return -EINVAL;
	mutex_lock(&df->lock);
	d = df->governor_data;
	if (d && df->governor && !strcmp(df->governor->name, DEVFREQ_GOV_STEPPED)) {
		stepped_set_defaults(df, d, up, margin, stay);
		d->fast_down = fast_down;
		ret = 0;
	}
	mutex_unlock(&df->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(devfreq_stepped_tune);

/**
 * devfreq_stepped_set_up() - change the up threshold of one OPP
 * @df:		devfreq device running the stepped governor
 * @freq:	the OPP's frequency (exact)
 * @up:		step up when the load exceeds this (percent); its down threshold
 *		stays as it is
 *
 * The next higher OPP's down threshold is derived from this up threshold
 * again (the load this OPP would see at @up, less the margin), so stepping
 * down into the held OPP still lands below its new up threshold.
 *
 * A higher up threshold makes the governor hold an efficient OPP until the
 * load really needs the next one.  Call after devfreq_stepped_tune().
 */
int devfreq_stepped_set_up(struct devfreq *df, unsigned long freq,
			   unsigned int up)
{
	struct stepped_data *d;
	unsigned int i;
	int ret = -EINVAL;

	if (!up || up > 100)
		return -EINVAL;
	mutex_lock(&df->lock);
	d = df->governor_data;
	if (d && df->governor && !strcmp(df->governor->name, DEVFREQ_GOV_STEPPED)) {
		for (i = 0; i < d->nr; i++) {
			if (df->freq_table[i] == freq && up >= d->lvl[i].down) {
				d->lvl[i].up = up;
				if (i + 1 < d->nr && df->freq_table[i + 1]) {
					unsigned int down;

					down = div64_u64((u64)up * df->freq_table[i] +
							 df->freq_table[i + 1] / 2,
							 df->freq_table[i + 1]);
					down = down > d->margin ? down - d->margin : 0;
					if (down <= d->lvl[i + 1].up)
						d->lvl[i + 1].down = down;
				}
				ret = 0;
				break;
			}
		}
	}
	mutex_unlock(&df->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(devfreq_stepped_set_up);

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
			unsigned int j = i - 1;

			/* load at OPP j would be load * f[i] / f[j] */
			while (d->fast_down && j > 0 &&
			       div64_u64((u64)load * df->freq_table[i],
					 df->freq_table[j - 1]) + STEPPED_MARGIN <
			       d->lvl[j - 1].up)
				j--;
			*freq = df->freq_table[j];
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
STEPPED_ATTR(fast_down, 1);

static struct attribute *stepped_attrs[] = {
	&dev_attr_thresholds.attr,
	&dev_attr_hispeed_freq.attr,
	&dev_attr_hispeed_load.attr,
	&dev_attr_fast_down.attr,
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
	stepped_set_defaults(df, d, STEPPED_UP, STEPPED_MARGIN, 1);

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
