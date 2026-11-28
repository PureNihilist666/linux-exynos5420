// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2011-2016 Synaptics Incorporated
 * Copyright (c) 2011 Unixphere
 */

#include <linux/export.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/device.h>
#include <linux/of.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/rmi.h>
#include "rmi_driver.h"
#include "rmi_2d_sensor.h"

#define RMI_2D_REL_POS_MIN		-128
#define RMI_2D_REL_POS_MAX		127

/* maximum ABS_MT_POSITION displacement (in mm) */
#define DMAX 10

void rmi_2d_sensor_abs_process(struct rmi_2d_sensor *sensor,
				struct rmi_2d_sensor_abs_object *obj,
				int slot)
{
	struct rmi_2d_axis_alignment *axis_align = &sensor->axis_align;

	/* we keep the previous values if the finger is released */
	if (obj->type == RMI_2D_OBJECT_NONE)
		return;

	if (axis_align->flip_x)
		obj->x = sensor->max_x - obj->x;

	if (axis_align->flip_y)
		obj->y = sensor->max_y - obj->y;

	if (axis_align->swap_axes)
		swap(obj->x, obj->y);

	/*
	 * Here checking if X offset or y offset are specified is
	 * redundant. We just add the offsets or clip the values.
	 *
	 * Note: offsets need to be applied before clipping occurs,
	 * or we could get funny values that are outside of
	 * clipping boundaries.
	 */
	obj->x += axis_align->offset_x;
	obj->y += axis_align->offset_y;

	obj->x =  max(axis_align->clip_x_low, obj->x);
	obj->y =  max(axis_align->clip_y_low, obj->y);

	if (axis_align->clip_x_high)
		obj->x = min(sensor->max_x, obj->x);

	if (axis_align->clip_y_high)
		obj->y =  min(sensor->max_y, obj->y);

	sensor->tracking_pos[slot].x = obj->x;
	sensor->tracking_pos[slot].y = obj->y;
}
EXPORT_SYMBOL_GPL(rmi_2d_sensor_abs_process);

/*
 * Palm suppression for touchscreens.  Firmware usually classifies only the
 * largest part of a palm, and late: the rest of the hand arrives as short
 * "finger" contacts.  Treat a contact as a palm, until it lifts, if the
 * firmware says so, if it is at least palm_min_size wide, or if it is within
 * palm_radius of a palm.  Userspace then cancels it instead of seeing taps.
 */
static int rmi_2d_sensor_contact(struct rmi_2d_sensor *sensor, int i)
{
	return sensor->kernel_tracking ? sensor->tracking_slots[i] : i;
}

void rmi_2d_sensor_palm_filter(struct rmi_2d_sensor *sensor, int objects)
{
	u32 r2 = sensor->palm_radius * sensor->palm_radius;
	unsigned long present = 0, palm = 0;
	bool changed;
	int i, j, c;

	if (!sensor->palm_radius && !sensor->palm_min_size)
		return;

	for (i = 0; i < objects; i++) {
		struct rmi_2d_sensor_abs_object *obj = &sensor->objs[i];

		c = rmi_2d_sensor_contact(sensor, i);
		if (obj->type == RMI_2D_OBJECT_NONE || c < 0 || c >= BITS_PER_LONG)
			continue;

		__set_bit(i, &present);
		/* sticky: a palm stays a palm until it lifts */
		if (test_bit(c, &sensor->palm_slots) ||
		    obj->type == RMI_2D_OBJECT_PALM ||
		    (sensor->palm_min_size &&
		     max(obj->wx, obj->wy) >= sensor->palm_min_size))
			__set_bit(i, &palm);
	}

	/* spread to contacts near a palm, including through each other */
	do {
		changed = false;
		for_each_set_bit(i, &present, BITS_PER_LONG) {
			struct input_mt_pos *pi = &sensor->tracking_pos[i];

			if (!sensor->palm_radius || test_bit(i, &palm))
				continue;

			for_each_set_bit(j, &palm, BITS_PER_LONG) {
				struct input_mt_pos *pj = &sensor->tracking_pos[j];
				int dx = pi->x - pj->x, dy = pi->y - pj->y;

				if ((u32)(dx * dx + dy * dy) <= r2) {
					__set_bit(i, &palm);
					changed = true;
					break;
				}
			}
		}
	} while (changed);

	sensor->palm_slots = 0;
	for_each_set_bit(i, &palm, BITS_PER_LONG) {
		sensor->objs[i].type = RMI_2D_OBJECT_PALM;
		sensor->objs[i].mt_tool = MT_TOOL_PALM;
		__set_bit(rmi_2d_sensor_contact(sensor, i), &sensor->palm_slots);
	}
}
EXPORT_SYMBOL_GPL(rmi_2d_sensor_palm_filter);

