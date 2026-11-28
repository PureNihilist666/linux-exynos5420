// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung S6E3HA1 AMOLED DSI panel driver
 *
 * 8.4" 1600x2560 panel of the Samsung Galaxy Tab S 8.4 (SM-T700/T705,
 * "klimt"), driven over 4-lane MIPI-DSI in video mode with the Exynos
 * MIC (Mobile Image Compression) block in front of the DSI host.
 *
 * Init sequence, power sequence and timings come from the vendor kernel
 * (drivers/video/backlight/s6e3ha1_mipi_lcd.c, s6e3ha1_param.h and
 * arch/arm/mach-exynos/board-klimt-display.c, Samsung, GPL-2.0).
 *
 * Brightness is not implemented yet: the vendor driver derives its gamma
 * tables at runtime from per-panel calibration data (MTP), so for now the
 * panel runs on the default gamma it loads after reset.
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>

#include <video/mipi_display.h>

#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>

struct s6e3ha1 {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct regulator *vdd3;		/* 1.8 V logic */
	struct regulator *vci;		/* 3.0 V analog */
	struct regulator *vddr;		/* 1.6 V DDI core */
	struct gpio_desc *reset_gpio;

	/* factory calibration, read once from the panel (as the vendor driver) */
	bool calib_valid;
	u8 id[3];
	u8 mtp[87];		/* C8h: gamma offsets, HBM ELVSS, manufacture date */
	u8 elvss[21];		/* B6h: ELVSS, last byte = non-HBM ELVSS setting */
};

static inline struct s6e3ha1 *to_s6e3ha1(struct drm_panel *panel)
{
	return container_of(panel, struct s6e3ha1, panel);
}

/*
 * The vendor driver retries every command up to 5 times, 17 ms apart
 * ("MIPI timeout for PSR"): the panel sometimes misses one while it
 * comes up.  Same here, on top of the multi-context error accumulation.
 */
#define S6E3HA1_TRIES	5

static void s6e3ha1_write(struct mipi_dsi_multi_context *ctx,
			  const u8 *seq, size_t len)
{
	struct device *dev = &ctx->dsi->dev;
	ssize_t ret = 0;
	int i;

	if (ctx->accum_err)
		return;

	for (i = 0; i < S6E3HA1_TRIES; i++) {
		ret = mipi_dsi_dcs_write_buffer(ctx->dsi, seq, len);
		if (ret >= 0)
			break;
		msleep(17);
	}

	if (ret < 0) {
		dev_err(dev, "command %02x failed after %d tries: %zd\n",
			seq[0], S6E3HA1_TRIES, ret);
		ctx->accum_err = ret;
	} else if (i) {
		dev_warn(dev, "command %02x needed %d tries\n", seq[0], i + 1);
	}
}

#define s6e3ha1_seq(ctx, seq...)					\
	do {								\
		static const u8 d[] = { seq };				\
		s6e3ha1_write(ctx, d, ARRAY_SIZE(d));			\
	} while (0)

/* Level-2 / level-3 "test key" commands unlock the vendor registers. */
#define s6e3ha1_test_key_on(ctx)					\
	do {								\
		s6e3ha1_seq(ctx, 0xf0, 0x5a, 0x5a);			\
		s6e3ha1_seq(ctx, 0xfc, 0x5a, 0x5a);			\
	} while (0)

#define s6e3ha1_test_key_off(ctx)					\
	do {								\
		s6e3ha1_seq(ctx, 0xfc, 0xa5, 0xa5);			\
		s6e3ha1_seq(ctx, 0xf0, 0xa5, 0xa5);			\
	} while (0)

/* Single DSI link, MIC-compressed input, panel self refresh on. */
#define s6e3ha1_interface_setup(ctx)					\
	do {								\
		s6e3ha1_seq(ctx, 0xf2, 0x07, 0x48);			\
		s6e3ha1_seq(ctx, 0xf9, 0x09);				\
		s6e3ha1_seq(ctx, 0xb9, 0x08);				\
	} while (0)

