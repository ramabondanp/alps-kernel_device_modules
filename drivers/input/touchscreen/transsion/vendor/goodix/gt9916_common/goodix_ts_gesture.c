// SPDX-License-Identifier: GPL-2.0
/*
 * Goodix GT9916 Gesture & FOD Module for Transsion X6871
 */
#include <linux/spinlock.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/platform_device.h>
#include <linux/delay.h>
#include <linux/atomic.h>
#include <linux/fs.h>
#include <linux/proc_fs.h>
#include <linux/uaccess.h>
#include "goodix_ts_core.h"

#define GESTURE_DOUBLE_TAP_BIT		BIT(0)
#define GESTURE_SINGLE_TAP_BIT		BIT(1)
#define GESTURE_FOD_PRESS_BIT		BIT(2)
#define GESTURE_LETTER_BIT		BIT(3)
#define GESTURE_MUSIC_BIT		BIT(4)

struct gesture_module {
	atomic_t registered;
	bool irq_wake_enabled;
	bool gesture_suspended;
	bool fod_enabled;
	struct goodix_ts_core *ts_core;
	struct goodix_ext_module module;
	struct proc_dir_entry *fp_proc;
	int fp_status;
};

static struct gesture_module *gsx_gesture;
static bool module_initialized;
int tran_fingerprint_status;
int g_fp_flag;

/* Userspace switches FOD through its own node; add it to the core's types. */
static u8 gsx_gesture_types(struct gesture_module *gsx)
{
	u32 types = tran_gesture_types();
	u8 mask = 0;

	if (types & BIT(TRAN_GESTURE_DOUBLE_TAP))
		mask |= GESTURE_DOUBLE_TAP_BIT;
	if (types & BIT(TRAN_GESTURE_CLICK))
		mask |= GESTURE_SINGLE_TAP_BIT;
	if (types & BIT(TRAN_GESTURE_LETTER))
		mask |= GESTURE_LETTER_BIT;
	if (types & BIT(TRAN_GESTURE_MUSIC))
		mask |= GESTURE_MUSIC_BIT;
	if (READ_ONCE(gsx->fod_enabled))
		mask |= GESTURE_FOD_PRESS_BIT;
	return mask;
}

static ssize_t fingerprint_status_read(struct file *file, char __user *buf,
				       size_t count, loff_t *ppos)
{
	char tmp[8];
	int len;

	if (!gsx_gesture)
		return 0;
	len = scnprintf(tmp, sizeof(tmp), "%d\n", tran_fingerprint_status);
	return simple_read_from_buffer(buf, count, ppos, tmp, len);
}

static ssize_t fingerprint_status_write(struct file *file, const char __user *buf,
					size_t count, loff_t *ppos)
{
	struct goodix_ts_core *cd;
	struct goodix_ts_cmd cmd;
	char tmp[4] = { 0 };
	int val;

	if (!count || !gsx_gesture)
		return -EINVAL;
	if (copy_from_user(tmp, buf, 1))
		return -EFAULT;

	cd = gsx_gesture->ts_core;
	switch (tmp[0]) {
	case '0':
		val = 0;
		break;
	case '1':
		val = 1;
		if (cd && cd->hw_ops && cd->hw_ops->send_cmd) {
			memset(&cmd, 0, sizeof(cmd));
			cmd.len = 5;
			cmd.cmd = 0x30;
			cmd.data[0] = 0x00;
			if (cd->hw_ops->send_cmd(cd, &cmd))
				ts_err("failed send fp enable cmd (1)");
		}
		break;
	case '2':
		val = 2;
		if (cd && cd->hw_ops && cd->hw_ops->send_cmd) {
			memset(&cmd, 0, sizeof(cmd));
			cmd.len = 5;
			cmd.cmd = 0x30;
			cmd.data[0] = 0x01;
			if (cd->hw_ops->send_cmd(cd, &cmd))
				ts_err("failed send fp enable cmd (2)");
		}
		break;
	default:
		ts_info("invalid fingerprint_status value: 0x%02x", tmp[0]);
		return count;
	}

	tran_fingerprint_status = val;
	gsx_gesture->fp_status = val;
	WRITE_ONCE(gsx_gesture->fod_enabled, val != 0);
	ts_info("tran_fingerprint_status = %d", tran_fingerprint_status);
	return count;
}

static const struct proc_ops fp_status_proc_ops = {
	.proc_read = fingerprint_status_read,
	.proc_write = fingerprint_status_write,
};

