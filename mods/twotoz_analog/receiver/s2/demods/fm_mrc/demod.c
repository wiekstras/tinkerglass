/*
 * fm_mrc: DC removal, maximal-ratio combining of 1, 2 or 4 antennas, a pre-detection low-pass,
 * then the shared FM discriminator (rk_fm_disc.h).
 *
 *   A0..A3 --[DC]--[combine]--[7-tap low-pass]--[discriminator]--> FM_S8 byte
 *
 * The antennas follow the carrier on their own: there is nothing to switch by hand. With
 * `ANT auto` the daemon asks the hook for every antenna the plugin takes (4 when the hook has
 * the 4-antenna path, else A2 + A3); `ANT dual` forces A2 + A3; `ANT 0` / `ANT 1` one antenna.
 *
 * DC: a slow running mean per antenna is subtracted. DC pulls the phase of a weak carrier towards
 * a fixed point; at the range edge it matters most (harness: |DC| = 0.3 of the carrier doubles
 * the picture error at 8 dB). The time constant is long enough that a carrier sitting on 0 Hz
 * for a whole flat field is not eaten (the sync pulses turn its phase every line).
 *
 * Combining: all antennas share the die's LO and sample clock, so their signals differ only by a
 * slowly varying complex gain h_k while their noise is independent. Each chain may have its own
 * gain (AGC), so the noise is not assumed equal: it is measured per antenna from the envelope.
 * FM has a constant envelope, so with M2 = <|x|^2> and M4 = <|x|^4> (M2M4 estimator)
 *   signal s_k = sqrt(2 M2^2 - M4),  noise n_k = M2 - s_k      (pure noise: M4 = 2 M2^2, s = 0)
 * With c_rk = <x_r conj(x_k)> (= h_r conj(h_k) S) MRC rotated onto a reference antenna r is
 *   y = (s_r / n_r) x_r + sum_{k != r} (c_rk / n_k) x_k        (= h_r sum_k conj(h_k) x_k / n_k S)
 * The reference is the antenna with the best SNR s_k / n_k; it changes only when another one is
 * RK_MRC_HYST x better (each change is one phase step). A dead antenna gets ~0 weight however
 * loud its noise is (harness: an AGC-raised dead antenna cost 22 dB with an equal-noise model).
 * -D RK_COMB_SELECT: no combining, just the reference antenna (classic switching diversity);
 * the cheapest fallback if the AP core cannot keep up.
 *
 * Low-pass: FM threshold follows the noise bandwidth in front of the discriminator. A VTX needs
 * ~13 MHz, the stream is 15.36 MHz wide. Applied once, after combining.
 *
 * Every number marked ESTIMATE is a safe first value chosen on the PC harness (synthetic IQ),
 * to be refined with real captures (`iq probe`, `iq analyze`, `demod test --iq`).
 */
#include "rk_demod.h"
#include "rk_fm_disc.h"

#ifndef RK_DEMOD_NAME
#define RK_DEMOD_NAME "fm_mrc"
#endif
#ifndef RK_COMB_SELECT
#define RK_DEMOD_MODE_SELECT 1
#endif
/* I/Q fusion is inspired by the C5VRX Triversity project. */
#define RK_DEMOD_DUAL 1
#ifndef RK_CLASSIC_ONLY
#define RK_DEMOD_QUAD 1
#endif
#define RK_DEMOD_AEABI 1        /* the state is zeroed with __aeabi_memclr8 */

/* ---- tunables (override at build time: s2 build / demod test -D NAME=value) ------------------- */
#ifndef RK_DC_SHIFT
#define RK_DC_SHIFT   14       /* ESTIMATE: DC mean time constant 2^14 samples (1.07 ms, ~17 lines).
                                * 12 eats a carrier parked on 0 Hz in a flat field; 16 is slower
                                * to follow a DC change. */
