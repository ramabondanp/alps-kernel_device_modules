/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef X6871_TRANS_BALANCE_H
#define X6871_TRANS_BALANCE_H

#include <linux/types.h>

struct task_struct;
struct trans_sched_interface;

/* State bit of the stock HAL that turns on the tick and newidle pulls. */
#define TRANS_SCHED_BALANCE	0x200U

/* Zero if p has no usable UX tag. The caller disables preemption. */
u8 trans_ux_priority(struct task_struct *p);

void trans_balance_refresh(void);
void trans_balance_request(u32 state);
void trans_balance_recheck(struct task_struct *p);
void trans_balance_attach(struct trans_sched_interface *ops);
void trans_balance_detach(struct trans_sched_interface *ops);

#endif
