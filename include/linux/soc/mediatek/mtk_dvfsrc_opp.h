/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOC_MTK_DVFSRC_OPP_H
#define __SOC_MTK_DVFSRC_OPP_H

#include <linux/types.h>

struct device_node;

/* For consumers with a direct dependency on mtk-dvfsrc.ko. */
u32 dvfsrc_get_required_opp_peak_bw(struct device_node *np, int index);

#endif
