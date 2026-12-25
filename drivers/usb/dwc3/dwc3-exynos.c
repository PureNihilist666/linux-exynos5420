// SPDX-License-Identifier: GPL-2.0
/*
 * dwc3-exynos.c - Samsung Exynos DWC3 Specific Glue layer
 *
 * Copyright (c) 2012 Samsung Electronics Co., Ltd.
 *		http://www.samsung.com
 *
 * Author: Anton Tikhomirov <av.tikhomirov@samsung.com>
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/platform_device.h>
#include <linux/clk.h>
#include <linux/extcon.h>
#include <linux/pm_runtime.h>
#include <linux/workqueue.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/regulator/consumer.h>

#define DWC3_EXYNOS_MAX_CLOCKS	4

struct dwc3_exynos_driverdata {
	const char		*clk_names[DWC3_EXYNOS_MAX_CLOCKS];
	int			num_clks;
	int			suspend_clk_idx;
};

struct dwc3_exynos {
	struct device		*dev;

	const char		**clk_names;
	struct clk		*clks[DWC3_EXYNOS_MAX_CLOCKS];
	int			num_clks;
	int			suspend_clk_idx;

	struct regulator	*vdd33;
	struct regulator	*vdd10;

	bool			keep_clocks;

	/* optional: runtime PM of the dwc3 core follows a USB cable extcon */
	struct extcon_dev	*edev;
	struct notifier_block	cable_nb;
	struct notifier_block	cdp_nb;
	struct delayed_work	cable_work;
	struct device		*core;
	unsigned int		cable_tries;
	bool			cable_held;
	bool			rpm_allowed;
};

#define DWC3_EXYNOS_CABLE_RETRY_MS	1000

/*
 * Development: "cable_detached=1" makes the glue treat the USB cable as
 * unplugged whatever the extcon says: the core runtime-suspends and the PHY
 * powers off, as on a real unplug, and the host sees a disconnect.  Together
 * with the charger's input switched off this lets battery-powered tests run
 * with the cable in place.  Writing 0 brings USB back.
 */
static bool dwc3_exynos_cable_detached;
static struct dwc3_exynos *dwc3_exynos_cable_glue;	/* the one with a cable extcon */

static int dwc3_exynos_set_cable_detached(const char *val,
					  const struct kernel_param *kp)
{
	int ret = param_set_bool(val, kp);
	struct dwc3_exynos *exynos = READ_ONCE(dwc3_exynos_cable_glue);

	if (!ret && exynos)
		mod_delayed_work(system_freezable_wq, &exynos->cable_work, 0);
	return ret;
}

static const struct kernel_param_ops dwc3_exynos_cable_detached_ops = {
	.set = dwc3_exynos_set_cable_detached,
	.get = param_get_bool,
};
module_param_cb(cable_detached, &dwc3_exynos_cable_detached_ops,
		&dwc3_exynos_cable_detached, 0644);
MODULE_PARM_DESC(cable_detached, "treat the USB cable as unplugged (development)");
#define DWC3_EXYNOS_CABLE_TRIES		120
/*
 * Not "extcon": fw_devlink would make the cable detector a probe supplier of
 * the glue, and with the detector in a module USB would only come up when that
 * module loads (too late for a USB-network boot).
 */
#define DWC3_EXYNOS_CABLE_PROP		"samsung,usb-cable-extcon"

/*
 * The dwc3 core probes with runtime PM forbidden, so a peripheral-only port
 * keeps its controller and PHYs powered with no cable (Galaxy Tab S: ~15 mA
 * per controller), and a runtime-suspended core doesn't notice a cable on its
 * own.  With a "samsung,usb-cable-extcon" phandle (the MUIC/charger detector)
 * the glue allows runtime PM on the core and holds a reference while a data
 * cable (EXTCON_USB, or EXTCON_CHG_USB_CDP, which max77693 reports alone) is
 * attached: the core suspends on detach and resumes on attach.
 * The extcon provider may be a module that loads after USB is needed at boot,
 * so it is looked up lazily; until then the core stays powered, as without
 * the property.  Some detectors (max77693-muic) report "detached" until their
 * first detection, up to 20 s after probe: a detached first reading only takes
 * effect after a grace period, or at the first real cable event.
 */
#define DWC3_EXYNOS_CABLE_GRACE_MS	30000

/* a data cable: SDP (EXTCON_USB) or a charging downstream port (CDP) */
static bool dwc3_exynos_cable_data(struct extcon_dev *edev)
{
	return extcon_get_state(edev, EXTCON_USB) > 0 ||
	       extcon_get_state(edev, EXTCON_CHG_USB_CDP) > 0;
}

