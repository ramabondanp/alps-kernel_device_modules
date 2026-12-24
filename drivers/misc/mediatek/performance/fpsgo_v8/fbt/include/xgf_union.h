/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Built-in frame CPU time estimator for FPSGO XGF
 */

#ifndef _XGF_UNION_H_
#define _XGF_UNION_H_

#include <linux/types.h>

struct tracepoint;

struct xgf_union_frame {
	int pid;
	unsigned long long bufid;
	int tgid;

	/* tasks which always count towards the frame, 0 entries are ignored */
	const int *extra_tid;
	int extra_num;

	/* new = (raw * ema_dividend + old * (10 - ema_dividend)) / 10 */
	int ema_dividend;

	unsigned long long start_ts;
	unsigned long long end_ts;
};

int xgf_union_init(struct tracepoint *sched_switch_tp);
void xgf_union_exit(void);
int xgf_union_set_enable(int enable);
int xgf_union_get_enable(void);

/* The callers below serialize themselves with xgf_main_lock. */
int xgf_union_estimate(const struct xgf_union_frame *frame,
	int *dep_list, int *dep_list_num, int max_dep_list_num,
	unsigned long long *raw_t_cpu, unsigned long long *ema_t_cpu);
void xgf_union_delete(int pid, unsigned long long bufid);
void xgf_union_delete_all(void);

#endif
