// SPDX-License-Identifier: GPL-2.0-only
/*
 * Built-in frame CPU time estimator for FPSGO XGF
 *
 * XGF hands the CPU time of every frame to FBT, which derives the uclamp
 * window of the game threads from it. The estimator is a hook which only an
 * optional module fills in, so without that module the CPU time stays zero
 * and FBT never runs.
 *
 * This estimator measures how long at least one of the threads that matter
 * for a frame was on a CPU. The rest of the frame is slack: all of the
 * threads were waiting, so slowing the CPU down by that much still meets the
 * deadline. Adding the threads up would count parallel work twice, and using
 * only the busiest one would miss work that is handed from one thread to the
 * next.
 *
 * The threads are the one which queues the buffers, the ones the caller asks
 * for and the busiest others of the same process. They are picked from the
 * run time the scheduler already keeps, and only their context switches are
 * recorded.
 */

#include <linux/bitmap.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/mutex.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/sched/deadline.h>
#include <linux/sched/rt.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/tracepoint.h>

#include "fpsgo_frame_info.h"
#include "fpsgo_base.h"
#include "xgf_union.h"

#define UNION_MAX_RENDER	4
#define UNION_MAX_TASK		8
#define UNION_MAX_PICK		3
#define UNION_MAX_THREAD	512
#define UNION_FILTER_BITS	256

/* A thread has to use this share of one CPU to be picked. */
#define UNION_PICK_MIN_PCT	10

/* Pick soon after a render shows up, then follow changes slowly. */
#define UNION_FIRST_SCAN_NS	(200 * NSEC_PER_MSEC)
#define UNION_SCAN_NS		NSEC_PER_SEC

/* Longer frames mean that the render paused. */
#define UNION_MAX_FRAME_NS	NSEC_PER_SEC

struct union_runtime {
	int tid;
	unsigned long long runtime;
};

struct union_render {
	/* protects the fields up to since_ts against the sched_switch probe */
	raw_spinlock_t lock;
	int task_num;
	int task[UNION_MAX_TASK];
	unsigned long running;
	unsigned long long busy_ns;
	unsigned long long since_ts;

	/* the fields below are only used by the serialized callers */
	bool used;
	bool picked;
	int pid;
	unsigned long long bufid;
	int pick[UNION_MAX_PICK];
	unsigned long long read_ts;
	unsigned long long end_ts;
	unsigned long long ema_t_cpu;

	unsigned long long scan_ts;
	struct union_runtime *scan;
	struct union_runtime *scan_prev;
	int scan_prev_num;
};

static struct union_render union_renders[UNION_MAX_RENDER];

/*
 * Tells the probe which PIDs might belong to a tracked task. False positives
 * are fine, they are sorted out under the lock of the render.
 */
static DECLARE_BITMAP(union_filter, UNION_FILTER_BITS);

static DEFINE_MUTEX(union_enable_lock);
static struct tracepoint *union_tp;
static int union_enable;

static unsigned int union_hash(int tid)
{
	return (unsigned int)tid % UNION_FILTER_BITS;
}

static unsigned long union_task_mask(const struct union_render *r, int tid)
{
	int i;

	for (i = 0; i < r->task_num; i++)
		if (r->task[i] == tid)
			return BIT(i);

	return 0;
}

/* Close the running interval at @ts and open a new one if needed. */
static void union_account(struct union_render *r, unsigned long long ts)
{
	if (r->running && ts > r->since_ts)
		r->busy_ns += ts - r->since_ts;
	r->since_ts = ts;
}

static void union_switch(struct union_render *r, int prev_tid, int next_tid)
{
	unsigned long running;

	raw_spin_lock(&r->lock);
	running = r->running & ~union_task_mask(r, prev_tid);
	running |= union_task_mask(r, next_tid);
	if (running != r->running) {
		/* The lock orders the time stamps of different CPUs. */
		union_account(r, fpsgo_get_time());
		r->running = running;
	}
	raw_spin_unlock(&r->lock);
}

