/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef X6871_TRANS_UX_POLICY_H
#define X6871_TRANS_UX_POLICY_H

#include <linux/types.h>

/* All inputs belong to one snapshot. The caller owns task lifetime and locks. */
struct trans_ux_input {
	__u64 runtime_ns;
	__u32 enable;
	__u32 scene;
	__u32 tags;
	__s32 prio;
	__u8 has_record;
	__u8 leader;
	__u8 exiting;
	__u8 worker_enabled;
};

enum trans_ux_reason {
	TRANS_UX_ELIGIBLE = 0,
	TRANS_UX_OVER_BUDGET = 1,
	TRANS_UX_DISABLED = 2,
	TRANS_UX_PRIO = 3,
	TRANS_UX_NO_TAG = 4,
	TRANS_UX_EXITING = 5,
	TRANS_UX_WORKER_DISABLED = 6,
};

#define TRANS_UX_WORKER		(1U << 29)
#define TRANS_UX_CLASS_MASK	0xf8U
#define TRANS_UX_SHARE_MASK	0xf0000U
#define TRANS_SCENE_CLEAR	(1U << 31)

/* A zero command resets the scene. Bit 31 clears the selected bits. */
static inline __u32 trans_scene_update(__u32 scene, __u32 command)
{
	if (!command)
		return 0;
	if (command & TRANS_SCENE_CLEAR)
		return scene & ~(command & ~TRANS_SCENE_CLEAR);
	return scene | command;
}

static inline __u64 trans_ux_limit_ns(const struct trans_ux_input *in)
{
	static const __u8 slice_ms[] = { 4, 8, 16, 32, 64, 80, 96, 128 };
	__u32 index = (in->tags >> 8) & 15;
	__u64 limit;

	if (!in->has_record || !(in->tags & ~TRANS_UX_SHARE_MASK) ||
	    index >= sizeof(slice_ms))
		return 0;

	limit = slice_ms[index] * 1000000ULL;
	if (in->tags & (TRANS_UX_SHARE_MASK | TRANS_UX_WORKER))
		return limit;

	/* Scene bit 0 takes precedence even for non-leader threads. */
	if (in->scene & 1)
		return in->leader ? limit + 128000000ULL : limit;
	return in->scene & 4 ? limit * 2 : limit;
}

/* Zero is eligible. Keep the stock rejection order for diagnostics. */
static inline enum trans_ux_reason
trans_ux_check(const struct trans_ux_input *in, int check_runtime)
{
	__u32 class_bits = in->tags & TRANS_UX_CLASS_MASK;

	if (!(in->enable & 1))
		return TRANS_UX_DISABLED;
	if (in->prio < 100 || in->prio >= 140)
		return TRANS_UX_PRIO;
	if (!in->has_record || !class_bits || (class_bits & (class_bits - 1)))
		return TRANS_UX_NO_TAG;
	if ((in->tags & TRANS_UX_WORKER) && !in->worker_enabled)
		return TRANS_UX_WORKER_DISABLED;
	if (in->exiting)
		return TRANS_UX_EXITING;
	if (check_runtime && in->runtime_ns > trans_ux_limit_ns(in))
		return TRANS_UX_OVER_BUDGET;
	return TRANS_UX_ELIGIBLE;
}

/* Only the low byte participates in the wakeup comparison. */
enum trans_wake_decision {
	TRANS_DEFAULT,
	TRANS_PREEMPT,
	TRANS_KEEP,
};

static inline enum trans_wake_decision trans_wake(__u8 running, __u8 waking)
{
	if (waking > running)
		return TRANS_PREEMPT;
	if (running && !waking)
		return TRANS_KEEP;
	return TRANS_DEFAULT;
}

#define TRANS_UX_EXACT		0x100000U
#define TRANS_ABINDER		0x400000U
#define TRANS_ABINDER_SET	(TRANS_ABINDER | 0xffU)
#define TRANS_BINDER_SHARE	0x10000U
#define TRANS_UX_HINT		0x7000U
#define TRANS_UX_FALLBACK	0x523U
#define TRANS_SHARE_LIMIT	3

/* HAL tag encodings. The three hint bits are independently adjustable. */
static inline int trans_valid_tag(__u32 tags)
{
	if (tags == TRANS_ABINDER_SET || tags == 0x500440)
		return 1;

	switch (tags & ~TRANS_UX_HINT) {
	case 0x508:
	case 0x510:
	case 0x520:
	case 0x540:
	case 0x580:
	case 0x640:
	case 0x100408:
	case 0x100410:
	case 0x100420:
	case 0x100440:
	case 0x100480:
	case 0x100520:
	case 0x100540:
	case 0x100620:
	case 0x100640:
	case 0x2000510:
	case 0x2000520:
	case 0x2000540:
	case 0x4100440:
		return 1;
	default:
		return 0;
	}
}

