// SPDX-License-Identifier: GPL-2.0-only
/*
 * Transsion X6871 sensorhub platform integration (mediatek,tran_sensor).
 *
 * Parses /soc/tran_sensor_cust from stock DTBO and relays scaled OLED
 * brightness (IPI cmd 12) and HWC RGB data (IPI cmd 13) to stock SCP.
 */

#define pr_fmt(fmt) "tran_sensor " fmt

#include <linux/atomic.h>
#include <linux/hrtimer.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include "leds-mtk-tran.h"
#include "sensor_comm.h"
#include "tran_sensor.h"

#if IS_ENABLED(CONFIG_TRAN_SENSORHUB_SUPPORT)

#define TRAN_BRIGHTNESS_POLL_MS 25

struct tran_brightness_payload {
	uint32_t brightness;
	uint32_t reserved;
} __packed __aligned(4);

struct tran_cwb_payload {
	uint32_t r;
	uint32_t g;
	uint32_t b;
	uint32_t sensor_type;
} __packed __aligned(4);

struct tran_sensor_ctx {
	bool probed;
	bool brightness_support;
	bool vrefresh_support;
	bool cwb_support;
	bool ml_als_support;
	bool ml_nv_support;
	uint32_t nv_restore_times;
	struct tran_sensor_roi ml_roi;
	uint32_t dts_sensor_types[6];

	atomic_t als_enabled;
	atomic_t als_epoch;
	int work_epoch;
	int last_brightness;
	struct hrtimer brightness_timer;
	struct workqueue_struct *brightness_wq;
	struct work_struct brightness_work;
};

static DEFINE_MUTEX(tran_state_lock);

static struct tran_sensor_ctx g_tran_ctx = {
	.nv_restore_times = 1,
	.last_brightness = -1,
};

static int tran_sensor_send_ctrl(int sensor_type, int cmd,
				 const void *payload, uint8_t length)
{
	struct sensor_comm_ctrl *ctrl;
	uint32_t ctrl_size;
	int ret;

	ctrl_size = ipi_comm_size(sizeof(*ctrl) + length);
	ctrl = kzalloc(ctrl_size, GFP_KERNEL);
	if (!ctrl)
		return -ENOMEM;

	ctrl->sensor_type = sensor_type;
	ctrl->command = cmd;
	ctrl->length = length;
	if (length && payload)
		memcpy(ctrl->data, payload, length);

	ret = sensor_comm_ctrl_send(ctrl, ctrl_size);
	kfree(ctrl);
	return ret;
}

static void tran_brightness_work_func(struct work_struct *work)
{
	struct tran_sensor_ctx *ctx =
		container_of(work, struct tran_sensor_ctx, brightness_work);
	struct tran_brightness_payload payload = { 0 };
	int cur_epoch;
	int level;
	int ret;

	BUILD_BUG_ON(sizeof(payload) != 8);

	if (!atomic_read(&ctx->als_enabled))
		return;

	cur_epoch = atomic_read(&ctx->als_epoch);
	if (cur_epoch != ctx->work_epoch) {
		ctx->last_brightness = -1;
		ctx->work_epoch = cur_epoch;
	}

	level = READ_ONCE(g_tran_brightness_level);
	if (level == ctx->last_brightness)
		return;

	payload.brightness = (uint32_t)level;
	ret = tran_sensor_send_ctrl(SENSOR_TYPE_LIGHT,
				    SENS_COMM_CTRL_DEBUG_CMD,
				    &payload, sizeof(payload));
	if (ret >= 0)
		ctx->last_brightness = level;
	else
		pr_warn_ratelimited("send brightness %d fail %d\n", level, ret);
}

static enum hrtimer_restart tran_brightness_timer_cb(struct hrtimer *timer)
{
	struct tran_sensor_ctx *ctx =
		container_of(timer, struct tran_sensor_ctx, brightness_timer);

	if (!atomic_read(&ctx->als_enabled))
		return HRTIMER_NORESTART;

	if (ctx->brightness_wq)
		queue_work(ctx->brightness_wq, &ctx->brightness_work);

	hrtimer_forward_now(timer, ms_to_ktime(TRAN_BRIGHTNESS_POLL_MS));
	return HRTIMER_RESTART;
}

void tran_sensor_handle_als_enable(bool en)
{
	struct tran_sensor_ctx *ctx = &g_tran_ctx;

	mutex_lock(&tran_state_lock);
	if (!READ_ONCE(ctx->probed) || !ctx->brightness_support) {
		mutex_unlock(&tran_state_lock);
		return;
	}

	if (en) {
		atomic_inc(&ctx->als_epoch);
		atomic_set(&ctx->als_enabled, 1);
		if (ctx->brightness_wq)
			queue_work(ctx->brightness_wq, &ctx->brightness_work);
		hrtimer_start(&ctx->brightness_timer,
			      ms_to_ktime(TRAN_BRIGHTNESS_POLL_MS),
			      HRTIMER_MODE_REL);
	} else {
		atomic_set(&ctx->als_enabled, 0);
		hrtimer_cancel(&ctx->brightness_timer);
		cancel_work_sync(&ctx->brightness_work);
	}
	mutex_unlock(&tran_state_lock);
}