/* Runs with interrupts disabled and the runqueue locked. */
static void union_sched_switch(void *ignore, bool preempt,
	struct task_struct *prev, struct task_struct *next,
	unsigned int prev_state)
{
	int i;

	if (!test_bit(union_hash(prev->pid), union_filter) &&
		!test_bit(union_hash(next->pid), union_filter))
		return;

	for (i = 0; i < UNION_MAX_RENDER; i++)
		if (READ_ONCE(union_renders[i].task_num))
			union_switch(&union_renders[i], prev->pid, next->pid);
}

static void union_update_filter(void)
{
	DECLARE_BITMAP(filter, UNION_FILTER_BITS) = { 0 };
	int i, j;

	for (i = 0; i < UNION_MAX_RENDER; i++)
		for (j = 0; j < union_renders[i].task_num; j++)
			__set_bit(union_hash(union_renders[i].task[j]), filter);

	/* Tasks which stay tracked keep their bit set all the time. */
	for (i = 0; i < BITS_TO_LONGS(UNION_FILTER_BITS); i++)
		WRITE_ONCE(union_filter[i], filter[i]);
}

/*
 * A task which is new in the list counts from its next context switch on.
 * Whether it runs right now can't be told without racing with the probe.
 */
static void union_set_tasks(struct union_render *r, const int *task, int num)
{
	unsigned long running = 0;
	unsigned long flags;
	int i;

	raw_spin_lock_irqsave(&r->lock, flags);
	union_account(r, fpsgo_get_time());
	for (i = 0; i < num; i++)
		if (r->running & union_task_mask(r, task[i]))
			running |= BIT(i);
	for (i = 0; i < num; i++)
		r->task[i] = task[i];
	WRITE_ONCE(r->task_num, num);
	r->running = running;
	raw_spin_unlock_irqrestore(&r->lock, flags);

	union_update_filter();
}

/* Return the busy time since the last call, and the time of this call. */
static unsigned long long union_read(struct union_render *r,
	unsigned long long *now)
{
	unsigned long long busy;
	unsigned long flags;

	raw_spin_lock_irqsave(&r->lock, flags);
	*now = fpsgo_get_time();
	union_account(r, *now);
	busy = r->busy_ns;
	r->busy_ns = 0;
	raw_spin_unlock_irqrestore(&r->lock, flags);

	return busy;
}

static void union_release(struct union_render *r)
{
	union_set_tasks(r, NULL, 0);
	kvfree(r->scan);
	kvfree(r->scan_prev);
	r->scan = NULL;
	r->scan_prev = NULL;
	r->used = false;
}

static struct union_render *union_find(int pid, unsigned long long bufid)
{
	int i;

	for (i = 0; i < UNION_MAX_RENDER; i++)
		if (union_renders[i].used && union_renders[i].pid == pid &&
			union_renders[i].bufid == bufid)
			return &union_renders[i];

	return NULL;
}

/* Take a free slot, or the one of a render which stopped drawing. */
static struct union_render *union_get_slot(unsigned long long now)
{
	int i;

	for (i = 0; i < UNION_MAX_RENDER; i++)
		if (!union_renders[i].used)
			return &union_renders[i];

	for (i = 0; i < UNION_MAX_RENDER; i++) {
		if (now > union_renders[i].read_ts &&
			now - union_renders[i].read_ts > UNION_MAX_FRAME_NS) {
			union_release(&union_renders[i]);
			return &union_renders[i];
		}
	}

	return NULL;
}

static bool union_is_fixed_task(const struct xgf_union_frame *frame, int tid)
{
	int i;

	if (tid == frame->pid)
		return true;

	for (i = 0; i < frame->extra_num; i++)
		if (tid == frame->extra_tid[i])
			return true;

	return false;
}

/*
 * Look for the run time of @tid in the last scan. Threads stay in the order
 * in which they were created, so start behind the last match.
 */
static bool union_last_runtime(const struct union_render *r, int tid,
	int *pos, unsigned long long *runtime)
{
	int i;

	for (i = *pos; i < r->scan_prev_num; i++) {
		if (r->scan_prev[i].tid == tid) {
			*runtime = r->scan_prev[i].runtime;
			*pos = i + 1;
			return true;
		}
	}

	return false;
}

