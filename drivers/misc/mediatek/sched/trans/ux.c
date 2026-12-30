// SPDX-License-Identifier: GPL-2.0-only
/* X6871 UX tags and fair wakeup policy for the Transsion scheduler HAL. */
#define pr_fmt(fmt) "trans_sched: " fmt

#include <linux/cred.h>
#include <linux/fs.h>
#include <linux/hashtable.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pid.h>
#include <linux/random.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "../../task_turbo/binder_inherit.h"
#include "../trans_sched.h"
#include "trans_balance.h"
#include "trans_sched_abi.h"
#include "trans_ux_policy.h"

#define UX_MAX_RECORDS	512
#define UX_ID_LEN	64
#define UX_INFO_LEN	256

/*
 * The PID reference keeps a recycled numeric TID from inheriting tags.
 * start_boottime also distinguishes the leader exchange during exec.
 * Never retain a task_struct or extend MediaTek's per-task storage.
 */
struct ux_record {
	struct hlist_node node;
	struct rcu_head rcu;
	struct pid *pid;
	u64 start;
	u64 baseline;
	struct trans_tags tags;
	char id[UX_ID_LEN];
	char pending_id[UX_ID_LEN];
};

static DEFINE_HASHTABLE(records, 8);
static DEFINE_MUTEX(ux_lock);
static unsigned int nr_records;
static u32 enabled = 1;
static u32 scene;

/* Writers hold ux_lock. Scheduler readers hold RCU and never block. */
static struct ux_record *ux_lookup(struct task_struct *p)
{
	struct pid *pid = READ_ONCE(p->thread_pid);
	struct ux_record *rec;

	hash_for_each_possible_rcu(records, rec, node, (unsigned long)pid,
				   lockdep_is_held(&ux_lock)) {
		if (rec->pid == pid && rec->start == p->start_boottime)
			return rec;
	}
	return NULL;
}

static void ux_release(struct rcu_head *head)
{
	struct ux_record *rec = container_of(head, struct ux_record, rcu);

	put_pid(rec->pid);
	kfree(rec);
}

static void ux_remove(struct ux_record *rec)
{
	hash_del_rcu(&rec->node);
	WRITE_ONCE(nr_records, nr_records - 1);
	call_rcu(&rec->rcu, ux_release);
}

/* Reclaim dead tasks on the control path, outside of the runqueue lock. */
static bool ux_alive(const struct ux_record *rec)
{
	struct task_struct *p;
	bool alive;

	rcu_read_lock();
	p = pid_task(rec->pid, PIDTYPE_PID);
	alive = p && p->start_boottime == rec->start && !(READ_ONCE(p->flags) & PF_EXITING);
	rcu_read_unlock();
	return alive;
}

static unsigned int ux_sweep(bool all, const char *id)
{
	struct hlist_node *tmp;
	struct ux_record *rec;
	unsigned int bucket, refs = 0;

	hash_for_each_safe(records, bucket, tmp, rec, node) {
		if (all || !ux_alive(rec)) {
			ux_remove(rec);
			continue;
		}
		if (id && !strcmp(rec->id, id))
			refs++;
		if (id && rec->tags.pending && !strcmp(rec->pending_id, id))
			refs++;
	}
	return refs;
}

/*
 * Keep temporary receiver state separate from HAL records so its release never
 * undoes an explicit assignment. A one-way call has no reply and ends when the
 * thread returns to the pool. A synchronous call ends with its transaction.
 * The Rust thread owns its task until release. Only compare the key here.
 */
struct ux_share {
	struct hlist_node node;
	struct rcu_head rcu;
	unsigned long key;
	u64 start;
	u64 baseline;
	u32 tags;
	u32 depth;
};

static DEFINE_HASHTABLE(shares, 8);
static DEFINE_SPINLOCK(share_lock);
static unsigned int nr_shares;
static u32 generation;

static struct ux_share *ux_shared(struct task_struct *p)
{
	struct ux_share *share;