static void dwc3_exynos_cable_sync(struct dwc3_exynos *exynos)
{
	bool attached = !READ_ONCE(dwc3_exynos_cable_detached) &&
			dwc3_exynos_cable_data(exynos->edev);

	if (attached && !exynos->cable_held) {
		/* fails while system PM has runtime PM disabled: retry later */
		if (pm_runtime_resume_and_get(exynos->core) < 0) {
			queue_delayed_work(system_freezable_wq,
					   &exynos->cable_work,
					   msecs_to_jiffies(100));
			return;
		}
		exynos->cable_held = true;
	} else if (!attached && exynos->cable_held) {
		pm_runtime_put(exynos->core);
		exynos->cable_held = false;
	}
	if (!exynos->rpm_allowed) {
		pm_runtime_allow(exynos->core);
		exynos->rpm_allowed = true;
	}
	dev_dbg(exynos->dev, "USB cable %s\n", attached ? "attached" : "detached");
}

static int dwc3_exynos_cable_notify(struct notifier_block *nb,
				    unsigned long event, void *ptr)
{
	struct dwc3_exynos *exynos = container_of(nb, struct dwc3_exynos,
						  cable_nb);

	/* freezable: a cable event during system suspend waits for the thaw */
	mod_delayed_work(system_freezable_wq, &exynos->cable_work, 0);
	return NOTIFY_DONE;
}

static int dwc3_exynos_cdp_notify(struct notifier_block *nb,
				  unsigned long event, void *ptr)
{
	struct dwc3_exynos *exynos = container_of(nb, struct dwc3_exynos,
						  cdp_nb);

	mod_delayed_work(system_freezable_wq, &exynos->cable_work, 0);
	return NOTIFY_DONE;
}

static void dwc3_exynos_cable_work(struct work_struct *work)
{
	struct dwc3_exynos *exynos = container_of(to_delayed_work(work),
						  struct dwc3_exynos,
						  cable_work);
	struct device *dev = exynos->dev;
	struct extcon_dev *edev;

	if (exynos->edev) {
		dwc3_exynos_cable_sync(exynos);
		return;
	}

	if (!exynos->core) {
		struct device *core = device_find_any_child(dev);

		if (core && core->driver)
			exynos->core = core;
		else
			put_device(core);
	}
	{
		struct device_node *np = of_parse_phandle(dev->of_node,
						DWC3_EXYNOS_CABLE_PROP, 0);

		edev = np ? extcon_find_edev_by_node(np) : ERR_PTR(-ENODEV);
		of_node_put(np);
	}
	if (exynos->core && !IS_ERR(edev)) {
		exynos->cable_nb.notifier_call = dwc3_exynos_cable_notify;
		exynos->cdp_nb.notifier_call = dwc3_exynos_cdp_notify;
		if (devm_extcon_register_notifier(dev, edev, EXTCON_USB,
						  &exynos->cable_nb) ||
		    devm_extcon_register_notifier(dev, edev, EXTCON_CHG_USB_CDP,
						  &exynos->cdp_nb)) {
			dev_warn(dev, "can't watch the USB cable, core stays powered\n");
			return;
		}
		exynos->edev = edev;
		dev_info(dev, "core runtime PM follows the USB cable (%s)\n",
			 extcon_get_edev_name(edev));
		if (dwc3_exynos_cable_data(edev))
			dwc3_exynos_cable_sync(exynos);
		else
			mod_delayed_work(system_freezable_wq,
					 &exynos->cable_work,
				msecs_to_jiffies(DWC3_EXYNOS_CABLE_GRACE_MS));
		return;
	}
	if (!IS_ERR(edev) || PTR_ERR(edev) == -EPROBE_DEFER) {
		if (++exynos->cable_tries < DWC3_EXYNOS_CABLE_TRIES) {
			queue_delayed_work(system_freezable_wq,
					   &exynos->cable_work,
				msecs_to_jiffies(DWC3_EXYNOS_CABLE_RETRY_MS));
			return;
		}
	}
	dev_warn(dev, "no USB cable extcon (%ld), core stays powered\n",
		 IS_ERR(edev) ? PTR_ERR(edev) : 0L);
}

