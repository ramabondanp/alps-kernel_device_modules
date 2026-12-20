/* SPDX-License-Identifier: GPL-2.0-only */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM mtk_drm

#if !defined(_MTK_FRAME_TRACE_H) || defined(TRACE_HEADER_MULTI_READ)
#define _MTK_FRAME_TRACE_H

#include <linux/tracepoint.h>

/* A commit may span multiple CRTCs. Callback stages have a single bit set. */
TRACE_EVENT(mtk_drm_fence,
	TP_PROTO(const char *stage, unsigned int crtc_mask, unsigned int fence, int result),
	TP_ARGS(stage, crtc_mask, fence, result),
	TP_STRUCT__entry(
		__string(stage, stage)
		__field(unsigned int, crtc_mask)
		__field(unsigned int, fence)
		__field(int, result)
	),
	TP_fast_assign(
		__assign_str(stage);
		__entry->crtc_mask = crtc_mask;
		__entry->fence = fence;
		__entry->result = result;
	),
	TP_printk("stage=%s mask=%#x fence=%u result=%d",
		  __get_str(stage), __entry->crtc_mask, __entry->fence, __entry->result)
);

#endif

#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH .
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE mtk_frame_trace
#include <trace/define_trace.h>