/* Pick the threads which were the busiest since the last scan. */
static void union_scan(struct union_render *r,
	const struct xgf_union_frame *frame, unsigned long long now)
{
	unsigned long long top[UNION_MAX_PICK] = { 0 };
	int pick[UNION_MAX_PICK] = { 0 };
	unsigned long long min_ns = div_u64((now - r->scan_ts) *
						UNION_PICK_MIN_PCT, 100);
	struct task_struct *leader, *tsk;
	int num = 0, pos = 0;
	int i, j;

	rcu_read_lock();
	leader = find_task_by_vpid(frame->tgid);
	if (!leader)
		goto unlock;

	for_each_thread(leader, tsk) {
		unsigned long long runtime, last, delta;

		if (num >= UNION_MAX_THREAD)
			break;

		runtime = READ_ONCE(tsk->se.sum_exec_runtime);
		r->scan[num].tid = tsk->pid;
		r->scan[num].runtime = runtime;
		num++;

		if (!union_last_runtime(r, tsk->pid, &pos, &last) ||
			runtime <= last)
			continue;

		/* FBT leaves these alone, so don't budget for them. */
		if (rt_task(tsk) || dl_task(tsk) ||
			union_is_fixed_task(frame, tsk->pid))
			continue;

		delta = runtime - last;
		if (delta < min_ns)
			continue;

		/* Prefer the current picks so that the list doesn't flap. */
		for (i = 0; i < UNION_MAX_PICK; i++)
			if (r->pick[i] == tsk->pid)
				delta += delta / 4;

		for (i = 0; i < UNION_MAX_PICK; i++) {
			if (delta <= top[i])
				continue;
			for (j = UNION_MAX_PICK - 1; j > i; j--) {
				top[j] = top[j - 1];
				pick[j] = pick[j - 1];
			}
			top[i] = delta;
			pick[i] = tsk->pid;
			break;
		}
	}

unlock:
	rcu_read_unlock();

	/* The first scan has nothing to compare with. */
	if (r->scan_prev_num) {
		memcpy(r->pick, pick, sizeof(pick));
		r->picked = true;
	}

	swap(r->scan, r->scan_prev);
	r->scan_prev_num = num;
	r->scan_ts = now;
}

static int union_add_task(int *task, int num, int tid)
{
	int i;

	if (tid <= 0 || num >= UNION_MAX_TASK)
		return num;

	for (i = 0; i < num; i++)
		if (task[i] == tid)
			return num;

	task[num] = tid;
	return num + 1;
}

static void union_refresh_tasks(struct union_render *r,
	const struct xgf_union_frame *frame)
{
	int task[UNION_MAX_TASK];
	int num = 0;
	int i;

	num = union_add_task(task, num, frame->pid);
	for (i = 0; i < UNION_MAX_PICK; i++)
		num = union_add_task(task, num, r->pick[i]);
	for (i = 0; i < frame->extra_num; i++)
		num = union_add_task(task, num, frame->extra_tid[i]);

	if (num == r->task_num && !memcmp(task, r->task, num * sizeof(task[0])))
		return;

	union_set_tasks(r, task, num);
}

static int union_start(const struct xgf_union_frame *frame)
{
	struct union_render *r;
	unsigned long long now = fpsgo_get_time();

	r = union_get_slot(now);
	if (!r)
		return -EBUSY;

	r->scan = kvcalloc(UNION_MAX_THREAD, sizeof(*r->scan), GFP_KERNEL);
	r->scan_prev = kvcalloc(UNION_MAX_THREAD, sizeof(*r->scan_prev),
				GFP_KERNEL);
	if (!r->scan || !r->scan_prev) {
		kvfree(r->scan);
		kvfree(r->scan_prev);
		r->scan = NULL;
		r->scan_prev = NULL;
		return -ENOMEM;
	}

	r->used = true;
	r->picked = false;
	r->pid = frame->pid;
	r->bufid = frame->bufid;
	r->end_ts = frame->end_ts;
	r->ema_t_cpu = 0;
	r->scan_prev_num = 0;
	r->scan_ts = now;
	memset(r->pick, 0, sizeof(r->pick));

	union_scan(r, frame, now);
	union_refresh_tasks(r, frame);
	union_read(r, &r->read_ts);

	return -EAGAIN;
}