static int dwc3_exynos_probe(struct platform_device *pdev)
{
	struct dwc3_exynos	*exynos;
	struct device		*dev = &pdev->dev;
	struct device_node	*node = dev->of_node;
	const struct dwc3_exynos_driverdata *driver_data;
	int			i, ret;

	exynos = devm_kzalloc(dev, sizeof(*exynos), GFP_KERNEL);
	if (!exynos)
		return -ENOMEM;

	driver_data = of_device_get_match_data(dev);
	exynos->dev = dev;
	/*
	 * Galaxy Tab S (Exynos5420) DRD 0 in peripheral mode: gating usbd300
	 * in system suspend stalls the SoC (root cause unknown). The FSYS
	 * domain is powered down in SLEEP mode anyway.
	 */
	exynos->keep_clocks = of_property_read_bool(dev->of_node,
					"samsung,keep-clocks-in-suspend");
	exynos->num_clks = driver_data->num_clks;
	exynos->clk_names = (const char **)driver_data->clk_names;
	exynos->suspend_clk_idx = driver_data->suspend_clk_idx;

	platform_set_drvdata(pdev, exynos);

	for (i = 0; i < exynos->num_clks; i++) {
		exynos->clks[i] = devm_clk_get(dev, exynos->clk_names[i]);
		if (IS_ERR(exynos->clks[i])) {
			dev_err(dev, "failed to get clock: %s\n",
				exynos->clk_names[i]);
			return PTR_ERR(exynos->clks[i]);
		}
	}

	for (i = 0; i < exynos->num_clks; i++) {
		ret = clk_prepare_enable(exynos->clks[i]);
		if (ret) {
			while (i-- > 0)
				clk_disable_unprepare(exynos->clks[i]);
			return ret;
		}
	}

	if (exynos->suspend_clk_idx >= 0)
		clk_prepare_enable(exynos->clks[exynos->suspend_clk_idx]);

	exynos->vdd33 = devm_regulator_get(dev, "vdd33");
	if (IS_ERR(exynos->vdd33)) {
		ret = PTR_ERR(exynos->vdd33);
		goto vdd33_err;
	}
	ret = regulator_enable(exynos->vdd33);
	if (ret) {
		dev_err(dev, "Failed to enable VDD33 supply\n");
		goto vdd33_err;
	}

	exynos->vdd10 = devm_regulator_get(dev, "vdd10");
	if (IS_ERR(exynos->vdd10)) {
		ret = PTR_ERR(exynos->vdd10);
		goto vdd10_err;
	}
	ret = regulator_enable(exynos->vdd10);
	if (ret) {
		dev_err(dev, "Failed to enable VDD10 supply\n");
		goto vdd10_err;
	}

	if (node) {
		ret = of_platform_populate(node, NULL, NULL, dev);
		if (ret) {
			dev_err(dev, "failed to add dwc3 core\n");
			goto populate_err;
		}
		if (of_property_present(node, DWC3_EXYNOS_CABLE_PROP)) {
			INIT_DELAYED_WORK(&exynos->cable_work,
					  dwc3_exynos_cable_work);
			WRITE_ONCE(dwc3_exynos_cable_glue, exynos);
			queue_delayed_work(system_freezable_wq,
					   &exynos->cable_work, 0);
		}
	} else {
		dev_err(dev, "no device node, failed to add dwc3 core\n");
		ret = -ENODEV;
		goto populate_err;
	}

	return 0;

populate_err:
	regulator_disable(exynos->vdd10);
vdd10_err:
	regulator_disable(exynos->vdd33);
vdd33_err:
	for (i = exynos->num_clks - 1; i >= 0; i--)
		clk_disable_unprepare(exynos->clks[i]);

	if (exynos->suspend_clk_idx >= 0)
		clk_disable_unprepare(exynos->clks[exynos->suspend_clk_idx]);

	return ret;
}

static void dwc3_exynos_remove(struct platform_device *pdev)
{
	struct dwc3_exynos	*exynos = platform_get_drvdata(pdev);
	int i;

	if (of_property_present(pdev->dev.of_node, DWC3_EXYNOS_CABLE_PROP)) {
		WRITE_ONCE(dwc3_exynos_cable_glue, NULL);
		if (exynos->edev) {
			devm_extcon_unregister_notifier(&pdev->dev, exynos->edev,
							EXTCON_USB,
							&exynos->cable_nb);
			devm_extcon_unregister_notifier(&pdev->dev, exynos->edev,
							EXTCON_CHG_USB_CDP,
							&exynos->cdp_nb);
		}
		cancel_delayed_work_sync(&exynos->cable_work);
		if (exynos->core) {
			if (exynos->rpm_allowed)
				pm_runtime_forbid(exynos->core);
			if (exynos->cable_held)
				pm_runtime_put(exynos->core);
			put_device(exynos->core);
		}
	}
	of_platform_depopulate(&pdev->dev);

	for (i = exynos->num_clks - 1; i >= 0; i--)
		clk_disable_unprepare(exynos->clks[i]);

	if (exynos->suspend_clk_idx >= 0)
		clk_disable_unprepare(exynos->clks[exynos->suspend_clk_idx]);

	regulator_disable(exynos->vdd33);
	regulator_disable(exynos->vdd10);
}

static const struct dwc3_exynos_driverdata exynos2200_drvdata = {
	.clk_names = { "link_aclk" },
	.num_clks = 1,
	.suspend_clk_idx = -1,
};

static const struct dwc3_exynos_driverdata exynos5250_drvdata = {
	.clk_names = { "usbdrd30" },
	.num_clks = 1,
	.suspend_clk_idx = -1,
};

