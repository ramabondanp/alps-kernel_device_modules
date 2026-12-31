// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) <2024> Transsion Inc.
 */

#include <linux/atomic.h>
#include <linux/backlight.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_panel.h>
#include <drm/drm_modes.h>
#include <linux/delay.h>
#include <linux/ktime.h>
#include <linux/kobject.h>
#include <linux/kstrtox.h>
#include <linux/mutex.h>
#include <linux/sysfs.h>
#include <drm/drm_connector.h>
#include <drm/drm_device.h>

#include <linux/gpio/consumer.h>
#include <linux/regulator/consumer.h>

#include <video/mipi_display.h>
#include <video/of_videomode.h>
#include <video/videomode.h>

#include <linux/module.h>
#include <linux/of_platform.h>
#include <linux/of_graph.h>
#include <linux/platform_device.h>

#include "../mediatek/mediatek_v2/mtk_disp_notify.h"
#include "../mediatek/mediatek_v2/mtk_panel_ext.h"
#include "../mediatek/mediatek_v2/mtk_drm_graphics_base.h"
#include "../mediatek/mediatek_v2/v1/mtk_panel_hbm.h"
#if IS_ENABLED(CONFIG_PXLW_IRIS)
#include "iris_mtk_api.h"
#endif

#define LCM_MIPISWITCH_TE_DELAY 0
#define REGFLAG_DELAY           0xFFFC
#define REGFLAG_UDELAY          0xFFFB
#define REGFLAG_END_OF_TABLE    0xFFFD
#define FRAME_WIDTH				(1080)
#define FRAME_HEIGHT			(2436)
#define PHYSICAL_WIDTH          (69480)
#define PHYSICAL_HEIGHT         (157510)
#define PLL_CLOCK_144			(528)
#define PLL_CLOCK_120			(528)
#define PLL_CLOCK_60			(528)
#define HFP_144                 (24)
#define HFP_120                 (120)
#define HSA                     (4)
#define HBP                     (16)
#define VFP_144                 (40)
#define VFP_120                 (64)
#define VFP_60                  (2584)
#define VFP_40                  (5100)
#define VSA                     (4)
#define VBP                     (16)

static int current_fps = 144;

struct tran_panel_driver_params {
	bool panel_hbm_state;
	unsigned int dimming_status;
	unsigned int lcm_low_backlight;
};
struct tran_panel_driver_params panel_driver_status = {0};

static int g_aod_enable;
static int g_hbm_enable;
static unsigned int mapped_level, input_brightness;
static bool restore_dim_speed;
static bool aod_light_set;
static unsigned int g_dim_enable;
static unsigned int g_need_dim_enable;
#if LCM_MIPISWITCH_TE_DELAY
static int g_te_need_delay;
#endif

unsigned int rm692j0_fhdp_dsi_cmd_144hz_dphy_buf_thresh[14] = {
	896, 1792, 2688, 3584, 4480, 5376, 6272, 6720, 7168, 7616, 7744, 7872, 8000, 8064};
unsigned int rm692j0_fhdp_dsi_cmd_144hz_dphy_range_min_qp[15] = {
	0, 0, 1, 1, 3, 3, 3, 3, 3, 3, 5, 5, 5, 7, 13};
unsigned int rm692j0_fhdp_dsi_cmd_144hz_dphy_range_max_qp[15] = {
	4, 4, 5, 6, 7, 7, 7, 8, 9, 10, 11, 12, 13, 13, 15};
int rm692j0_fhdp_dsi_cmd_144hz_dphy_range_bpg_ofs[15] = {
	2, 0, 0, -2, -4, -6, -8, -8, -8, -10, -10, -12, -12, -12, -12};

struct lcm {
	struct device *dev;
	struct drm_panel panel;
	struct backlight_device *backlight;
	struct kobject *tran_display;
	struct kobj_attribute name_attr;
	struct kobj_attribute dim_attr;
	struct kobj_attribute hbm_attr;
	struct mutex dim_lock;
	struct attribute *display_attrs[5];
	struct attribute_group display_group;
#if IS_ENABLED(CONFIG_TRANSSION_DOZE_BRIGHTNESS_SUPPORT)
	struct kobj_attribute doze_attr;
	u32 doze_backlight[4];
#endif
	struct gpio_desc *reset_gpio;
	struct gpio_desc *vddi_gpio;
	struct regulator *vci_regulator;
	struct regulator *dvdd_regulator;
	ktime_t power_off_time;
	bool dvdd_on;
	bool vci_on;

	int error;
	bool prepared;
	bool enabled;
	bool hbm_en;
	bool hbm_wait;
#if LCM_MIPISWITCH_TE_DELAY
	unsigned int lcm_src_datarate;
	unsigned int lcm_dst_datarate;
#endif
};

#ifdef CONFIG_TRAN_GET_VREFRESH_SUPPORT
int g_tran_get_vrefresh;
EXPORT_SYMBOL_GPL(g_tran_get_vrefresh);

int g_tran_get_vrefresh_main;
EXPORT_SYMBOL_GPL(g_tran_get_vrefresh_main);
#endif

#define lcm_dcs_write_seq(ctx, seq...) \
({\
	const u8 d[] = { seq };\
	BUILD_BUG_ON_MSG(ARRAY_SIZE(d) > 64, "DCS sequence too big for stack");\
	lcm_dcs_write(ctx, d, ARRAY_SIZE(d));\
})

#define lcm_dcs_write_seq_static(ctx, seq...) \
({\
	static const u8 d[] = { seq };\
	lcm_dcs_write(ctx, d, ARRAY_SIZE(d));\
})

static inline struct lcm *panel_to_lcm(struct drm_panel *panel)
{
	return container_of(panel, struct lcm, panel);
}

static void lcm_dcs_write(struct lcm *ctx, const void *data, size_t len)
{
	struct mipi_dsi_device *dsi = to_mipi_dsi_device(ctx->dev);
	ssize_t ret;
	char *addr;

	if (ctx->error < 0)
		return;

	addr = (char *)data;
#if IS_ENABLED(CONFIG_PXLW_IRIS)
	if (iris_is_chip_supported() && iris_is_pt_mode()) {
		if (len > 0)
			iris_panel_cmd_passthrough((u8)addr[0], len - 1,
						   (u8 *)addr + 1, NULL, 0, 0);
		return;
	}
#endif
	if ((int)*addr < 0xB0)
		ret = mipi_dsi_dcs_write_buffer(dsi, data, len);
	else
		ret = mipi_dsi_generic_write(dsi, data, len);
	if (ret < 0) {
		dev_err(ctx->dev, "error %zd writing seq: %ph\n", ret, data);
		ctx->error = ret;
	}
}

#ifdef PANEL_SUPPORT_READBACK
static int lcm_dcs_read(struct lcm *ctx, u8 cmd, void *data, size_t len)
{
	struct mipi_dsi_device *dsi = to_mipi_dsi_device(ctx->dev);
	ssize_t ret;

	if (ctx->error < 0)
		return 0;

	ret = mipi_dsi_dcs_read(dsi, cmd, data, len);
	if (ret < 0) {
		dev_err(ctx->dev, "error %zd reading dcs seq:(%#x)\n", ret, cmd);
		ctx->error = ret;
	}

	return ret;
}

static void lcm_panel_get_data(struct lcm *ctx)
{
	u8 buffer[3] = {0};
	static int ret;

	if (ret == 0) {
		ret = lcm_dcs_read(ctx,  0x0A, buffer, 1);
		dev_info(ctx->dev, "return %d data(0x%08x) to dsi engine\n",
			 ret, buffer[0] | (buffer[1] << 8));
	}
}

static int lcm_panel_get_ab_data(struct drm_panel *panel)
{
	struct lcm *ctx = panel_to_lcm(panel);
	u8 buffer[3] = {0};
	int ret;

	if (!ctx->enabled)
		return 0;
	ret = lcm_dcs_read(ctx,  0xAB, buffer, 1);
	dev_info(ctx->dev, "return %d data(0x%08x) to 0xAB\n",
		 ret, buffer[0] | (buffer[1] << 8));
	ret = lcm_dcs_read(ctx,  0x0A, buffer, 1);
	dev_info(ctx->dev, "return %d data(0x%08x) to 0x0A\n",
		 ret, buffer[0] | (buffer[1] << 8));

	lcm_dcs_write_seq_static(ctx, 0xF0, 0x55, 0xAA, 0x52, 0x08, 0x00);
	ret = lcm_dcs_read(ctx,  0xC3, buffer, 1);
	dev_info(ctx->dev, "return %d data(0x%08x) to 0xC3\n",
		 ret, buffer[0] | (buffer[1] << 8));
	ret = lcm_dcs_read(ctx,  0xEA, buffer, 1);
	dev_info(ctx->dev, "return %d data(0x%08x) to 0xEA\n",
		 ret, buffer[0] | (buffer[1] << 8));

	return ret;
}
#endif

struct LCM_setting_table {
	unsigned int cmd;
	unsigned char count;
	unsigned char para_list[120];
};

static struct LCM_setting_table hbm_mode_enter_setting[] = {
	{0xFE, 1, {0x00}},
	{0x83, 3, {0x01, 0x7F, 0x1F}},
};

static struct LCM_setting_table hbm_mode_exit_setting[] = {
	{0xFE, 1, {0x00}},
	{0x83, 1, {0x00}},
};

