// SPDX-License-Identifier: GPL-2.0-only
/*
 * Transsion X6871 sensorhub platform integration (mediatek,tran_sensor).
 *
 * Parses /soc/tran_sensor_cust from stock DTBO and relays scaled OLED
 * brightness (IPI cmd 12) and under-display ALS CWB / HWC RGB data
 * (IPI cmd 13) to stock SCP.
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
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#include "leds-mtk-tran.h"
#include "sensor_comm.h"
#include "tran_cwb.h"
#include "tran_sensor.h"

#if IS_ENABLED(CONFIG_TRAN_SENSORHUB_SUPPORT)

#define TRAN_BRIGHTNESS_POLL_MS	25
#define TRAN_CWB_RETRY_MS	20
#define TRAN_CWB_MAX_RETRY	50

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

	int debug_mode;
	atomic_t als_enabled;
	atomic_t als_epoch;
	int work_epoch;
	int last_brightness;
	struct hrtimer brightness_timer;
	struct workqueue_struct *brightness_wq;
	struct work_struct brightness_work;

	atomic_t cwb_active;
	bool cwb_draining;
	int cwb_retries;
	bool last_rgb_valid;
	struct tran_cwb_rgb_info last_rgb;
	struct hrtimer cwb_timer;
	struct workqueue_struct *cwb_wq;
	struct work_struct cwb_work;
	struct proc_dir_entry *rgb_proc;
	struct proc_dir_entry *stats_proc;

	atomic64_t als_enable_count;
	atomic64_t als_disable_count;
	atomic64_t brightness_tx_ok;
	atomic64_t brightness_tx_fail;
	atomic64_t cwb_rgb_tx_ok;
	atomic64_t cwb_rgb_tx_fail;
	atomic64_t cwb_enable_ok;
	atomic64_t cwb_enable_fail;
	atomic64_t cwb_disable_fail;
	atomic64_t hwc_cwb_ok;
	atomic64_t hwc_cwb_fail;
	atomic64_t nv_store_count;
	atomic64_t nv_restore_ok;
	atomic64_t nv_restore_fail;
	atomic_t last_nv_type;
	atomic_t last_nv_len;
	atomic_t last_nv_ret;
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

static void tran_sensor_poll_cwb_rgb(struct tran_sensor_ctx *ctx)
{
	struct tran_cwb_rgb_info rgb = { 0 };
	struct tran_cwb_payload payload = { 0 };
	int ret;

	if (!ctx->cwb_support || !ctx->ml_als_support ||
	    !atomic_read(&ctx->cwb_active))
		return;

	if (transsion_get_cwb_rgb_info(0, &rgb) < 0)
		return;

	if (ctx->last_rgb_valid &&
	    rgb.r == ctx->last_rgb.r &&
	    rgb.g == ctx->last_rgb.g &&
	    rgb.b == ctx->last_rgb.b)
		return;

	payload.r = rgb.r;
	payload.g = rgb.g;
	payload.b = rgb.b;
	payload.sensor_type = SENSOR_TYPE_LIGHT;

	ret = tran_sensor_send_ctrl(SENSOR_TYPE_LIGHT,
				    SENS_COMM_CTRL_HOST_PARAM_CMD,
				    &payload, sizeof(payload));
	if (ret >= 0) {
		ctx->last_rgb = rgb;
		ctx->last_rgb_valid = true;
		atomic64_inc(&ctx->cwb_rgb_tx_ok);
	} else {
		atomic64_inc(&ctx->cwb_rgb_tx_fail);
		pr_warn_ratelimited("send cwb rgb (%u,%u,%u) fail %d\n",
				    rgb.r, rgb.g, rgb.b, ret);
	}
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
	if (READ_ONCE(ctx->debug_mode) == 2)
		return;

	cur_epoch = atomic_read(&ctx->als_epoch);
	if (cur_epoch != ctx->work_epoch) {
		ctx->last_brightness = -1;
		ctx->last_rgb_valid = false;
		ctx->work_epoch = cur_epoch;
	}

	if (ctx->brightness_support) {
		level = READ_ONCE(g_tran_brightness_level);
		if (level != ctx->last_brightness) {
			payload.brightness = (uint32_t)level;
			ret = tran_sensor_send_ctrl(SENSOR_TYPE_LIGHT,
						    SENS_COMM_CTRL_DEBUG_CMD,
						    &payload, sizeof(payload));
			if (ret >= 0) {
				ctx->last_brightness = level;
				atomic64_inc(&ctx->brightness_tx_ok);
			} else {
				atomic64_inc(&ctx->brightness_tx_fail);
				pr_warn_ratelimited("send brightness %d fail %d\n",
						    level, ret);
			}
		}
	}

	tran_sensor_poll_cwb_rgb(ctx);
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

/* Called after draining CWB work, or by the ordered CWB worker itself. */
static int tran_cwb_disable(struct tran_sensor_ctx *ctx)
{
	int ret;

	if (!atomic_read(&ctx->cwb_active))
		return 0;

	ret = transsion_cwb_enable(0, 0);
	if (ret) {
		atomic64_inc(&ctx->cwb_disable_fail);
		pr_warn_ratelimited("cwb disable failed: %d\n", ret);
	} else {
		atomic_set(&ctx->cwb_active, 0);
		ctx->cwb_retries = 0;
	}
	return ret;
}

