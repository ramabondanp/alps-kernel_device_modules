// SPDX-License-Identifier: GPL-2.0-only
/*
 * Pull UX tasks that wait on a busy CPU. A CPU about to go idle takes them
 * first. A CPU that runs ordinary work also looks for them on each tick.
 *
 * Like the stock scheduler, only pull from CPUs of the same or a lower
 * capacity. The smallest CPUs do not pull on the tick.
 */
#include <linux/cpumask.h>
#include <linux/kstrtox.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/percpu.h>
#include <linux/sysfs.h>

#include <sched/sched.h>

#include "../eas/balance.h"
#include "../trans_sched.h"
#include "trans_balance.h"

enum { UX_NEWIDLE, UX_TICK, UX_PULL_TYPES };

static bool balance = true;

/* Scheduler hooks read this without a lock. param_set_bool() stores it plainly. */
static int balance_set(const char *val, const struct kernel_param *kp)
{
	bool on, was = balance;
	int ret = kstrtobool(val, &on);

	if (ret)
		return ret;
	WRITE_ONCE(balance, on);
	if (on && !was)
		trans_balance_refresh();
	return 0;
}

static int balance_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "%c\n", balance ? 'Y' : 'N');
}

static const struct kernel_param_ops balance_ops = {
	.set = balance_set,
	.get = balance_get,
};
module_param_cb(balance, &balance_ops, NULL, 0644);
MODULE_PARM_DESC(balance, "Pull waiting UX tasks when the HAL asks for it");

static bool requested;
static DEFINE_PER_CPU(unsigned int [UX_PULL_TYPES], ux_pulled);

/*
 * CPUs that may have a waiting UX task. Enqueue sets a bit and a scan that
 * finds no UX task clears it, both under that runqueue lock. Readers without
 * the lock use it as a hint only.
 */
static struct cpumask ux_cpus;

/*
 * The running UX task if the last scan found no other UX task on that CPU.
 * A new UX enqueue or a late HAL tag can invalidate this hint.
 * Written under the runqueue lock. Only compared, never dereferenced.
 */
static DEFINE_PER_CPU(struct task_struct *, ux_alone);

static int pulled_get(char *buf, const struct kernel_param *kp)
{
	unsigned int sum[UX_PULL_TYPES] = {};
	int cpu;

	for_each_possible_cpu(cpu)
		for (int i = 0; i < UX_PULL_TYPES; i++)
			sum[i] += READ_ONCE(per_cpu(ux_pulled, cpu)[i]);
	return sysfs_emit(buf, "newidle=%u tick=%u\n", sum[UX_NEWIDLE], sum[UX_TICK]);
}

static const struct kernel_param_ops pulled_ops = {
	.get = pulled_get,
};
module_param_cb(pulled, &pulled_ops, NULL, 0444);
MODULE_PARM_DESC(pulled, "Number of UX tasks pulled");

static bool ux_balance_on(void)
{
	return READ_ONCE(requested) && READ_ONCE(balance);
}

/*
 * Waiting tasks can become eligible at once without an enqueue. Mark every
 * CPU and let the next scan clear the ones without a UX task. An enqueue that
 * missed the new setting has already left the runqueue lock taken here.
 */
void trans_balance_refresh(void)
{
	int cpu;

	for_each_possible_cpu(cpu) {
		struct rq *rq = cpu_rq(cpu);
		struct rq_flags rf;

		rq_lock_irqsave(rq, &rf);
		WRITE_ONCE(per_cpu(ux_alone, cpu), NULL);
		cpumask_set_cpu(cpu, &ux_cpus);
		rq_unlock_irqrestore(rq, &rf);
	}
}

/* The HAL repeats its request, so only refresh when the pulls turn on. */
void trans_balance_request(u32 state)
{
	bool on = (state & 1) && (state & TRANS_SCHED_BALANCE), was = requested;

	WRITE_ONCE(requested, on);
	if (on && !was)
		trans_balance_refresh();
}

static void ux_enqueue(void *data, struct rq *rq, struct task_struct *p, int flags)
{
	int cpu = cpu_of(rq);

	if (!ux_balance_on() ||
	    (cpumask_test_cpu(cpu, &ux_cpus) && !per_cpu(ux_alone, cpu)))
		return;
	if (trans_ux_priority(p)) {
		WRITE_ONCE(per_cpu(ux_alone, cpu), NULL);
		cpumask_set_cpu(cpu, &ux_cpus);
	}
}

/*
 * A task can gain a UX tag while waiting behind the cached running task, or
 * while it runs and before it is preempted. The caller keeps the task alive
 * but has dropped ux_lock and share_lock. Serialize
 * with migration and ux_pick(), then check the current tag under RCU.
 * Sleeping tasks will be checked by their next enqueue.
 */
void trans_balance_recheck(struct task_struct *p)
{
	struct rq_flags rf;
	struct rq *rq;

	if (!ux_balance_on())
		return;

	rq = task_rq_lock(p, &rf);
	if (task_on_rq_queued(p)) {
		rcu_read_lock();
		ux_enqueue(NULL, rq, p, 0);
		rcu_read_unlock();
	}
	task_rq_unlock(rq, p, &rf);
}

/*
 * Return the waiting UX task with the highest priority, or the one that has
 * waited longest among equals. A negative dst only asks if any task waits.
 */
static struct task_struct *ux_pick(struct rq *rq, int dst)
{
	struct task_struct *p, *best = NULL;
	u8 prio, best_prio = 0;
	bool found = false;

	lockdep_assert_rq_held(rq);