static const unsigned int brightness_mapped_to_alpha_256[256][2] = {
	{0x00, 0x00}, {0x0A, 0x1C}, {0x0E, 0x07}, {0x11, 0x0C}, {0x13, 0x1A}, {0x15, 0x12}, {0x17, 0x04}, {0x18, 0x19},
	{0x1A, 0x09}, {0x1B, 0x19}, {0x1D, 0x0B}, {0x1E, 0x1B}, {0x20, 0x04}, {0x21, 0x0A}, {0x22, 0x10}, {0x23, 0x14},
	{0x24, 0x16}, {0x25, 0x17}, {0x26, 0x17}, {0x27, 0x16}, {0x28, 0x1C}, {0x29, 0x1B}, {0x2A, 0x1A}, {0x2B, 0x15},
	{0x2C, 0x0F}, {0x2D, 0x06}, {0x2D, 0x1D}, {0x2E, 0x0F}, {0x2F, 0x00}, {0x2F, 0x1C}, {0x30, 0x0F}, {0x31, 0x0A},
	{0x31, 0x1A}, {0x32, 0x12}, {0x33, 0x09}, {0x34, 0x05}, {0x34, 0x1C}, {0x35, 0x0B}, {0x35, 0x19}, {0x36, 0x0B},
	{0x36, 0x19}, {0x37, 0x07}, {0x37, 0x15}, {0x38, 0x04}, {0x38, 0x14}, {0x39, 0x03}, {0x39, 0x10}, {0x3A, 0x00},
	{0x3A, 0x0E}, {0x3A, 0x1C}, {0x3B, 0x0C}, {0x3B, 0x1A}, {0x3C, 0x0A}, {0x3C, 0x16}, {0x3D, 0x06}, {0x3D, 0x14},
	{0x3E, 0x02}, {0x3E, 0x10}, {0x3F, 0x00}, {0x3F, 0x0F}, {0x40, 0x00}, {0x40, 0x10}, {0x41, 0x00}, {0x41, 0x10},
	{0x42, 0x00}, {0x42, 0x10}, {0x43, 0x02}, {0x43, 0x12}, {0x44, 0x02}, {0x44, 0x12}, {0x45, 0x02}, {0x45, 0x12},
	{0x46, 0x02}, {0x46, 0x12}, {0x47, 0x02}, {0x47, 0x12}, {0x48, 0x05}, {0x48, 0x17}, {0x49, 0x07}, {0x49, 0x17},
	{0x4A, 0x07}, {0x4A, 0x18}, {0x4B, 0x07}, {0x4B, 0x19}, {0x4C, 0x09}, {0x4C, 0x1B}, {0x4D, 0x0A}, {0x4D, 0x1B},
	{0x4E, 0x0B}, {0x4E, 0x1C}, {0x4F, 0x0C}, {0x50, 0x00}, {0x50, 0x10}, {0x51, 0x03}, {0x51, 0x07}, {0x51, 0x14},
	{0x51, 0x1B}, {0x52, 0x05}, {0x52, 0x10}, {0x52, 0x18}, {0x53, 0x00}, {0x53, 0x07}, {0x53, 0x10}, {0x53, 0x17},
	{0x54, 0x00}, {0x54, 0x0A}, {0x54, 0x14}, {0x54, 0x1B}, {0x55, 0x02}, {0x55, 0x0B}, {0x55, 0x12}, {0x55, 0x1C},
	{0x56, 0x04}, {0x56, 0x0D}, {0x56, 0x15}, {0x56, 0x1E}, {0x57, 0x0C}, {0x57, 0x15}, {0x57, 0x1E}, {0x58, 0x08},
	{0x58, 0x10}, {0x58, 0x17}, {0x59, 0x01}, {0x59, 0x09}, {0x59, 0x11}, {0x59, 0x19}, {0x5A, 0x02}, {0x5A, 0x0A},
	{0x5A, 0x13}, {0x5A, 0x1C}, {0x5B, 0x04}, {0x5B, 0x0D}, {0x5B, 0x14}, {0x5B, 0x1E}, {0x5C, 0x05}, {0x5C, 0x0F},
	{0x5C, 0x16}, {0x5D, 0x00}, {0x5D, 0x08}, {0x5D, 0x11}, {0x5D, 0x1F}, {0x5E, 0x08}, {0x5E, 0x10}, {0x5E, 0x17},
	{0x5F, 0x00}, {0x5F, 0x09}, {0x5F, 0x13}, {0x5F, 0x1A}, {0x60, 0x04}, {0x60, 0x0E}, {0x60, 0x16}, {0x61, 0x00},
	{0x61, 0x08}, {0x61, 0x13}, {0x61, 0x1C}, {0x62, 0x03}, {0x62, 0x0E}, {0x62, 0x17}, {0x63, 0x00}, {0x63, 0x08},
	{0x63, 0x12}, {0x63, 0x1A}, {0x64, 0x04}, {0x64, 0x12}, {0x64, 0x1B}, {0x65, 0x06}, {0x65, 0x10}, {0x65, 0x18},
	{0x66, 0x01}, {0x66, 0x0B}, {0x66, 0x14}, {0x66, 0x1C}, {0x67, 0x06}, {0x67, 0x10}, {0x67, 0x18}, {0x68, 0x02},
	{0x68, 0x0B}, {0x68, 0x14}, {0x68, 0x1E}, {0x69, 0x06}, {0x69, 0x0F}, {0x69, 0x18}, {0x6A, 0x01}, {0x6A, 0x0B},
	{0x6A, 0x14}, {0x6A, 0x1C}, {0x6B, 0x0C}, {0x6B, 0x16}, {0x6B, 0x1F}, {0x6C, 0x08}, {0x6C, 0x11}, {0x6C, 0x19},
	{0x6D, 0x02}, {0x6D, 0x0D}, {0x6D, 0x15}, {0x6D, 0x1F}, {0x6E, 0x07}, {0x6E, 0x10}, {0x6E, 0x18}, {0x6F, 0x02},
	{0x6F, 0x0B}, {0x6F, 0x14}, {0x6F, 0x1E}, {0x70, 0x07}, {0x70, 0x11}, {0x70, 0x1A}, {0x71, 0x04}, {0x71, 0x0C},
	{0x71, 0x16}, {0x72, 0x06}, {0x72, 0x10}, {0x72, 0x18}, {0x73, 0x03}, {0x73, 0x0C}, {0x73, 0x14}, {0x73, 0x1E},
	{0x74, 0x08}, {0x74, 0x12}, {0x74, 0x1A}, {0x75, 0x03}, {0x75, 0x0D}, {0x75, 0x17}, {0x76, 0x00}, {0x76, 0x09},
	{0x76, 0x12}, {0x76, 0x1B}, {0x77, 0x05}, {0x77, 0x0E}, {0x77, 0x18}, {0x78, 0x02}, {0x78, 0x0C}, {0x78, 0x14},
	{0x79, 0x07}, {0x79, 0x11}, {0x79, 0x19}, {0x7A, 0x02}, {0x7A, 0x0C}, {0x7A, 0x15}, {0x7A, 0x1E}, {0x7B, 0x08},
	{0x7B, 0x11}, {0x7B, 0x19}, {0x7C, 0x04}, {0x7C, 0x0E}, {0x7C, 0x17}, {0x7D, 0x01}, {0x7D, 0x0B}, {0x7D, 0x14},
	{0x7D, 0x1F}, {0x7E, 0x08}, {0x7E, 0x11}, {0x7E, 0x1C}, {0x7F, 0x05}, {0x7F, 0x10}, {0x7F, 0x17}, {0x7F, 0x1F},
};

