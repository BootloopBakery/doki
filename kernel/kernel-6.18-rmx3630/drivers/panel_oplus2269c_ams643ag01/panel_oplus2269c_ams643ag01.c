// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung AMS643AG01 6.4" 1080x2400 60/90Hz CMD-mode AMOLED panel driver
 * Ported to Linux 6.18 GKI DDK (mediatek_drm_v2 / mtk_panel_ext)
 * for realme 10 4G (RMX3630 / oplus2269C, MediaTek MT6789).
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_graph.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>

#include <drm/drm_connector.h>
#include <drm/drm_device.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>

#include <video/mipi_display.h>

#include <mindone/dsi-panel-select.h>
#include "mtk_panel_ext.h"
#include "wl2868c.h"

#define BRIGHTNESS_MIN_VISIBLE	4
#define BRIGHTNESS_MAX		4095
#define BRIGHTNESS_HALF		2047
#define REGFLAG_CMD		0xfffa
#define REGFLAG_UDELAY		0xfffb
#define REGFLAG_DELAY		0xfffc
#define REGFLAG_END_OF_TABLE	0xfffd

enum ams643_mode_id {
	FHD_SDC60 = 0,
	FHD_SDC90 = 1,
};

struct ams643_lcm {
	struct device *dev;
	struct drm_panel panel;
	struct backlight_device *backlight;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *bias_gpio;
	struct drm_display_mode *cur_mode;

	bool prepared;
	bool enabled;
	bool power_on;
	bool hbm_en;
	bool hbm_wait;
	bool aod_state;
	bool flag_hbm;
	bool backlight_set;
	unsigned int esd_brightness;
	unsigned int gate_ic;
	int error;
};

struct lcm_setting_table {
	unsigned int cmd;
	unsigned char count;
	unsigned char para_list[32];
};

static inline struct ams643_lcm *panel_to_lcm(struct drm_panel *panel)
{
	return container_of(panel, struct ams643_lcm, panel);
}

static void lcm_dcs_write(struct ams643_lcm *ctx, const void *data, size_t len)
{
	struct mipi_dsi_device *dsi = to_mipi_dsi_device(ctx->dev);
	const u8 *addr = data;
	ssize_t ret;

	if (ctx->error < 0)
		return;

	if (addr[0] < 0xb0)
		ret = mipi_dsi_dcs_write_buffer(dsi, data, len);
	else
		ret = mipi_dsi_generic_write(dsi, data, len);
	if (ret < 0) {
		dev_err(ctx->dev, "ams643ag01: DSI write err %zd (cmd 0x%02x)\n",
			ret, addr[0]);
		ctx->error = ret;
	}
}

#define lcm_dcs_write_seq_static(ctx, seq...) \
	do { \
		static const u8 d[] = { seq }; \
		lcm_dcs_write(ctx, d, ARRAY_SIZE(d)); \
	} while (0)

static int get_mode_enum(const struct drm_display_mode *m)
{
	if (!m)
		return FHD_SDC90;
	return drm_mode_vrefresh(m) == 60 ? FHD_SDC60 : FHD_SDC90;
}

static const struct lcm_setting_table lcm_normal_to_aod[] = {
	{ REGFLAG_CMD, 1, { 0x28 } },
	{ REGFLAG_DELAY, 34, {} },
	{ REGFLAG_CMD, 3, { 0xf0, 0x5a, 0x5a } },
	{ REGFLAG_CMD, 2, { 0x91, 0x01 } },
	{ REGFLAG_CMD, 2, { 0x53, 0x24 } },
	{ REGFLAG_CMD, 2, { 0xbb, 0x1d } },
	{ REGFLAG_CMD, 3, { 0xf0, 0xa5, 0xa5 } },
	{ REGFLAG_CMD, 3, { 0xf0, 0x5a, 0x5a } },
	{ REGFLAG_CMD, 2, { 0x5d, 0x00 } },
	{ REGFLAG_CMD, 2, { 0x62, 0x01 } },
	{ REGFLAG_CMD, 3, { 0xf0, 0xa5, 0xa5 } },
	{ REGFLAG_END_OF_TABLE, 0, {} }
};