/*
 * Double tap to wake: two single-finger taps (down < 250 ms, moving less than
 * 60 px) within 400 ms and 150 px of each other emit KEY_WAKEUP.  Userspace
 * ignores it while the screen is on.  Mostly useful with the controller kept
 * powered as a wakeup source during suspend.
 */
#define TAP_MAX_MS		250
#define TAP_MAX_MOVE		60
#define TAP_GAP_MS		400
#define TAP_GAP_DIST		150

static void rmi_2d_sensor_tap_wake(struct rmi_2d_sensor *sensor, int slot,
				   bool down, int x, int y)
{
	bool was_down = test_bit(slot, &sensor->down_slots);
	ktime_t now = ktime_get();

	if (down && !was_down) {
		set_bit(slot, &sensor->down_slots);
		/* a second finger cancels the tap */
		if (hweight_long(sensor->down_slots) == 1) {
			sensor->down_slot = slot;
			sensor->down_time = now;
			sensor->down_x = x;
			sensor->down_y = y;
			sensor->down_moved = false;
		} else {
			sensor->down_slot = -1;
		}
		return;
	}

	if (down) {
		if (slot == sensor->down_slot &&
		    (abs(x - sensor->down_x) > TAP_MAX_MOVE ||
		     abs(y - sensor->down_y) > TAP_MAX_MOVE))
			sensor->down_moved = true;
		return;
	}

	if (!was_down)
		return;
	clear_bit(slot, &sensor->down_slots);
	if (slot != sensor->down_slot)
		return;
	sensor->down_slot = -1;

	if (sensor->down_moved ||
	    ktime_ms_delta(now, sensor->down_time) > TAP_MAX_MS) {
		sensor->tap_time = 0;
		return;
	}

	if (sensor->tap_time &&
	    ktime_ms_delta(now, sensor->tap_time) < TAP_GAP_MS &&
	    abs(sensor->down_x - sensor->tap_x) < TAP_GAP_DIST &&
	    abs(sensor->down_y - sensor->tap_y) < TAP_GAP_DIST) {
		input_report_key(sensor->input, KEY_WAKEUP, 1);
		input_report_key(sensor->input, KEY_WAKEUP, 0);
		pm_wakeup_event(sensor->fn->rmi_dev->xport->dev, 0);
		sensor->tap_time = 0;
		return;
	}

	sensor->tap_time = now;
	sensor->tap_x = sensor->down_x;
	sensor->tap_y = sensor->down_y;
}

void rmi_2d_sensor_abs_report(struct rmi_2d_sensor *sensor,
				struct rmi_2d_sensor_abs_object *obj,
				int slot)
{
	struct rmi_2d_axis_alignment *axis_align = &sensor->axis_align;
	struct input_dev *input = sensor->input;
	int wide, major, minor;

	if (sensor->tap_wake && slot < BITS_PER_LONG)
		rmi_2d_sensor_tap_wake(sensor, slot,
				       obj->type == RMI_2D_OBJECT_FINGER,
				       sensor->tracking_pos[slot].x,
				       sensor->tracking_pos[slot].y);

	if (sensor->kernel_tracking) {
		/* INPUT_MT_TRACK releases unreported slots at sync_frame */
		if (obj->type == RMI_2D_OBJECT_NONE ||
		    sensor->tracking_slots[slot] < 0)
			return;
		input_mt_slot(input, sensor->tracking_slots[slot]);
	} else {
		input_mt_slot(input, slot);
	}

	input_mt_report_slot_state(input, obj->mt_tool,
				   obj->type != RMI_2D_OBJECT_NONE);

	if (obj->type != RMI_2D_OBJECT_NONE) {
		obj->x = sensor->tracking_pos[slot].x;
		obj->y = sensor->tracking_pos[slot].y;

		if (axis_align->swap_axes)
			swap(obj->wx, obj->wy);

		wide = (obj->wx > obj->wy);
		major = max(obj->wx, obj->wy);
		minor = min(obj->wx, obj->wy);

		if (obj->type == RMI_2D_OBJECT_STYLUS) {
			major = max(1, major);
			minor = max(1, minor);
		}

		input_event(sensor->input, EV_ABS, ABS_MT_POSITION_X, obj->x);
		input_event(sensor->input, EV_ABS, ABS_MT_POSITION_Y, obj->y);
		input_event(sensor->input, EV_ABS, ABS_MT_ORIENTATION, wide);
		input_event(sensor->input, EV_ABS, ABS_MT_PRESSURE, obj->z);
		input_event(sensor->input, EV_ABS, ABS_MT_TOUCH_MAJOR, major);
		input_event(sensor->input, EV_ABS, ABS_MT_TOUCH_MINOR, minor);

		rmi_dbg(RMI_DEBUG_2D_SENSOR, &sensor->input->dev,
			"%s: obj[%d]: type: 0x%02x X: %d Y: %d Z: %d WX: %d WY: %d\n",
			__func__, slot, obj->type, obj->x, obj->y, obj->z,
			obj->wx, obj->wy);
	}
}
EXPORT_SYMBOL_GPL(rmi_2d_sensor_abs_report);