static int s6e3ha1_power_on(struct s6e3ha1 *ctx)
{
	struct device *dev = &ctx->dsi->dev;
	int ret;

	ret = regulator_enable(ctx->vdd3);
	if (ret) {
		dev_err(dev, "failed to enable vdd3: %d\n", ret);
		return ret;
	}

	ret = regulator_enable(ctx->vci);
	if (ret) {
		dev_err(dev, "failed to enable vci: %d\n", ret);
		goto err_vdd3;
	}
	usleep_range(5000, 6000);

	ret = regulator_enable(ctx->vddr);
	if (ret) {
		dev_err(dev, "failed to enable vddr: %d\n", ret);
		goto err_vci;
	}
	msleep(30);	/* power on to LP-11 */

	/* reset is active low: release, pulse, release */
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(1000, 2000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(1000, 2000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(10000, 15000);

	return 0;

err_vci:
	regulator_disable(ctx->vci);
err_vdd3:
	regulator_disable(ctx->vdd3);
	return ret;
}

static void s6e3ha1_power_off(struct s6e3ha1 *ctx)
{
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	regulator_disable(ctx->vddr);
	usleep_range(5000, 6000);
	regulator_disable(ctx->vci);
	regulator_disable(ctx->vdd3);
}

static int s6e3ha1_dcs_read(struct s6e3ha1 *ctx, u8 cmd, u8 *buf, size_t len)
{
	int ret;

	/* without this the panel answers with its 1-byte default */
	ret = mipi_dsi_set_maximum_return_packet_size(ctx->dsi, len);
	if (ret < 0)
		return ret;
	ret = mipi_dsi_dcs_read(ctx->dsi, cmd, buf, len);
	if (ret < 0)
		return ret;
	return ret == len ? 0 : -EIO;
}

/*
 * ID (04h), MTP (C8h) and ELVSS (B6h), as the vendor driver reads them at
 * probe.  They're needed to build the brightness (gamma/AID/ELVSS) tables.
 * Non-fatal: without them the panel runs at its default brightness.
 */
static void s6e3ha1_read_calibration(struct s6e3ha1 *ctx)
{
	struct device *dev = &ctx->dsi->dev;
	int ret;

	ret = s6e3ha1_dcs_read(ctx, MIPI_DCS_GET_DISPLAY_ID, ctx->id,
			       sizeof(ctx->id));
	if (!ret)
		ret = s6e3ha1_dcs_read(ctx, 0xc8, ctx->mtp, sizeof(ctx->mtp));
	if (!ret)
		ret = s6e3ha1_dcs_read(ctx, 0xb6, ctx->elvss, sizeof(ctx->elvss));
	if (ret) {
		dev_warn(dev, "failed to read the panel calibration: %d\n", ret);
		return;
	}

	ctx->calib_valid = true;
	dev_info(dev, "panel id %02x %02x %02x, manufactured %02x%02x\n",
		 ctx->id[0], ctx->id[1], ctx->id[2], ctx->mtp[40], ctx->mtp[41]);
	print_hex_dump(KERN_INFO, "s6e3ha1 mtp: ", DUMP_PREFIX_OFFSET, 16, 1,
		       ctx->mtp, sizeof(ctx->mtp), false);
	print_hex_dump(KERN_INFO, "s6e3ha1 elvss: ", DUMP_PREFIX_OFFSET, 16, 1,
		       ctx->elvss, sizeof(ctx->elvss), false);
}

static int s6e3ha1_init(struct s6e3ha1 *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };
	struct device *dev = &ctx->dsi->dev;
	s6e3ha1_test_key_on(&dsi_ctx);
	/*
	 * TE on (35 00), sent by the vendor driver here, is left out for now:
	 * on this host it was the last command to go out before the link
	 * stopped transmitting (test 3e).  Video mode does not use TE.
	 */
	s6e3ha1_interface_setup(&dsi_ctx);

	s6e3ha1_seq(&dsi_ctx, MIPI_DCS_EXIT_SLEEP_MODE);
	mipi_dsi_msleep(&dsi_ctx, 120);

	/* the vendor driver repeats the interface setup after sleep out */
	s6e3ha1_interface_setup(&dsi_ctx);

	s6e3ha1_seq(&dsi_ctx, 0xbd, 0x85);	/* touch hsync on */
	s6e3ha1_seq(&dsi_ctx, 0xc0, 0x00, 0x0f, 0xd8, 0xd8); /* pentile */
	s6e3ha1_seq(&dsi_ctx, 0xb0, 0x20);	/* global param: 33rd */
	s6e3ha1_seq(&dsi_ctx, 0xfe, 0x08);	/* POC setting */
	s6e3ha1_seq(&dsi_ctx, 0xff, 0x00, 0x00, 0x00, 0x08); /* setup margin */

	/* TODO: gamma / AID / ELVSS / ACL from MTP calibration (brightness) */

	/* the calibration registers need test key F0 unlocked */
	if (!dsi_ctx.accum_err && !ctx->calib_valid)
		s6e3ha1_read_calibration(ctx);

	s6e3ha1_test_key_off(&dsi_ctx);

	if (dsi_ctx.accum_err)
		dev_err(dev, "panel init failed: %d\n", dsi_ctx.accum_err);
	else
		dev_info(dev, "panel init done\n");

	return dsi_ctx.accum_err;
}

static int s6e3ha1_prepare(struct drm_panel *panel)
{
	struct s6e3ha1 *ctx = to_s6e3ha1(panel);
	int ret;

	ret = s6e3ha1_power_on(ctx);
	if (ret)
		return ret;

	ret = s6e3ha1_init(ctx);
	if (ret) {
		s6e3ha1_power_off(ctx);
		return ret;
	}

	return 0;
}

static int s6e3ha1_enable(struct drm_panel *panel)
{
	struct s6e3ha1 *ctx = to_s6e3ha1(panel);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	/* the video stream is running now; give the panel one frame */
	mipi_dsi_msleep(&dsi_ctx, 16);
	s6e3ha1_seq(&dsi_ctx, MIPI_DCS_SET_DISPLAY_ON);

	if (!dsi_ctx.accum_err)
		dev_info(&ctx->dsi->dev, "display on\n");

	return dsi_ctx.accum_err;
}

static int s6e3ha1_disable(struct drm_panel *panel)
{
	struct s6e3ha1 *ctx = to_s6e3ha1(panel);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	mipi_dsi_dcs_set_display_off_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 10);
	mipi_dsi_dcs_enter_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 120);

	return dsi_ctx.accum_err;
}