static const struct dwc3_exynos_driverdata exynos5433_drvdata = {
	.clk_names = { "aclk", "susp_clk", "pipe_pclk", "phyclk" },
	.num_clks = 4,
	.suspend_clk_idx = 1,
};

static const struct dwc3_exynos_driverdata exynos7_drvdata = {
	.clk_names = { "usbdrd30", "usbdrd30_susp_clk", "usbdrd30_axius_clk" },
	.num_clks = 3,
	.suspend_clk_idx = 1,
};

static const struct dwc3_exynos_driverdata exynos7870_drvdata = {
	.clk_names = { "bus_early", "ref", "ctrl" },
	.num_clks = 3,
	.suspend_clk_idx = -1,
};

static const struct dwc3_exynos_driverdata exynos850_drvdata = {
	.clk_names = { "bus_early", "ref" },
	.num_clks = 2,
	.suspend_clk_idx = -1,
};

static const struct dwc3_exynos_driverdata gs101_drvdata = {
	.clk_names = { "bus_early", "susp_clk", "link_aclk", "link_pclk" },
	.num_clks = 4,
	.suspend_clk_idx = 1,
};

static const struct dwc3_exynos_driverdata exynosautov920_drvdata = {
	.clk_names = { "ref", "susp_clk"},
	.num_clks = 2,
	.suspend_clk_idx = 1,
};

static const struct of_device_id exynos_dwc3_match[] = {
	{
		.compatible = "samsung,exynos2200-dwusb3",
		.data = &exynos2200_drvdata,
	}, {
		.compatible = "samsung,exynos5250-dwusb3",
		.data = &exynos5250_drvdata,
	}, {
		.compatible = "samsung,exynos5433-dwusb3",
		.data = &exynos5433_drvdata,
	}, {
		.compatible = "samsung,exynos7-dwusb3",
		.data = &exynos7_drvdata,
	}, {
		.compatible = "samsung,exynos7870-dwusb3",
		.data = &exynos7870_drvdata,
	}, {
		.compatible = "samsung,exynos850-dwusb3",
		.data = &exynos850_drvdata,
	}, {
		.compatible = "samsung,exynosautov920-dwusb3",
		.data = &exynosautov920_drvdata,
	}, {
		.compatible = "google,gs101-dwusb3",
		.data = &gs101_drvdata,
	}, {
	}
};
MODULE_DEVICE_TABLE(of, exynos_dwc3_match);

static int dwc3_exynos_suspend(struct device *dev)
{
	struct dwc3_exynos *exynos = dev_get_drvdata(dev);
	int i;

	if (exynos->keep_clocks)
		return 0;

	for (i = exynos->num_clks - 1; i >= 0; i--)
		clk_disable_unprepare(exynos->clks[i]);

	regulator_disable(exynos->vdd33);
	regulator_disable(exynos->vdd10);

	return 0;
}

static int dwc3_exynos_resume_hw(struct device *dev)
{
	struct dwc3_exynos *exynos = dev_get_drvdata(dev);
	int i, ret;

	if (exynos->keep_clocks)
		return 0;

	ret = regulator_enable(exynos->vdd33);
	if (ret) {
		dev_err(dev, "Failed to enable VDD33 supply\n");
		return ret;
	}
	ret = regulator_enable(exynos->vdd10);
	if (ret) {
		dev_err(dev, "Failed to enable VDD10 supply\n");
		return ret;
	}

	for (i = 0; i < exynos->num_clks; i++) {
		ret = clk_prepare_enable(exynos->clks[i]);
		if (ret) {
			while (i-- > 0)
				clk_disable_unprepare(exynos->clks[i]);
			return ret;
		}
	}

	return 0;
}

static int dwc3_exynos_resume(struct device *dev)
{
	struct dwc3_exynos *exynos = dev_get_drvdata(dev);
	int ret = dwc3_exynos_resume_hw(dev);

	/* the cable may have changed while asleep: re-read it after the thaw */
	if (exynos->edev)
		mod_delayed_work(system_freezable_wq, &exynos->cable_work, 0);
	return ret;
}

static DEFINE_SIMPLE_DEV_PM_OPS(dwc3_exynos_dev_pm_ops,
				dwc3_exynos_suspend, dwc3_exynos_resume);

static struct platform_driver dwc3_exynos_driver = {
	.probe		= dwc3_exynos_probe,
	.remove		= dwc3_exynos_remove,
	.driver		= {
		.name	= "exynos-dwc3",
		.of_match_table = exynos_dwc3_match,
		.pm	= pm_sleep_ptr(&dwc3_exynos_dev_pm_ops),
	},
};

module_platform_driver(dwc3_exynos_driver);

MODULE_AUTHOR("Anton Tikhomirov <av.tikhomirov@samsung.com>");
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("DesignWare USB3 Exynos Glue Layer");
