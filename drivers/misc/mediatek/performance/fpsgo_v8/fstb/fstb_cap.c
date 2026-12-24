// SPDX-License-Identifier: GPL-2.0-only
/*
 * Built-in detection of application frame rate caps for FPSGO FSTB
 *
 * Many games limit their own frame rate, for example to 45 fps on a 60 Hz
 * display. With the refresh rate as target every frame of such a game looks
 * late, and both CPU and GPU are boosted for frames which never come.
 *
 * A cap can't be told from an overload by a single look, because both of
 * them keep the frame rate below the target. But a cap holds the average at
 * one of a few common rates, while the frame rate of an overloaded game
 * follows the scene. So a cap is only assumed after the average stayed at
 * such a rate for some seconds while the refresh rate was the target, which
 * means that a boost didn't help.
 *
 * The guess can still be wrong, or become wrong when the user changes the
 * settings of the game. A frame rate above or well below the cap drops it.
 * Lowering the target may also hide that the game could be faster now, so
 * the refresh rate is tried again for one window from time to time.
 */

#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/string.h>
#include <linux/time64.h>

#include "fstb_cap.h"

#define CAP_MAX_RENDER		8

/* The frame rate is measured in units of 0.01 fps over this time. */
#define CAP_WINDOW_NS		NSEC_PER_SEC

/* A longer frame is a pause, which says nothing about the frame rate. */
#define CAP_MAX_FRAME_NS	(500 * NSEC_PER_MSEC)

/*
 * Every window of a run has to be near the cap, and the run as a whole very
 * near. This accepts single late frames, but not a drifting frame rate.
 */
#define CAP_RUN_WINDOWS		6
#define CAP_WINDOW_TOL_PCT	4
#define CAP_RUN_TOL_PERMILLE	10

/* This many slow windows in a row end the cap. */
#define CAP_MAX_SLOW		2

/* Time between two trials of the refresh rate. It doubles on each failure. */
#define CAP_MIN_TRIAL_NS	(5 * NSEC_PER_SEC)
#define CAP_MAX_TRIAL_NS	(30 * NSEC_PER_SEC)

struct cap_render {
	int pid;
	unsigned long long bufid;
	int ceiling;

	unsigned long long last_ts;
	unsigned long long window_ts;
	int window_frames;

	/* consecutive windows near the same rate */
	int run_fps;
	int run_windows;
	unsigned long long run_ns;
	int run_frames;

	/* the detected cap, 0 if there is none */
	int cap;
	int slow_windows;
	int trial;
	unsigned long long trial_ts;
	unsigned long long trial_ns;
};

/* 35 fps is a step of the vendor's thermal policy for games. */
static const int cap_rates[] = { 30, 35, 40, 45, 60, 90, 120 };

static struct cap_render cap_renders[CAP_MAX_RENDER];
static int cap_enable = 1;

int fstb_cap_get_enable(void)
{
	return READ_ONCE(cap_enable);
}

void fstb_cap_set_enable(int enable)
{
	WRITE_ONCE(cap_enable, enable);
}

void fstb_cap_reset(void)
{
	memset(cap_renders, 0, sizeof(cap_renders));
}

static int cap_calc_fps(int frames, unsigned long long duration)
{
	return (int)div64_u64(frames * 100ULL * NSEC_PER_SEC, duration);
}

/* Return the common rate below the refresh rate which @fps is near to. */
static int cap_match_rate(int fps, int ceiling)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(cap_rates); i++) {
		int rate = cap_rates[i];

		if (rate >= ceiling)
			break;
		if (abs(fps - rate * 100) <= rate * CAP_WINDOW_TOL_PCT)
			return rate;
	}

	return 0;
}

static void cap_drop(struct cap_render *r)
{
	r->cap = 0;
	r->trial = 0;
	r->slow_windows = 0;
	r->run_windows = 0;
}

static void cap_learn(struct cap_render *r, int fps, unsigned long long duration)
{
	int rate = cap_match_rate(fps, r->ceiling);
	int run_fps;

	if (!rate) {
		r->run_windows = 0;
		return;
	}

	if (!r->run_windows || rate != r->run_fps) {
		r->run_fps = rate;
		r->run_windows = 0;
		r->run_frames = 0;
		r->run_ns = 0;
	}

	r->run_windows++;
	r->run_frames += r->window_frames;
	r->run_ns += duration;
	if (r->run_windows < CAP_RUN_WINDOWS)
		return;

	run_fps = cap_calc_fps(r->run_frames, r->run_ns);
	r->run_windows = 0;
	if (abs(run_fps - rate * 100) * 10 > rate * CAP_RUN_TOL_PERMILLE)
		return;

	r->cap = rate;
	r->slow_windows = 0;
	r->trial = 0;
	r->trial_ns = CAP_MIN_TRIAL_NS;
	r->trial_ts = r->last_ts + r->trial_ns;
}

static void cap_check(struct cap_render *r, int fps)
{
	int tolerance = r->cap * CAP_WINDOW_TOL_PCT;

	if (fps > r->cap * 100 + tolerance) {
		cap_drop(r);
		return;
	}

	if (fps < r->cap * 100 - tolerance) {
		if (++r->slow_windows >= CAP_MAX_SLOW) {
			cap_drop(r);
			return;
		}
	} else
		r->slow_windows = 0;

	if (r->trial) {
		r->trial = 0;
		r->trial_ns = min(r->trial_ns * 2, CAP_MAX_TRIAL_NS);
		r->trial_ts = r->last_ts + r->trial_ns;
	} else if (r->last_ts >= r->trial_ts)
		r->trial = 1;
}

static struct cap_render *cap_get_render(int pid, unsigned long long bufid)
{
	struct cap_render *oldest = &cap_renders[0];
	int i;

	for (i = 0; i < CAP_MAX_RENDER; i++) {
		struct cap_render *r = &cap_renders[i];

		if (r->pid == pid && r->bufid == bufid)
			return r;
		if (r->last_ts < oldest->last_ts)
			oldest = r;
	}

	memset(oldest, 0, sizeof(*oldest));
	oldest->pid = pid;
	oldest->bufid = bufid;

	return oldest;
}

/*
 * Account the frame which was queued at @ts and return the frame rate to aim
 * for, which is @ceiling unless the application limits itself to less.
 *
 * @throttled tells that the target is lowered on purpose. The frame rate
 * says nothing about the application then, so nothing is learned from it.
 */
int fstb_cap_get_target_fps(int pid, unsigned long long bufid, int ceiling,
	unsigned long long ts, int throttled)
{
	struct cap_render *r;
	unsigned long long duration;
	int fps;

	if (!fstb_cap_get_enable())
		return ceiling;

	r = cap_get_render(pid, bufid);

	if (r->ceiling != ceiling) {
		cap_drop(r);
		r->ceiling = ceiling;
		r->window_ts = 0;
	}

	if (!r->window_ts || throttled || ts <= r->last_ts ||
		ts - r->last_ts > CAP_MAX_FRAME_NS) {
		r->run_windows = 0;
		r->window_frames = 0;
		r->window_ts = ts;
		r->last_ts = ts;
		goto out;
	}

	r->last_ts = ts;
	r->window_frames++;
	duration = ts - r->window_ts;
	if (duration < CAP_WINDOW_NS)
		goto out;

	fps = cap_calc_fps(r->window_frames, duration);
	if (r->cap)
		cap_check(r, fps);
	else
		cap_learn(r, fps, duration);

	r->window_frames = 0;
	r->window_ts = ts;

out:
	return r->cap && !r->trial ? r->cap : ceiling;
}