static const struct lcm_setting_table lcm_aod_to_normal[] = {
	{ REGFLAG_CMD, 3, { 0xf0, 0x5a, 0x5a } },
	{ REGFLAG_CMD, 5, { 0xbb, 0x11, 0x0c, 0x50, 0x10 } },
	{ REGFLAG_CMD, 3, { 0xf0, 0xa5, 0xa5 } },
	{ REGFLAG_CMD, 3, { 0xf0, 0x5a, 0x5a } },
	{ REGFLAG_CMD, 2, { 0x91, 0x02 } },
	{ REGFLAG_CMD, 2, { 0x53, 0x20 } },
	{ REGFLAG_CMD, 3, { 0xf0, 0xa5, 0xa5 } },
	{ REGFLAG_END_OF_TABLE, 0, {} }
};

static const struct lcm_setting_table lcm_hbm_on_seq[] = {
	{ REGFLAG_CMD, 3, { 0xf0, 0x5a, 0x5a } },
	{ REGFLAG_CMD, 2, { 0x53, 0xe0 } },
	{ REGFLAG_CMD, 3, { 0x51, 0x0f, 0xff } },
	{ REGFLAG_CMD, 3, { 0xf0, 0xa5, 0xa5 } },
	{ REGFLAG_END_OF_TABLE, 0, {} }
};

static void lcm_push_table(const struct lcm_setting_table *tbl, void *dsi,
			   dcs_write_gce cb, void *handle)
{
	unsigned int i;

	for (i = 0; tbl[i].cmd != REGFLAG_END_OF_TABLE; i++) {
		switch (tbl[i].cmd) {
		case REGFLAG_DELAY:
			msleep(tbl[i].count);
			break;
		case REGFLAG_UDELAY:
			udelay(tbl[i].count);
			break;
		default:
			cb(dsi, handle, (void *)tbl[i].para_list, tbl[i].count);
			break;
		}
	}
}

