// SPDX-License-Identifier: GPL-2.0
/*
 * FocalTech FT8756 (Huaxing) 1080x2400 DSI video mode panel driver.
 *
 * Command sequences converted from the downstream atoll panel DT
 * (dsi-panel-ft8756-huaxing-fhd-video.dtsi). HBM/CABC command sets
 * from the downstream DT are not implemented; brightness is driven
 * through the PM6150L WLED backlight (see the "backlight" DT property,
 * handled by the DRM panel core).
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>

#include <drm/drm_mipi_dsi.h>
#include <video/mipi_display.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>

struct ft8756_cmd {
	u8 type;
	const u8 *data;
	size_t len;
	unsigned int delay_ms;
};

struct ft8756_ctx {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct gpio_desc *reset_gpio;
	struct regulator *vddio;
	struct regulator *lab;
	struct regulator *ibb;
	bool prepared;
};

static void ft8756_delay(unsigned int ms)
{
	if (ms < 20)
		usleep_range(ms * 1000, ms * 1000 + 1000);
	else
		msleep(ms);
}

/* mipi_dsi_device_transfer() was removed upstream; call host ops directly. */
static ssize_t ft8756_dsi_transfer(struct mipi_dsi_device *dsi,
				   struct mipi_dsi_msg *msg)
{
	if (!dsi->host->ops->transfer)
		return -ENOSYS;

	return dsi->host->ops->transfer(dsi->host, msg);
}

static int ft8756_send(struct ft8756_ctx *ctx, const struct ft8756_cmd *cmd,
		       bool lp)
{
	struct mipi_dsi_device *dsi = ctx->dsi;
	struct mipi_dsi_msg msg = {
		.channel = dsi->channel,
		.type = cmd->type,
		.tx_len = cmd->len,
		.tx_buf = cmd->data,
	};
	ssize_t ret;

	if (lp)
		msg.flags |= MIPI_DSI_MSG_USE_LPM;

	ret = ft8756_dsi_transfer(dsi, &msg);
	if (ret < 0)
		return ret;

	if (cmd->delay_ms)
		ft8756_delay(cmd->delay_ms);

	return 0;
}

static int ft8756_send_all(struct ft8756_ctx *ctx,
			    const struct ft8756_cmd *cmds, size_t num, bool lp)
{
	size_t i;
	int ret;

	for (i = 0; i < num; i++) {
		ret = ft8756_send(ctx, &cmds[i], lp);
		if (ret < 0)
			return ret;
	}

	return 0;
}

#define FT8756_LONG(data_) { MIPI_DSI_DCS_LONG_WRITE, data_, ARRAY_SIZE(data_), 0 }
static const u8 ft8756_cmd_00_80[] = { 0x00, 0x80 };
static const u8 ft8756_cmd_unlock[] = { 0xFF, 0x87, 0x56, 0x01 };
static const u8 ft8756_cmd_ff[] = { 0xFF, 0x87, 0x56 };
static const u8 ft8756_cmd_cabc1[] = {
	0xCA, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80
};
static const u8 ft8756_cmd_00_90[] = { 0x00, 0x90 };
static const u8 ft8756_cmd_cabc2[] = {
	0xCA, 0xFE, 0xFF, 0x66, 0xF6, 0xFF, 0x66, 0xFB, 0xFF, 0x32
};
static const u8 ft8756_cmd_51_b8[] = { 0x51, 0xB8 };
static const u8 ft8756_cmd_53_24[] = { 0x53, 0x24 };
static const u8 ft8756_cmd_55_00[] = { 0x55, 0x00 };
static const u8 ft8756_cmd_00_b5[] = { 0x00, 0xB5 };
static const u8 ft8756_cmd_ca_04[] = { 0xCA, 0x04 };
static const u8 ft8756_cmd_sleep_out[] = { 0x11, 0x00 };
static const u8 ft8756_cmd_display_on[] = { 0x29, 0x00 };
static const u8 ft8756_cmd_display_off[] = { 0x28, 0x00 };
static const u8 ft8756_cmd_sleep_in[] = { 0x10, 0x00 };
static const u8 ft8756_cmd_00_00[] = { 0x00, 0x00 };
static const u8 ft8756_cmd_lock[] = { 0xF7, 0x5A, 0xA5, 0x95, 0x27 };