void rmi_2d_sensor_rel_report(struct rmi_2d_sensor *sensor, int x, int y)
{
	struct rmi_2d_axis_alignment *axis_align = &sensor->axis_align;

	x = min(RMI_2D_REL_POS_MAX, max(RMI_2D_REL_POS_MIN, (int)x));
	y = min(RMI_2D_REL_POS_MAX, max(RMI_2D_REL_POS_MIN, (int)y));

	if (axis_align->flip_x)
		x = min(RMI_2D_REL_POS_MAX, -x);

	if (axis_align->flip_y)
		y = min(RMI_2D_REL_POS_MAX, -y);

	if (axis_align->swap_axes)
		swap(x, y);

	if (x || y) {
		input_report_rel(sensor->input, REL_X, x);
		input_report_rel(sensor->input, REL_Y, y);
	}
}
EXPORT_SYMBOL_GPL(rmi_2d_sensor_rel_report);

static void rmi_2d_sensor_set_input_params(struct rmi_2d_sensor *sensor)
{
	struct input_dev *input = sensor->input;
	int res_x;
	int res_y;
	int max_x, max_y;
	int input_flags = 0;

	if (sensor->report_abs) {
		sensor->min_x = sensor->axis_align.clip_x_low;
		if (sensor->axis_align.clip_x_high)
			sensor->max_x = min(sensor->max_x,
				sensor->axis_align.clip_x_high);

		sensor->min_y = sensor->axis_align.clip_y_low;
		if (sensor->axis_align.clip_y_high)
			sensor->max_y = min(sensor->max_y,
				sensor->axis_align.clip_y_high);

		set_bit(EV_ABS, input->evbit);

		max_x = sensor->max_x;
		max_y = sensor->max_y;
		if (sensor->axis_align.swap_axes)
			swap(max_x, max_y);
		input_set_abs_params(input, ABS_MT_POSITION_X, 0, max_x, 0, 0);
		input_set_abs_params(input, ABS_MT_POSITION_Y, 0, max_y, 0, 0);

		if (sensor->x_mm && sensor->y_mm) {
			res_x = (sensor->max_x - sensor->min_x) / sensor->x_mm;
			res_y = (sensor->max_y - sensor->min_y) / sensor->y_mm;
			if (sensor->axis_align.swap_axes)
				swap(res_x, res_y);

			input_abs_set_res(input, ABS_X, res_x);
			input_abs_set_res(input, ABS_Y, res_y);

			input_abs_set_res(input, ABS_MT_POSITION_X, res_x);
			input_abs_set_res(input, ABS_MT_POSITION_Y, res_y);

			if (!sensor->dmax)
				sensor->dmax = DMAX * res_x;
		}

		input_set_abs_params(input, ABS_MT_PRESSURE, 0, 0xff, 0, 0);
		/* F11 widths are 4 bits, F12 widths 8 bits */
		input_set_abs_params(input, ABS_MT_TOUCH_MAJOR, 0,
				     sensor->fn->fd.function_number == 0x12 ?
				     0xff : 0x0f, 0, 0);
		input_set_abs_params(input, ABS_MT_TOUCH_MINOR, 0,
				     sensor->fn->fd.function_number == 0x12 ?
				     0xff : 0x0f, 0, 0);
		input_set_abs_params(input, ABS_MT_ORIENTATION, 0, 1, 0, 0);
		input_set_abs_params(input, ABS_MT_TOOL_TYPE,
				     0, MT_TOOL_MAX, 0, 0);

		if (sensor->sensor_type == rmi_sensor_touchpad)
			input_flags = INPUT_MT_POINTER;
		else
			input_flags = INPUT_MT_DIRECT;

		if (sensor->kernel_tracking)
			input_flags |= INPUT_MT_TRACK | INPUT_MT_DROP_UNUSED;

		input_mt_init_slots(input, sensor->nbr_fingers, input_flags);
	}

	if (sensor->report_rel) {
		set_bit(EV_REL, input->evbit);
		set_bit(REL_X, input->relbit);
		set_bit(REL_Y, input->relbit);
	}

	if (sensor->topbuttonpad)
		set_bit(INPUT_PROP_TOPBUTTONPAD, input->propbit);
}

