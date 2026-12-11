#ifndef RK_DEMOD_MODE_H
#define RK_DEMOD_MODE_H

#include <stdint.h>

#define RK_FM_CLASSIC_FLAG (1u << 12)
#define RK_FM_AUTO_LAYOUT_FLAG (1u << 13)
#define RK_FM_CLASSIC_4ANT_FLAG (1u << 14)
#define RK_FM_QUIET_RING_FLAG (1u << 15)
#define RK_FM_ASYNC_USB_FLAG (1u << 16)
#define RK_FM_DMA_HALVES_FLAG (1u << 17)
#define RK_FM_PERSISTENT_FLAG (1u << 19)
/* Phase D: Quadversity on native IQ8X4 records (4 chains x signed 8-bit I/Q, 8 B per instant).
 * Only honoured with RK_FM_CAP_IQ8X4; the hook rejects it with RK_FM_STATUS_LAYOUT otherwise. */
#define RK_FM_IQ8X4_FLAG (1u << 20)
#define RK_FM_PERSISTENT_RESET_SEQ 0x7fffffffu
#define RK_FM_CMD_PARK_STREAM 25u
/* 27 was RK_FM_CMD_IQ8X4_CFG (a dump format word for IQ8X4). Retired: IQ8X4 uses the stock
 * word 0x00103100 with mask 0x0f plus path-mode alignment (rk_s2_hook.c rk_cal_align). A hook
 * answers 27 with ST_UNKNOWN; do not reuse the number. */
#define RK_FM_CAP_DUAL 1u
#define RK_FM_CAP_QUAD 2u
#define RK_FM_CAP_SELECT 4u
#define RK_FM_CAP_QUAD_BLOCK 8u
#define RK_FM_CAP_FAST_CLASSIC 16u
#define RK_FM_CAP_QUAD_LAYOUT 32u
#define RK_FM_CAP_CLASSIC_4ANT 64u
#define RK_FM_CAP_CACHE 128u
#define RK_FM_CAP_PERSISTENT 256u
#define RK_FM_CAP_IQ8X4 512u   /* IQ8X4 kernel built in, G3 layout (stock word + path-mode alignment) */
#define RK_FM_STATUS_LAYOUT 0xe0000012u

/* A receiver with no four-meter capability stays on its single configured chain. */
static inline uint32_t rk_fm_classic_flags(int automatic, uint32_t capabilities)
{
    return RK_FM_CLASSIC_FLAG |
           (automatic && (capabilities & RK_FM_CAP_CLASSIC_4ANT) ? RK_FM_CLASSIC_4ANT_FLAG : 0u);
}

#endif