int tran_sensor_transfer_hwc_cwb_data(struct hf_device *hfdev,
				      int sensor_type, uint8_t *data,
				      uint8_t len)
{
	struct tran_cwb_payload payload = { 0 };

	BUILD_BUG_ON(sizeof(payload) != 16);

	if (!data || len < 3)
		return -EINVAL;

	payload.r = data[0];
	payload.g = data[1];
	payload.b = data[2];
	payload.sensor_type = (uint32_t)sensor_type;

	return tran_sensor_send_ctrl(sensor_type,
				     SENS_COMM_CTRL_HOST_PARAM_CMD,
				     &payload, sizeof(payload));
}

bool tran_sensor_ml_nv_enabled(void)
{
	return g_tran_ctx.probed && g_tran_ctx.ml_nv_support;
}

uint32_t tran_sensor_get_nv_restore_times(void)
{
	return g_tran_ctx.nv_restore_times;
}

bool tran_sensor_cwb_supported(void)
{
	return g_tran_ctx.probed && g_tran_ctx.cwb_support &&
	       g_tran_ctx.ml_als_support;
}

int tran_sensor_get_als_roi(struct tran_sensor_roi *roi)
{
	if (!roi || !tran_sensor_cwb_supported())
		return -ENODEV;

	*roi = g_tran_ctx.ml_roi;
	return 0;
}

static void tran_sensor_parse_dt(struct device_node *np,
				 struct tran_sensor_ctx *ctx)
{
	uint32_t val = 0;
	uint32_t un_als[4] = { 0 };
	uint32_t ml_lcm[4] = { 0 };
	uint32_t ml_nv[3] = { 0 };

	if (!of_property_read_u32(np, "tran-get-brightness-level-support", &val))
		ctx->brightness_support = (val != 0);
	if (!of_property_read_u32(np, "tran-get-vrefresh-support", &val))
		ctx->vrefresh_support = (val != 0);
	if (!of_property_read_u32(np, "tran-cwb-support", &val))
		ctx->cwb_support = (val != 0);

	if (!of_property_read_u32_array(np, "un_als_support", un_als,
					ARRAY_SIZE(un_als)))
		ctx->ml_als_support = (un_als[0] != 0);

	if (!of_property_read_u32_array(np, "ml_lcm_info", ml_lcm,
					ARRAY_SIZE(ml_lcm))) {
		ctx->ml_roi.x = ml_lcm[0];
		ctx->ml_roi.y = ml_lcm[1];
		ctx->ml_roi.w = ml_lcm[2];
		ctx->ml_roi.h = ml_lcm[3];
	}

	if (!of_property_read_u32_array(np, "ml_nv_info", ml_nv,
					ARRAY_SIZE(ml_nv)))
		ctx->ml_nv_support = (ml_nv[0] != 0);

	if (!of_property_read_u32(np, "nv_restore_time", &val) && val > 0)
		ctx->nv_restore_times = min_t(uint32_t, val, TRAN_NV_MAX_SLOTS);
	else
		ctx->nv_restore_times = 1;

	of_property_read_u32_array(np, "sensor_type", ctx->dts_sensor_types,
				   ARRAY_SIZE(ctx->dts_sensor_types));
}

static int tran_sensor_probe(struct platform_device *pdev)
{
	struct tran_sensor_ctx *ctx = &g_tran_ctx;

	if (!pdev->dev.of_node)
		return -ENODEV;

	tran_sensor_parse_dt(pdev->dev.of_node, ctx);

	ctx->brightness_wq = alloc_ordered_workqueue("tran_brightness_wq", 0);
	if (!ctx->brightness_wq)
		return -ENOMEM;

	INIT_WORK(&ctx->brightness_work, tran_brightness_work_func);
	hrtimer_init(&ctx->brightness_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	ctx->brightness_timer.function = tran_brightness_timer_cb;
	atomic_set(&ctx->als_enabled, 0);
	atomic_set(&ctx->als_epoch, 0);
	ctx->work_epoch = 0;
	ctx->last_brightness = -1;
	WRITE_ONCE(ctx->probed, true);

	pr_info("probed: brightness=%u cwb=%u roi=(%u,%u,%u,%u) nv=%u/%u\n",
		ctx->brightness_support, ctx->cwb_support,
		ctx->ml_roi.x, ctx->ml_roi.y, ctx->ml_roi.w, ctx->ml_roi.h,
		ctx->ml_nv_support, ctx->nv_restore_times);
	return 0;
}

static void tran_sensor_remove(struct platform_device *pdev)
{
	struct tran_sensor_ctx *ctx = &g_tran_ctx;

	mutex_lock(&tran_state_lock);
	WRITE_ONCE(ctx->probed, false);
	atomic_set(&ctx->als_enabled, 0);
	hrtimer_cancel(&ctx->brightness_timer);
	cancel_work_sync(&ctx->brightness_work);
	mutex_unlock(&tran_state_lock);

	if (ctx->brightness_wq) {
		destroy_workqueue(ctx->brightness_wq);
		ctx->brightness_wq = NULL;
	}
}

static const struct of_device_id tran_sensor_of_match[] = {
	{ .compatible = "mediatek,tran_sensor" },
	{},
};
MODULE_DEVICE_TABLE(of, tran_sensor_of_match);

static struct platform_driver tran_sensor_driver = {
	.probe = tran_sensor_probe,
	.remove = tran_sensor_remove,
	.driver = {
		.name = "tran_sensor",
		.of_match_table = tran_sensor_of_match,
	},
};

int tran_sensor_init(void)
{
	return platform_driver_register(&tran_sensor_driver);
}

void tran_sensor_exit(void)
{
	platform_driver_unregister(&tran_sensor_driver);
}

#endif /* IS_ENABLED(CONFIG_TRAN_SENSORHUB_SUPPORT) */