#endif
#ifndef RK_MRC_BLOCK
#define RK_MRC_BLOCK  256u     /* ESTIMATE: samples per weight update (16.7 us) */
#endif
#ifndef RK_MRC_FIRST
#define RK_MRC_FIRST  32u      /* first weights after 32 samples; until then the first antenna */
#endif
#ifndef RK_MRC_SMOOTH
#define RK_MRC_SMOOTH 2        /* ESTIMATE: weights follow block sums with 1/4: ~1000 samples (67 us);
                                * the antennas' relative phase must stay put over that time
                                * (5.8 GHz: ~580 Hz Doppler at 30 m/s -> ~1.7 ms) */
#endif
#ifndef RK_MRC_HYST
#define RK_MRC_HYST   2        /* ESTIMATE: the reference changes when another antenna scores 2x */
#endif
#ifndef RK_COV_DECIM
#define RK_COV_DECIM  2u       /* ESTIMATE: statistics from every 2nd sample (power of 2); halves
                                * their cost, the estimate is still over 128 samples per block */
#endif
/* ESTIMATE: 7-tap Hamming-windowed sinc, cutoff 6.5 MHz at 15.36 MSPS, Q8 (sum 256):
 * -0.1 dB at 2 MHz, -0.9 at 4, -2.0 at 5, -3.7 at 6, -5.8 at 7.68. Mild on purpose: a VTX with
 * more deviation than the harness's 4 MHz still passes. 6.0 MHz (-D RK_LP_T1=-12 -D RK_LP_T2=39
 * -D RK_LP_T3=198) was slightly better on the harness. -D RK_LP_OFF bypasses it. */
#ifndef RK_LP_T0
#define RK_LP_T0 2
#endif
#ifndef RK_LP_T1
#define RK_LP_T1 (-10)
#endif
#ifndef RK_LP_T2
#define RK_LP_T2 29
#endif
#ifndef RK_LP_T3
#define RK_LP_T3 214
#endif

#define RK_MRC_W   13          /* weights are Q13: |component| < 2^13 */
#define RK_NANT    4
#define RK_NPAIR   6           /* (0,1) (0,2) (0,3) (1,2) (1,3) (2,3) */

static const uint8_t rk_pair_j[RK_NPAIR] = { 0, 0, 0, 1, 1, 2 };
static const uint8_t rk_pair_k[RK_NPAIR] = { 1, 2, 3, 2, 3, 3 };

struct rk_dc {
    int32_t ai, aq;            /* running mean << RK_DC_SHIFT */
};

struct rk_demod_state {
    struct rk_fm_disc d;
    struct rk_dc dc[RK_NANT];
    uint32_t lp[6];           /* packed I/Q history, lp[0] newest */
    int64_t ap[RK_NANT], aq[RK_NANT], acr[RK_NPAIR], aci[RK_NPAIR];   /* this block's sums */
    int64_t p[RK_NANT], q4[RK_NANT], cr[RK_NPAIR], ci[RK_NPAIR];      /* smoothed */
    uint32_t weight[RK_NANT];  /* packed complex weights, Q13 */
    uint32_t n;
    int nant;                  /* antennas in the current stream (1, 2, 4) */
    int ref;                   /* reference antenna */
    int classic;
    int have;                  /* weights measured at least once */
};

static inline int32_t rk_sat16(int32_t v)
{
#ifdef RK_IQ_NATIVE_DSP
    return __builtin_arm_ssat(v, 16);
#else
    return v > 32767 ? 32767 : (v < -32768 ? -32768 : v);
#endif
}

/* ---- DC ------------------------------------------------------------------------------------ */
static inline void rk_dc_step(struct rk_dc *m, int32_t *i, int32_t *q)
{
    int32_t di = m->ai >> RK_DC_SHIFT, dq = m->aq >> RK_DC_SHIFT;
    m->ai += *i - di;          /* |ai| <= 2^15 << 14 = 2^29 */
    m->aq += *q - dq;
    *i = rk_sat16(*i - di);    /* keeps every later product inside int32 */
    *q = rk_sat16(*q - dq);
}