/*
 * Estimate the CPU time of the frame which was just queued. The frames of a
 * render have to be reported one after the other. The result is only set on
 * success, so a frame which can't be measured looks like one without an
 * estimator.
 */
int xgf_union_estimate(const struct xgf_union_frame *frame,
	int *dep_list, int *dep_list_num, int max_dep_list_num,
	unsigned long long *raw_t_cpu, unsigned long long *ema_t_cpu)
{
	unsigned long long now, busy, window, length, raw;
	unsigned long long last_read_ts, last_end_ts;
	struct union_render *r;
	int weight;
	int i;

	if (!READ_ONCE(union_enable))
		return -ENOENT;

	r = union_find(frame->pid, frame->bufid);
	if (!r)
		return union_start(frame);

	last_read_ts = r->read_ts;
	last_end_ts = r->end_ts;
	busy = union_read(r, &now);
	r->read_ts = now;
	r->end_ts = frame->end_ts;

	if (now - r->scan_ts >= (r->picked ? UNION_SCAN_NS :
						UNION_FIRST_SCAN_NS))
		union_scan(r, frame, now);
	union_refresh_tasks(r, frame);

	/* Too low an estimate costs frames, so wait for the busy threads. */
	if (!r->picked)
		return -EAGAIN;

	if (frame->start_ts != last_end_ts || frame->end_ts <= frame->start_ts)
		return -EAGAIN;

	window = now - last_read_ts;
	length = frame->end_ts - frame->start_ts;
	if (!window || window > UNION_MAX_FRAME_NS ||
		length > UNION_MAX_FRAME_NS)
		return -EAGAIN;

	/*
	 * The frame is handled a bit after it was queued, and that delay
	 * varies. Apply the busy share of the measured window to the frame.
	 */
	raw = div64_u64(min(busy, window) * length, window);
	if (!raw)
		return -EAGAIN;

	weight = clamp(frame->ema_dividend, 1, 10);
	if (r->ema_t_cpu)
		r->ema_t_cpu = div_u64(raw * weight +
				r->ema_t_cpu * (10 - weight), 10);
	else
		r->ema_t_cpu = raw;

	*raw_t_cpu = raw;
	*ema_t_cpu = r->ema_t_cpu;

	*dep_list_num = min(r->task_num, max_dep_list_num);
	for (i = 0; i < *dep_list_num; i++)
		dep_list[i] = r->task[i];

	return 0;
}

void xgf_union_delete(int pid, unsigned long long bufid)
{
	struct union_render *r = union_find(pid, bufid);

	if (r)
		union_release(r);
}

void xgf_union_delete_all(void)
{
	int i;

	for (i = 0; i < UNION_MAX_RENDER; i++)
		if (union_renders[i].used)
			union_release(&union_renders[i]);
}

int xgf_union_get_enable(void)
{
	return READ_ONCE(union_enable);
}

/* The caller has to delete all renders after disabling the estimator. */
int xgf_union_set_enable(int enable)
{
	int ret = 0;

	mutex_lock(&union_enable_lock);
	if (!union_tp) {
		ret = -ENODEV;
		goto unlock;
	}

	if (enable == union_enable)
		goto unlock;

	if (enable)
		ret = tracepoint_probe_register(union_tp, union_sched_switch,
						NULL);
	else
		ret = tracepoint_probe_unregister(union_tp, union_sched_switch,
						NULL);
	if (!ret)
		WRITE_ONCE(union_enable, enable);

unlock:
	mutex_unlock(&union_enable_lock);
	return ret;
}

int xgf_union_init(struct tracepoint *sched_switch_tp)
{
	int i;

	for (i = 0; i < UNION_MAX_RENDER; i++)
		raw_spin_lock_init(&union_renders[i].lock);

	union_tp = sched_switch_tp;

	return xgf_union_set_enable(1);
}

void xgf_union_exit(void)
{
	xgf_union_set_enable(0);
	tracepoint_synchronize_unregister();
}