	hash_for_each_possible_rcu(shares, share, node, (unsigned long)p) {
		if (share->key == (unsigned long)p && share->start == p->start_boottime)
			return share;
	}
	return NULL;
}

static void ux_unshare(struct ux_share *share)
{
	hash_del_rcu(&share->node);
	WRITE_ONCE(nr_shares, nr_shares - 1);
	kfree_rcu(share, rcu);
}

/* Called under share_lock. The receiver has no share yet. */
static bool ux_share_add(struct task_struct *p, u32 tags, u32 depth)
{
	struct ux_share *share;

	if (nr_shares >= UX_MAX_RECORDS || (READ_ONCE(p->flags) & PF_EXITING))
		return false;
	share = kzalloc_obj(*share, GFP_ATOMIC | __GFP_NOWARN);
	if (!share)
		return false;
	share->key = (unsigned long)p;
	share->start = p->start_boottime;
	share->baseline = READ_ONCE(p->se.sum_exec_runtime);
	share->tags = tags;
	share->depth = depth;
	hash_add_rcu(shares, &share->node, share->key);
	WRITE_ONCE(nr_shares, nr_shares + 1);
	return true;
}

static void ux_enable(u32 value)
{
	struct hlist_node *tmp;
	struct ux_share *share;
	unsigned int bucket;
	u32 next = value & 1 ? value & 3 : 0;

	spin_lock(&share_lock);
	if (enabled != next) {
		/* Invalidate queued requests across disable and re-enable. */
		WRITE_ONCE(generation, (generation + 1) ?: 1);
		WRITE_ONCE(enabled, next);
		hash_for_each_safe(shares, bucket, tmp, share, node)
			ux_unshare(share);
	}
	spin_unlock(&share_lock);
}

/* Non-faultable tracepoint. Never sleep or acquire ux_lock here. */
static void ux_oneway(void *unused, struct task_struct *sender,
		      struct task_struct *leader, struct task_struct *receiver, u32 *cookie)
{
	struct ux_record *rec;
	struct ux_share *share;
	bool added = false;
	u32 epoch = READ_ONCE(generation);
	u32 tags;
	int prio;

	if (READ_ONCE(enabled) != 3)
		return;
	if (sender) {
		if (!READ_ONCE(nr_records))
			return;
		rcu_read_lock();
		rec = ux_lookup(sender);
		if (rec && trans_abinder_target(READ_ONCE(rec->tags.active),
						__kuid_val(task_uid(leader))))
			*cookie = epoch;
		rcu_read_unlock();
		return;
	}
	if (leader) {
		prio = READ_ONCE(receiver->prio);
		if (prio < 100 || prio >= 140)
			return;
	} else if (!READ_ONCE(nr_shares)) {
		return;
	}

	rcu_read_lock();
	/* Most pool threads never received a marked transaction. */
	if (!leader && !ux_shared(receiver)) {
		rcu_read_unlock();
		return;
	}
	spin_lock(&share_lock);
	share = ux_shared(receiver);
	if (!leader) {
		if (share)
			ux_unshare(share);
		goto out;
	}
	if (share || enabled != 3 || *cookie != generation)
		goto out;
	rec = ux_lookup(receiver);
	if (rec && (READ_ONCE(rec->tags.active) & TRANS_UX_CLASS_MASK))
		goto out;
	rec = ux_lookup(leader);
	tags = rec ? READ_ONCE(rec->tags.active) : 0;
	added = ux_share_add(receiver, trans_abinder_share(tags), 1);
out:
	spin_unlock(&share_lock);
	rcu_read_unlock();
	/* The receiver already runs, so no enqueue will see the new tag. */
	if (added)
		trans_balance_recheck(receiver);
}

