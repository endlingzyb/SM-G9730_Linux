// SPDX-License-Identifier: GPL-2.0-only
// Samsung S6E3HA9 AMOLED DSI panel driver (Galaxy S10 / SM-G9730 beyond1q).
// Initialization sequence derived from the vendor DTBO panel node
// ss_dsi_panel_S6E3HA9_AMB611WE01_WQHD.

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>

#include <video/mipi_display.h>

#include <drm/display/drm_dsc.h>
#include <drm/display/drm_dsc_helper.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

struct s6e3ha9 {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct drm_dsc_config dsc;
	struct gpio_desc *reset_gpio;
	struct regulator_bulk_data *supplies;
	struct backlight_device *bl;
	bool prepared;
	bool display_off;
};

static const struct regulator_bulk_data s6e3ha9_supplies[] = {
	{ .supply = "vdd3" },
	{ .supply = "vddr" },
	{ .supply = "vci" },
};

static inline struct s6e3ha9 *to_s6e3ha9(struct drm_panel *panel)
{
	return container_of(panel, struct s6e3ha9, panel);
}

static void s6e3ha9_reset(struct s6e3ha9 *priv)
{
	/* Reset is active low (GPIO_ACTIVE_LOW in DT). */
	gpiod_set_value_cansleep(priv->reset_gpio, 1);
	usleep_range(2000, 3000);
	gpiod_set_value_cansleep(priv->reset_gpio, 0);
	usleep_range(5000, 6000);
}

static int s6e3ha9_on(struct s6e3ha9 *priv)
{
	struct mipi_dsi_device *dsi = priv->dsi;
	struct mipi_dsi_multi_context ctx = { .dsi = dsi };

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	mipi_dsi_dcs_write_seq_multi(&ctx, 0x9f, 0xa5, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_compression_mode_multi(&ctx, true);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf2, 0x13);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);
	mipi_dsi_dcs_exit_sleep_mode_multi(&ctx);
	mipi_dsi_msleep(&ctx, 10);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf2, 0x13);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x2a, 0x00, 0x00, 0x05, 0x9f);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x2b, 0x00, 0x00, 0x0b, 0xdf);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xba, 0x01);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x35, 0x00);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xed, 0x04, 0x4c);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xfc, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xc5, 0x0d, 0x10, 0xb4, 0x3e, 0x01);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xfc, 0xa5, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb9, 0x00, 0xb0, 0x91, 0x09, 0x00,
				     0x00, 0x00, 0x11, 0x03);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb0, 0x04, 0xf6);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf6, 0x43);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x86, 0x01, 0x08, 0x10, 0x21, 0x11,
				     0x42, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
				     0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xe1, 0x05, 0x3f, 0x3f, 0x00, 0x00,
				     0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x3f,
				     0x00, 0x00, 0x00, 0x00, 0x05, 0x9f, 0x00, 0x5f,
				     0x00, 0x00, 0x00, 0x60, 0x05, 0x9f, 0x00, 0xc4,
				     0x00, 0x00, 0x00, 0xc5, 0x05, 0x9f, 0x0a, 0xcf,
				     0x00, 0x00, 0x0a, 0xd0, 0x05, 0x9f, 0x0b, 0x8f,
				     0x04, 0x24, 0x00, 0xa9, 0x04, 0x4b, 0x00, 0xcb,
				     0x04, 0x24, 0x00, 0xa9, 0x04, 0x4b, 0x00, 0xcb);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb0, 0x95, 0xb1);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb1, 0x00, 0x01, 0x00, 0x01, 0x00,
				     0x00);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb0, 0x06, 0xb1);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb1, 0x01, 0xaf, 0x00, 0x54, 0x68,
				     0xcc, 0x78, 0x30, 0xcc, 0x64, 0xff);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb0, 0x02, 0x96);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x96, 0x53, 0xff);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xca, 0x2a, 0x00, 0x00, 0x00, 0x80,
				     0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80,
				     0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80,
				     0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80,
				     0x80, 0x80, 0x80, 0x80, 0x44, 0x40, 0x00);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb1, 0x00, 0x14);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb5, 0x19, 0xdc, 0x16);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb0, 0x38, 0xb5);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xb5, 0x14);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf4, 0xeb, 0x23);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf7, 0x03);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x9f, 0x5a, 0x5a);

	return ctx.accum_err;
}

static int s6e3ha9_off(struct s6e3ha9 *priv)
{
	struct mipi_dsi_device *dsi = priv->dsi;
	struct mipi_dsi_multi_context ctx = { .dsi = dsi };

	mipi_dsi_dcs_write_seq_multi(&ctx, 0x9f, 0xa5, 0xa5);
	mipi_dsi_dcs_set_display_off_multi(&ctx);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x9f, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0x5a, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xe2, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0xf0, 0xa5, 0xa5);
	mipi_dsi_msleep(&ctx, 20);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x9f, 0xa5, 0xa5);
	mipi_dsi_dcs_enter_sleep_mode_multi(&ctx);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x9f, 0x5a, 0x5a);
	mipi_dsi_msleep(&ctx, 160);

	return ctx.accum_err;
}

