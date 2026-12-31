/* SPDX-License-Identifier: GPL-2.0-only */
/* Direct panel HBM control for the built-in display. */

#ifndef _MTK_PANEL_HBM_H_
#define _MTK_PANEL_HBM_H_

#include <linux/types.h>

struct drm_crtc;
struct mtk_ddp_comp;

void mtk_dsi_set_panel_hbm(struct drm_crtc *crtc, bool en);
bool mtk_dsi_panel_hbm_held(struct mtk_ddp_comp *comp);
void mtkfb_set_panel_hbm(bool en);

#endif /* _MTK_PANEL_HBM_H_ */