int rmi_2d_sensor_configure_input(struct rmi_function *fn,
					struct rmi_2d_sensor *sensor)
{
	struct rmi_device *rmi_dev = fn->rmi_dev;
	struct rmi_driver_data *drv_data = dev_get_drvdata(&rmi_dev->dev);

	if (!drv_data->input)
		return -ENODEV;

	sensor->input = drv_data->input;
	rmi_2d_sensor_set_input_params(sensor);

	sensor->down_slot = -1;
	input_set_capability(sensor->input, EV_KEY, KEY_WAKEUP);

	return 0;
}
EXPORT_SYMBOL_GPL(rmi_2d_sensor_configure_input);

#ifdef CONFIG_OF
int rmi_2d_sensor_of_probe(struct device *dev,
			struct rmi_2d_sensor_platform_data *pdata)
{
	int retval;
	u32 val;

	pdata->axis_align.swap_axes = of_property_read_bool(dev->of_node,
						"touchscreen-swapped-x-y");

	pdata->axis_align.flip_x = of_property_read_bool(dev->of_node,
						"touchscreen-inverted-x");

	pdata->axis_align.flip_y = of_property_read_bool(dev->of_node,
						"touchscreen-inverted-y");

	retval = rmi_of_property_read_u32(dev, &val, "syna,clip-x-low", 1);
	if (retval)
		return retval;

	pdata->axis_align.clip_x_low = val;

	retval = rmi_of_property_read_u32(dev, &val, "syna,clip-y-low",	1);
	if (retval)
		return retval;

	pdata->axis_align.clip_y_low = val;

	retval = rmi_of_property_read_u32(dev, &val, "syna,clip-x-high", 1);
	if (retval)
		return retval;

	pdata->axis_align.clip_x_high = val;

	retval = rmi_of_property_read_u32(dev, &val, "syna,clip-y-high", 1);
	if (retval)
		return retval;

	pdata->axis_align.clip_y_high = val;

	pdata->kernel_tracking = of_property_read_bool(dev->of_node,
						       "syna,kernel-tracking");
	of_property_read_u32(dev->of_node, "syna,tracking-dmax", &pdata->dmax);

	of_property_read_u32(dev->of_node, "syna,palm-radius",
			     &pdata->palm_radius);
	of_property_read_u32(dev->of_node, "syna,palm-min-size",
			     &pdata->palm_min_size);

	retval = rmi_of_property_read_u32(dev, &val, "syna,offset-x", 1);
	if (retval)
		return retval;

	pdata->axis_align.offset_x = val;

	retval = rmi_of_property_read_u32(dev, &val, "syna,offset-y", 1);
	if (retval)
		return retval;

	pdata->axis_align.offset_y = val;

	retval = rmi_of_property_read_u32(dev, &val, "syna,delta-x-threshold",
						1);
	if (retval)
		return retval;

	pdata->axis_align.delta_x_threshold = val;

	retval = rmi_of_property_read_u32(dev, &val, "syna,delta-y-threshold",
						1);
	if (retval)
		return retval;

	pdata->axis_align.delta_y_threshold = val;

	retval = rmi_of_property_read_u32(dev, (u32 *)&pdata->sensor_type,
			"syna,sensor-type", 1);
	if (retval)
		return retval;

	retval = rmi_of_property_read_u32(dev, &val, "touchscreen-x-mm", 1);
	if (retval)
		return retval;

	pdata->x_mm = val;

	retval = rmi_of_property_read_u32(dev, &val, "touchscreen-y-mm", 1);
	if (retval)
		return retval;

	pdata->y_mm = val;

	retval = rmi_of_property_read_u32(dev, &val,
				"syna,disable-report-mask", 1);
	if (retval)
		return retval;

	pdata->disable_report_mask = val;

	retval = rmi_of_property_read_u32(dev, &val, "syna,rezero-wait-ms",
						1);
	if (retval)
		return retval;

	pdata->rezero_wait = val;

	return 0;
}
#else
inline int rmi_2d_sensor_of_probe(struct device *dev,
			struct rmi_2d_sensor_platform_data *pdata)
{
	return -ENODEV;
}
#endif
EXPORT_SYMBOL_GPL(rmi_2d_sensor_of_probe);

void rmi_2d_sensor_set_tap_wake(struct rmi_2d_sensor *sensor, bool on)
{
	struct device *xport_dev = sensor->fn->rmi_dev->xport->dev;

	sensor->tap_wake = on;
	sensor->tap_time = 0;
	/* keep the controller powered and its interrupt armed in suspend */
	device_set_wakeup_capable(xport_dev, true);
	device_set_wakeup_enable(xport_dev, on);
}
EXPORT_SYMBOL_GPL(rmi_2d_sensor_set_tap_wake);
