/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef X6871_TRANS_SCHED_ABI_H
#define X6871_TRANS_SCHED_ABI_H

#include <linux/ioctl.h>
#include <linux/types.h>

/* X6871 SP09 and SP20, AArch64 vendor HAL. Pointers below are user addresses. */
struct trans_ux_tag {
	__s32 pid;
	__u32 tags;
	__u32 ref;
	__u32 reserved;
	__aligned_u64 id;
};

struct trans_ux_priority {
	__s32 pid;
	__u32 command;
};

struct trans_ux_info {
	__s32 pid;
	__u32 reserved0;
	__aligned_u64 buffer;
	__u32 size;
	__u32 reserved1;
};

#define TRANS_SCHED_GET_STATE	_IOR('T', 0x01, __u32)
#define TRANS_SCHED_SET_STATE	_IOW('T', 0x02, __u32)
#define TRANS_SCHED_SET_PID	_IOW('T', 0x03, struct trans_ux_tag)
#define TRANS_SCHED_SET_SCENE	_IOW('T', 0x10, __u32)
#define TRANS_SCHED_GET_SCENE	_IOR('T', 0x11, __u32)
#define TRANS_SCHED_CONVERT	_IOW('T', 0x12, struct trans_ux_priority)
#define TRANS_SCHED_SET_TARGET	_IOW('T', 0x13, struct trans_ux_tag)
/* Both read commands consume an input PID. GET_TAGS writes only tags. */
#define TRANS_SCHED_GET_TAGS	_IOR('T', 0x14, struct trans_ux_tag)
#define TRANS_SCHED_GET_INFO	_IOR('T', 0x15, struct trans_ux_info)
#define TRANS_SCHED_DUMP	_IO('T', 0x16)

#endif