static const struct ft8756_cmd ft8756_init_cmds[] = {
	FT8756_LONG(ft8756_cmd_00_80),
	FT8756_LONG(ft8756_cmd_unlock),
	FT8756_LONG(ft8756_cmd_00_80),
	FT8756_LONG(ft8756_cmd_ff),
	{ MIPI_DSI_DCS_SHORT_WRITE_PARAM, ft8756_cmd_00_80,
	  ARRAY_SIZE(ft8756_cmd_00_80), 0 },
	FT8756_LONG(ft8756_cmd_cabc1),
	{ MIPI_DSI_DCS_SHORT_WRITE_PARAM, ft8756_cmd_00_90,
	  ARRAY_SIZE(ft8756_cmd_00_90), 0 },
	FT8756_LONG(ft8756_cmd_cabc2),
	{ MIPI_DSI_DCS_SHORT_WRITE_PARAM, ft8756_cmd_51_b8,
	  ARRAY_SIZE(ft8756_cmd_51_b8), 0 },
	{ MIPI_DSI_DCS_SHORT_WRITE_PARAM, ft8756_cmd_53_24,
	  ARRAY_SIZE(ft8756_cmd_53_24), 0 },
	{ MIPI_DSI_DCS_SHORT_WRITE_PARAM, ft8756_cmd_55_00,
	  ARRAY_SIZE(ft8756_cmd_55_00), 0 },
	FT8756_LONG(ft8756_cmd_00_b5),
	FT8756_LONG(ft8756_cmd_ca_04),
	{ MIPI_DSI_DCS_SHORT_WRITE, ft8756_cmd_sleep_out,
	  ARRAY_SIZE(ft8756_cmd_sleep_out), 90 },
	{ MIPI_DSI_DCS_SHORT_WRITE, ft8756_cmd_display_on,
	  ARRAY_SIZE(ft8756_cmd_display_on), 5 },
};

static const struct ft8756_cmd ft8756_off_cmds[] = {
	{ MIPI_DSI_DCS_SHORT_WRITE, ft8756_cmd_display_off,
	  ARRAY_SIZE(ft8756_cmd_display_off), 10 },
	{ MIPI_DSI_DCS_SHORT_WRITE, ft8756_cmd_sleep_in,
	  ARRAY_SIZE(ft8756_cmd_sleep_in), 150 },
	FT8756_LONG(ft8756_cmd_00_00),
	FT8756_LONG(ft8756_cmd_lock),
};

static void ft8756_reset(struct ft8756_ctx *ctx)
{
	/*
	 * Downstream reset sequence: <1 4>, <0 1>, <1 10> (gpio value,
	 * delay in ms). The DT declares the pin GPIO_ACTIVE_HIGH, so
	 * these are the driven logical values.
	 */
	gpiod_set_value(ctx->reset_gpio, 1);
	ft8756_delay(4);
	gpiod_set_value(ctx->reset_gpio, 0);
	ft8756_delay(1);
	gpiod_set_value(ctx->reset_gpio, 1);
	ft8756_delay(10);
}

static int ft8756_supplies_on(struct ft8756_ctx *ctx)
{
	int ret;

	ret = regulator_set_voltage(ctx->vddio, 1800000, 1904000);
	if (ret < 0)
		return ret;

	ret = regulator_enable(ctx->vddio);
	if (ret < 0)
		return ret;

	/* vddio post-on sleep (downstream supply entries) */
	ft8756_delay(1);

	ret = regulator_set_voltage(ctx->lab, 4600000, 6000000);
	if (ret < 0)
		goto err_vddio;

	ret = regulator_enable(ctx->lab);
	if (ret < 0)
		goto err_vddio;

	/* lab post-on sleep; ibb has no post-on sleep downstream */
	ft8756_delay(3);

	ret = regulator_set_voltage(ctx->ibb, 4600000, 6000000);
	if (ret < 0)
		goto err_lab;

	ret = regulator_enable(ctx->ibb);
	if (ret < 0)
		goto err_lab;

	return 0;

err_lab:
	regulator_disable(ctx->lab);
err_vddio:
	regulator_disable(ctx->vddio);
	return ret;
}

static void ft8756_supplies_off(struct ft8756_ctx *ctx)
{
	regulator_disable(ctx->ibb);
	ft8756_delay(4);
	regulator_disable(ctx->lab);
	ft8756_delay(10);
	regulator_disable(ctx->vddio);
	ft8756_delay(15);
}

static int ft8756_prepare(struct drm_panel *panel)
{
	struct ft8756_ctx *ctx = container_of(panel, struct ft8756_ctx, panel);
	int ret;

	if (ctx->prepared)
		return 0;

	ret = ft8756_supplies_on(ctx);
	if (ret < 0)
		return ret;

	ft8756_reset(ctx);

	/* Init commands are sent in LP mode (downstream dsi_lp_mode). */
	ret = ft8756_send_all(ctx, ft8756_init_cmds,
			      ARRAY_SIZE(ft8756_init_cmds), true);
	if (ret < 0) {
		dev_err(&ctx->dsi->dev, "panel init failed: %d\n", ret);
		ft8756_supplies_off(ctx);
		return ret;
	}

	ctx->prepared = true;

	return 0;
}

