/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Analog USB-C audio switch controlled by GPIO.
 */

#ifndef __SPLITSWITCH_GPIO_H__
#define __SPLITSWITCH_GPIO_H__

#include <linux/types.h>

enum tran_splitswitch_cmd {
	ANA_TYPEC_PLUG_OUT,
	ANA_TYPEC_PLUG_IN,
	ANA_TYPEC_ACCDET_CHECK_0,
	ANA_TYPEC_ACCDET_CHECK_1,
	ANA_TYPEC_NO_MIC,
};

bool tran_splitswitch_support(void);
void tran_splitswitch_set_gpio(int cmd);

#endif /* __SPLITSWITCH_GPIO_H__ */