static const unsigned int brightness_mapped_to_alpha_low[248][2] = {
	{0x00, 0x00}, {0x0A, 0x07}, {0x0A, 0x07}, {0x0A, 0x07}, {0x0A, 0x07}, {0x0A, 0x07}, {0x0A, 0x07}, {0x0A, 0x07},
	{0x0A, 0x07}, {0x0A, 0x07}, {0x0A, 0x10}, {0x0A, 0x19}, {0x0A, 0x1F}, {0x0A, 0x1F}, {0x0B, 0x0D}, {0x0B, 0x15},
	{0x0B, 0x1F}, {0x0C, 0x02}, {0x0C, 0x0F}, {0x0C, 0x13}, {0x0C, 0x1F}, {0x0D, 0x08}, {0x0D, 0x10}, {0x0D, 0x19},
	{0x0E, 0x03}, {0x0E, 0x0A}, {0x0E, 0x14}, {0x0E, 0x1B}, {0x0F, 0x02}, {0x0F, 0x0C}, {0x0F, 0x16}, {0x0F, 0x1F},
	{0x10, 0x0A}, {0x10, 0x0F}, {0x10, 0x17}, {0x10, 0x1F}, {0x11, 0x05}, {0x11, 0x0A}, {0x11, 0x0F}, {0x11, 0x14},
	{0x11, 0x1A}, {0x11, 0x1F}, {0x12, 0x06}, {0x12, 0x0B}, {0x12, 0x14}, {0x12, 0x1A}, {0x13, 0x00}, {0x13, 0x04},
	{0x13, 0x08}, {0x13, 0x0D}, {0x13, 0x14}, {0x13, 0x1A}, {0x14, 0x02}, {0x14, 0x0A}, {0x14, 0x10}, {0x14, 0x17},
	{0x14, 0x1A}, {0x14, 0x1B}, {0x14, 0x1F}, {0x15, 0x02}, {0x15, 0x05}, {0x15, 0x0B}, {0x15, 0x0F}, {0x15, 0x11},
	{0x15, 0x13}, {0x15, 0x17}, {0x15, 0x1F}, {0x16, 0x03}, {0x16, 0x09}, {0x16, 0x0A}, {0x16, 0x0F}, {0x16, 0x12},
	{0x16, 0x18}, {0x16, 0x1A}, {0x16, 0x1F}, {0x17, 0x02}, {0x17, 0x05}, {0x17, 0x07}, {0x17, 0x0A}, {0x17, 0x0F},
	{0x17, 0x12}, {0x17, 0x17}, {0x17, 0x1B}, {0x17, 0x1F}, {0x18, 0x03}, {0x18, 0x06}, {0x18, 0x0A}, {0x18, 0x0F},
	{0x18, 0x14}, {0x18, 0x18}, {0x18, 0x1B}, {0x18, 0x1F}, {0x19, 0x04}, {0x19, 0x06}, {0x19, 0x0A}, {0x19, 0x0F},
	{0x19, 0x13}, {0x19, 0x18}, {0x19, 0x1B}, {0x19, 0x1F}, {0x1A, 0x02}, {0x1A, 0x07}, {0x1A, 0x09}, {0x1A, 0x0D},
	{0x1A, 0x11}, {0x1A, 0x16}, {0x1A, 0x19}, {0x1A, 0x1B}, {0x1A, 0x1F}, {0x1B, 0x04}, {0x1B, 0x07}, {0x1B, 0x0A},
	{0x1B, 0x0E}, {0x1B, 0x11}, {0x1B, 0x14}, {0x1B, 0x1A}, {0x1B, 0x1C}, {0x1B, 0x1E}, {0x1C, 0x02}, {0x1C, 0x06},
	{0x1C, 0x0A}, {0x1C, 0x0E}, {0x1C, 0x12}, {0x1C, 0x16}, {0x1C, 0x1A}, {0x1C, 0x1E}, {0x1D, 0x02}, {0x1D, 0x06},
	{0x1D, 0x0A}, {0x1D, 0x0E}, {0x1D, 0x12}, {0x1D, 0x15}, {0x1D, 0x18}, {0x1D, 0x1C}, {0x1D, 0x1F}, {0x1E, 0x02},
	{0x1E, 0x06}, {0x1E, 0x0A}, {0x1E, 0x0E}, {0x1E, 0x12}, {0x1E, 0x16}, {0x1E, 0x1A}, {0x1E, 0x1E}, {0x1F, 0x01},
	{0x1F, 0x04}, {0x1F, 0x08}, {0x1F, 0x0C}, {0x1F, 0x0F}, {0x1F, 0x13}, {0x1F, 0x17}, {0x1F, 0x1A}, {0x1F, 0x1E},
	{0x20, 0x02}, {0x20, 0x05}, {0x20, 0x09}, {0x20, 0x0C}, {0x20, 0x0F}, {0x20, 0x11}, {0x20, 0x14}, {0x20, 0x17},
	{0x20, 0x1B}, {0x20, 0x1D}, {0x21, 0x00}, {0x21, 0x03}, {0x21, 0x06}, {0x21, 0x09}, {0x21, 0x0C}, {0x21, 0x0F},
	{0x21, 0x12}, {0x21, 0x15}, {0x21, 0x18}, {0x21, 0x1B}, {0x21, 0x1E}, {0x22, 0x01}, {0x22, 0x04}, {0x22, 0x07},
	{0x22, 0x0A}, {0x22, 0x0C}, {0x22, 0x0E}, {0x22, 0x10}, {0x22, 0x13}, {0x22, 0x16}, {0x22, 0x1A}, {0x22, 0x1C},
	{0x22, 0x1F}, {0x23, 0x02}, {0x23, 0x04}, {0x23, 0x07}, {0x23, 0x0A}, {0x23, 0x0C}, {0x23, 0x0F}, {0x23, 0x12},
	{0x23, 0x14}, {0x23, 0x17}, {0x23, 0x1A}, {0x23, 0x1D}, {0x23, 0x1F}, {0x24, 0x02}, {0x24, 0x04}, {0x24, 0x06},
	{0x24, 0x09}, {0x24, 0x0C}, {0x24, 0x0E}, {0x24, 0x11}, {0x24, 0x14}, {0x24, 0x16}, {0x24, 0x19}, {0x24, 0x1C},
	{0x24, 0x1F}, {0x25, 0x01}, {0x25, 0x04}, {0x25, 0x06}, {0x25, 0x08}, {0x25, 0x09}, {0x25, 0x0C}, {0x25, 0x0E},
	{0x25, 0x11}, {0x25, 0x14}, {0x25, 0x19}, {0x25, 0x1C}, {0x25, 0x1F}, {0x26, 0x00}, {0x26, 0x03}, {0x26, 0x05},
	{0x26, 0x07}, {0x26, 0x0A}, {0x26, 0x0C}, {0x26, 0x0E}, {0x26, 0x11}, {0x26, 0x13}, {0x26, 0x15}, {0x26, 0x19},
	{0x26, 0x1B}, {0x26, 0x1D}, {0x27, 0x00}, {0x27, 0x02}, {0x27, 0x04}, {0x27, 0x06}, {0x27, 0x08}, {0x27, 0x0A},
	{0x27, 0x0C}, {0x27, 0x0E}, {0x27, 0x10}, {0x27, 0x12}, {0x27, 0x14}, {0x27, 0x16}, {0x27, 0x18}, {0x27, 0x1A},
};

static noinline void rm69220_cb_write(void *dsi, dcs_write_gce cb, void *handle,
				      const void *data, size_t len)
{
#if IS_ENABLED(CONFIG_PXLW_IRIS)
	/* Iris handles HDR backlight and copies commands unchanged in bypass. */
	if (iris_is_chip_supported() && len) {
		u8 iris_buf[512] = { 0 };
		int iris_len;

		iris_len = iris_conver_one_panel_cmd(iris_buf, (u8 *)data, len);
		if (iris_len > 0)
			cb(dsi, handle, iris_buf, iris_len);
		return;
	}
#endif
	cb(dsi, handle, data, len);
}

static void push_table_cb(void *dsi, dcs_write_gce cb, void *handle, struct LCM_setting_table *table, unsigned int table_count)
{
	unsigned int i, j;
	unsigned char temp[255] = {0};
	unsigned int cmd;

	for (i = 0; i < table_count; i++) {
		cmd = table[i].cmd;
		memset(temp, 0, sizeof(temp));
		switch (cmd) {
		case REGFLAG_DELAY:
			msleep(table[i].count);
			break;
		case REGFLAG_UDELAY:
			udelay(table[i].count);
			break;
		case REGFLAG_END_OF_TABLE:
			break;
		default:
			temp[0] = cmd;
			for (j = 0; j < table[i].count; j++)
				temp[j+1] = table[i].para_list[j];
			rm69220_cb_write(dsi, cb, handle, temp, table[i].count + 1);
		}
	}
}


static u8 rm69220_init_mode(int fps)
{
	switch (fps) {
	case 40:
	case 60:
		return 0x06;
	case 120:
		return 0x05;
	default:
		return 0x00;
	}
}

static void push_init_table_cpu(struct lcm *ctx, const struct LCM_setting_table *table,
				unsigned int table_count)
{
	u8 mode = rm69220_init_mode(READ_ONCE(current_fps));
	unsigned int i, j;
	unsigned char temp[255];
	unsigned int cmd;

	for (i = 0; i < table_count; i++) {
		cmd = table[i].cmd;
		memset(temp, 0, sizeof(temp));
		switch (cmd) {
		case REGFLAG_DELAY:
			msleep(table[i].count);
			break;
		case REGFLAG_UDELAY:
			udelay(table[i].count);
			break;
		case REGFLAG_END_OF_TABLE:
			break;
		default:
			temp[0] = cmd;
			for (j = 0; j < table[i].count; j++)
				temp[j + 1] = table[i].para_list[j];
			/* Only the initial page-zero 0x2f selects the refresh rate. */
			if (i == 1 && cmd == 0x2f && table[i].count == 1)
				temp[1] = mode;
			lcm_dcs_write(ctx, temp, table[i].count + 1);
		}
	}
}

/* Init sequence dari modul panel vendor revisi A (rm69220_..._x6871),
 * diekstrak dari lcm_initialization_setting (126 entri, stride 128). */