/* ---- low-pass ------------------------------------------------------------------------------ */
static inline void rk_lp_step(struct rk_demod_state *s, int32_t *i, int32_t *q)
{
#ifdef RK_LP_OFF
    (void)s; (void)i; (void)q;
#else
    const uint32_t a = s->lp[0], b = s->lp[1], c = s->lp[2];
    const uint32_t d = s->lp[3], e = s->lp[4], f = s->lp[5];
    s->lp[0] = rk_iq_pack(*i, *q);
    s->lp[1] = a; s->lp[2] = b; s->lp[3] = c; s->lp[4] = d; s->lp[5] = e;
    int32_t yi = RK_LP_T0 * (*i + rk_iq_i(f)) + RK_LP_T1 * (rk_iq_i(a) + rk_iq_i(e)) +
                 RK_LP_T2 * (rk_iq_i(b) + rk_iq_i(d)) + RK_LP_T3 * rk_iq_i(c);
    int32_t yq = RK_LP_T0 * (*q + rk_iq_q(f)) + RK_LP_T1 * (rk_iq_q(a) + rk_iq_q(e)) +
                 RK_LP_T2 * (rk_iq_q(b) + rk_iq_q(d)) + RK_LP_T3 * rk_iq_q(c);
    *i = rk_sat16(yi >> 8);
    *q = rk_sat16(yq >> 8);
#endif
}

/* ---- weights ------------------------------------------------------------------------------- */
static inline uint32_t rk_bits64(uint64_t v)
{
    uint32_t hi = (uint32_t)(v >> 32);
    return hi ? 64u - (uint32_t)__builtin_clz(hi) : (v ? 32u - (uint32_t)__builtin_clz((uint32_t)v) : 0u);
}

static inline uint64_t rk_isqrt(uint64_t v)
{
    if (!v) return 0u;
    uint64_t r = 0u, bit = (uint64_t)1 << ((rk_bits64(v) - 1u) & ~1u);
    while (bit) {
        if (v >= r + bit) { v -= r + bit; r = (r >> 1) + bit; }
        else r >>= 1;
        bit >>= 2;
    }
    return r;
}

static inline int64_t rk_abs64(int64_t v) { return v < 0 ? -v : v; }

static inline int rk_pair(int j, int k)    /* index of (min, max) */
{
    int a = j < k ? j : k, b = j < k ? k : j;
    return a == 0 ? b - 1 : (a == 1 ? b + 1 : 5);
}

static inline void rk_only(struct rk_demod_state *s, int r)
{
    for (int k = 0; k < RK_NANT; k++) s->weight[k] = 0;
    s->weight[r] = 1u << RK_MRC_W;
}

