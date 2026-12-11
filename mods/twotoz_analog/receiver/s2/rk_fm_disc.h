/*
 * The reference FM discriminator, shared by demod plugins (s2/demods/fm_atan, fm_mrc, ...).
 * Phase step between consecutive samples from cross/dot products, angle from a 257-entry
 * atan table plus octant folding, 127 codes per pi radians. Max 1 code off atan2.
 * Inputs: int16-range I/Q. rk_fm_disc_reset: the next sample only primes and outputs 0.
 */
#ifndef RK_FM_DISC_H
#define RK_FM_DISC_H

#include <stdint.h>
#include "rk_iq_math.h"

struct rk_fm_disc {
    uint32_t previous;
    int valid;
};

/* atan(i / 256) scaled to 127 codes per pi radians. */
static const uint8_t rk_fm_disc_atan[257] = {
    0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 2, 2,
    3, 3, 3, 3, 3, 3, 3, 4, 4, 4, 4, 4, 4, 5, 5, 5,
    5, 5, 5, 5, 6, 6, 6, 6, 6, 6, 7, 7, 7, 7, 7, 7,
    7, 8, 8, 8, 8, 8, 8, 9, 9, 9, 9, 9, 9, 9, 10, 10,
    10, 10, 10, 10, 10, 11, 11, 11, 11, 11, 11, 12, 12, 12, 12, 12,
    12, 12, 13, 13, 13, 13, 13, 13, 13, 14, 14, 14, 14, 14, 14, 14,
    15, 15, 15, 15, 15, 15, 15, 15, 16, 16, 16, 16, 16, 16, 16, 17,
    17, 17, 17, 17, 17, 17, 17, 18, 18, 18, 18, 18, 18, 18, 18, 19,
    19, 19, 19, 19, 19, 19, 19, 20, 20, 20, 20, 20, 20, 20, 20, 21,
    21, 21, 21, 21, 21, 21, 21, 22, 22, 22, 22, 22, 22, 22, 22, 22,
    23, 23, 23, 23, 23, 23, 23, 23, 23, 24, 24, 24, 24, 24, 24, 24,
    24, 24, 25, 25, 25, 25, 25, 25, 25, 25, 25, 26, 26, 26, 26, 26,
    26, 26, 26, 26, 26, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27, 27,
    28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 29, 29, 29, 29, 29, 29,
    29, 29, 29, 29, 29, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30,
    30, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 31, 32, 32, 32,
    32,
};

static inline void rk_fm_disc_reset(struct rk_fm_disc *s)
{
    s->valid = 0;
}

static inline uint8_t rk_fm_disc_step(struct rk_fm_disc *s, int32_t i, int32_t q)
{
    /* Halve the int16 inputs so both products and their sum fit int32_t. */
    uint32_t iq = rk_iq_pack(i >> 1, q >> 1);
    uint32_t previous = s->previous;
    int valid = s->valid;
    s->previous = iq;
    s->valid = 1;
    if (!valid) return 0;
    int32_t cross = rk_iq_cross(previous, iq);
    int32_t dot = (int32_t)rk_iq_dot(previous, iq);
    if (!cross && !dot) return 0;

    uint32_t x = (uint32_t)(dot < 0 ? -dot : dot);
    uint32_t y = (uint32_t)(cross < 0 ? -cross : cross);
    uint32_t large = x > y ? x : y;
    uint32_t small = x > y ? y : x;
    /* Preserve up to 23 bits in the denominator to keep the scaled ratio
     * and rounding term within uint32_t. ARMv7E-M has a hardware divide. */
    uint32_t leading = (uint32_t)__builtin_clz(large);
    uint32_t shift = leading < 9u ? 9u - leading : 0u;
    large >>= shift;
    small >>= shift;
    uint32_t ratio = ((small << 8) + (large >> 1)) / large;
    int32_t phase = rk_fm_disc_atan[ratio];
    if (y > x) phase = 64 - phase;
    if (dot < 0) phase = 127 - phase;
    return (uint8_t)(cross < 0 ? -phase : phase);
}

#endif