static const struct LCM_setting_table lcm_init_table_a[] = {
	{0xfe, 1, {0x00}},
	{0x2f, 1, {0x00}},
	{0xfe, 1, {0x60}},
	{0x00, 1, {0xe8}},
	{0x1b, 1, {0xe8}},
	{0x12, 1, {0xe8}},
	{0x2f, 1, {0xe8}},
	{0xfe, 1, {0x60}},
	{0xc6, 1, {0x4d}},
	{0xda, 1, {0x4d}},
	{0xfe, 1, {0x61}},
	{0x3b, 1, {0xe0}},
	{0xfe, 1, {0x60}},
	{0x71, 9, {0xcc, 0x00, 0x04, 0x02, 0x00, 0x07, 0x4c, 0x22, 0x00}},
	{0xfe, 1, {0x62}},
	{0x1b, 9, {0xcc, 0x00, 0x04, 0x02, 0x00, 0x07, 0x54, 0x20, 0x00}},
	{0xfe, 1, {0x62}},
	{0x55, 1, {0x40}},
	{0x56, 1, {0x51}},
	{0xfe, 1, {0xd0}},
	{0x9b, 1, {0x09}},
	{0xfe, 1, {0x98}},
	{0x20, 1, {0x03}},
	{0xfe, 1, {0x70}},
	{0x0d, 1, {0x33}},
	{0xfe, 1, {0x70}},
	{0x0e, 1, {0x03}},
	{0xfe, 1, {0x00}},
	{0x53, 1, {0x20}},
	{0xfe, 1, {0x6d}},
	{0x90, 1, {0x80}},
	{0xfe, 1, {0x40}},
	{0xbb, 1, {0x1f}},
	{0xfe, 1, {0x16}},
	{0x35, 1, {0x00}},
	{0x0d, 1, {0x00}},
	{0x0e, 1, {0x05}},
	{0x0f, 1, {0x06}},
	{0x10, 1, {0x07}},
	{0x11, 1, {0x08}},
	{0x12, 1, {0x09}},
	{0x13, 1, {0x0a}},
	{0x14, 1, {0x0a}},
	{0x15, 1, {0x0b}},
	{0x16, 1, {0x0b}},
	{0x17, 1, {0x0c}},
	{0x18, 1, {0x0d}},
	{0x19, 1, {0x0e}},
	{0x1a, 1, {0x10}},
	{0x1b, 1, {0x11}},
	{0x1c, 1, {0x12}},
	{0x1d, 1, {0x14}},
	{0x1e, 1, {0x15}},
	{0x1f, 1, {0x16}},
	{0x20, 1, {0x17}},
	{0x21, 1, {0x18}},
	{0x22, 1, {0x18}},
	{0x23, 1, {0x1b}},
	{0x24, 1, {0x1e}},
	{0x25, 1, {0x1f}},
	{0xfe, 1, {0x6d}},
	{0x96, 1, {0x03}},
	{0xfe, 1, {0x53}},
	{0xd9, 1, {0x00}},
	{0xfe, 1, {0x42}},
	{0xa2, 1, {0x27}},
	{0x96, 1, {0x0a}},
	{0x82, 1, {0xe6}},
	{0x83, 1, {0xcc}},
	{0x87, 1, {0x60}},
	{0x1b, 1, {0x10}},
	{0xfe, 1, {0x70}},
	{0x29, 1, {0x01}},
	{0x20, 1, {0x62}},
	{0x1b, 1, {0x03}},
	{0xfe, 1, {0x9c}},
	{0x00, 1, {0x13}},
	{0x34, 1, {0x13}},
	{0xa0, 1, {0x13}},
	{0xfe, 1, {0x4a}},
	{0x01, 1, {0x3c}},
	{0x21, 1, {0x83}},
	{0x22, 1, {0x00}},
	{0x23, 1, {0x01}},
	{0x24, 1, {0x7b}},
	{0x25, 1, {0x4a}},
	{0x26, 1, {0x0a}},
	{0x27, 1, {0x83}},
	{0x28, 1, {0x00}},
	{0x29, 1, {0x00}},
	{0x2a, 1, {0x85}},
	{0x2b, 1, {0x4a}},
	{0x2d, 1, {0x0d}},
	{0x7b, 1, {0xfe}},
	{0x7c, 1, {0x9a}},
	{0x7d, 1, {0x58}},
	{0x7e, 1, {0x00}},
	{0x7f, 1, {0xfe}},
	{0x80, 1, {0x9b}},
	{0x81, 1, {0x22}},
	{0x82, 1, {0x41}},
	{0x83, 1, {0xfe}},
	{0x84, 1, {0x00}},
	{0x85, 1, {0xff}},
	{0x86, 1, {0x01}},
	{0x87, 1, {0x02}},
	{0x88, 1, {0xfe}},
	{0x89, 1, {0x9a}},
	{0x8a, 1, {0x58}},
	{0x8b, 1, {0x40}},
	{0x8c, 1, {0xfe}},
	{0x8d, 1, {0x9b}},
	{0x8e, 1, {0x22}},
	{0x8f, 1, {0x11}},
	{0x90, 1, {0xfe}},
	{0x91, 1, {0x00}},
	{0xfe, 1, {0x00}},
	{0xfa, 1, {0x01}},
	{0xc1, 1, {0x03}},
	{0xc2, 1, {0x03}},
	{0x35, 1, {0x00}},
	{0x51, 2, {0x00, 0x00}},
	{0x11, 0, {}},
	{0xfffc, 120, {}},
	{0x29, 0, {}},
	{0xfffc, 20, {}},
};

static int lcm_panel_init(struct lcm *ctx)
{
	unsigned int level;

	pr_info("[LCM] %s begin\n", __func__);
#if IS_ENABLED(CONFIG_PXLW_IRIS)
	if (iris_is_chip_supported())
		iris_reset();
#endif
	ctx->reset_gpio =
		devm_gpiod_get(ctx->dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset_gpio)) {
		dev_err(ctx->dev, "%s: cannot get reset_gpio %ld\n",
			__func__, PTR_ERR(ctx->reset_gpio));
		return PTR_ERR(ctx->reset_gpio);
	}
	/* SP20: two 2 ms pulses, then 35 ms before Iris light-up. */
	gpiod_set_value(ctx->reset_gpio, 1);
	usleep_range(2000, 2100);
	gpiod_set_value(ctx->reset_gpio, 0);
	usleep_range(2000, 2100);
	gpiod_set_value(ctx->reset_gpio, 1);
	devm_gpiod_put(ctx->dev, ctx->reset_gpio);
	msleep(35);

#if IS_ENABLED(CONFIG_PXLW_IRIS)
	if (iris_is_chip_supported())
		iris_enable(NULL);
#endif
	push_init_table_cpu(ctx, lcm_init_table_a, ARRAY_SIZE(lcm_init_table_a));

	/* SP09 restores the last panel code after the display-on delay. */
	level = READ_ONCE(mapped_level);
	if (!ctx->error && level)
		lcm_dcs_write_seq(ctx, 0x51, level >> 8, level & 0xff);

#if IS_ENABLED(CONFIG_PXLW_IRIS)
	if (iris_is_chip_supported()) {
		if (ctx->error < 0) {
			iris_disable(NULL);
			iris_set_valid(2);
		} else {
			iris_set_valid(4);
		}
	}
#endif

	pr_info("[LCM] %s end error=%d\n", __func__, ctx->error);
	return ctx->error;
}

static int lcm_disable(struct drm_panel *panel)
{
	struct lcm *ctx = panel_to_lcm(panel);

	if (!ctx->enabled)
		return 0;

	if (ctx->backlight) {
		ctx->backlight->props.power = BACKLIGHT_POWER_OFF;
		backlight_update_status(ctx->backlight);
	}

	ctx->enabled = false;
	return 0;
}

static int lcm_unprepare(struct drm_panel *panel)
{
	struct lcm *ctx = panel_to_lcm(panel);

	if (!ctx->prepared)
		return 0;

	g_aod_enable = 0;
	g_hbm_enable = 0;
	ctx->hbm_en = false;
	ctx->hbm_wait = false;
	lcm_dcs_write_seq_static(ctx, 0x28);
	msleep(10);
	lcm_dcs_write_seq_static(ctx, 0x10);
	msleep(100);

#if IS_ENABLED(CONFIG_PXLW_IRIS)
	if (iris_is_chip_supported()) {
		iris_disable(NULL);
		iris_set_valid(2);
	}
#endif

	ctx->error = 0;
	ctx->prepared = false;

	return 0;
}

static int lcm_prepare(struct drm_panel *panel)
{
	struct lcm *ctx = panel_to_lcm(panel);
	int ret;

	if (ctx->prepared)
		return 0;
	pr_info("[LCM] %s enter prepared=%d\n", __func__, ctx->prepared);
	if (!ctx->dvdd_on || !ctx->vci_on)
		return -EIO;

	ret = lcm_panel_init(ctx);
	if (ret < 0) {
		ctx->error = 0;
		return ret;
	}

	g_dim_enable = 0;
	g_need_dim_enable = 0;
	restore_dim_speed = false;
	aod_light_set = false;
	ctx->prepared = true;

#ifdef PANEL_SUPPORT_READBACK
	lcm_panel_get_data(ctx);
#endif

	return ret;
}

static int lcm_enable(struct drm_panel *panel)
{
	struct lcm *ctx = panel_to_lcm(panel);

	if (ctx->enabled)
		return 0;

	if (ctx->backlight) {
		ctx->backlight->props.power = BACKLIGHT_POWER_ON;
		backlight_update_status(ctx->backlight);
	}

	ctx->enabled = true;

	return 0;
}

static const struct drm_display_mode switch_mode_144hz = {
	.clock = 403992,
	.hdisplay = FRAME_WIDTH,
	.hsync_start = FRAME_WIDTH + HFP_144,
	.hsync_end = FRAME_WIDTH + HFP_144 + HSA,
	.htotal = FRAME_WIDTH + HFP_144 + HSA + HBP,
	.vdisplay = FRAME_HEIGHT,
	.vsync_start = FRAME_HEIGHT + VFP_144,
	.vsync_end = FRAME_HEIGHT + VFP_144 + VSA,
	.vtotal = FRAME_HEIGHT + VFP_144 + VSA + VBP,
};

static const struct drm_display_mode switch_mode_120hz = {
	.clock = 368928,
	.hdisplay = FRAME_WIDTH,
	.hsync_start = FRAME_WIDTH + HFP_120,
	.hsync_end = FRAME_WIDTH + HFP_120 + HSA,
	.htotal = FRAME_WIDTH + HFP_120 + HSA + HBP,
	.vdisplay = FRAME_HEIGHT,
	.vsync_start = FRAME_HEIGHT + VFP_120,
	.vsync_end = FRAME_HEIGHT + VFP_120 + VSA,
	.vtotal = FRAME_HEIGHT + VFP_120 + VSA + VBP,
};

static const struct drm_display_mode switch_mode_60hz = {
	.clock = 368928,
	.hdisplay = FRAME_WIDTH,
	.hsync_start = FRAME_WIDTH + HFP_120,
	.hsync_end = FRAME_WIDTH + HFP_120 + HSA,
	.htotal = FRAME_WIDTH + HFP_120 + HSA + HBP,
	.vdisplay = FRAME_HEIGHT,
	.vsync_start = FRAME_HEIGHT + VFP_60,
	.vsync_end = FRAME_HEIGHT + VFP_60 + VSA,
	.vtotal = FRAME_HEIGHT + VFP_60 + VSA + VBP,
};

static const struct drm_display_mode switch_mode_40hz = {
	.clock = 368732,
	.hdisplay = FRAME_WIDTH,
	.hsync_start = FRAME_WIDTH + HFP_120,
	.hsync_end = FRAME_WIDTH + HFP_120 + HSA,
	.htotal = FRAME_WIDTH + HFP_120 + HSA + HBP,
	.vdisplay = FRAME_HEIGHT,
	.vsync_start = FRAME_HEIGHT + VFP_40,
	.vsync_end = FRAME_HEIGHT + VFP_40 + VSA,
	.vtotal = FRAME_HEIGHT + VFP_40 + VSA + VBP,
};


static int panel_ext_reset(struct drm_panel *panel, int on)
{
	struct lcm *ctx = panel_to_lcm(panel);

	pr_info("%s value=%d\n", __func__, on);
	ctx->reset_gpio =
		devm_gpiod_get(ctx->dev, "reset", on ? GPIOD_OUT_HIGH : GPIOD_OUT_LOW);
	if (IS_ERR(ctx->reset_gpio)) {
		dev_err(ctx->dev, "%s: cannot get reset_gpio %ld\n",
			__func__, PTR_ERR(ctx->reset_gpio));
		return PTR_ERR(ctx->reset_gpio);
	}
	gpiod_set_value(ctx->reset_gpio, on);
	devm_gpiod_put(ctx->dev, ctx->reset_gpio);

	return 0;
}