static void tran_cwb_work_func(struct work_struct *work)
{
	struct tran_sensor_ctx *ctx =
		container_of(work, struct tran_sensor_ctx, cwb_work);
	bool enable = atomic_read(&ctx->als_enabled);
	int ret;

	if (!READ_ONCE(ctx->probed) || enable == atomic_read(&ctx->cwb_active))
		return;

	if (!enable) {
		ret = tran_cwb_disable(ctx);
		if (!ret)
			return;
		goto retry;
	}

	ret = transsion_cwb_enable(1, 0);
	if (ret == 0) {
		atomic_set(&ctx->cwb_active, 1);
		ctx->cwb_retries = 0;
		atomic64_inc(&ctx->cwb_enable_ok);
		return;
	}

	atomic64_inc(&ctx->cwb_enable_fail);
retry:
	if (!READ_ONCE(ctx->probed) || enable != atomic_read(&ctx->als_enabled))
		return;
	if (++ctx->cwb_retries < TRAN_CWB_MAX_RETRY) {
		hrtimer_start(&ctx->cwb_timer,
			      ms_to_ktime(TRAN_CWB_RETRY_MS),
			      HRTIMER_MODE_REL);
	} else {
		pr_warn_ratelimited("cwb target=%d failed after %d retries (%d)\n",
				    enable, ctx->cwb_retries, ret);
	}
}

static enum hrtimer_restart tran_cwb_timer_cb(struct hrtimer *timer)
{
	struct tran_sensor_ctx *ctx =
		container_of(timer, struct tran_sensor_ctx, cwb_timer);

	if (READ_ONCE(ctx->cwb_draining) || !READ_ONCE(ctx->probed) ||
	    atomic_read(&ctx->als_enabled) == atomic_read(&ctx->cwb_active))
		return HRTIMER_NORESTART;

	if (ctx->cwb_wq)
		queue_work(ctx->cwb_wq, &ctx->cwb_work);

	return HRTIMER_NORESTART;
}

/* Block timer -> work while draining work -> timer under tran_state_lock. */
static void tran_cwb_drain(struct tran_sensor_ctx *ctx)
{
	WRITE_ONCE(ctx->cwb_draining, true);
	hrtimer_cancel(&ctx->cwb_timer);
	cancel_work_sync(&ctx->cwb_work);
	hrtimer_cancel(&ctx->cwb_timer);
	WRITE_ONCE(ctx->cwb_draining, false);
	ctx->cwb_retries = 0;
}

