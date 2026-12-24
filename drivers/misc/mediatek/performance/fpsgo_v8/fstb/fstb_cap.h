/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Built-in detection of application frame rate caps for FPSGO FSTB
 */

#ifndef _FSTB_CAP_H_
#define _FSTB_CAP_H_

int fstb_cap_get_enable(void);
void fstb_cap_set_enable(int enable);

/* The callers below serialize themselves with fstb_ko_lock. */
int fstb_cap_get_target_fps(int pid, unsigned long long bufid, int ceiling,
	unsigned long long ts, int throttled);
void fstb_cap_reset(void);

#endif