/* The bootloader hands us a live panel. Own exactly one vote per rail. */
static int rm69220_power_on(struct lcm *ctx)
{
	s64 elapsed;
	int ret;

	if (ctx->dvdd_on && ctx->vci_on)
		return 0;

	elapsed = ktime_us_delta(ktime_get_boottime(), ctx->power_off_time);
	if (elapsed < 7000)
		usleep_range(7000 - elapsed, 7100 - elapsed);

	if (!ctx->dvdd_on) {
		ret = regulator_set_voltage(ctx->dvdd_regulator, 1254000, 1254000);
		if (ret)
			return ret;
		ret = regulator_enable(ctx->dvdd_regulator);
		if (ret)
			return ret;
		ctx->dvdd_on = true;
		usleep_range(5000, 5100);
	}

	ret = regulator_set_voltage(ctx->vci_regulator, 3000000, 3000000);
	if (!ret)
		ret = regulator_enable(ctx->vci_regulator);
	if (ret) {
		if (regulator_disable(ctx->dvdd_regulator)) {
			dev_err(ctx->dev, "cannot roll back DVDD\n");
		} else {
			ctx->dvdd_on = false;
			ctx->power_off_time = ktime_get_boottime();
		}
		return ret;
	}
	ctx->vci_on = true;
	usleep_range(5000, 5100);
	return 0;
}

static int rm69220_power_off(struct lcm *ctx)
{
	int ret;

	if (!ctx->dvdd_on && !ctx->vci_on)
		return 0;

	/* DSI is now in ULPS. VDDI stays high for screen-off touch. */
#if IS_ENABLED(CONFIG_PXLW_IRIS)
	if (iris_is_chip_supported())
		iris_reset_off();
#endif
	if (ctx->vci_on) {
		ret = regulator_disable(ctx->vci_regulator);
		if (ret)
			return ret;
		ctx->vci_on = false;
		usleep_range(5000, 5100);
	}
	if (ctx->dvdd_on) {
		ret = regulator_disable(ctx->dvdd_regulator);
		if (ret)
			return ret;
		ctx->dvdd_on = false;
		usleep_range(5000, 5100);
	}
	ctx->power_off_time = ktime_get_boottime();
	return 0;
}

static int panel_ext_lcm_power_set(struct drm_panel *panel, bool on)
{
	struct lcm *ctx = panel_to_lcm(panel);

	pr_info("%s status=%d\n", __func__, on);
	return on ? rm69220_power_on(ctx) : rm69220_power_off(ctx);
}

static int panel_doze_enable(struct drm_panel *panel,
			void *dsi, dcs_write_gce cb, void *handle)
{
	pr_info("[LCM] %s enter\n", __func__);
	g_aod_enable = 1;
	pr_info("[LCM] %s exit\n", __func__);
	return 0;
}
static int panel_doze_disable(struct drm_panel *panel,
			void *dsi, dcs_write_gce cb, void *handle)
{
	pr_info("[LCM] %s enter\n", __func__);
	g_aod_enable = 0;
	pr_info("[LCM] %s exit\n", __func__);
	return 0;
}

#if IS_ENABLED(CONFIG_TRANSSION_DOZE_BRIGHTNESS_SUPPORT)
static int panel_set_aod_light_mode(void *dsi, dcs_write_gce cb,
			void *handle, unsigned int level)
{
	char page0[] = {0xFE, 0x00};
	char bl_aod_level[] = {0x51, 0x01, 0x58};
	unsigned int aod_mapped_level = 0;

	if (!cb)
		return -1;

	if (level >= 1 && level < 100) {
		aod_mapped_level = 0x03e;
	} else if (level >= 100 && level < 300) {
		aod_mapped_level = 0x057;
	} else {
		aod_mapped_level = 0x158;
	}

	aod_light_set = true;
	WRITE_ONCE(mapped_level, aod_mapped_level);
	pr_info("[LCM] %s level is %u, aod_mapped_level is %u\n",
		__func__, level, aod_mapped_level);

	bl_aod_level[1] = (aod_mapped_level >> 8) & 0x0f;
	bl_aod_level[2] = aod_mapped_level & 0xff;
	/* SP20 sends AOD brightness directly, outside Iris HDR mapping. */
	cb(dsi, handle, page0, sizeof(page0));
	cb(dsi, handle, bl_aod_level, sizeof(bl_aod_level));

	return 0;
}
#endif

static int panel_ata_check(struct drm_panel *panel)
{
	struct mtk_panel_ext *ext = find_panel_ext(panel);

	pr_info("ATA read data %x\n", ext->is_connected);

	return ext->is_connected;
}

static void panel_hbm_fill_alpha(void)
{
	unsigned int level = READ_ONCE(mapped_level);
	unsigned int input = min(READ_ONCE(input_brightness), 4095U);
	const unsigned int *entry;
	u8 *alpha = &hbm_mode_enter_setting[1].para_list[1];

	if (g_aod_enable) {
		alpha[0] = 0x2e;
		alpha[1] = 0x19;
		return;
	}
	if (level >= 3316) {
		alpha[0] = 0x7f;
		alpha[1] = 0x1f;
		return;
	}

	if (level < ARRAY_SIZE(brightness_mapped_to_alpha_low))
		entry = brightness_mapped_to_alpha_low[level];
	else
		entry = brightness_mapped_to_alpha_256[input * 255 / 4095];
	alpha[0] = entry[0];
	alpha[1] = entry[1];
}

static int panel_hbm_set_cmdq(struct drm_panel *panel, void *dsi,
			dcs_write_gce cb, void *handle, bool en)
{
	struct lcm *ctx = panel_to_lcm(panel);
	char page0[] = {0xFE, 0x00};
	char bl_dim_off[] = {0x53, 0x20};
	char bl_dim_on[] = {0x53, 0x28};
	unsigned int clamped = (input_brightness < 4095) ? input_brightness : 4095;
	unsigned int map_index = (clamped * 255) / 4095;

	if (!cb)
		return -1;
	if (ctx->hbm_en == en)
		goto done;

	/* Only the HBM table and dimming restore go through Iris. */
	cb(dsi, handle, page0, sizeof(page0));
	cb(dsi, handle, bl_dim_off, sizeof(bl_dim_off));

	pr_info("%s FPS=%dHz en=%d, mapped_level=%u, aod=%d, map_index=%u\n",
		__func__, READ_ONCE(current_fps), en, mapped_level, g_aod_enable, map_index);

	if (en) {
		panel_hbm_fill_alpha();
		push_table_cb(dsi, cb, handle, hbm_mode_enter_setting,
			ARRAY_SIZE(hbm_mode_enter_setting));
	} else {
		push_table_cb(dsi, cb, handle, hbm_mode_exit_setting,
			ARRAY_SIZE(hbm_mode_exit_setting));
		if (g_aod_enable && mapped_level >= 0x16b && handle) {
			/* SP20 waits in the GCE packet, after the HBM exit writes. */
			if (cmdq_pkt_sleep(handle, CMDQ_US_TO_TICK(35000), CMDQ_GPR_R03)) {
				dev_warn(ctx->dev, "cannot queue AOD dimming delay\n");
			} else {
				rm69220_cb_write(dsi, cb, handle, page0, sizeof(page0));
				rm69220_cb_write(dsi, cb, handle, bl_dim_on, sizeof(bl_dim_on));
			}
		}
	}
	g_dim_enable = 0;
	g_need_dim_enable = 1;
	ctx->hbm_en = en;
	ctx->hbm_wait = true;
	g_hbm_enable = ctx->hbm_en;
done:
	return 0;
}

static int __maybe_unused panel_hbm_set_cmdq_switch(struct drm_panel *panel, void *dsi,
			dcs_write_gce cb, void *handle, bool en)
{
	if (panel_driver_status.panel_hbm_state == en) {
		pr_info("hbm\n");
		return 0;
	}
	pr_info("%s FPS=%dHz en=%d, mapped_level=%u, aod=%d\n",
		__func__, READ_ONCE(current_fps), en, mapped_level, g_aod_enable);
	if (en) {
		panel_hbm_fill_alpha();
		push_table_cb(dsi, cb, handle, hbm_mode_enter_setting,
			ARRAY_SIZE(hbm_mode_enter_setting));
	} else {
		push_table_cb(dsi, cb, handle, hbm_mode_exit_setting,
			ARRAY_SIZE(hbm_mode_exit_setting));
		g_dim_enable = 0;
		g_need_dim_enable = 0;
	}
	panel_driver_status.panel_hbm_state = en;
	return 0;
}

static void panel_hbm_get_state(struct drm_panel *panel, bool *state)
{
	struct lcm *ctx = panel_to_lcm(panel);
	*state = ctx->hbm_en;
}

static void panel_hbm_get_wait_state(struct drm_panel *panel, bool *wait)
{
	struct lcm *ctx = panel_to_lcm(panel);
	*wait = ctx->hbm_wait;
}

static bool panel_hbm_set_wait_state(struct drm_panel *panel, bool wait)
{
	struct lcm *ctx = panel_to_lcm(panel);
	bool old = ctx->hbm_wait;

	ctx->hbm_wait = wait;
	return old;
}

/* SP20 uses a minimum nonzero code of 13 and starts the high range at 3315. */
static unsigned int rm69220_map_brightness(unsigned int level)
{
	if (!level)
		return 0;
	if (level <= 12)
		return 13;
	if (level <= 4095)
		return 13 + (level - 12) * 3302 / 4083;
	return 3315 + (level - 4095) * 780 / 1024;
}