static int s6e3ha1_unprepare(struct drm_panel *panel)
{
	s6e3ha1_power_off(to_s6e3ha1(panel));
	return 0;
}

/*
 * 1600x2560@60, timings from board-klimt-display.c:
 * HFP 10, HSW 5, HBP 10, VFP 11, VSW 1, VBP 4.
 */
static const struct drm_display_mode s6e3ha1_mode = {
	.clock = 1625 * 2576 * 60 / 1000,
	.hdisplay = 1600,
	.hsync_start = 1600 + 10,
	.hsync_end = 1600 + 10 + 5,
	.htotal = 1600 + 10 + 5 + 10,
	.vdisplay = 2560,
	.vsync_start = 2560 + 11,
	.vsync_end = 2560 + 11 + 1,
	.vtotal = 2560 + 11 + 1 + 4,
	.width_mm = 113,
	.height_mm = 180,
	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
};

static int s6e3ha1_get_modes(struct drm_panel *panel,
			     struct drm_connector *connector)
{
	struct drm_display_mode *mode;

	mode = drm_mode_duplicate(connector->dev, &s6e3ha1_mode);
	if (!mode)
		return -ENOMEM;

	drm_mode_set_name(mode);
	drm_mode_probed_add(connector, mode);
	connector->display_info.width_mm = mode->width_mm;
	connector->display_info.height_mm = mode->height_mm;

	return 1;
}

static const struct drm_panel_funcs s6e3ha1_panel_funcs = {
	.prepare = s6e3ha1_prepare,
	.enable = s6e3ha1_enable,
	.disable = s6e3ha1_disable,
	.unprepare = s6e3ha1_unprepare,
	.get_modes = s6e3ha1_get_modes,
};

static int s6e3ha1_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct s6e3ha1 *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct s6e3ha1, panel,
				   &s6e3ha1_panel_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	ctx->vdd3 = devm_regulator_get(dev, "vdd3");
	if (IS_ERR(ctx->vdd3))
		return dev_err_probe(dev, PTR_ERR(ctx->vdd3), "no vdd3 supply\n");
	ctx->vci = devm_regulator_get(dev, "vci");
	if (IS_ERR(ctx->vci))
		return dev_err_probe(dev, PTR_ERR(ctx->vci), "no vci supply\n");
	ctx->vddr = devm_regulator_get(dev, "vddr");
	if (IS_ERR(ctx->vddr))
		return dev_err_probe(dev, PTR_ERR(ctx->vddr), "no vddr supply\n");

	/* asserted (low) until prepare: the panel stays in reset */
	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "no reset gpio\n");

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_BURST |
			  MIPI_DSI_MODE_VIDEO_NO_HFP |
			  MIPI_DSI_MODE_NO_EOT_PACKET;

	/* the DSI host must be up (LP-11) before we send init commands */
	ctx->panel.prepare_prev_first = true;

	drm_panel_add(&ctx->panel);

	ret = mipi_dsi_attach(dsi);
	if (ret) {
		dev_err(dev, "failed to attach to DSI host: %d\n", ret);
		drm_panel_remove(&ctx->panel);
		return ret;
	}

	return 0;
}

static void s6e3ha1_remove(struct mipi_dsi_device *dsi)
{
	struct s6e3ha1 *ctx = mipi_dsi_get_drvdata(dsi);

	mipi_dsi_detach(dsi);
	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id s6e3ha1_of_match[] = {
	{ .compatible = "samsung,s6e3ha1" },
	{ }
};
MODULE_DEVICE_TABLE(of, s6e3ha1_of_match);

static struct mipi_dsi_driver s6e3ha1_driver = {
	.probe = s6e3ha1_probe,
	.remove = s6e3ha1_remove,
	.driver = {
		.name = "panel-samsung-s6e3ha1",
		.of_match_table = s6e3ha1_of_match,
	},
};
module_mipi_dsi_driver(s6e3ha1_driver);

MODULE_DESCRIPTION("Samsung S6E3HA1 AMOLED DSI panel driver");
MODULE_LICENSE("GPL");
