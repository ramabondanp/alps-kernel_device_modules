/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _MTK_BINDER_INHERIT_H
#define _MTK_BINDER_INHERIT_H

#include <trace/hooks/rust_binder.h>

/* Per synchronous transaction. Never store borrowed task pointers here. */
#define MTK_BINDER_TURBO	BIT(0)
#define MTK_BINDER_VIP		BIT(1)
#define MTK_BINDER_UCLAMP	BIT(2)
#define MTK_BINDER_UX		BIT(3)

#endif