static void rm69220_dim_speed(void *dsi, dcs_write_gce cb, void *handle, u8 speed)
{
	const u8 page[] = { 0xfe, 0x70 };
	const u8 value[] = { 0x0d, speed };

	rm69220_cb_write(dsi, cb, handle, page, sizeof(page));
	rm69220_cb_write(dsi, cb, handle, value, sizeof(value));
}

static void rm69220_dim_modify(void *dsi, dcs_write_gce cb, void *handle, u8 value)
{
	const u8 unlock[] = { 0xf0, 0xaa, 0x13 };
	static const u8 regs[] = { 0xc8, 0xd0, 0xe0, 0xe8 };
	unsigned int i;

	rm69220_cb_write(dsi, cb, handle, unlock, sizeof(unlock));
	for (i = 0; i < ARRAY_SIZE(regs); i++) {
		const u8 cmd[] = { regs[i], value };

		rm69220_cb_write(dsi, cb, handle, cmd, sizeof(cmd));
	}
}

static int lcm_setbacklight_cmdq(void *dsi, dcs_write_gce cb,
				 void *handle, unsigned int level)
{
	const u8 page0[] = { 0xfe, 0x00 };
	const u8 dim_on[] = { 0x53, 0x28 };
	const u8 dim_off[] = { 0x53, 0x20 };
	u8 bl[] = { 0x51, 0, 0 };
	unsigned int dim;

	if (!cb)
		return -EINVAL;

	level = min(level, 5119U);
	WRITE_ONCE(input_brightness, level);
	WRITE_ONCE(mapped_level, rm69220_map_brightness(level));

	if (restore_dim_speed) {
		rm69220_dim_speed(dsi, cb, handle, 0x33);
		restore_dim_speed = false;
	}

	/*
	 * A wake level can arrive before doze_disable, with no later
	 * update to replay it. Keep normal writes during this transition.
	 */
	if (g_aod_enable && mapped_level) {
		if (mapped_level >= 0x16b) {
			rm69220_dim_speed(dsi, cb, handle, 0x03);
			restore_dim_speed = true;
		}
		rm69220_cb_write(dsi, cb, handle, page0, sizeof(page0));
		if (restore_dim_speed)
			rm69220_cb_write(dsi, cb, handle, dim_on, sizeof(dim_on));
		goto write_level;
	}

	rm69220_cb_write(dsi, cb, handle, page0, sizeof(page0));
	dim = READ_ONCE(panel_driver_status.dimming_status);
	/* Leave concurrent sysfs requests pending while queuing commands. */
	if ((dim == 1 || dim == 2) &&
	    try_cmpxchg(&panel_driver_status.dimming_status, &dim, 100U)) {
		rm69220_dim_modify(dsi, cb, handle, dim == 1 ? 0x20 : 0x06);
		g_dim_enable = 0;
	}
	if (!g_dim_enable && g_need_dim_enable) {
		rm69220_cb_write(dsi, cb, handle, dim_on, sizeof(dim_on));
		g_dim_enable = 1;
	}
	if (aod_light_set)
		aod_light_set = false;
	else
		g_need_dim_enable = 1;
	if (!mapped_level || !dim) {
		rm69220_cb_write(dsi, cb, handle, dim_off, sizeof(dim_off));
		g_dim_enable = 0;
		g_need_dim_enable = 0;
	}

write_level:
	bl[1] = mapped_level >> 8;
	bl[2] = mapped_level & 0xff;
	rm69220_cb_write(dsi, cb, handle, bl, sizeof(bl));
	pr_info("%s level = %u, mapped_level = %u dimming_status = %u\n",
		__func__, input_brightness, mapped_level,
		READ_ONCE(panel_driver_status.dimming_status));
	return 0;
}

static struct mtk_panel_params ext_params = {
	.pll_clk = PLL_CLOCK_144,
	.data_rate = PLL_CLOCK_144 * 2,
	.change_fps_by_vfp_send_cmd = 1,
	.cust_esd_check = 0,
	.esd_check_enable = 0,
	.lcm_esd_check_table[0] = {
		.cmd = 0x0a,
		.count = 1,
		.para_list[0] = 0x9c,
	},
	.physical_width_um = PHYSICAL_WIDTH,
	.physical_height_um = PHYSICAL_HEIGHT,
	.lp_perline_en = 0,
	.cmd_null_pkt_en = 1,
	.cmd_null_pkt_len = 0,
	.output_mode = MTK_PANEL_DSC_SINGLE_PORT,
	.dsc_param_load_mode = 0,
	.lcm_color_mode = MTK_DRM_COLOR_MODE_DISPLAY_P3,
	.dsc_params = {
		.enable = 1,
		.ver = 17,
		.slice_mode = 1,
		.rgb_swap = 0,
		.dsc_cfg = 34,
		.rct_on = 1,
		.bit_per_channel = 8,
		.dsc_line_buf_depth = 9,
		.bp_enable = 1,
		.bit_per_pixel = 128,
		.pic_height = FRAME_HEIGHT,
		.pic_width = FRAME_WIDTH,
		.slice_height = 12,
		.slice_width = (FRAME_WIDTH/2),
		.chunk_size = 540,
		.xmit_delay = 512,
		.dec_delay = 526,
		.scale_value = 32,
		.increment_interval = 287,
		.decrement_interval = 7,
		.line_bpg_offset = 12,
		.nfl_bpg_offset = 2235,
		.slice_bpg_offset = 2170,
		.initial_offset = 6144,
		.final_offset = 4336,
		.flatness_minqp = 3,
		.flatness_maxqp = 12,
		.rc_model_size = 8192,
		.rc_edge_factor = 6,
		.rc_quant_incr_limit0 = 11,
		.rc_quant_incr_limit1 = 11,
		.rc_tgt_offset_hi = 3,
		.rc_tgt_offset_lo = 3,

		.ext_pps_cfg = {
			.enable = 1,
			.rc_buf_thresh = rm692j0_fhdp_dsi_cmd_144hz_dphy_buf_thresh,
			.range_min_qp = rm692j0_fhdp_dsi_cmd_144hz_dphy_range_min_qp,
			.range_max_qp = rm692j0_fhdp_dsi_cmd_144hz_dphy_range_max_qp,
			.range_bpg_ofs = rm692j0_fhdp_dsi_cmd_144hz_dphy_range_bpg_ofs,
		},
	},
	.dyn_fps = {
		.switch_en = 0,
		.dfps_cmd_table[0] = {0, 2, {0xFE, 0x00}},
		.dfps_cmd_table[1] = {0, 2, {0x2F, 0x00}},
	},
};

static struct mtk_panel_params ext_params_120hz = {
	.pll_clk = PLL_CLOCK_120,
	.data_rate = PLL_CLOCK_120 * 2,
	.change_fps_by_vfp_send_cmd = 1,
	.cust_esd_check = 0,
	.esd_check_enable = 0,
	.lcm_esd_check_table[0] = {
		.cmd = 0x0a,
		.count = 1,
		.para_list[0] = 0x9c,
	},
	.physical_width_um = PHYSICAL_WIDTH,
	.physical_height_um = PHYSICAL_HEIGHT,
	.lp_perline_en = 0,
	.cmd_null_pkt_en = 1,
	.cmd_null_pkt_len = 0,
	.output_mode = MTK_PANEL_DSC_SINGLE_PORT,
	.dsc_param_load_mode = 0,
	.lcm_color_mode = MTK_DRM_COLOR_MODE_DISPLAY_P3,
	.dsc_params = {
		.enable = 1,
		.ver = 17,
		.slice_mode = 1,
		.rgb_swap = 0,
		.dsc_cfg = 34,
		.rct_on = 1,
		.bit_per_channel = 8,
		.dsc_line_buf_depth = 9,
		.bp_enable = 1,
		.bit_per_pixel = 128,
		.pic_height = FRAME_HEIGHT,
		.pic_width = FRAME_WIDTH,
		.slice_height = 12,
		.slice_width = (FRAME_WIDTH/2),
		.chunk_size = 540,
		.xmit_delay = 512,
		.dec_delay = 526,
		.scale_value = 32,
		.increment_interval = 287,
		.decrement_interval = 7,
		.line_bpg_offset = 12,
		.nfl_bpg_offset = 2235,
		.slice_bpg_offset = 2170,
		.initial_offset = 6144,
		.final_offset = 4336,
		.flatness_minqp = 3,
		.flatness_maxqp = 12,
		.rc_model_size = 8192,
		.rc_edge_factor = 6,
		.rc_quant_incr_limit0 = 11,
		.rc_quant_incr_limit1 = 11,
		.rc_tgt_offset_hi = 3,
		.rc_tgt_offset_lo = 3,

		.ext_pps_cfg = {
			.enable = 1,
			.rc_buf_thresh = rm692j0_fhdp_dsi_cmd_144hz_dphy_buf_thresh,
			.range_min_qp = rm692j0_fhdp_dsi_cmd_144hz_dphy_range_min_qp,
			.range_max_qp = rm692j0_fhdp_dsi_cmd_144hz_dphy_range_max_qp,
			.range_bpg_ofs = rm692j0_fhdp_dsi_cmd_144hz_dphy_range_bpg_ofs,
		},
	},
	.dyn_fps = {
		.switch_en = 0,
		.dfps_cmd_table[0] = {0, 2, {0xFE, 0x00}},
		.dfps_cmd_table[1] = {0, 2, {0x2F, 0x05}},
	},
};

