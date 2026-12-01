/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Transsion X6871 sensorhub extensions (brightness sync, NV restore, CWB).
 */

#ifndef _TRAN_SENSOR_H_
#define _TRAN_SENSOR_H_

#include <linux/types.h>
#include "hf_manager.h"

#define TRAN_NV_MAX_SLOTS 3

struct tran_sensor_roi {
	uint32_t x;
	uint32_t y;
	uint32_t w;
	uint32_t h;
};

#if IS_ENABLED(CONFIG_TRAN_SENSORHUB_SUPPORT)
int tran_sensor_init(void);
void tran_sensor_exit(void);
void tran_sensor_handle_als_enable(bool en);
int tran_sensor_transfer_hwc_cwb_data(struct hf_device *hfdev,
				      int sensor_type, uint8_t *data,
				      uint8_t len);
void tran_sensor_note_nv_store(uint8_t sensor_type, uint8_t length);
void tran_sensor_note_nv_restore(uint8_t sensor_type, uint8_t length,
				 int ret);
bool tran_sensor_ml_nv_enabled(void);
uint32_t tran_sensor_get_nv_restore_times(void);
bool tran_sensor_cwb_supported(void);
int tran_sensor_get_als_roi(struct tran_sensor_roi *roi);
#else
static inline int tran_sensor_init(void)
{
	return 0;
}

static inline void tran_sensor_exit(void)
{
}

static inline void tran_sensor_handle_als_enable(bool en)
{
}

static inline int tran_sensor_transfer_hwc_cwb_data(struct hf_device *hfdev,
						    int sensor_type,
						    uint8_t *data, uint8_t len)
{
	return -EOPNOTSUPP;
}

static inline void tran_sensor_note_nv_store(uint8_t sensor_type,
					     uint8_t length)
{
}

static inline void tran_sensor_note_nv_restore(uint8_t sensor_type,
					       uint8_t length, int ret)
{
}

static inline bool tran_sensor_ml_nv_enabled(void)
{
	return false;
}

static inline uint32_t tran_sensor_get_nv_restore_times(void)
{
	return 1;
}

static inline bool tran_sensor_cwb_supported(void)
{
	return false;
}

static inline int tran_sensor_get_als_roi(struct tran_sensor_roi *roi)
{
	return -ENODEV;
}
#endif

#endif
