/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Transsion X6871 backlight brightness export for sensorhub.
 */

#ifndef _LEDS_MTK_TRAN_H_
#define _LEDS_MTK_TRAN_H_

extern int g_tran_brightness_level;
void update_tran_brightness(int id, int brightness);

#endif /* _LEDS_MTK_TRAN_H_ */