static struct mtk_panel_params ext_params_60hz = {
	.pll_clk = PLL_CLOCK_60,
	.data_rate = PLL_CLOCK_60 * 2,
	.change_fps_by_vfp_send_cmd = 1,
	.cust_esd_check = 0,
	.esd_check_enable = 0,
	.lcm_esd_check_table[0] = {
		.cmd = 0x0a,
		.count = 1,
		.para_list[0] = 0x9c,
	},
	.physical_width_um = PHYSICAL_WIDTH,
	.physical_height_um = PHYSICAL_HEIGHT,
	.lp_perline_en = 0,
	.cmd_null_pkt_en = 1,
	.cmd_null_pkt_len = 0,
	.output_mode = MTK_PANEL_DSC_SINGLE_PORT,
	.dsc_param_load_mode = 0,
	.lcm_color_mode = MTK_DRM_COLOR_MODE_DISPLAY_P3,
	.dsc_params = {
		.enable = 1,
		.ver = 17,
		.slice_mode = 1,
		.rgb_swap = 0,
		.dsc_cfg = 34,
		.rct_on = 1,
		.bit_per_channel = 8,
		.dsc_line_buf_depth = 9,
		.bp_enable = 1,
		.bit_per_pixel = 128,
		.pic_height = FRAME_HEIGHT,
		.pic_width = FRAME_WIDTH,
		.slice_height = 12,
		.slice_width = (FRAME_WIDTH/2),
		.chunk_size = 540,
		.xmit_delay = 512,
		.dec_delay = 526,
		.scale_value = 32,
		.increment_interval = 287,
		.decrement_interval = 7,
		.line_bpg_offset = 12,
		.nfl_bpg_offset = 2235,
		.slice_bpg_offset = 2170,
		.initial_offset = 6144,
		.final_offset = 4336,
		.flatness_minqp = 3,
		.flatness_maxqp = 12,
		.rc_model_size = 8192,
		.rc_edge_factor = 6,
		.rc_quant_incr_limit0 = 11,
		.rc_quant_incr_limit1 = 11,
		.rc_tgt_offset_hi = 3,
		.rc_tgt_offset_lo = 3,

		.ext_pps_cfg = {
			.enable = 1,
			.rc_buf_thresh = rm692j0_fhdp_dsi_cmd_144hz_dphy_buf_thresh,
			.range_min_qp = rm692j0_fhdp_dsi_cmd_144hz_dphy_range_min_qp,
			.range_max_qp = rm692j0_fhdp_dsi_cmd_144hz_dphy_range_max_qp,
			.range_bpg_ofs = rm692j0_fhdp_dsi_cmd_144hz_dphy_range_bpg_ofs,
		},
	},
	.dyn_fps = {
		.switch_en = 0,
		.dfps_cmd_table[0] = {0, 2, {0xFE, 0x00}},
		.dfps_cmd_table[1] = {0, 2, {0x2F, 0x06}},
	},
};

struct drm_display_mode *get_mode_by_id(struct drm_connector *connector,
	unsigned int mode)
{
	struct drm_display_mode *m = NULL;
	unsigned int i = 0;

	list_for_each_entry(m, &connector->modes, head) {
		if (i == mode)
			return m;
		i++;
	}
	return NULL;
}


static int mtk_panel_ext_param_set(struct drm_panel *panel,
			struct drm_connector *connector, unsigned int mode)
{
	struct mtk_panel_ext *ext = find_panel_ext(panel);
	struct drm_display_mode *m = get_mode_by_id(connector, mode);
	int vrefresh;

	if (!m || !ext)
		return 1;
	vrefresh = drm_mode_vrefresh(m);

	pr_info("%s set mode=%d FPS from %d to %d\n",
		__func__, mode, READ_ONCE(current_fps), vrefresh);
	if (vrefresh == 60 || vrefresh == 40)
		ext->params = &ext_params_60hz;
	else if (vrefresh == 120)
		ext->params = &ext_params_120hz;
	else if (vrefresh == 144)
		ext->params = &ext_params;
	else
		return 1;

	WRITE_ONCE(current_fps, vrefresh);
	return 0;
}

static struct mtk_panel_funcs ext_funcs = {
	.reset = panel_ext_reset,
	.lcm_power_set = panel_ext_lcm_power_set,
	.set_backlight_cmdq = lcm_setbacklight_cmdq,
	.ext_param_set = mtk_panel_ext_param_set,
#if IS_ENABLED(CONFIG_TRANSSION_DOZE_BRIGHTNESS_SUPPORT)
	.set_aod_light_mode = panel_set_aod_light_mode,
#endif
	.ata_check = panel_ata_check,
	.hbm_set_cmdq = panel_hbm_set_cmdq,
	.hbm_get_state = panel_hbm_get_state,
	.hbm_get_wait_state = panel_hbm_get_wait_state,
	.hbm_set_wait_state = panel_hbm_set_wait_state,
	.doze_enable = panel_doze_enable,
	.doze_disable = panel_doze_disable,
};

struct panel_desc {
	const struct drm_display_mode *modes;
	unsigned int num_modes;

	unsigned int bpc;

	struct {
		unsigned int width;
		unsigned int height;
	} size;

	struct {
		unsigned int prepare;
		unsigned int enable;
		unsigned int disable;
		unsigned int unprepare;
	} delay;
};

static int lcm_get_modes(struct drm_panel *panel, struct drm_connector *connector)
{
	struct drm_display_mode *mode;
	struct drm_display_mode *mode1;
	struct drm_display_mode *mode2;
	struct drm_display_mode *mode3;

	mode = drm_mode_duplicate(connector->dev, &switch_mode_144hz);
	if (!mode) {
		dev_err(connector->dev->dev, "failed to add mode %ux%ux@%u\n",
			switch_mode_144hz.hdisplay, switch_mode_144hz.vdisplay,
			drm_mode_vrefresh(&switch_mode_144hz));
		return -ENOMEM;
	}

	drm_mode_set_name(mode);
	mode->type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
	drm_mode_probed_add(connector, mode);

	mode1 = drm_mode_duplicate(connector->dev, &switch_mode_120hz);
	if (!mode1)
		return -ENOMEM;

	drm_mode_set_name(mode1);
	mode1->type = DRM_MODE_TYPE_DRIVER;
	drm_mode_probed_add(connector, mode1);

	mode2 = drm_mode_duplicate(connector->dev, &switch_mode_60hz);
	if (!mode2) {
		dev_err(connector->dev->dev, "failed to add mode %ux%ux@%u\n",
			switch_mode_60hz.hdisplay, switch_mode_60hz.vdisplay,
			drm_mode_vrefresh(&switch_mode_60hz));
		return -ENOMEM;
	}

	drm_mode_set_name(mode2);
	mode2->type = DRM_MODE_TYPE_DRIVER;
	drm_mode_probed_add(connector, mode2);

	mode3 = drm_mode_duplicate(connector->dev, &switch_mode_40hz);
	if (!mode3)
		return -ENOMEM;

	drm_mode_set_name(mode3);
	mode3->type = DRM_MODE_TYPE_DRIVER;
	drm_mode_probed_add(connector, mode3);

	connector->display_info.width_mm = 69;
	connector->display_info.height_mm = 157;

	return 4;
}

static const struct drm_panel_funcs lcm_drm_funcs = {
	.disable = lcm_disable,
	.unprepare = lcm_unprepare,
	.prepare = lcm_prepare,
	.enable = lcm_enable,
	.get_modes = lcm_get_modes,
};

static int lcm_regulator_power_init(struct lcm *ctx)
{
	int ret;

	ctx->dvdd_regulator = devm_regulator_get(ctx->dev, "dvdd");
	if (IS_ERR_OR_NULL(ctx->dvdd_regulator)) {
		ret = ctx->dvdd_regulator ? PTR_ERR(ctx->dvdd_regulator) : -ENODEV;
		dev_err(ctx->dev, "cannot get dvdd regulator ret[%d]\n", ret);
		return ret;
	}
	ret = regulator_set_voltage(ctx->dvdd_regulator, 1254000, 1254000);
	if (ret < 0) {
		dev_err(ctx->dev, "cannot set dvdd vol ret[%d]\n", ret);
		return ret;
	}
	ret = regulator_enable(ctx->dvdd_regulator);
	if (ret < 0) {
		dev_err(ctx->dev, "cannot enable dvdd ret[%d]\n", ret);
		return ret;
	}

	ctx->vci_regulator = devm_regulator_get(ctx->dev, "vci");
	if (IS_ERR_OR_NULL(ctx->vci_regulator)) {
		ret = ctx->vci_regulator ? PTR_ERR(ctx->vci_regulator) : -ENODEV;
		dev_err(ctx->dev, "cannot get vci regulator ret[%d]\n", ret);
		goto err_disable_dvdd;
	}
	ret = regulator_set_voltage(ctx->vci_regulator, 3000000, 3000000);
	if (ret < 0) {
		dev_err(ctx->dev, "cannot set vci vol ret[%d]\n", ret);
		goto err_disable_dvdd;
	}
	ret = regulator_enable(ctx->vci_regulator);
	if (ret < 0) {
		dev_err(ctx->dev, "cannot enable vci ret[%d]\n", ret);
		goto err_disable_dvdd;
	}

	return 0;

err_disable_dvdd:
	regulator_disable(ctx->dvdd_regulator);
	return ret;
}

static ssize_t lcm_name_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct lcm *ctx = container_of(attr, struct lcm, name_attr);

	/* ColorDisplayService matches the bound driver name without a newline. */
	return sysfs_emit(buf, "%s", dev_driver_string(ctx->dev));
}

#if IS_ENABLED(CONFIG_TRANSSION_DOZE_BRIGHTNESS_SUPPORT)
static ssize_t lcm_doze_backlight_show(struct kobject *kobj,
				       struct kobj_attribute *attr, char *buf)
{
	struct lcm *ctx = container_of(attr, struct lcm, doze_attr);
	const u32 *bl = ctx->doze_backlight;

	/* SystemUI expects the SP20 prefix and trailing separator. */
	return sysfs_emit(buf, "lcm_doze_backlight:%u;%u;%u;%u;",
			  bl[0], bl[1], bl[2], bl[3]);
}

static bool rm69220_init_doze_attr(struct lcm *ctx)
{
	struct kobj_attribute *attr = &ctx->doze_attr;
	u32 *bl = ctx->doze_backlight;

	if (of_property_read_u32_array(ctx->dev->of_node, "doze_backlight",
				       bl, ARRAY_SIZE(ctx->doze_backlight)) ||
	    !bl[0] || bl[0] >= ARRAY_SIZE(ctx->doze_backlight))
		return false;

	sysfs_attr_init(&attr->attr);
	attr->attr.name = "lcm_doze_backlight";
	attr->attr.mode = 0444;
	attr->show = lcm_doze_backlight_show;
	return true;
}
#endif