void tran_sensor_handle_als_enable(bool en)
{
	struct tran_sensor_ctx *ctx = &g_tran_ctx;

	mutex_lock(&tran_state_lock);
	if (!READ_ONCE(ctx->probed) ||
	    (!ctx->brightness_support && !ctx->cwb_support)) {
		mutex_unlock(&tran_state_lock);
		return;
	}

	if (en) {
		atomic64_inc(&ctx->als_enable_count);
		atomic_inc(&ctx->als_epoch);
		atomic_set(&ctx->als_enabled, 1);

		if (ctx->cwb_support && ctx->ml_als_support) {
			tran_cwb_drain(ctx);
			if (!atomic_read(&ctx->cwb_active))
				hrtimer_start(&ctx->cwb_timer,
					      ms_to_ktime(TRAN_CWB_RETRY_MS),
					      HRTIMER_MODE_REL);
		}
		if (ctx->brightness_wq)
			queue_work(ctx->brightness_wq, &ctx->brightness_work);
		hrtimer_start(&ctx->brightness_timer,
			      ms_to_ktime(TRAN_BRIGHTNESS_POLL_MS),
			      HRTIMER_MODE_REL);
	} else {
		atomic64_inc(&ctx->als_disable_count);
		atomic_set(&ctx->als_enabled, 0);
		hrtimer_cancel(&ctx->brightness_timer);
		cancel_work_sync(&ctx->brightness_work);
		if (ctx->cwb_support && ctx->ml_als_support) {
			tran_cwb_drain(ctx);
			if (tran_cwb_disable(ctx))
				hrtimer_start(&ctx->cwb_timer,
					      ms_to_ktime(TRAN_CWB_RETRY_MS),
					      HRTIMER_MODE_REL);
		}
	}
	mutex_unlock(&tran_state_lock);
}

int tran_sensor_transfer_hwc_cwb_data(struct hf_device *hfdev,
				      int sensor_type, uint8_t *data,
				      uint8_t len)
{
	struct tran_cwb_payload payload = { 0 };
	int ret;

	BUILD_BUG_ON(sizeof(payload) != 16);

	if (!data || len < 3)
		return -EINVAL;

	payload.r = data[0];
	payload.g = data[1];
	payload.b = data[2];
	payload.sensor_type = (uint32_t)sensor_type;

	ret = tran_sensor_send_ctrl(sensor_type,
				    SENS_COMM_CTRL_HOST_PARAM_CMD,
				    &payload, sizeof(payload));
	if (ret >= 0)
		atomic64_inc(&g_tran_ctx.hwc_cwb_ok);
	else
		atomic64_inc(&g_tran_ctx.hwc_cwb_fail);

	return ret;
}

void tran_sensor_note_nv_store(uint8_t sensor_type, uint8_t length)
{
	struct tran_sensor_ctx *ctx = &g_tran_ctx;

	atomic64_inc(&ctx->nv_store_count);
	atomic_set(&ctx->last_nv_type, sensor_type);
	atomic_set(&ctx->last_nv_len, length);
}

void tran_sensor_note_nv_restore(uint8_t sensor_type, uint8_t length,
				 int ret)
{
	struct tran_sensor_ctx *ctx = &g_tran_ctx;

	if (ret < 0)
		atomic64_inc(&ctx->nv_restore_fail);
	else
		atomic64_inc(&ctx->nv_restore_ok);

	atomic_set(&ctx->last_nv_type, sensor_type);
	atomic_set(&ctx->last_nv_len, length);
	atomic_set(&ctx->last_nv_ret, ret);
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

static int tran_rgb_proc_show(struct seq_file *m, void *v)
{
	struct tran_cwb_rgb_info rgb = { 0 };
	int i;

	for (i = 0; i < TRAN_CWB_MAX_SLOTS; i++) {
		uint32_t stype = (i == 0 && g_tran_ctx.ml_als_support) ?
			SENSOR_TYPE_LIGHT : 0;

		memset(&rgb, 0, sizeof(rgb));
		if (g_tran_ctx.cwb_support)
			transsion_get_cwb_rgb_info(i, &rgb);
		seq_printf(m, "%u:%u:%u:%u\n", stype, rgb.r, rgb.g, rgb.b);
	}
	return 0;
}

static int tran_rgb_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, tran_rgb_proc_show, NULL);
}