static void lcm_panel_init(struct ams643_lcm *ctx)
{
	int mode_id = get_mode_enum(ctx->cur_mode);

	/* DSC 1.1 PPS table for 1080x2400, 2 slices/line (540x30) */
	lcm_dcs_write_seq_static(ctx, 0x9e,
		0x11, 0x00, 0x00, 0x89, 0x30, 0x80, 0x09, 0x60, 0x04, 0x38,
		0x00, 0x1e, 0x02, 0x1c, 0x02, 0x1c, 0x02, 0x00, 0x02, 0x0e,
		0x00, 0x20, 0x02, 0xe3, 0x00, 0x07, 0x00, 0x0c, 0x03, 0x50,
		0x03, 0x64, 0x18, 0x00, 0x10, 0xf0, 0x03, 0x0c, 0x20, 0x00,
		0x06, 0x0b, 0x0b, 0x33, 0x0e, 0x1c, 0x2a, 0x38, 0x46, 0x54,
		0x62, 0x69, 0x70, 0x77, 0x79, 0x7b, 0x7d, 0x7e, 0x01, 0x02,
		0x01, 0x00, 0x09, 0x40, 0x09, 0xbe, 0x19, 0xfc, 0x19, 0xfa,
		0x19, 0xf8, 0x1a, 0x38, 0x1a, 0x78, 0x1a, 0xb6, 0x2a, 0xf6,
		0x2b, 0x34, 0x2b, 0x74, 0x3b, 0x74, 0x6b, 0xf4, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00);
	lcm_dcs_write_seq_static(ctx, 0xc2, 0x14);
	lcm_dcs_write_seq_static(ctx, 0x9d, 0x01);

	/* Sleep out */
	lcm_dcs_write_seq_static(ctx, 0x11);
	msleep(120);

	/* TE vsync on */
	lcm_dcs_write_seq_static(ctx, 0x35, 0x00);
	lcm_dcs_write_seq_static(ctx, 0x44, 0x09, 0x60);

	/* CASET / PASET (1080x2400) */
	lcm_dcs_write_seq_static(ctx, 0x2a, 0x00, 0x00, 0x04, 0x37);
	lcm_dcs_write_seq_static(ctx, 0x2b, 0x00, 0x00, 0x09, 0x5f);

	/* FQ CON */
	lcm_dcs_write_seq_static(ctx, 0xf0, 0x5a, 0x5a);
	lcm_dcs_write_seq_static(ctx, 0xb0, 0x27, 0xf2);
	lcm_dcs_write_seq_static(ctx, 0xf2, 0x00);
	lcm_dcs_write_seq_static(ctx, 0xf0, 0xa5, 0xa5);

	/* Refresh rate: 60Hz (0x00) or 90Hz (0x08) */
	lcm_dcs_write_seq_static(ctx, 0xf0, 0x5a, 0x5a);
	if (mode_id == FHD_SDC60)
		lcm_dcs_write_seq_static(ctx, 0x60, 0x00, 0x00);
	else
		lcm_dcs_write_seq_static(ctx, 0x60, 0x08, 0x00);
	lcm_dcs_write_seq_static(ctx, 0xf7, 0x0f);
	lcm_dcs_write_seq_static(ctx, 0xf0, 0xa5, 0xa5);

	/* ELVSS offset */
	lcm_dcs_write_seq_static(ctx, 0xf0, 0x5a, 0x5a);
	lcm_dcs_write_seq_static(ctx, 0xb0, 0xb4, 0x63);
	lcm_dcs_write_seq_static(ctx, 0x63,
		0xea, 0xfe, 0xdf, 0xf0, 0xff, 0x3f, 0xf6, 0xff, 0x9f, 0xfc, 0xff);
	lcm_dcs_write_seq_static(ctx, 0xf0, 0xa5, 0xa5);

	/* Dimming on, HBM off */
	lcm_dcs_write_seq_static(ctx, 0xf0, 0x5a, 0x5a);
	lcm_dcs_write_seq_static(ctx, 0xb0, 0x91, 0x63);
	lcm_dcs_write_seq_static(ctx, 0x63, 0x30);
	lcm_dcs_write_seq_static(ctx, 0x53, 0x20);
	lcm_dcs_write_seq_static(ctx, 0xf0, 0xa5, 0xa5);

	/* Vivid DCI-P3 seed calibration (seed_mode=100 / lcm_seed_mode2) */
	lcm_dcs_write_seq_static(ctx, 0xf0, 0x5a, 0x5a);
	lcm_dcs_write_seq_static(ctx, 0x72, 0x2c, 0x21, 0x00);
	lcm_dcs_write_seq_static(ctx, 0xf8, 0x00);
	lcm_dcs_write_seq_static(ctx, 0xf0, 0x5a, 0x5a);
	lcm_dcs_write_seq_static(ctx, 0x5d, 0x00);
	lcm_dcs_write_seq_static(ctx, 0x62, 0x01);
	lcm_dcs_write_seq_static(ctx, 0xb0, 0x2b, 0x62);
	lcm_dcs_write_seq_static(ctx, 0x62,
		0xd8, 0x00, 0x04, 0x00, 0xff, 0x02, 0x00,
		0x00, 0xff, 0x18, 0xff, 0xe4, 0xfb, 0x00,
		0xf0, 0xf6, 0xea, 0x01, 0xff, 0xff, 0xff);
	lcm_dcs_write_seq_static(ctx, 0xf0, 0xa5, 0xa5);
	lcm_dcs_write_seq_static(ctx, 0x72, 0x2c, 0x01, 0x00);
	lcm_dcs_write_seq_static(ctx, 0xf0, 0xa5, 0xa5);

	msleep(20);
	/*
	 * Restore brightness on cold boot (before userspace Lights HAL runs)
	 * and on ESD recovery while keeping sleep->wake dark until Lights HAL
	 * applies the requested level.
	 */
	{
		unsigned int bl = ctx->backlight_set ? ctx->esd_brightness
						     : BRIGHTNESS_HALF;

		if (bl > 0) {
			u8 bl_cmd[3] = { 0x51, (bl >> 8) & 0x0f, bl & 0xff };

			if (bl > BRIGHTNESS_HALF)
				lcm_dcs_write_seq_static(ctx, 0x53, 0xe0);
			lcm_dcs_write(ctx, bl_cmd, sizeof(bl_cmd));
		}
	}
	/* Display on */
	lcm_dcs_write_seq_static(ctx, 0x29);
}

static int lcm_disable(struct drm_panel *panel)
{
	struct ams643_lcm *ctx = panel_to_lcm(panel);

	if (!ctx->enabled)
		return 0;

	if (ctx->backlight) {
		ctx->backlight->props.power = FB_BLANK_POWERDOWN;
		backlight_update_status(ctx->backlight);
	}
	ctx->enabled = false;
	return 0;
}