static ssize_t lcm_dimming_state_show(struct kobject *kobj,
				      struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "dimming status:%u",
			  READ_ONCE(panel_driver_status.dimming_status));
}

static ssize_t lcm_dimming_state_store(struct kobject *kobj,
				       struct kobj_attribute *attr,
				       const char *buf, size_t count)
{
	struct lcm *ctx = container_of(attr, struct lcm, dim_attr);
	unsigned int value, state;
	int event, ret;

	ret = kstrtouint(buf, 10, &value);
	if (ret)
		return ret;

	switch (value) {
	case 0:
	case 1024:
		state = 0;
		event = TRAN_DISP_BLANK_ENTER_DIMMING_OFF_NOTIFY;
		break;
	case 1:
	case 2048:
		state = 1;
		event = TRAN_DISP_BLANK_ENTER_DIMMING_ON_NOTIFY;
		break;
	default:
		return -EINVAL;
	}

	/* Keep writers and their blocking notifications in the same order. */
	mutex_lock(&ctx->dim_lock);
	WRITE_ONCE(panel_driver_status.dimming_status, state);
	mtk_disp_notifier_call_chain(MTK_DISP_EVENT_BLANK, &event);
	mutex_unlock(&ctx->dim_lock);
	return count;
}

static ssize_t lcm_hbm_state_show(struct kobject *kobj,
				  struct kobj_attribute *attr, char *buf)
{
	/* The stock node returns this constant and not the panel state. */
	return sysfs_emit(buf, "0xFA\n");
}

static ssize_t lcm_hbm_state_store(struct kobject *kobj,
				   struct kobj_attribute *attr,
				   const char *buf, size_t count)
{
	unsigned long value;
	int ret;

	ret = kstrtoul(buf, 10, &value);
	if (ret)
		return ret;

	/* Like the stock node, accept but ignore any other value. */
	pr_info("%s value=%lu\n", __func__, value);
	/* HBM dims the image for the level at entry. Level 0 would blank it. */
	if (value == 1 && !READ_ONCE(mapped_level))
		pr_info("%s: ignored, backlight is off\n", __func__);
	else if (value <= 1)
		mtkfb_set_panel_hbm(value);

	return count;
}

static int rm69220_register_display(struct lcm *ctx)
{
	struct kobj_attribute *attr = &ctx->name_attr;
	int ret;

	ctx->tran_display = kobject_create_and_add("tran_display", kernel_kobj);
	if (!ctx->tran_display)
		return -ENOMEM;

	sysfs_attr_init(&attr->attr);
	attr->attr.name = "lcm_name";
	attr->attr.mode = 0444;
	attr->show = lcm_name_show;
	ctx->display_attrs[0] = &attr->attr;

	mutex_init(&ctx->dim_lock);
	attr = &ctx->dim_attr;
	sysfs_attr_init(&attr->attr);
	attr->attr.name = "lcm_dimming_state";
	attr->attr.mode = 0664;
	attr->show = lcm_dimming_state_show;
	attr->store = lcm_dimming_state_store;
	ctx->display_attrs[1] = &attr->attr;

	attr = &ctx->hbm_attr;
	sysfs_attr_init(&attr->attr);
	attr->attr.name = "lcm_hbm_state";
	attr->attr.mode = 0664;
	attr->show = lcm_hbm_state_show;
	attr->store = lcm_hbm_state_store;
	ctx->display_attrs[2] = &attr->attr;
#if IS_ENABLED(CONFIG_TRANSSION_DOZE_BRIGHTNESS_SUPPORT)
	if (rm69220_init_doze_attr(ctx))
		ctx->display_attrs[3] = &ctx->doze_attr.attr;
	else
		dev_warn(ctx->dev, "invalid doze brightness levels\n");
#endif
	ctx->display_group.attrs = ctx->display_attrs;
	ret = sysfs_create_group(ctx->tran_display, &ctx->display_group);
	if (ret) {
		kobject_put(ctx->tran_display);
		ctx->tran_display = NULL;
	}
	return ret;
}

static void rm69220_unregister_display(struct lcm *ctx)
{
	if (!ctx->tran_display)
		return;

	sysfs_remove_group(ctx->tran_display, &ctx->display_group);
	kobject_put(ctx->tran_display);
	ctx->tran_display = NULL;
}

static int lcm_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct device_node *dsi_node, *remote_node = NULL, *endpoint = NULL;
	struct lcm *ctx;
	struct device_node *backlight;
	int ret;

	pr_info("%s+\n", __func__);

	dsi_node = of_get_parent(dev->of_node);
	if (dsi_node) {
		endpoint = of_graph_get_next_endpoint(dsi_node, NULL);
		if (endpoint) {
			remote_node = of_graph_get_remote_port_parent(endpoint);
			if (!remote_node) {
				pr_info("No panel connected,skip probe lcm\n");
				return -ENODEV;
			}
			pr_info("device node name:%s\n", remote_node->name);
		}
	}
	if (remote_node != dev->of_node) {
		pr_info("%s+ skip probe due to not current lcm\n", __func__);
		return -ENODEV;
	}

	panel_driver_status.dimming_status = 100;

	ctx = devm_drm_panel_alloc(dev, struct lcm, panel, &lcm_drm_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	mipi_dsi_set_drvdata(dsi, ctx);

	ctx->dev = dev;
	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	/*
	 * Sama dengan modul vendor (mode_flags 0xc05): video + sync pulse,
	 * non-continuous clock, LPM. Bukan burst mode.
	 */
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_SYNC_PULSE |
			 MIPI_DSI_CLOCK_NON_CONTINUOUS | MIPI_DSI_MODE_LPM;

	backlight = of_parse_phandle(dev->of_node, "backlight", 0);
	if (backlight) {
		ctx->backlight = of_find_backlight_by_node(backlight);
		of_node_put(backlight);

		if (!ctx->backlight)
			return -EPROBE_DEFER;
	}

	ctx->vddi_gpio = devm_gpiod_get(dev, "vddi", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->vddi_gpio)) {
		dev_err(dev, "cannot get vddi-gpios %ld\n", PTR_ERR(ctx->vddi_gpio));
		return PTR_ERR(ctx->vddi_gpio);
	}
	devm_gpiod_put(dev, ctx->vddi_gpio);

	ret = lcm_regulator_power_init(ctx);
	if (ret < 0)
		return ret;
	ctx->dvdd_on = true;
	ctx->vci_on = true;

	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset_gpio)) {
		ret = PTR_ERR(ctx->reset_gpio);
		dev_err(dev, "%s: cannot get reset-gpios %d\n", __func__, ret);
		goto err_disable_regulators;
	}
	devm_gpiod_put(dev, ctx->reset_gpio);

	ctx->prepared = true;
	ctx->enabled = true;

	drm_panel_add(&ctx->panel);

	ret = mipi_dsi_attach(dsi);
	if (ret < 0)
		goto err_remove_panel;

	ret = mtk_panel_ext_create(dev, &ext_params, &ext_funcs, &ctx->panel);
	if (ret < 0)
		goto err_detach_dsi;

	ret = rm69220_register_display(ctx);
	if (ret)
		dev_warn(dev, "cannot publish panel attributes: %d\n", ret);
#if LCM_MIPISWITCH_TE_DELAY
	ctx->lcm_dst_datarate = ext_params_120hz.data_rate;
#endif

	pr_info("%s-\n", __func__);

	return 0;

err_detach_dsi:
	mipi_dsi_detach(dsi);
err_remove_panel:
	drm_panel_remove(&ctx->panel);
err_disable_regulators:
	regulator_disable(ctx->vci_regulator);
	regulator_disable(ctx->dvdd_regulator);
	return ret;
}

static void lcm_remove(struct mipi_dsi_device *dsi)
{
	struct lcm *ctx = mipi_dsi_get_drvdata(dsi);
	struct mtk_panel_ctx *ext_ctx = find_panel_ctx(&ctx->panel);

	rm69220_unregister_display(ctx);
	mipi_dsi_detach(dsi);
	drm_panel_remove(&ctx->panel);

	if (ext_ctx != NULL) {
		mtk_panel_detach(ext_ctx);
		mtk_panel_remove(ext_ctx);
	}
	if (rm69220_power_off(ctx))
		dev_warn(ctx->dev, "cannot release panel supplies\n");
}

static void lcm_shutdown(struct mipi_dsi_device *dsi)
{
	struct lcm *ctx = mipi_dsi_get_drvdata(dsi);

	pr_info("[LCM] %s ctx->prepared=%d, begin\n", __func__, ctx->prepared);
	if (ctx->prepared) {
		lcm_dcs_write_seq_static(ctx, 0x53, 0x20);
		mdelay(17);
		lcm_dcs_write_seq_static(ctx, 0x51, 0x00, 0x00);
	}
	lcm_disable(&ctx->panel);
}

static const struct of_device_id lcm_of_match[] = {
	{ .compatible = "rm69220,fhdp,dsi,vdo,dsc,csot,csot,144hz,x6871", },
	{ }
};

MODULE_DEVICE_TABLE(of, lcm_of_match);

static struct mipi_dsi_driver lcm_driver = {
	.probe = lcm_probe,
	.remove = lcm_remove,
	.shutdown = lcm_shutdown,
	.driver = {
		.name = "rm69220_fhdp_dsi_vdo_dsc_csot_csot_144hz_x6871",
		.owner = THIS_MODULE,
		.of_match_table = lcm_of_match,
	},
};

module_mipi_dsi_driver(lcm_driver);

MODULE_AUTHOR("Transsion Inc.");
MODULE_DESCRIPTION("RM69220 RAMLESS VDO 144HZ AMOLED Panel Driver");
MODULE_LICENSE("GPL v2");