static void ux_snapshot(struct trans_ux_input *in, struct task_struct *p)
{
	struct ux_record *rec = ux_lookup(p);
	struct ux_share *share;
	u64 base, runtime;

	in->enable = READ_ONCE(enabled);
	in->scene = READ_ONCE(scene);
	in->prio = READ_ONCE(p->prio);
	in->exiting = !!(READ_ONCE(p->flags) & PF_EXITING);
	in->leader = thread_group_leader(p);
	in->tags = rec ? READ_ONCE(rec->tags.active) : 0;
	share = in->enable == 3 && READ_ONCE(nr_shares) &&
		!(in->tags & TRANS_UX_CLASS_MASK) ? ux_shared(p) : NULL;
	if (share) {
		in->tags |= share->tags;
		base = READ_ONCE(share->baseline);
	} else if (rec) {
		base = READ_ONCE(rec->baseline);
	} else {
		return;
	}
	in->has_record = 1;
	runtime = READ_ONCE(p->se.sum_exec_runtime);
	in->runtime_ns = runtime > base ? runtime - base : 0;
}

/*
 * The request is delivered and the matching pop calls ux_sync_end() once. Only
 * the transaction that added the share owns it, so a nested call on the same
 * thread cannot end the outer one early.
 */
static void ux_sync_begin(void *unused, struct task_struct *from,
			  struct task_struct *to, u32 *state)
{
	struct trans_ux_input src = {}, dst = {};
	struct ux_share *share;
	bool added = false;
	u32 tags, depth;

	if (READ_ONCE(enabled) != 3)
		return;
	if (READ_ONCE(from->prio) >= 100 && !READ_ONCE(nr_records) && !READ_ONCE(nr_shares))
		return;

	rcu_read_lock();
	spin_lock(&share_lock);
	/* An expired share still belongs to the call that added it. */
	if (enabled != 3 || ux_shared(to))
		goto out;
	ux_snapshot(&src, from);
	ux_snapshot(&dst, to);
	share = ux_shared(from);
	depth = share && (src.tags & TRANS_UX_SHARE_MASK) ? share->depth : 0;
	tags = trans_binder_sync(&src, &dst, depth);
	added = tags && ux_share_add(to, tags, depth + 1);
	if (added)
		*state |= MTK_BINDER_UX;
out:
	spin_unlock(&share_lock);
	rcu_read_unlock();
	if (added)
		trans_balance_recheck(to);
}

static void ux_sync_end(void *unused, struct task_struct *to, u32 state)
{
	struct ux_share *share;

	if (!(state & MTK_BINDER_UX))
		return;
	rcu_read_lock();
	spin_lock(&share_lock);
	share = ux_shared(to);
	if (share)
		ux_unshare(share);
	spin_unlock(&share_lock);
	rcu_read_unlock();
}

u8 trans_ux_priority(struct task_struct *p)
{
	struct trans_ux_input in = {};

	if (!READ_ONCE(enabled) || (!READ_ONCE(nr_records) && !READ_ONCE(nr_shares)))
		return 0;

	ux_snapshot(&in, p);
	return trans_ux_check(&in, true) == TRANS_UX_ELIGIBLE ? (u8)in.tags : 0;
}

/* The provider supplies rq->curr in data, including for remote wakeups. */
static void ux_wakeup(void *data, struct rq *rq, struct task_struct *p,
		      bool *preempt, bool *ignore, int flags,
		      struct sched_entity *se, struct sched_entity *pse)
{
	if (!READ_ONCE(enabled) || (!READ_ONCE(nr_records) && !READ_ONCE(nr_shares)))
		return;

	switch (trans_wake(trans_ux_priority(data), trans_ux_priority(p))) {
	case TRANS_PREEMPT:
		*preempt = true;
		break;
	case TRANS_KEEP:
		*ignore = true;
		break;
	case TRANS_DEFAULT:
		break;
	}
}

static void ux_dequeue(void *data, struct rq *rq, struct task_struct *p, int flags)
{
	struct ux_record *rec;
	struct ux_share *share;

	if (READ_ONCE(p->__state) == TASK_RUNNING)
		return;
	if (READ_ONCE(nr_shares)) {
		share = ux_shared(p);
		if (share)
			WRITE_ONCE(share->baseline, p->se.sum_exec_runtime);
	}
	if (!READ_ONCE(nr_records))
		return;
	rec = ux_lookup(p);
	if (rec)
		WRITE_ONCE(rec->baseline, p->se.sum_exec_runtime);
}