static int s6e3ha9_bl_update_status(struct backlight_device *bl)
{
	struct s6e3ha9 *priv = bl_get_data(bl);
	struct mipi_dsi_device *dsi = priv->dsi;
	struct mipi_dsi_multi_context ctx = { .dsi = dsi };
	u16 brightness = backlight_get_brightness(bl);
	bool turning_off = !brightness && !priv->display_off;
	bool turning_on = brightness && priv->display_off;

	if (!priv->prepared)
		return 0;

	/*
	 * S6E3HA9 requires its vendor level-2 key (0x9f a5 a5) around panel
	 * state commands and expects them in LP mode.  Sending DCS 0x28 in HS
	 * mode without the key returns success but is silently ignored by the
	 * panel (observed: brightness=0 while drm_log kept scanning out).
	 */
	dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x9f, 0xa5, 0xa5);
	if (!brightness) {
		mipi_dsi_dcs_set_display_off_multi(&ctx);
	} else {
		if (turning_on)
			mipi_dsi_dcs_set_display_on_multi(&ctx);
		mipi_dsi_dcs_set_display_brightness_multi(&ctx, brightness);
	}
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x9f, 0x5a, 0x5a);

	if (ctx.accum_err)
		return ctx.accum_err;

	if (turning_off) {
		priv->display_off = true;
		dev_info(&priv->dsi->dev, "display off (brightness 0, DCS 0x28 LP+unlock)\n");
	} else if (turning_on) {
		priv->display_off = false;
		dev_info(&priv->dsi->dev, "display on\n");
	}
	return 0;
}
static int s6e3ha9_bl_get_brightness(struct backlight_device *bl)
{
	return backlight_get_brightness(bl);
}

static const struct backlight_ops s6e3ha9_bl_ops = {
	.update_status = s6e3ha9_bl_update_status,
	.get_brightness = s6e3ha9_bl_get_brightness,
};

static int s6e3ha9_prepare(struct drm_panel *panel)
{
	struct s6e3ha9 *priv = to_s6e3ha9(panel);
	struct mipi_dsi_device *dsi = priv->dsi;
	struct mipi_dsi_multi_context ctx = { .dsi = dsi };
	struct drm_dsc_picture_parameter_set pps;
	int ret;

	ret = regulator_bulk_enable(ARRAY_SIZE(s6e3ha9_supplies), priv->supplies);
	if (ret < 0)
		return ret;

	/* Vendor DT: qcom,supply-post-on-sleep = 10ms for vci. */
	usleep_range(10000, 11000);
	s6e3ha9_reset(priv);

	ret = s6e3ha9_on(priv);
	if (ret < 0) {
		gpiod_set_value_cansleep(priv->reset_gpio, 1);
		goto err_regulators;
	}

	drm_dsc_pps_payload_pack(&pps, &priv->dsc);

	mipi_dsi_dcs_write_seq_multi(&ctx, 0x9f, 0xa5, 0xa5);
	mipi_dsi_picture_parameter_set_multi(&ctx, &pps);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x9f, 0x5a, 0x5a);
	mipi_dsi_msleep(&ctx, 28);

	if (ctx.accum_err) {
		ret = ctx.accum_err;
		gpiod_set_value_cansleep(priv->reset_gpio, 1);
		goto err_regulators;
	}

	priv->prepared = true;
	priv->display_off = true;
	return 0;

err_regulators:
	regulator_bulk_disable(ARRAY_SIZE(s6e3ha9_supplies), priv->supplies);
	return ret;
}

static int s6e3ha9_enable(struct drm_panel *panel)
{
	struct s6e3ha9 *priv = to_s6e3ha9(panel);
	struct mipi_dsi_multi_context ctx = { .dsi = priv->dsi };
	u16 brightness = priv->bl ? backlight_get_brightness(priv->bl) : 0;

	mipi_dsi_dcs_write_seq_multi(&ctx, 0x9f, 0xa5, 0xa5);
	mipi_dsi_dcs_set_display_on_multi(&ctx);
	mipi_dsi_dcs_write_seq_multi(&ctx, 0x9f, 0x5a, 0x5a);
	if (brightness)
		mipi_dsi_dcs_set_display_brightness_multi(&ctx, brightness);
	if (!ctx.accum_err)
		priv->display_off = false;

	return ctx.accum_err;
}

static int s6e3ha9_disable(struct drm_panel *panel)
{
	struct s6e3ha9 *priv = to_s6e3ha9(panel);
	int ret;

	priv->prepared = false;
	ret = s6e3ha9_off(priv);
	if (!ret)
		priv->display_off = true;
	return ret;
}