static int lcm_panel_poweron(struct drm_panel *panel)
{
	struct ams643_lcm *ctx = panel_to_lcm(panel);

	if (ctx->prepared || ctx->power_on)
		return 0;

	if (ctx->bias_gpio)
		gpiod_set_value_cansleep(ctx->bias_gpio, 1);
	msleep(5);
	wl2868c_set_ldo_enable(LDO3, 3000);
	msleep(5);
	if (ctx->reset_gpio) {
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);
		msleep(5);
		gpiod_set_value_cansleep(ctx->reset_gpio, 0);
		msleep(5);
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);
		msleep(15);
	} else {
		msleep(15);
	}
	ctx->power_on = true;
	return 0;
}

static int lcm_panel_poweroff(struct drm_panel *panel)
{
	struct ams643_lcm *ctx = panel_to_lcm(panel);

	if (ctx->prepared || !ctx->power_on)
		return 0;

	usleep_range(5000, 5500);
	if (ctx->reset_gpio)
		gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	msleep(5);
	if (ctx->bias_gpio)
		gpiod_set_value_cansleep(ctx->bias_gpio, 0);
	msleep(5);
	wl2868c_set_ldo_disable(LDO3);
	msleep(15);
	ctx->power_on = false;
	return 0;
}

static int lcm_unprepare(struct drm_panel *panel)
{
	struct ams643_lcm *ctx = panel_to_lcm(panel);

	if (!ctx->prepared)
		return 0;

	ctx->error = 0;
	lcm_dcs_write_seq_static(ctx, 0xf0, 0x5a, 0x5a);
	lcm_dcs_write_seq_static(ctx, 0xb0, 0x0a, 0xb5);
	lcm_dcs_write_seq_static(ctx, 0xb5, 0x48, 0x60, 0x00, 0x00, 0x03);
	lcm_dcs_write_seq_static(ctx, 0xf0, 0xa5, 0xa5);
	lcm_dcs_write_seq_static(ctx, 0x28);
	msleep(10);
	lcm_dcs_write_seq_static(ctx, 0x10);
	msleep(120);

	ctx->error = 0;
	ctx->prepared = false;
	ctx->hbm_en = false;
	ctx->flag_hbm = false;
	ctx->aod_state = false;
	return 0;
}

static int lcm_prepare(struct drm_panel *panel)
{
	struct ams643_lcm *ctx = panel_to_lcm(panel);
	int ret = 0;
	int attempt;

	if (ctx->prepared)
		return 0;

	for (attempt = 0; attempt < 2; attempt++) {
		ctx->aod_state = false;
		ctx->error = 0;

		if (!ctx->power_on)
			lcm_panel_poweron(panel);

		lcm_panel_init(ctx);
		ret = ctx->error;
		if (ret == 0) {
			ctx->prepared = true;
			return 0;
		}

		dev_warn(ctx->dev,
			 "ams643ag01: init failed (%d) on attempt %d, cycling rails\n",
			 ret, attempt + 1);
		ctx->error = 0;
		if (attempt == 0) {
			lcm_panel_poweroff(panel);
			msleep(15);
		}
	}

	return ret;
}

static int lcm_enable(struct drm_panel *panel)
{
	struct ams643_lcm *ctx = panel_to_lcm(panel);

	if (ctx->enabled)
		return 0;

	if (ctx->backlight) {
		ctx->backlight->props.power = FB_BLANK_UNBLANK;
		backlight_update_status(ctx->backlight);
	}
	ctx->enabled = true;
	return 0;
}

static const struct drm_display_mode mode_60hz = {
	.clock = 163070,
	.hdisplay = 1080,
	.hsync_start = 1080 + 10,
	.hsync_end = 1080 + 10 + 24,
	.htotal = 1080 + 10 + 24 + 10,
	.vdisplay = 2400,
	.vsync_start = 2400 + 8,
	.vsync_end = 2400 + 8 + 4,
	.vtotal = 2400 + 8 + 4 + 6,
};

static const struct drm_display_mode mode_90hz = {
	.clock = 243734,
	.hdisplay = 1080,
	.hsync_start = 1080 + 8,
	.hsync_end = 1080 + 8 + 24,
	.htotal = 1080 + 8 + 24 + 8,
	.vdisplay = 2400,
	.vsync_start = 2400 + 8,
	.vsync_end = 2400 + 8 + 4,
	.vtotal = 2400 + 8 + 4 + 6,
};