static int ux_set(struct task_struct *p, struct pid *pid,
		  const struct trans_ux_tag *req, const char *id)
{
	struct ux_record *rec;
	struct trans_tags next;
	u32 tags = req->tags;
	bool marker = tags == TRANS_ABINDER_SET || tags == TRANS_ABINDER;

	if ((tags & ~0xffU) == 0x8100400)
		return -EOPNOTSUPP;
	if (marker) {
		rec = ux_lookup(p);
		if (rec) {
			next = rec->tags;
			next.active = trans_abinder_mark(next.active, tags);
			if (!next.active && !next.pending)
				ux_remove(rec);
			else
				WRITE_ONCE(rec->tags.active, next.active);
			return 0;
		}
		tags = trans_abinder_mark(0, tags);
	} else if (!(tags & 0xff)) {
		tags = 0;
	} else if (!trans_valid_tag(tags)) {
		return -EOPNOTSUPP;
	}

	/* A repeated target for the same task consumes no extra HAL slot. */
	rec = ux_lookup(p);
	if ((tags & TRANS_ABINDER) && rec && rec->tags.active == (tags | 3) &&
	    !strcmp(rec->id, id))
		return 0;
	if (!marker && tags && req->ref && !strncmp(id, "ux_", 3) &&
	    ux_sweep(false, id) >= req->ref)
		return -EACCES;

	rec = ux_lookup(p);
	if (!rec) {
		if (!tags)
			return 0;
		if (nr_records >= UX_MAX_RECORDS) {
			ux_sweep(false, NULL);
			if (nr_records >= UX_MAX_RECORDS)
				return -ENOSPC;
		}
		rec = kzalloc(sizeof(*rec), GFP_KERNEL);
		if (!rec)
			return -ENOMEM;
		rec->pid = get_pid(pid);
		rec->start = p->start_boottime;
		rec->baseline = READ_ONCE(p->se.sum_exec_runtime);
		if (marker)
			rec->tags.active = tags;
		else
			rec->tags = trans_set_tags(rec->tags, tags);
		strscpy(rec->id, id);
		hash_add_rcu(records, &rec->node, (unsigned long)pid);
		WRITE_ONCE(nr_records, nr_records + 1);
		return 0;
	}

	/* A lone sender marker must not occupy the pending priority slot. */
	if (rec->tags.active == TRANS_ABINDER && tags) {
		next = trans_set_tags((struct trans_tags){}, tags);
		next.active |= TRANS_ABINDER;
		strscpy(rec->id, id);
		WRITE_ONCE(rec->tags.active, next.active);
		return 0;
	}
	next = trans_set_tags(rec->tags, tags);
	if (!next.active) {
		ux_remove(rec);
		return 0;
	}
	if (tags && !rec->tags.pending) {
		if (next.active == rec->tags.active) {
			strscpy(rec->pending_id, id);
		} else {
			strscpy(rec->pending_id, rec->id);
			strscpy(rec->id, id);
		}
	} else if (!tags && (rec->tags.active & TRANS_UX_EXACT)) {
		strscpy(rec->id, rec->pending_id);
	}
	rec->tags.pending = next.pending;
	WRITE_ONCE(rec->tags.active, next.active);
	return 0;
}

static int ux_convert(struct task_struct *p, u32 command)
{
	struct ux_record *rec = ux_lookup(p);

	if (!trans_valid_conversion(command))
		return -EINVAL;
	if (!rec)
		return -EPERM;
	WRITE_ONCE(rec->tags.active, trans_convert(rec->tags.active, command));
	return 0;
}

