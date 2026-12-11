/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef RK_FM_HANDOFF_H
#define RK_FM_HANDOFF_H

#include <stdint.h>

enum { RK_FM_IO_HELD = 1u, RK_FM_IO_CLEANUP = 2u };
#define RK_FM_LEASE_TICKS 1500u

static inline int rk_fm_take_io(uint32_t *owner)
{
    uint32_t free = 0u;
    return __atomic_compare_exchange_n(owner, &free, RK_FM_IO_HELD, 0,
                                       __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
}

/* Once DMA is stopped, either participant can be the last owner. Exactly one
 * must restore cache state before making the FM session available again. */
static inline int rk_fm_offer_cleanup(uint32_t *owner)
{
    return !(__atomic_fetch_or(owner, RK_FM_IO_CLEANUP, __ATOMIC_ACQ_REL) & RK_FM_IO_HELD);
}

static inline int rk_fm_drop_io(uint32_t *owner)
{
    return (__atomic_fetch_and(owner, ~RK_FM_IO_HELD, __ATOMIC_ACQ_REL) & RK_FM_IO_CLEANUP) != 0u;
}

static inline int rk_fm_lease_expired(uint32_t now, uint32_t renewed)
{
    return now - renewed >= RK_FM_LEASE_TICKS;
}

#endif