	list_for_each_entry_reverse(p, &rq->cfs_tasks, se.group_node) {
		if (p == rq->curr || p == rq->donor || p->se.sched_delayed)
			continue;
		prio = trans_ux_priority(p);
		if (!prio)
			continue;
		if (dst < 0)
			return p;
		found = true;
		if (prio <= best_prio)
			continue;
		if (is_migration_disabled(p) || !mtk_can_migrate_task(p, dst))
			continue;
		best = p;
		best_prio = prio;
	}
	if (found)
		return best;
	/*
	 * A running UX task can be preempted later without another enqueue, so
	 * keep the bit. Remember the task to skip this CPU until it switches.
	 */
	if (!trans_ux_priority(rq->curr) &&
	    (rq->donor == rq->curr || !trans_ux_priority(rq->donor)))
		cpumask_clear_cpu(cpu_of(rq), &ux_cpus);
	else if (rq->donor == rq->curr)
		WRITE_ONCE(per_cpu(ux_alone, cpu_of(rq)), rq->curr);
	return NULL;
}

/* Skip the remote lock if the CPU has nothing to pull. */
static bool ux_source(int cpu, int dst)
{
	struct rq *rq = cpu_rq(cpu);

	return cpu != dst && READ_ONCE(rq->nr_running) > 1 &&
	       READ_ONCE(per_cpu(ux_alone, cpu)) != READ_ONCE(rq->curr) &&
	       arch_scale_cpu_capacity(cpu) <= arch_scale_cpu_capacity(dst);
}

/* The mask can change at any time, so work on a copy. */
static bool ux_sources(struct cpumask *src)
{
	return data_race(cpumask_and(src, &ux_cpus, cpu_active_mask));
}

/* Called with interrupts off and without any runqueue lock. */
static bool ux_pull(struct rq *this_rq, int type)
{
	int cpu, dst = cpu_of(this_rq);
	struct cpumask src;

	if (!ux_sources(&src))
		return false;
	for_each_cpu(cpu, &src) {
		struct rq *rq = cpu_rq(cpu);
		struct task_struct *p;
		struct rq_flags rf;

		if (!ux_source(cpu, dst))
			continue;

		rq_lock(rq, &rf);
		p = rq->active_balance ? NULL : ux_pick(rq, dst);
		if (p) {
			update_rq_clock(rq);
			deactivate_task(rq, p, DEQUEUE_NOCLOCK);
			set_task_cpu(p, dst);
		}
		rq_unlock(rq, &rf);

		if (p) {
			/* TASK_ON_RQ_MIGRATING keeps others away until this. */
			attach_one_task(this_rq, p);
			__this_cpu_inc(ux_pulled[type]);
			return true;
		}
	}
	return false;
}

static void ux_tick(void *data, struct rq *rq)
{
	struct task_struct *curr = rq->curr;
	int cpu = cpu_of(rq);
	struct rq_flags rf;
	bool waiting;

	if (!ux_balance_on() || data_race(cpumask_empty(&ux_cpus)) || !cpu_active(cpu))
		return;
	/* CPU 0 belongs to the smallest cluster. */
	if (arch_scale_cpu_capacity(cpu) <= arch_scale_cpu_capacity(0))
		return;
	if (is_idle_task(curr) || rt_or_dl_prio(curr->prio) || rq->donor != curr ||
	    trans_ux_priority(curr))
		return;

	/* A UX task that already waits here comes first. */
	if (cpumask_test_cpu(cpu, &ux_cpus)) {
		rq_lock(rq, &rf);
		waiting = ux_pick(rq, -1);
		rq_unlock(rq, &rf);
		if (waiting)
			return;
	}
	ux_pull(rq, UX_TICK);
}

/* Return true if the CPU has work and the MediaTek balancer can be skipped. */
static bool ux_newidle(void *data, struct rq *this_rq, struct rq_flags *rf,
		       int *pulled_task, int *done)
{
	int cpu, dst = cpu_of(this_rq);
	bool source = false;
	struct cpumask src;

	if (!ux_balance_on() || !ux_sources(&src))
		return false;
	for_each_cpu(cpu, &src) {
		source = ux_source(cpu, dst);
		if (source)
			break;
	}
	if (!source)
		return false;

	rq_unpin_lock(this_rq, rf);
	raw_spin_rq_unlock(this_rq);
	ux_pull(this_rq, UX_NEWIDLE);
	raw_spin_rq_lock(this_rq);

	/* Other tasks can arrive while the lock is dropped. */
	if (this_rq->cfs.h_nr_queued)
		*pulled_task = 1;
	if (this_rq->nr_running != this_rq->cfs.h_nr_queued)
		*pulled_task = -1;
	if (*pulled_task) {
		this_rq->idle_stamp = 0;
		*done = 1;
	}
	rq_repin_lock(this_rq, rf);
	return *done;
}

void trans_balance_attach(struct trans_sched_interface *ops)
{
	rcu_assign_pointer(ops->enqueue_task, ux_enqueue);
	rcu_assign_pointer(ops->newidle_balance, ux_newidle);
	rcu_assign_pointer(ops->tick_balance, ux_tick);
}

/* The caller waits for an RCU grace period before the module goes away. */
void trans_balance_detach(struct trans_sched_interface *ops)
{
	trans_balance_request(0);
	RCU_INIT_POINTER(ops->tick_balance, NULL);
	RCU_INIT_POINTER(ops->newidle_balance, NULL);
	RCU_INIT_POINTER(ops->enqueue_task, NULL);
}