static int ux_task_command(unsigned int cmd, void __user *arg)
{
	struct trans_ux_tag __user *out = arg;
	struct trans_ux_tag req = {};
	struct trans_ux_priority prio;
	struct trans_ux_info info;
	struct trans_ux_input in = {};
	struct task_struct *p;
	struct pid *pid;
	char id[UX_ID_LEN] = {};
	char name[TASK_COMM_LEN];
	char buf[UX_INFO_LEN] = {};
	bool recheck = false;
	int ret = 0;

	switch (cmd) {
	case TRANS_SCHED_CONVERT:
		if (copy_from_user(&prio, arg, sizeof(prio)))
			return -EFAULT;
		req.pid = prio.pid;
		break;
	case TRANS_SCHED_GET_INFO:
		if (copy_from_user(&info, arg, sizeof(info)))
			return -EFAULT;
		req.pid = info.pid;
		break;
	case TRANS_SCHED_SET_PID:
	case TRANS_SCHED_SET_TARGET:
	case TRANS_SCHED_GET_TAGS:
		if (copy_from_user(&req, arg, sizeof(req)))
			return -EFAULT;
		if (cmd == TRANS_SCHED_GET_TAGS)
			break;
		if (cmd == TRANS_SCHED_SET_PID)
			req.ref = 0;
		if (req.id && strncpy_from_user(id, u64_to_user_ptr(req.id),
					       sizeof(id) - 1) < 0)
			return -EFAULT;
		break;
	default:
		return -ENOTTY;
	}

	if (req.pid <= 0)
		return -EINVAL;
	pid = find_get_pid(req.pid);
	if (!pid)
		return -ESRCH;
	p = get_pid_task(pid, PIDTYPE_PID);
	if (!p) {
		put_pid(pid);
		return -ESRCH;
	}

	mutex_lock(&ux_lock);
	if (READ_ONCE(p->thread_pid) != pid || (READ_ONCE(p->flags) & PF_EXITING)) {
		ret = -ESRCH;
	} else if (cmd == TRANS_SCHED_GET_TAGS || cmd == TRANS_SCHED_GET_INFO) {
		rcu_read_lock();
		ux_snapshot(&in, p);
		rcu_read_unlock();
		if (cmd == TRANS_SCHED_GET_INFO)
			scnprintf(buf, sizeof(buf),
				  "%s/%d/%d, run_limit=%llu, ux_tags=%#x:%#x\n",
				  get_task_comm(name, p), p->pid, p->tgid,
				  trans_ux_limit_ns(&in), in.tags, 0);
	} else if (!enabled) {
		ret = -EAGAIN;
	} else if (cmd == TRANS_SCHED_CONVERT) {
		ret = ux_convert(p, prio.command);
	} else {
		ret = ux_set(p, pid, &req, id);
		/* Sender markers alone do not change the priority class. */
		recheck = !ret && req.tags != TRANS_ABINDER_SET && req.tags != TRANS_ABINDER;
	}
	mutex_unlock(&ux_lock);
	if (recheck)
		trans_balance_recheck(p);
	put_task_struct(p);
	put_pid(pid);
	if (ret)
		return ret;

	if (cmd == TRANS_SCHED_GET_TAGS)
		return put_user(in.tags, &out->tags);
	if (cmd == TRANS_SCHED_GET_INFO &&
	    copy_to_user(u64_to_user_ptr(info.buffer), buf, min_t(u32, info.size, sizeof(buf))))
		return -EFAULT;
	return ret;
}

