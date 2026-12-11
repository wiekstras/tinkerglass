/*
 * fm_atan: the reference FM discriminator (stream format 5, FM_S8), one antenna.
 * The discriminator itself is s2/rk_fm_disc.h (shared with the other plugins).
 */
#include "rk_demod.h"
#include "rk_fm_disc.h"

#define RK_DEMOD_NAME "fm_atan"

struct rk_demod_state {
    struct rk_fm_disc d;
};

static inline void rk_demod_reset(struct rk_demod_state *s)
{
    rk_fm_disc_reset(&s->d);
}

static inline uint8_t rk_demod_step(struct rk_demod_state *s, int32_t i, int32_t q)
{
    return rk_fm_disc_step(&s->d, i, q);
}
