/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Transsion under-display ALS Color Write-Back (CWB) interface for
 * mediatek_drm_v1 -> sensorhub.
 */

#ifndef _TRAN_CWB_H_
#define _TRAN_CWB_H_

#include <linux/types.h>

#define TRAN_CWB_BUF_SIZE	49152
#define TRAN_CWB_MAX_SLOTS	4

struct tran_cwb_rgb_info {
	uint32_t r;
	uint32_t g;
	uint32_t b;
	uint32_t sensor_type;
};

int transsion_cwb_init(void);
int transsion_cwb_registor(int lcm_id, uint32_t offset_x, uint32_t offset_y,
			   uint32_t clip_w, uint32_t clip_h);
int transsion_cwb_enable(int en, int lcm_id);
int transsion_get_cwb_rgb_info(int lcm_id, struct tran_cwb_rgb_info *out);

#endif
