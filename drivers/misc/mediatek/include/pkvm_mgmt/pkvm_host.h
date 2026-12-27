/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Host side access to the pKVM EL2 module calls.
 */

#ifndef _MTK_PKVM_HOST_H
#define _MTK_PKVM_HOST_H

#include <linux/errno.h>

/*
 * The EL2 module API is only provided by Android common kernels. Without it
 * no EL2 module can be loaded, so there is nothing to call.
 */
#if __has_include(<asm/kvm_pkvm_module.h>)
#include <asm/kvm_pkvm_module.h>
#define mtk_pkvm_el2_call(id, ...)	pkvm_el2_mod_call(id, ##__VA_ARGS__)
#else
#define mtk_pkvm_el2_call(id, ...)	({ (void)(id); -EOPNOTSUPP; })
#endif

#endif /* _MTK_PKVM_HOST_H */