struct trans_tags {
	__u32 active;
	__u32 pending;
};

/* An ABinder marker authorizes sending. It is not a priority class. */
static inline __u32 trans_abinder_mark(__u32 active, __u32 command)
{
	return command == TRANS_ABINDER_SET ? active | TRANS_ABINDER :
					      active & ~TRANS_ABINDER;
}

static inline int trans_abinder_target(__u32 sender, __u32 uid)
{
	return (sender & TRANS_ABINDER) && uid >= 10001 && uid <= 10998;
}

/* Delivery uses the destination process leader, never the sender's priority. */
static inline __u32 trans_abinder_share(__u32 leader)
{
	__u32 bits = leader & TRANS_UX_CLASS_MASK;

	if (!bits || (bits & (bits - 1)))
		leader = TRANS_UX_FALLBACK;
	return (leader & ~TRANS_ABINDER) | TRANS_BINDER_SHARE;
}

/*
 * A synchronous receiver takes the caller's own tag. An RT caller has none, so
 * its receiver gets the fallback. Zero leaves the receiver alone. depth counts
 * the inherited hops behind the caller and stops long call chains.
 */
static inline __u32 trans_binder_sync(const struct trans_ux_input *from,
				      const struct trans_ux_input *to, __u32 depth)
{
	enum trans_ux_reason reason = trans_ux_check(to, 1);
	__u32 bits = to->has_record ? to->tags & TRANS_UX_CLASS_MASK : 0;
	__u32 tags = from->tags;

	if (trans_ux_check(from, 1) != TRANS_UX_ELIGIBLE)
		return from->prio < 100 && reason == TRANS_UX_NO_TAG ?
		       TRANS_UX_FALLBACK | TRANS_BINDER_SHARE : 0;
	if (reason != TRANS_UX_NO_TAG &&
	    (reason != TRANS_UX_PRIO || (bits && !(bits & (bits - 1)))))
		return 0;
	if ((tags & TRANS_UX_SHARE_MASK) &&
	    ((tags & TRANS_UX_SHARE_MASK) != TRANS_BINDER_SHARE || depth >= TRANS_SHARE_LIMIT))
		return 0;
	/* The scene extends the budget of a main thread. Pass that on. */
	if ((from->scene & 1) && from->leader)
		tags = ((tags & ~0xf00U) | 0x700) + ((tags & 7) == 3);
	return (tags & ~TRANS_ABINDER) | TRANS_BINDER_SHARE;
}

/* Keep one lower-priority request until the exact tag is released. */
static inline struct trans_tags trans_set_tags(struct trans_tags old, __u32 tags)
{
	struct trans_tags next = { 0 };

	if (old.pending && tags)
		return old;
	if (!tags) {
		if (old.active & TRANS_UX_EXACT)
			tags = old.pending;
		else if (old.pending)
			return (struct trans_tags){ .active = old.active };
	}
	if (old.active && tags && !old.pending) {
		if ((tags & TRANS_UX_CLASS_MASK) <= (old.active & TRANS_UX_CLASS_MASK))
			return (struct trans_tags){ old.active, tags };
		next.pending = old.active;
	}
	next.active = tags && !(tags & 7) ? tags | 3 : tags;
	return next;
}

static inline int trans_valid_conversion(__u32 command)
{
	__u32 op = command & 0xb;
	__u32 hint = command & 0xf0;

	if (command & 0x104 || op == 1 || op == 2)
		return 1;
	return !op && (hint == 0x10 || hint == 0x20 ||
		       hint == 0x40 || hint == 0x80);
}

static inline __u32 trans_convert(__u32 tags, __u32 command)
{
	__u32 hint;

	switch (command & 4 ? 4 : command & 0xb) {
	case 1:
		if (tags & 7)
			tags--;
		break;
	case 2:
		if ((tags & 7) != 7)
			tags++;
		break;
	case 4:
		tags = (tags & ~7U) | 3;
		break;
	}

	switch (command & 0x100 ? 0x100 : command & 0xf0) {
	case 0x10:
		hint = 7;
		break;
	case 0x20:
		hint = 6;
		break;
	case 0x40:
		hint = 3;
		break;
	case 0x80:
		hint = 1;
		break;
	case 0x100:
		hint = 0;
		break;
	default:
		return tags;
	}
	return (tags & ~TRANS_UX_HINT) | (hint << 12);
}

#endif