static int ft8756_unprepare(struct drm_panel *panel)
{
	struct ft8756_ctx *ctx = container_of(panel, struct ft8756_ctx, panel);

	if (!ctx->prepared)
		return 0;

	gpiod_set_value(ctx->reset_gpio, 0);
	ft8756_supplies_off(ctx);

	ctx->prepared = false;

	return 0;
}

static int ft8756_enable(struct drm_panel *panel)
{
	struct ft8756_ctx *ctx = container_of(panel, struct ft8756_ctx, panel);

	/* Backlight is enabled by the DRM panel core. */
	return ctx->prepared ? 0 : -EINVAL;
}

static int ft8756_disable(struct drm_panel *panel)
{
	struct ft8756_ctx *ctx = container_of(panel, struct ft8756_ctx, panel);
	int ret;

	if (!ctx->prepared)
		return 0;

	/* Power-off commands are sent in HS mode (downstream state). */
	ret = ft8756_send_all(ctx, ft8756_off_cmds,
			      ARRAY_SIZE(ft8756_off_cmds), false);
	if (ret < 0)
		dev_err(&ctx->dsi->dev, "panel power-off failed: %d\n", ret);

	return 0;
}

static int ft8756_get_modes(struct drm_panel *panel,
			     struct drm_connector *connector)
{
	static const struct drm_display_mode mode = {
		.clock = 164823,
		.hdisplay = 1080,
		.hsync_start = 1100,
		.hsync_end = 1104,
		.htotal = 1124,
		.vdisplay = 2400,
		.vsync_start = 2432,
		.vsync_end = 2436,
		.vtotal = 2444,
		.width_mm = 69,
		.height_mm = 154,
	};
	struct drm_display_mode *m;

	m = drm_mode_duplicate(connector->dev, &mode);
	if (!m)
		return -ENOMEM;

	m->type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
	drm_mode_set_name(m);
	drm_mode_probed_add(connector, m);

	return 1;
}

static const struct drm_panel_funcs ft8756_panel_funcs = {
	.prepare = ft8756_prepare,
	.unprepare = ft8756_unprepare,
	.enable = ft8756_enable,
	.disable = ft8756_disable,
	.get_modes = ft8756_get_modes,
};

static int ft8756_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct ft8756_ctx *ctx;
	int ret;

	ctx = devm_kzalloc(dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	dsi->mode_flags = MIPI_DSI_MODE_VIDEO |
			  MIPI_DSI_MODE_VIDEO_SYNC_PULSE;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->lanes = 4;

	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "failed to get reset GPIO\n");

	ctx->vddio = devm_regulator_get(dev, "vddio");
	if (IS_ERR(ctx->vddio))
		return dev_err_probe(dev, PTR_ERR(ctx->vddio),
				     "failed to get vddio regulator\n");

	ctx->lab = devm_regulator_get(dev, "lab");
	if (IS_ERR(ctx->lab))
		return dev_err_probe(dev, PTR_ERR(ctx->lab),
				     "failed to get lab regulator\n");

	ctx->ibb = devm_regulator_get(dev, "ibb");
	if (IS_ERR(ctx->ibb))
		return dev_err_probe(dev, PTR_ERR(ctx->ibb),
				     "failed to get ibb regulator\n");

	drm_panel_init(&ctx->panel, dev, &ft8756_panel_funcs,
		       DRM_MODE_CONNECTOR_DSI);

	ret = drm_panel_of_backlight(&ctx->panel);
	if (ret)
		return ret;

	drm_panel_add(&ctx->panel);

	ret = mipi_dsi_attach(dsi);
	if (ret < 0) {
		drm_panel_remove(&ctx->panel);
		return ret;
	}

	return 0;
}

static int ft8756_remove(struct mipi_dsi_device *dsi)
{
	struct ft8756_ctx *ctx = mipi_dsi_get_drvdata(dsi);

	mipi_dsi_detach(dsi);
	drm_panel_remove(&ctx->panel);

	return 0;
}

static const struct of_device_id ft8756_of_match[] = {
	{ .compatible = "focaltech,ft8756-huaxing" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, ft8756_of_match);

static struct mipi_dsi_driver ft8756_driver = {
	.probe = ft8756_probe,
	.remove = ft8756_remove,
	.driver = {
		.name = "panel-ft8756-huaxing",
		.of_match_table = ft8756_of_match,
	},
};
module_mipi_dsi_driver(ft8756_driver);

MODULE_DESCRIPTION("FocalTech FT8756 Huaxing 1080x2400 DSI panel driver");
MODULE_LICENSE("GPL v2");