#define AMS643_DSC_PARAMS { \
	.enable = 1, \
	.ver = 17, \
	.slice_mode = 1, \
	.rgb_swap = 0, \
	.dsc_cfg = 34, \
	.rct_on = 1, \
	.bit_per_channel = 8, \
	.dsc_line_buf_depth = 9, \
	.bp_enable = 1, \
	.bit_per_pixel = 128, \
	.pic_height = 2400, \
	.pic_width = 1080, \
	.slice_height = 30, \
	.slice_width = 540, \
	.chunk_size = 540, \
	.xmit_delay = 512, \
	.dec_delay = 526, \
	.scale_value = 32, \
	.increment_interval = 739, \
	.decrement_interval = 7, \
	.line_bpg_offset = 12, \
	.nfl_bpg_offset = 848, \
	.slice_bpg_offset = 868, \
	.initial_offset = 6144, \
	.final_offset = 4336, \
	.flatness_minqp = 3, \
	.flatness_maxqp = 12, \
	.rc_model_size = 8192, \
	.rc_edge_factor = 6, \
	.rc_quant_incr_limit0 = 11, \
	.rc_quant_incr_limit1 = 11, \
	.rc_tgt_offset_hi = 3, \
	.rc_tgt_offset_lo = 3, \
}

static struct mtk_panel_params ext_params_60hz = {
	.pll_clk = 299,
	.data_rate = 598,
	.cust_esd_check = 0,
	.esd_check_enable = 0,
	.lcm_esd_check_table[0] = {
		.cmd = 0x0a, .count = 1, .para_list[0] = 0x9d, .mask_list[0] = 0x9d,
	},
	.lcm_esd_check_table[1] = {
		.cmd = 0x0e, .count = 1, .para_list[0] = 0x80,
	},
	.lcm_esd_check_table[2] = {
		.cmd = 0x05, .count = 1, .para_list[0] = 0x00,
	},
	.skip_unnecessary_switch = true,
	.output_mode = MTK_PANEL_DSC_SINGLE_PORT,
	.dsc_params = AMS643_DSC_PARAMS,
	.physical_width_um = 67000,
	.physical_height_um = 149000,
	.hbm_en_time = 1,
	.hbm_dis_time = 0,
	.dyn_fps = {
		.switch_en = 1,
		.vact_timing_fps = 60,
	},
	.dyn = {
		.switch_en = 1,
		.pll_clk = 296,
		.data_rate = 592,
	},
};

static struct mtk_panel_params ext_params_90hz = {
	.pll_clk = 299,
	.data_rate = 598,
	.cust_esd_check = 0,
	.esd_check_enable = 0,
	.lcm_esd_check_table[0] = {
		.cmd = 0x0a, .count = 1, .para_list[0] = 0x9d, .mask_list[0] = 0x9d,
	},
	.lcm_esd_check_table[1] = {
		.cmd = 0x0e, .count = 1, .para_list[0] = 0x80,
	},
	.lcm_esd_check_table[2] = {
		.cmd = 0x05, .count = 1, .para_list[0] = 0x00,
	},
	.skip_unnecessary_switch = true,
	.output_mode = MTK_PANEL_DSC_SINGLE_PORT,
	.dsc_params = AMS643_DSC_PARAMS,
	.physical_width_um = 67000,
	.physical_height_um = 149000,
	.hbm_en_time = 1,
	.hbm_dis_time = 0,
	.dyn_fps = {
		.switch_en = 1,
		.vact_timing_fps = 90,
	},
	.dyn = {
		.switch_en = 1,
		.pll_clk = 296,
		.data_rate = 592,
	},
};

static struct drm_display_mode *get_mode_by_id(struct drm_connector *connector,
					       unsigned int mode_idx)
{
	struct drm_display_mode *m;
	unsigned int i = 0;

	list_for_each_entry(m, &connector->modes, head) {
		if (i == mode_idx)
			return m;
		i++;
	}
	return NULL;
}

static int panel_ext_reset(struct drm_panel *panel, int on)
{
	struct ams643_lcm *ctx = panel_to_lcm(panel);

	if (on == 2)
		return lcm_panel_poweron(panel);
	if (on == 3)
		return lcm_panel_poweroff(panel);

	if (ctx->reset_gpio)
		gpiod_set_value_cansleep(ctx->reset_gpio, on);
	return 0;
}