static ssize_t tran_rgb_proc_write(struct file *file,
				   const char __user *ubuf,
				   size_t count, loff_t *ppos)
{
	char mode;

	/* SP20 reads only the first byte, even for a two-byte write. */
	if (!count || count > 2)
		return -EINVAL;
	if (get_user(mode, ubuf))
		return -EFAULT;
	if (mode < '0' || mode > '5')
		return -EINVAL;

	WRITE_ONCE(g_tran_ctx.debug_mode, mode - '0');
	return count;
}

static const struct proc_ops tran_rgb_proc_ops = {
	.proc_open = tran_rgb_proc_open,
	.proc_read = seq_read,
	.proc_write = tran_rgb_proc_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int tran_stats_proc_show(struct seq_file *m, void *v)
{
	struct tran_sensor_ctx *ctx = &g_tran_ctx;

	seq_printf(m, "probed=%u brightness=%u cwb=%u ml_als=%u nv=%u/%u\n",
		   READ_ONCE(ctx->probed), ctx->brightness_support,
		   ctx->cwb_support, ctx->ml_als_support,
		   ctx->ml_nv_support, ctx->nv_restore_times);
	seq_printf(m, "als_enabled=%d debug_mode=%d als_enable=%lld als_disable=%lld\n",
		   atomic_read(&ctx->als_enabled), READ_ONCE(ctx->debug_mode),
		   atomic64_read(&ctx->als_enable_count),
		   atomic64_read(&ctx->als_disable_count));
	seq_printf(m, "brightness_tx ok=%lld fail=%lld last=%d\n",
		   atomic64_read(&ctx->brightness_tx_ok),
		   atomic64_read(&ctx->brightness_tx_fail),
		   READ_ONCE(ctx->last_brightness));
	seq_printf(m, "cwb_rgb_tx ok=%lld fail=%lld\n",
		   atomic64_read(&ctx->cwb_rgb_tx_ok),
		   atomic64_read(&ctx->cwb_rgb_tx_fail));
	seq_printf(m, "cwb_enable ok=%lld fail=%lld active=%d retries=%d\n",
		   atomic64_read(&ctx->cwb_enable_ok),
		   atomic64_read(&ctx->cwb_enable_fail),
		   atomic_read(&ctx->cwb_active), READ_ONCE(ctx->cwb_retries));
	seq_printf(m, "cwb_disable fail=%lld\n",
		   atomic64_read(&ctx->cwb_disable_fail));
	seq_printf(m, "hwc_cwb ok=%lld fail=%lld\n",
		   atomic64_read(&ctx->hwc_cwb_ok),
		   atomic64_read(&ctx->hwc_cwb_fail));
	seq_printf(m, "nv_store=%lld nv_restore ok=%lld fail=%lld last_type=%d last_len=%d last_ret=%d\n",
		   atomic64_read(&ctx->nv_store_count),
		   atomic64_read(&ctx->nv_restore_ok),
		   atomic64_read(&ctx->nv_restore_fail),
		   atomic_read(&ctx->last_nv_type),
		   atomic_read(&ctx->last_nv_len),
		   atomic_read(&ctx->last_nv_ret));
	return 0;
}

static int tran_stats_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, tran_stats_proc_show, NULL);
}