static int s6e3ha9_unprepare(struct drm_panel *panel)
{
	struct s6e3ha9 *priv = to_s6e3ha9(panel);

	priv->prepared = false;
	priv->display_off = true;
	gpiod_set_value_cansleep(priv->reset_gpio, 1);
	regulator_bulk_disable(ARRAY_SIZE(s6e3ha9_supplies), priv->supplies);

	return 0;
}

static const struct drm_display_mode s6e3ha9_mode = {
	.clock = (1440 + 44 + 104 + 112) * (3040 + 82 + 124 + 124) * 60 / 1000,
	.hdisplay = 1440,
	.hsync_start = 1440 + 112,
	.hsync_end = 1440 + 112 + 44,
	.htotal = 1440 + 112 + 44 + 104,
	.vdisplay = 3040,
	.vsync_start = 3040 + 124,
	.vsync_end = 3040 + 124 + 82,
	.vtotal = 3040 + 124 + 82 + 124,
	.width_mm = 66,
	.height_mm = 140,
	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
};

static int s6e3ha9_get_modes(struct drm_panel *panel,
			     struct drm_connector *connector)
{
	return drm_connector_helper_get_modes_fixed(connector, &s6e3ha9_mode);
}

static const struct drm_panel_funcs s6e3ha9_panel_funcs = {
	.prepare = s6e3ha9_prepare,
	.unprepare = s6e3ha9_unprepare,
	.enable = s6e3ha9_enable,
	.disable = s6e3ha9_disable,
	.get_modes = s6e3ha9_get_modes,
};

static int s6e3ha9_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct s6e3ha9 *priv;
	int ret;

	priv = devm_drm_panel_alloc(dev, struct s6e3ha9, panel,
				    &s6e3ha9_panel_funcs,
				    DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(priv))
		return PTR_ERR(priv);

	ret = devm_regulator_bulk_get_const(dev, ARRAY_SIZE(s6e3ha9_supplies),
					    s6e3ha9_supplies,
					    &priv->supplies);
	if (ret < 0)
		return dev_err_probe(dev, ret, "failed to get regulators\n");

	priv->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(priv->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(priv->reset_gpio),
				     "failed to get reset-gpios\n");

	priv->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, priv);

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_CLOCK_NON_CONTINUOUS |
			  MIPI_DSI_MODE_VIDEO_NO_HFP |
			  MIPI_DSI_MODE_VIDEO_NO_HBP |
			  MIPI_DSI_MODE_VIDEO_NO_HSA |
			  MIPI_DSI_MODE_NO_EOT_PACKET;

	priv->panel.prepare_prev_first = true;

	priv->dsc.dsc_version_major = 1;
	priv->dsc.dsc_version_minor = 1;
	priv->dsc.slice_height = 40;
	priv->dsc.slice_width = 720;
	priv->dsc.slice_count = 2;
	priv->dsc.bits_per_component = 8;
	priv->dsc.bits_per_pixel = 8 << 4; /* 4 fractional bits */
	priv->dsc.block_pred_enable = true;
	priv->dsc.pic_width = 1440;
	priv->dsc.pic_height = 3040;
	dsi->dsc = &priv->dsc;

	{
		const struct backlight_properties props = {
			.type = BACKLIGHT_RAW,
			.max_brightness = 255,
			.brightness = 128,
			.power = BACKLIGHT_POWER_ON,
		};

		priv->bl = devm_backlight_device_register(dev, "panel",
							  dev, priv,
							  &s6e3ha9_bl_ops,
							  &props);
		if (IS_ERR(priv->bl))
			return dev_err_probe(dev, PTR_ERR(priv->bl),
					     "failed to register backlight\n");
		priv->panel.backlight = priv->bl;
	}

	drm_panel_add(&priv->panel);

	ret = mipi_dsi_attach(dsi);
	if (ret < 0) {
		drm_panel_remove(&priv->panel);
		return ret;
	}

	return 0;
}

static void s6e3ha9_remove(struct mipi_dsi_device *dsi)
{
	struct s6e3ha9 *priv = mipi_dsi_get_drvdata(dsi);

	mipi_dsi_detach(dsi);
	drm_panel_remove(&priv->panel);
}

static const struct of_device_id s6e3ha9_of_match[] = {
	{ .compatible = "samsung,s6e3ha9" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, s6e3ha9_of_match);

static struct mipi_dsi_driver s6e3ha9_driver = {
	.probe = s6e3ha9_probe,
	.remove = s6e3ha9_remove,
	.driver = {
		.name = "panel-s6e3ha9",
		.of_match_table = s6e3ha9_of_match,
	},
};
module_mipi_dsi_driver(s6e3ha9_driver);

MODULE_DESCRIPTION("DRM driver for Samsung S6E3HA9 AMOLED DSI panel");
MODULE_LICENSE("GPL");