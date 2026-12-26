/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MTU3_PD_H
#define MTU3_PD_H

#include <linux/types.h>

/* The provider must unpublish the flag before releasing its storage. */
void mtu3_port0_pd_contract(const bool *contract, bool attach);

#endif