static int panel_ata_check(struct drm_panel *panel)
{
	struct ams643_lcm *ctx = panel_to_lcm(panel);
	struct mipi_dsi_device *dsi = to_mipi_dsi_device(ctx->dev);
	u8 data[3] = { 0 };
	ssize_t ret;

	ret = mipi_dsi_dcs_read(dsi, 0x04, data, sizeof(data));
	if (ret < 0)
		return 0;
	return 1;
}

static struct ams643_lcm *g_ams643_ctx;

static int lcm_setbacklight_cmdq(void *dsi, dcs_write_gce cb, void *handle,
				 unsigned int level)
{
	u8 bl_tb0[3] = { 0x51, 0x03, 0xff };
	u8 bl_tb1[2] = { 0x53, 0x20 };
	u8 disp_on[1] = { 0x29 };
	struct ams643_lcm *ctx = g_ams643_ctx;

	if (!cb)
		return -EINVAL;

	if (level > BRIGHTNESS_MAX)
		level = BRIGHTNESS_MAX;
	if (level > BRIGHTNESS_HALF && level < 3727)
		level = BRIGHTNESS_HALF;
	if (level > 1 && level < BRIGHTNESS_MIN_VISIBLE)
		level = BRIGHTNESS_MIN_VISIBLE;

	bl_tb0[1] = (level >> 8) & 0x0f;
	bl_tb0[2] = level & 0xff;
	if (ctx) {
		ctx->backlight_set = true;
		ctx->esd_brightness = level;
	}

	if (level == 1) {
		if (ctx && ctx->aod_state)
			cb(dsi, handle, disp_on, ARRAY_SIZE(disp_on));
		return 0;
	}

	if (level <= BRIGHTNESS_HALF) {
		if (ctx && ctx->flag_hbm) {
			bl_tb1[1] = 0x20;
			cb(dsi, handle, bl_tb1, ARRAY_SIZE(bl_tb1));
			ctx->flag_hbm = false;
		}
		cb(dsi, handle, bl_tb0, ARRAY_SIZE(bl_tb0));
	} else {
		if (ctx && !ctx->flag_hbm) {
			bl_tb1[1] = 0xe0;
			cb(dsi, handle, bl_tb1, ARRAY_SIZE(bl_tb1));
			ctx->flag_hbm = true;
		}
		cb(dsi, handle, bl_tb0, ARRAY_SIZE(bl_tb0));
	}
	return 0;
}

static int panel_doze_enable_start(struct drm_panel *panel, void *dsi,
				   dcs_write_gce cb, void *handle)
{
	u8 cmd = 0x28;

	cb(dsi, handle, &cmd, 1);
	msleep(16);
	return 0;
}

static int panel_doze_enable(struct drm_panel *panel, void *dsi,
			     dcs_write_gce cb, void *handle)
{
	struct ams643_lcm *ctx = panel_to_lcm(panel);

	ctx->aod_state = true;
	lcm_push_table(lcm_normal_to_aod, dsi, cb, handle);
	return 0;
}

static int panel_doze_disable(struct drm_panel *panel, void *dsi,
			      dcs_write_gce cb, void *handle)
{
	struct ams643_lcm *ctx = panel_to_lcm(panel);

	lcm_push_table(lcm_aod_to_normal, dsi, cb, handle);
	ctx->aod_state = false;
	return 0;
}

static int panel_doze_post_disp_on(struct drm_panel *panel, void *dsi,
				   dcs_write_gce cb, void *handle)
{
	u8 cmd = 0x29;

	cb(dsi, handle, &cmd, 1);
	return 0;
}

static int panel_hbm_set_cmdq(struct drm_panel *panel, void *dsi,
			      dcs_write_gce cb, void *handle, bool en)
{
	struct ams643_lcm *ctx = panel_to_lcm(panel);

	if (!cb)
		return -EINVAL;
	if (ctx->hbm_en == en)
		return 0;

	if (en)
		lcm_push_table(lcm_hbm_on_seq, dsi, cb, handle);
	else
		lcm_setbacklight_cmdq(dsi, cb, handle, ctx->esd_brightness);

	ctx->hbm_en = en;
	ctx->hbm_wait = true;
	return 0;
}