static inline void rk_weights(struct rk_demod_state *s)
{
    const int na = s->nant;
    if (na < 2) { rk_only(s, 0); return; }
    /* scale the powers to < 2^27: the squares and sums below then fit 64 bits */
    int64_t m = 0;
    for (int k = 0; k < na; k++) if (s->p[k] > m) m = s->p[k];
    if (m <= 0) { rk_only(s, s->ref); return; }
    uint32_t b = rk_bits64((uint64_t)m);
    uint32_t sh = b > 27u ? b - 27u : 0u;
    const int64_t nb = (int64_t)(RK_MRC_BLOCK / RK_COV_DECIM);   /* samples per block sum */
    int64_t P[RK_NANT], S[RK_NANT], N[RK_NANT];
    for (int k = 0; k < na; k++) {
        P[k] = s->p[k] >> sh;
        /* q4 = sum (|x|^2 / 32)^2, so 1024 q4 >> 2 sh is sum |x|^4 at P's scale */
        int64_t Q = (2u * sh >= 10u) ? (s->q4[k] >> (2u * sh - 10u)) : (s->q4[k] << (10u - 2u * sh));
        int64_t D = 2 * P[k] * P[k] - nb * Q;                  /* nb^2 (2 M2^2 - M4) */
        S[k] = D > 0 ? (int64_t)rk_isqrt((uint64_t)D) : 0;
        if (S[k] > P[k]) S[k] = P[k];
        N[k] = P[k] - S[k];
        if (N[k] < (P[k] >> 6) + 1) N[k] = (P[k] >> 6) + 1;   /* SNR estimates cap at 18 dB */
    }
    /* reference: best SNR, S_a / N_a > S_b / N_b  <=>  S_a N_b > S_b N_a (both < 2^54) */
    int best = 0;
    for (int k = 1; k < na; k++) if (S[k] * N[best] > S[best] * N[k]) best = k;
    if (s->ref >= na) s->ref = best;
    if (best != s->ref && S[best] * N[s->ref] > (int64_t)RK_MRC_HYST * S[s->ref] * N[best]) s->ref = best;
    const int r = s->ref;
    if (s->classic) {
        rk_only(s, r);
        return;
    }
    /* numerators: s_r for r, c_rk for the others (all < 2^27), then each times 2^30 / n_k */
    int64_t nr[RK_NANT], ni[RK_NANT];
    int64_t mn = 0, mx = 0;
    for (int k = 0; k < na; k++) {
        if (k == r) { nr[k] = S[r]; ni[k] = 0; }
        else {
            int q = rk_pair(r, k);
            nr[k] = s->cr[q] >> sh;
            ni[k] = (r < k) ? (s->ci[q] >> sh) : -(s->ci[q] >> sh);   /* c_rk, or conj */
        }
        if (rk_abs64(nr[k]) > mx) mx = rk_abs64(nr[k]);
        if (rk_abs64(ni[k]) > mx) mx = rk_abs64(ni[k]);
        if (N[k] > mn) mn = N[k];
    }
    if (!mx || S[r] == 0) { rk_only(s, r); return; }
    uint32_t xs = rk_bits64((uint64_t)mx);
    xs = xs > 16u ? xs - 16u : 0u;                          /* numerators to 16 bits */
    uint32_t ns = rk_bits64((uint64_t)mn);
    ns = ns > 15u ? ns - 15u : 0u;                          /* noise to 15 bits: 32-bit divide */
    int64_t ar[RK_NANT], ai[RK_NANT];
    int64_t mm = 0;
    for (int k = 0; k < na; k++) {
        uint32_t nk = (uint32_t)(N[k] >> ns);
        if (!nk) nk = 1u;
        int64_t inv = (int64_t)((1u << 30) / nk);
        ar[k] = (nr[k] >> xs) * inv;                         /* < 2^47 */
        ai[k] = (ni[k] >> xs) * inv;
        if (rk_abs64(ar[k]) > mm) mm = rk_abs64(ar[k]);
        if (rk_abs64(ai[k]) > mm) mm = rk_abs64(ai[k]);
    }
    if (!mm) { rk_only(s, r); return; }
    uint32_t wb = rk_bits64((uint64_t)mm);
    uint32_t ws = wb > RK_MRC_W ? wb - RK_MRC_W : 0u;
    uint32_t up = wb < RK_MRC_W ? RK_MRC_W - wb : 0u;
    for (int k = 0; k < RK_NANT; k++) {
        const int64_t scale = (int64_t)1 << up;
        s->weight[k] = k < na ? rk_iq_pack((int32_t)((ar[k] >> ws) * scale),
                                          (int32_t)((ai[k] >> ws) * scale)) : 0;
    }
}

/* Keep initialization and block-rate estimation out of the specialized sample loops. */
static __attribute__((noinline)) void rk_mrc_start_set(struct rk_demod_state *s, int na)
{
    s->nant = na;
    s->have = 0;
    s->n = 0u;
    s->ref = 0;
    for (int k = 0; k < RK_NANT; k++) s->ap[k] = s->aq[k] = 0;
    for (int p = 0; p < RK_NPAIR; p++) s->acr[p] = s->aci[p] = 0;
    rk_only(s, 0);
}

static __attribute__((noinline)) void rk_mrc_update(struct rk_demod_state *s, int na)
{
    const int64_t k1 = s->have ? 1 : (int64_t)(RK_MRC_BLOCK / RK_MRC_FIRST);
    for (int k = 0; k < na; k++) {
        int64_t a = s->ap[k] * k1, b = s->aq[k] * k1;
        s->p[k] = s->have ? s->p[k] + ((a - s->p[k]) >> RK_MRC_SMOOTH) : a;
        s->q4[k] = s->have ? s->q4[k] + ((b - s->q4[k]) >> RK_MRC_SMOOTH) : b;
        s->ap[k] = s->aq[k] = 0;
    }
    for (int p = 0; !s->classic && p < RK_NPAIR; p++) {
        int64_t a = s->acr[p] * k1, c = s->aci[p] * k1;
        s->cr[p] = s->have ? s->cr[p] + ((a - s->cr[p]) >> RK_MRC_SMOOTH) : a;
        s->ci[p] = s->have ? s->ci[p] + ((c - s->ci[p]) >> RK_MRC_SMOOTH) : c;
        s->acr[p] = s->aci[p] = 0;
    }
    s->have = 1;
    s->n = 0u;
    int previous_ref = s->ref;
    rk_weights(s);
    if (s->classic && s->ref != previous_ref)
        rk_fm_disc_reset(&s->d);
}