static long trans_sched_ioctl(struct file *file, unsigned int cmd, unsigned long addr)
{
	void __user *arg = (void __user *)addr;
	u32 value;

	/* Stock init can chmod the node. Only the root HAL controls other tasks. */
	if (!uid_eq(current_euid(), GLOBAL_ROOT_UID))
		return -EPERM;

	switch (cmd) {
	case TRANS_SCHED_GET_STATE:
		return put_user(READ_ONCE(enabled), (u32 __user *)arg);
	case TRANS_SCHED_GET_SCENE:
		return put_user(READ_ONCE(scene), (u32 __user *)arg);
	case TRANS_SCHED_SET_STATE:
	case TRANS_SCHED_SET_SCENE:
		if (get_user(value, (u32 __user *)arg))
			return -EFAULT;
		mutex_lock(&ux_lock);
		if (cmd == TRANS_SCHED_SET_STATE) {
			ux_enable(value);
			trans_balance_request(value);
			if (!enabled) {
				WRITE_ONCE(scene, 0);
				ux_sweep(true, NULL);
			}
		} else if (enabled) {
			value = trans_scene_update(scene, value);
			/* A new scene can extend the budget of waiting tasks. */
			if (value != scene) {
				WRITE_ONCE(scene, value);
				trans_balance_refresh();
			}
		}
		mutex_unlock(&ux_lock);
		return 0;
	case TRANS_SCHED_DUMP:
		mutex_lock(&ux_lock);
		ux_sweep(false, NULL);
		pr_info_ratelimited("enable=%#x scene=%#x records=%u\n",
				    enabled, scene, nr_records);
		mutex_unlock(&ux_lock);
		return 0;
	default:
		return ux_task_command(cmd, arg);
	}
}

static const struct file_operations trans_sched_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = trans_sched_ioctl,
};

static struct miscdevice trans_sched_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "trans_sched",
	.fops = &trans_sched_fops,
	.mode = 0600,
};

static int __init trans_sched_init(void)
{
	struct trans_sched_interface *ops = &g_trans_sched_interface;
	int ret;

	if (!IS_ENABLED(CONFIG_MTK_SCHED_VIP_TASK))
		return -ENODEV;
	if (rcu_access_pointer(ops->dequeue_task) ||
	    rcu_access_pointer(ops->check_preempt_wakeup))
		return -EBUSY;

	generation = get_random_u32() ?: 1;
	ret = register_trace_android_vh_rust_binder_oneway(ux_oneway, NULL);
	if (ret)
		return ret;
	/* Register the release first so that no share outlives its transaction. */
	ret = register_trace_android_vh_rust_binder_release_priority(ux_sync_end, NULL);
	if (ret)
		goto undo_oneway;
	ret = register_trace_android_vh_rust_binder_inherit_priority(ux_sync_begin, NULL);
	if (ret)
		goto undo_release;
	ret = misc_register(&trans_sched_dev);
	if (ret)
		goto undo_inherit;
	rcu_assign_pointer(ops->dequeue_task, ux_dequeue);
	rcu_assign_pointer(ops->check_preempt_wakeup, ux_wakeup);
	trans_balance_attach(ops);
	return 0;

undo_inherit:
	unregister_trace_android_vh_rust_binder_inherit_priority(ux_sync_begin, NULL);
undo_release:
	unregister_trace_android_vh_rust_binder_release_priority(ux_sync_end, NULL);
undo_oneway:
	unregister_trace_android_vh_rust_binder_oneway(ux_oneway, NULL);
	synchronize_srcu(&tracepoint_srcu);
	return ret;
}

static void __exit trans_sched_exit(void)
{
	misc_deregister(&trans_sched_dev);
	/* Drop inherited tags before a Binder completion can miss its hook. */
	ux_enable(0);
	trans_balance_detach(&g_trans_sched_interface);
	unregister_trace_android_vh_rust_binder_inherit_priority(ux_sync_begin, NULL);
	unregister_trace_android_vh_rust_binder_release_priority(ux_sync_end, NULL);
	unregister_trace_android_vh_rust_binder_oneway(ux_oneway, NULL);
	/* This hook is non-faultable, like Task Turbo's Binder hooks. */
	synchronize_srcu(&tracepoint_srcu);
	RCU_INIT_POINTER(g_trans_sched_interface.check_preempt_wakeup, NULL);
	RCU_INIT_POINTER(g_trans_sched_interface.dequeue_task, NULL);
	synchronize_rcu();
	ux_sweep(true, NULL);
	rcu_barrier();
}

module_init(trans_sched_init);
module_exit(trans_sched_exit);

MODULE_DESCRIPTION("Transsion X6871 UX wakeup scheduler");
MODULE_LICENSE("GPL");
