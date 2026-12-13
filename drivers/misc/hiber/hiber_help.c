// SPDX-License-Identifier: GPL-2.0-only
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/uaccess.h>
#include "tran_hiber.h"

static bool report_target(struct task_struct *from, struct task_struct *to)
{
	uid_t uid = task_uid(to).val;

	return (uid > MIN_USERAPP_UID || uid == HIBER_SYSTEM_UID) &&
	       !same_thread_group(from, to) && is_frozen_tg(to);
}

void binder_trans_handler(void *data, struct task_struct *from, struct task_struct *to,
			  bool oneway, u32 code, const void __user *buffer, size_t size)
{
	char parcel[INTERFACETOKEN_BUFF_SIZE];
	char token[INTERFACETOKEN_BUFF_SIZE] = {};
	size_t i, n = 0;

	if (!report_target(from, to))
		return;

	if (!oneway) {
		hiber_report(SYNC_BINDER, task_tgid_nr(from), task_uid(from).val,
			     task_tgid_nr(to), task_uid(to).val, "SYNC_BINDER", -1);
		return;
	}

	/* Trace callbacks cannot fault or retain the sender's user pointer. */
	size = min(size, sizeof(parcel));
	if (copy_from_user_nofault(parcel, buffer, size))
		return;
	for (i = PARCEL_OFFSET; i + 1 < size && parcel[i]; i += 2)
		token[n++] = parcel[i];
	hiber_report(ASYNC_BINDER, task_tgid_nr(from), task_uid(from).val,
		     task_tgid_nr(to), task_uid(to).val, token, code);
}

void binder_reply_handler(void *data, struct task_struct *from, struct task_struct *to, u32 code)
{
	if (report_target(from, to))
		hiber_report(SYNC_BINDER, task_tgid_nr(from), task_uid(from).val,
			     task_tgid_nr(to), task_uid(to).val, "SYNC_BINDER", -1);
}

void binder_alloc_handler(void *data, struct task_struct *to, size_t size, size_t remaining)
{
	/* Rust accounts for the aligned payload, without a C binder_buffer. */
	if ((remaining < 3 * size || remaining < 100 * 1024) && is_frozen_tg(to))
		hiber_report(ASYNC_BINDER, task_tgid_nr(current), task_uid(current).val,
			     task_tgid_nr(to), task_uid(to).val, "free_buffer_full", -1);
}

void binder_pending_handler(void *data, struct task_struct *to, bool sync_only,
			    bool stack, bool local_work)
{
	const char *name = stack ? "FROZEN_TRANS_STACK" :
			   local_work ? "FROZEN_TRANS_THREAD" : "FROZEN_TRANS_PROC";

	hiber_report(sync_only ? FROZEN_SYNC_TRANS : FROZEN_TRANS,
		     -1, -1, -1, task_uid(to).val, name, 1);
}

static void query_pending(uid_t uid, bool sync_only)
{
	if (uid == TRANS_BINDER_DEBUG_ON || uid == TRANS_BINDER_DEBUG_OFF) {
		WRITE_ONCE(g_hiber_debug, uid == TRANS_BINDER_DEBUG_ON);
		return;
	}
	if (rust_binder_scan_pending(uid, sync_only))
		pr_warn_ratelimited("HiberK: Binder query failed for uid %u\n", uid);
}

void hiber_check_frozen_transcation(uid_t uid, enum message_type type)
{
	query_pending(uid, false);
}

void hiber_check_frozen_sync_transcation(uid_t uid, enum message_type type)
{
	query_pending(uid, true);
}

void send_signal_handler(void *data, int sig, struct task_struct *killer,
			 struct task_struct *dst)
{
	if (is_frozen_tg(dst)
			&& (sig == SIGKILL || sig == SIGTERM || sig == SIGABRT || sig == SIGQUIT)) {
		if (hiber_report(SIGNAL, task_tgid_nr(killer), task_uid(killer).val,
				task_tgid_nr(dst), task_uid(dst).val, "signal", -1) == HIBER_ERROR)
			printk(KERN_ERR
			       "HiberK: report signal-freeze failed, sig = %d, caller = %d, target_uid = %d\n",
			       sig, task_tgid_nr(killer), task_uid(dst).val);
	}
}