static void panel_hbm_get_state(struct drm_panel *panel, bool *state)
{
	*state = panel_to_lcm(panel)->hbm_en;
}

static void panel_hbm_get_wait_state(struct drm_panel *panel, bool *wait)
{
	*wait = panel_to_lcm(panel)->hbm_wait;
}

static bool panel_hbm_set_wait_state(struct drm_panel *panel, bool wait)
{
	struct ams643_lcm *ctx = panel_to_lcm(panel);
	bool old = ctx->hbm_wait;

	ctx->hbm_wait = wait;
	return old;
}

static int mtk_panel_ext_param_set(struct drm_panel *panel,
				   struct drm_connector *connector,
				   unsigned int mode)
{
	struct mtk_panel_ext *ext = find_panel_ext(panel);
	struct drm_display_mode *m = get_mode_by_id(connector, mode);

	if (!ext || !m)
		return -EINVAL;

	if (drm_mode_vrefresh(m) == 60)
		ext->params = &ext_params_60hz;
	else if (drm_mode_vrefresh(m) == 90)
		ext->params = &ext_params_90hz;
	else
		return -EINVAL;
	return 0;
}

static int mtk_panel_ext_param_get(struct drm_panel *panel,
				   struct drm_connector *connector,
				   struct mtk_panel_params **ext_para,
				   unsigned int mode)
{
	struct drm_display_mode *m = get_mode_by_id(connector, mode);

	if (!m)
		return -EINVAL;

	if (drm_mode_vrefresh(m) == 60)
		*ext_para = &ext_params_60hz;
	else if (drm_mode_vrefresh(m) == 90)
		*ext_para = &ext_params_90hz;
	else
		return -EINVAL;
	return 0;
}

static int lcm_mode_switch(struct drm_panel *panel,
			   struct drm_connector *connector,
			   unsigned int cur_mode, unsigned int dst_mode,
			   enum MTK_PANEL_MODE_SWITCH_STAGE stage)
{
	struct ams643_lcm *ctx = panel_to_lcm(panel);
	struct drm_display_mode *m = get_mode_by_id(connector, dst_mode);

	if (!m)
		return -EINVAL;

	if (stage == AFTER_DSI_POWERON) {
		ctx->error = 0;
		lcm_dcs_write_seq_static(ctx, 0xf0, 0x5a, 0x5a);
		if (drm_mode_vrefresh(m) == 90)
			lcm_dcs_write_seq_static(ctx, 0x60, 0x08, 0x00);
		else
			lcm_dcs_write_seq_static(ctx, 0x60, 0x00, 0x00);
		lcm_dcs_write_seq_static(ctx, 0xf7, 0x0f);
		lcm_dcs_write_seq_static(ctx, 0xf0, 0xa5, 0xa5);
		usleep_range(3000, 4000);
	}

	ctx->cur_mode = m;
	return 0;
}

static struct mtk_panel_funcs ext_funcs = {
	.reset = panel_ext_reset,
	.set_backlight_cmdq = lcm_setbacklight_cmdq,
	.doze_enable_start = panel_doze_enable_start,
	.doze_enable = panel_doze_enable,
	.doze_disable = panel_doze_disable,
	.doze_post_disp_on = panel_doze_post_disp_on,
	.ata_check = panel_ata_check,
	.hbm_set_cmdq = panel_hbm_set_cmdq,
	.hbm_get_state = panel_hbm_get_state,
	.hbm_get_wait_state = panel_hbm_get_wait_state,
	.hbm_set_wait_state = panel_hbm_set_wait_state,
	.ext_param_set = mtk_panel_ext_param_set,
	.ext_param_get = mtk_panel_ext_param_get,
	.mode_switch = lcm_mode_switch,
};

static int lcm_get_modes(struct drm_panel *panel,
			 struct drm_connector *connector)
{
	struct drm_display_mode *m60, *m90;

	m60 = drm_mode_duplicate(connector->dev, &mode_60hz);
	if (!m60)
		return -ENOMEM;
	drm_mode_set_name(m60);
	m60->type = DRM_MODE_TYPE_DRIVER;
	drm_mode_probed_add(connector, m60);

	m90 = drm_mode_duplicate(connector->dev, &mode_90hz);
	if (!m90)
		return -ENOMEM;
	drm_mode_set_name(m90);
	m90->type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
	drm_mode_probed_add(connector, m90);