static const struct proc_ops tran_stats_proc_ops = {
	.proc_open = tran_stats_proc_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int tran_sensor_probe(struct platform_device *pdev)
{
	struct tran_sensor_ctx *ctx = &g_tran_ctx;
	int ret;

	if (!pdev->dev.of_node)
		return -ENODEV;

	tran_sensor_parse_dt(pdev->dev.of_node, ctx);

	ctx->brightness_wq = alloc_ordered_workqueue("tran_brightness_wq", 0);
	if (!ctx->brightness_wq)
		return -ENOMEM;

	INIT_WORK(&ctx->brightness_work, tran_brightness_work_func);
	hrtimer_setup(&ctx->brightness_timer, tran_brightness_timer_cb,
		      CLOCK_MONOTONIC, HRTIMER_MODE_REL);

	if (ctx->cwb_support && ctx->ml_als_support) {
		ctx->cwb_wq = alloc_ordered_workqueue("tran_cwb_wq", 0);
		if (!ctx->cwb_wq) {
			ret = -ENOMEM;
			goto err_destroy_bwq;
		}
		INIT_WORK(&ctx->cwb_work, tran_cwb_work_func);
		hrtimer_setup(&ctx->cwb_timer, tran_cwb_timer_cb,
			      CLOCK_MONOTONIC, HRTIMER_MODE_REL);
		ret = transsion_cwb_init();
		if (ret) {
			destroy_workqueue(ctx->cwb_wq);
			ctx->cwb_wq = NULL;
			ret = -EPROBE_DEFER;
			goto err_destroy_bwq;
		}
		ret = transsion_cwb_registor(0, ctx->ml_roi.x, ctx->ml_roi.y,
					     ctx->ml_roi.w, ctx->ml_roi.h);
		if (ret < 0) {
			pr_err("cwb register roi fail, disabling CWB path: %d\n",
			       ret);
			ctx->cwb_support = false;
			destroy_workqueue(ctx->cwb_wq);
			ctx->cwb_wq = NULL;
		} else {
			ctx->rgb_proc = proc_create("rgb_screeninfo", 0666, NULL,
						    &tran_rgb_proc_ops);
			if (!ctx->rgb_proc)
				pr_warn("failed to create /proc/rgb_screeninfo\n");
		}
	}

	atomic_set(&ctx->als_enabled, 0);
	atomic_set(&ctx->cwb_active, 0);
	atomic_set(&ctx->als_epoch, 0);
	ctx->work_epoch = 0;
	ctx->last_brightness = -1;
	ctx->last_rgb_valid = false;
	WRITE_ONCE(ctx->probed, true);

	ctx->stats_proc = proc_create("tran_sensor_stats", 0600, NULL,
				      &tran_stats_proc_ops);
	if (!ctx->stats_proc)
		pr_warn("failed to create /proc/tran_sensor_stats\n");

	pr_info("probed: brightness=%u cwb=%u roi=(%u,%u,%u,%u) nv=%u/%u\n",
		ctx->brightness_support, ctx->cwb_support,
		ctx->ml_roi.x, ctx->ml_roi.y, ctx->ml_roi.w, ctx->ml_roi.h,
		ctx->ml_nv_support, ctx->nv_restore_times);
	return 0;

err_destroy_bwq:
	destroy_workqueue(ctx->brightness_wq);
	ctx->brightness_wq = NULL;
	return ret;
}

static void tran_sensor_remove(struct platform_device *pdev)
{
	struct tran_sensor_ctx *ctx = &g_tran_ctx;

	mutex_lock(&tran_state_lock);
	WRITE_ONCE(ctx->probed, false);
	atomic_set(&ctx->als_enabled, 0);
	hrtimer_cancel(&ctx->brightness_timer);
	cancel_work_sync(&ctx->brightness_work);
	if (ctx->cwb_support && ctx->ml_als_support) {
		tran_cwb_drain(ctx);
		/* No retry timer on removal; DRM retains the slot for reprobe. */
		tran_cwb_disable(ctx);
	}
	mutex_unlock(&tran_state_lock);

	if (ctx->rgb_proc) {
		proc_remove(ctx->rgb_proc);
		ctx->rgb_proc = NULL;
	}
	if (ctx->stats_proc) {
		proc_remove(ctx->stats_proc);
		ctx->stats_proc = NULL;
	}
	if (ctx->cwb_wq) {
		destroy_workqueue(ctx->cwb_wq);
		ctx->cwb_wq = NULL;
	}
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