static int gsx_gesture_init(struct goodix_ts_core *cd,
			    struct goodix_ext_module *module)
{
	struct gesture_module *gsx = module->priv_data;

	if (!cd || !cd->hw_ops->gesture) {
		ts_err("gesture unsupported");
		return -EINVAL;
	}

	gsx->ts_core = cd;
	/* Let FOD work before userspace writes fingerprint_status. */
	WRITE_ONCE(gsx->fod_enabled, true);
	atomic_set(&gsx->registered, 1);

	return 0;
}

static int gsx_gesture_exit(struct goodix_ts_core *cd,
			    struct goodix_ext_module *module)
{
	struct gesture_module *gsx = module->priv_data;

	if (!cd || !cd->hw_ops->gesture) {
		ts_err("gesture unsupported");
		return -EINVAL;
	}

	atomic_set(&gsx->registered, 0);
	return 0;
}

#define TRAN_KEY_SINGLE_TAP	190 /* 0xbe - stock GestureHandle single-tap */
#define TRAN_KEY_FOD		195 /* 0xc3 - stock GestureHandle FOD press/release */
#define TRAN_KEY_DT2W		198 /* 0xc6 - stock GestureHandle KEY_F26 (double-tap/gestures) */

static int gsx_gesture_ist(struct goodix_ts_core *cd,
			   struct goodix_ext_module *module)
{
	struct gesture_module *gsx = module->priv_data;
	struct goodix_ts_hw_ops *hw_ops = cd->hw_ops;
	struct goodix_ts_event gs_event = { 0 };
	u8 types;
	int ret;

	/*
	 * Once the IC is in gesture mode every event is ours, even if userspace
	 * has switched all gestures off since.
	 */
	if (atomic_read(&cd->suspended) == 0 || !gsx->gesture_suspended)
		return EVT_CONTINUE;
	types = gsx_gesture_types(gsx);

	ts_info("gesture irq: suspended=%d type=0x%02x",
		atomic_read(&cd->suspended), types);

	memset(&gs_event, 0, sizeof(gs_event));
	ret = hw_ops->event_handler(cd, &gs_event);
	if (ret) {
		ts_err("failed get gesture data (ret=%d)", ret);
		goto re_send_ges_cmd;
	}

	if (!(gs_event.event_type & EVENT_GESTURE)) {
		ts_debug("invalid event type: 0x%x", gs_event.event_type);
		goto re_send_ges_cmd;
	}

	ts_info("got valid gesture type 0x%x", gs_event.gesture_type);

	switch (gs_event.gesture_type) {
	case GESTURE_SINGLECLICK:
		if (types & GESTURE_SINGLE_TAP_BIT) {
			tran_gesture_set_code(GESTURE_SINGLECLICK);
			input_report_key(cd->input_dev, TRAN_KEY_SINGLE_TAP, 1);
			input_sync(cd->input_dev);
			input_report_key(cd->input_dev, TRAN_KEY_SINGLE_TAP, 0);
			input_sync(cd->input_dev);
		}
		break;
	case GESTURE_DOUBLECLICK:
	case GESTURE_C:
	case GESTURE_E:
	case GESTURE_M:
	case GESTURE_O:
	case GESTURE_S:
	case GESTURE_V:
	case GESTURE_W:
	case GESTURE_Z:
	case GESTURE_UP:
	case GESTURE_DOWN:
	case GESTURE_LEFT:
	case GESTURE_RIGHT:
		/* One key for all; userspace reads the code from procfs. */
		if (tran_gesture_code_enabled(gs_event.gesture_type)) {
			tran_gesture_set_code(gs_event.gesture_type);
			input_report_key(cd->input_dev, TRAN_KEY_DT2W, 1);
			input_sync(cd->input_dev);
			input_report_key(cd->input_dev, TRAN_KEY_DT2W, 0);
			input_sync(cd->input_dev);
		}
		break;
	case GESTURE_FOD_DOWN:
		if (types & GESTURE_FOD_PRESS_BIT) {
			tran_gesture_set_code(GESTURE_FOD_DOWN);
			input_report_key(cd->input_dev, TRAN_KEY_FOD, 1);
			input_sync(cd->input_dev);
		}
		break;
	case GESTURE_FOD_UP:
		if (types & GESTURE_FOD_PRESS_BIT) {
			tran_gesture_set_code(GESTURE_FOD_UP);
			input_report_key(cd->input_dev, TRAN_KEY_FOD, 0);
			input_sync(cd->input_dev);
		}
		break;
	default:
		ts_info("unsupported gesture: 0x%x", gs_event.gesture_type);
		break;
	}