	connector->display_info.width_mm = 67;
	connector->display_info.height_mm = 149;
	return 2;
}

static const struct drm_panel_funcs lcm_drm_funcs = {
	.disable = lcm_disable,
	.unprepare = lcm_unprepare,
	.prepare = lcm_prepare,
	.enable = lcm_enable,
	.get_modes = lcm_get_modes,
};

static int lcm_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct device_node *dsi_node, *remote_node = NULL;
	struct device_node *backlight;
	struct ams643_lcm *ctx;
	int ret;

	dsi_node = of_get_parent(dev->of_node);
	if (dsi_node) {
		remote_node = mindone_dsi_get_active_panel(dsi_node);
		of_node_put(dsi_node);
		if (!remote_node)
			return -ENODEV;
	}
	if (remote_node != dev->of_node) {
		of_node_put(remote_node);
		return -ENODEV;
	}
	of_node_put(remote_node);

	ctx = devm_kzalloc(dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	mipi_dsi_set_drvdata(dsi, ctx);
	ctx->dev = dev;
	g_ams643_ctx = ctx;

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_LPM | MIPI_DSI_MODE_NO_EOT_PACKET |
			  MIPI_DSI_CLOCK_NON_CONTINUOUS;

	of_property_read_u32(dev->of_node, "gate-ic", &ctx->gate_ic);

	backlight = of_parse_phandle(dev->of_node, "backlight", 0);
	if (backlight) {
		ctx->backlight = of_find_backlight_by_node(backlight);
		of_node_put(backlight);
		if (!ctx->backlight)
			return -EPROBE_DEFER;
	}

	ctx->bias_gpio = devm_gpiod_get_optional(dev, "bias", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->bias_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->bias_gpio),
				     "failed to get bias-gpios\n");

	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "failed to get reset-gpios\n");

	/*
	 * MindOne cold-inits DSI when LK takeover is inactive, so start
	 * unprepared/disabled so the first drm_panel_prepare() runs
	 * lcm_panel_init() cleanly instead of tripping ESD recovery.
	 */
	ctx->prepared = false;
	ctx->enabled = false;
	ctx->power_on = false;
	ctx->backlight_set = false;
	ctx->esd_brightness = BRIGHTNESS_HALF;

	drm_panel_init(&ctx->panel, dev, &lcm_drm_funcs, DRM_MODE_CONNECTOR_DSI);
	drm_panel_add(&ctx->panel);

	ret = mipi_dsi_attach(dsi);
	if (ret < 0) {
		drm_panel_remove(&ctx->panel);
		return ret;
	}

	mtk_panel_tch_handle_reg(&ctx->panel);
	ret = mtk_panel_ext_create(dev, &ext_params_90hz, &ext_funcs, &ctx->panel);
	if (ret < 0) {
		mipi_dsi_detach(dsi);
		drm_panel_remove(&ctx->panel);
		return ret;
	}

	dev_info(dev, "Samsung AMS643AG01 1080x2400 60/90Hz CMD AMOLED ready\n");
	return 0;
}

static void lcm_remove(struct mipi_dsi_device *dsi)
{
	struct ams643_lcm *ctx = mipi_dsi_get_drvdata(dsi);
	struct mtk_panel_ctx *ext_ctx = find_panel_ctx(&ctx->panel);

	mipi_dsi_detach(dsi);
	drm_panel_remove(&ctx->panel);
	if (ext_ctx) {
		mtk_panel_detach(ext_ctx);
		mtk_panel_remove(ext_ctx);
	}
	if (g_ams643_ctx == ctx)
		g_ams643_ctx = NULL;
}

static const struct of_device_id lcm_of_match[] = {
	{ .compatible = "oplus2269C_samsung_ams643ag01_1080p_dsi_cmd,lcm" },
	{ }
};
MODULE_DEVICE_TABLE(of, lcm_of_match);

static struct mipi_dsi_driver lcm_driver = {
	.probe = lcm_probe,
	.remove = lcm_remove,
	.driver = {
		.name = "panel_oplus2269c_ams643ag01",
		.of_match_table = lcm_of_match,
	},
};
module_mipi_dsi_driver(lcm_driver);

MODULE_DESCRIPTION("Samsung AMS643AG01 1080x2400 90Hz CMD AMOLED Panel (Linux 6.18 GKI)");
MODULE_LICENSE("GPL");
