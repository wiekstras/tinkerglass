/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef RK_IQ_MATH_H
#define RK_IQ_MATH_H

#include <stdint.h>

#if defined(__ARM_FEATURE_DSP) && !defined(RK_IQ_PORTABLE)
#define RK_IQ_NATIVE_DSP 1
#endif

/* I is the low halfword, Q the high halfword. */
static inline uint32_t rk_iq_pack(int32_t i, int32_t q)
{
    return (uint32_t)(uint16_t)i | ((uint32_t)(uint16_t)q << 16);
}

static inline int32_t rk_iq_i(uint32_t iq) { return (int16_t)iq; }
static inline int32_t rk_iq_q(uint32_t iq) { return (int32_t)iq >> 16; }

static inline uint32_t rk_iq_dot(uint32_t a, uint32_t b)
{
#ifdef RK_IQ_NATIVE_DSP
    uint32_t result;
    __asm__("smuad %0, %1, %2" : "=r"(result) : "r"(a), "r"(b));
    return result;
#else
    return (uint32_t)(rk_iq_i(a) * rk_iq_i(b)) + (uint32_t)(rk_iq_q(a) * rk_iq_q(b));
#endif
}

static inline int32_t rk_iq_cross(uint32_t a, uint32_t b)
{
#ifdef RK_IQ_NATIVE_DSP
    int32_t result;
    __asm__("smusdx %0, %1, %2" : "=r"(result) : "r"(a), "r"(b));
    return result;
#else
    return rk_iq_i(a) * rk_iq_q(b) - rk_iq_q(a) * rk_iq_i(b);
#endif
}

/* For signed Q13 weights the sum and difference each fit in int32_t. */
static inline int32_t rk_iq_real(uint32_t iq, uint32_t w)
{
#ifdef RK_IQ_NATIVE_DSP
    int32_t result;
    __asm__("smusd %0, %1, %2" : "=r"(result) : "r"(iq), "r"(w));
    return result;
#else
    return rk_iq_i(iq) * rk_iq_i(w) - rk_iq_q(iq) * rk_iq_q(w);
#endif
}

static inline int32_t rk_iq_imag(uint32_t iq, uint32_t w)
{
#ifdef RK_IQ_NATIVE_DSP
    int32_t result;
    __asm__("smuadx %0, %1, %2" : "=r"(result) : "r"(iq), "r"(w));
    return result;
#else
    return rk_iq_i(iq) * rk_iq_q(w) + rk_iq_q(iq) * rk_iq_i(w);
#endif
}

static inline void rk_iq_corr(int64_t *real, int64_t *imag, uint32_t a, uint32_t b)
{
#ifdef RK_IQ_NATIVE_DSP
    /* Long accumulators keep even the all-INT16_MIN input exact. */
    uint64_t r = (uint64_t)*real, i = (uint64_t)*imag;
    uint32_t rl = (uint32_t)r, rh = (uint32_t)(r >> 32);
    uint32_t il = (uint32_t)i, ih = (uint32_t)(i >> 32);
    __asm__("smlald %0, %1, %2, %3" : "+&r"(rl), "+&r"(rh) : "r"(a), "r"(b));
    __asm__("smlsldx %0, %1, %2, %3" : "+&r"(il), "+&r"(ih) : "r"(b), "r"(a));
    *real = (int64_t)(((uint64_t)rh << 32) | rl);
    *imag = (int64_t)(((uint64_t)ih << 32) | il);
#else
    *real += (int64_t)rk_iq_i(a) * rk_iq_i(b) + (int64_t)rk_iq_q(a) * rk_iq_q(b);
    *imag += (int64_t)rk_iq_q(a) * rk_iq_i(b) - (int64_t)rk_iq_i(a) * rk_iq_q(b);
#endif
}

#endif