	/*
	 * The core returns early on EVT_CANCEL_IRQEVT, so after_event_handler()
	 * would not run.  Without clearing the IC event the same gesture stays
	 * pending and every subsequent IRQ is consumed as 0xcc (interrupt
	 * storm, normal touch never reported).  Stock clears it here.
	 */
	if (hw_ops->after_event_handler)
		hw_ops->after_event_handler(cd);

	return EVT_CANCEL_IRQEVT;

re_send_ges_cmd:
	if (hw_ops->gesture(cd, 0))
		ts_info("warning: failed re_send gesture cmd");

	/* Stock clears the event on the invalid/error path too. */
	if (hw_ops->after_event_handler)
		hw_ops->after_event_handler(cd);

	return EVT_CANCEL_IRQEVT;
}

static int gsx_gesture_before_suspend(struct goodix_ts_core *cd,
				      struct goodix_ext_module *module)
{
	struct gesture_module *gsx = module->priv_data;
	int ret;
	const struct goodix_ts_hw_ops *hw_ops = cd->hw_ops;
	u8 types = gsx_gesture_types(gsx);

	if (!types)
		return EVT_CONTINUE;

	ret = hw_ops->gesture(cd, 0);
	if (ret)
		ts_err("failed enter gesture mode");
	else
		ts_info("enter gesture mode, type[0x%02x]", types);

	gsx->gesture_suspended = true;
	hw_ops->irq_enable(cd, true);
	if (!enable_irq_wake(cd->irq))
		gsx->irq_wake_enabled = true;
	else
		ts_err("failed to enable irq wake");

	return EVT_CANCEL_SUSPEND;
}

static int gsx_gesture_before_resume(struct goodix_ts_core *cd,
				     struct goodix_ext_module *module)
{
	struct gesture_module *gsx = module->priv_data;
	const struct goodix_ts_hw_ops *hw_ops = cd->hw_ops;

	if (gsx->irq_wake_enabled) {
		disable_irq_wake(cd->irq);
		gsx->irq_wake_enabled = false;
	}

	if (!gsx->gesture_suspended)
		return EVT_CONTINUE;

	gsx->gesture_suspended = false;
	hw_ops->reset(cd, GOODIX_NORMAL_RESET_DELAY_MS);

	return EVT_CANCEL_RESUME;
}

static struct goodix_ext_module_funcs gsx_gesture_funcs = {
	.irq_event = gsx_gesture_ist,
	.init = gsx_gesture_init,
	.exit = gsx_gesture_exit,
	.before_suspend = gsx_gesture_before_suspend,
	.before_resume = gsx_gesture_before_resume,
};

int gesture_module_init(void)
{
	if (module_initialized)
		return 0;

	gsx_gesture = kzalloc(sizeof(*gsx_gesture), GFP_KERNEL);
	if (!gsx_gesture)
		return -ENOMEM;

	gsx_gesture->module.funcs = &gsx_gesture_funcs;
	gsx_gesture->module.priority = EXTMOD_PRIO_GESTURE;
	gsx_gesture->module.name = "Goodix_gsx_gesture";
	gsx_gesture->module.priv_data = gsx_gesture;
	atomic_set(&gsx_gesture->registered, 0);

	gsx_gesture->fp_proc = proc_create("fingerprint_status", 0666,
					   NULL, &fp_status_proc_ops);
	if (!gsx_gesture->fp_proc)
		ts_err("create proc/fingerprint_status Failed!");
	else
		ts_info("create proc/fingerprint_status Succeeded!");

	module_initialized = true;
	goodix_register_ext_module_no_wait(&gsx_gesture->module);
	ts_info("gesture module init success");

	return 0;
}

void gesture_module_exit(void)
{
	ts_info("gesture module exit");
	if (!module_initialized || !gsx_gesture)
		return;
	if (gsx_gesture->fp_proc) {
		proc_remove(gsx_gesture->fp_proc);
		gsx_gesture->fp_proc = NULL;
	}
	goodix_unregister_ext_module(&gsx_gesture->module);
	kfree(gsx_gesture);
	gsx_gesture = NULL;
	module_initialized = false;
}