/* ---- one sample of na antennas ------------------------------------------------------------- */
static inline __attribute__((always_inline)) uint8_t rk_comb(struct rk_demod_state *s, int32_t *xi, int32_t *xq, int na)
{
#ifdef RK_COMB_SELECT
    s->classic = 1;
#endif
    if (na != s->nant)
        rk_mrc_start_set(s, na);
    uint32_t iq[RK_NANT];
    for (int k = 0; k < na; k++) {
        rk_dc_step(&s->dc[k], &xi[k], &xq[k]);
        iq[k] = rk_iq_pack(xi[k], xq[k]);
    }
    if ((s->n & (RK_COV_DECIM - 1u)) == 0u) {
        for (int k = 0; k < na; k++) {
            uint32_t e = rk_iq_dot(iq[k], iq[k]);
            uint32_t e5 = e >> 5;
            s->ap[k] += e;
            s->aq[k] += (int64_t)((uint64_t)e5 * e5);
        }
        if (!s->classic) {
            for (int p = 0; p < RK_NPAIR; p++) {
                int j = rk_pair_j[p], k = rk_pair_k[p];
                if (k >= na) break;
                rk_iq_corr(&s->acr[p], &s->aci[p], iq[j], iq[k]);
            }
        }
    }
    if (++s->n == (s->have ? RK_MRC_BLOCK : RK_MRC_FIRST))
        rk_mrc_update(s, na);

    int32_t yi = xi[s->ref], yq = xq[s->ref];
    if (!s->classic) {
        yi = 0;
        yq = 0;
        for (int k = 0; k < na; k++) {
            /* Keep truncation per branch, as in the scalar combiner. */
            yi += rk_iq_real(iq[k], s->weight[k]) >> 2;
            yq += rk_iq_imag(iq[k], s->weight[k]) >> 2;
        }
        yi = rk_sat16(yi >> 12);
        yq = rk_sat16(yq >> 12);
    }
    rk_lp_step(s, &yi, &yq);
    return rk_fm_disc_step(&s->d, yi, yq);
}

#ifdef RK_DEMOD_MODE_SELECT
static inline void rk_demod_set_classic(struct rk_demod_state *s, int classic)
{
    s->classic = classic;
}
#endif

/* ---- contract ------------------------------------------------------------------------------ */
static inline void rk_demod_reset(struct rk_demod_state *s)
{
    rk_fm_disc_reset(&s->d);
    if (!s->have) rk_only(s, 0);
    /* DC means, weights and the low-pass line are kept across a gap: same antennas, same carrier */
}

static inline uint8_t rk_demod_step(struct rk_demod_state *s, int32_t i, int32_t q)
{
    /* one antenna: nothing to combine or measure */
    rk_dc_step(&s->dc[0], &i, &q);
    rk_lp_step(s, &i, &q);
    return rk_fm_disc_step(&s->d, i, q);
}

static inline uint8_t rk_demod_step2(struct rk_demod_state *s,
                                     int32_t i2, int32_t q2, int32_t i3, int32_t q3)
{
    int32_t xi[2] = { i2, i3 }, xq[2] = { q2, q3 };
    return rk_comb(s, xi, xq, 2);
}

static inline uint8_t rk_demod_step4(struct rk_demod_state *s, const uint32_t *w)
{
    int32_t xi[4], xq[4];
    for (int k = 0; k < 4; k++) { xi[k] = (int16_t)w[k]; xq[k] = (int32_t)w[k] >> 16; }
    return rk_comb(s, xi, xq, 4);
}
