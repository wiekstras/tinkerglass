/*
 * rk_cvbs_demod.c - Recked Analog copy of OpenDJI sdr/fm_cvbs_demod.c (MIT, Copyright (c) 2026 LAP87)
 * with fixes marked RECKED FIX (unlocked flywheel re-phase) and RECKED STREAM (continuous stream
 * mode, rk_cvbs_stream.h). Header: fm_cvbs_demod.h (unchanged).
 *
 * Original header follows:
 * fm_cvbs_demod.c — Real-time Analog FPV (NTSC / PAL) FM-CVBS demodulator
 *
 * Self-contained C99 implementation (no libm dependency in the hot path — uses
 * fast rational atan2 and small lookup tables so it compiles both on host and
 * into freestanding -nostdlib aarch64 E3T binaries like s2_sdr_daemon).
 */

#include "fm_cvbs_demod.h"
#include "rk_cvbs_stream.h"
#include "../s2/rk_canvas.h"
/* RK_NEON: the hand-written NEON paths. Build with -DRK_NO_NEON (and -fno-vectorize
 * -fno-slp-vectorize) for the plain-C reference the #23 regression compares against. */
#if defined(__aarch64__) && !defined(RK_NO_NEON)
#define RK_NEON 1
#include <arm_neon.h>
#else
#define RK_NEON 0
#endif

/* RECKED STREAM: the continuous FM_S8 stream (rk_cvbs_feed). */
static struct {
    int on;          /* the demod runs on the stream */
    int synced;      /* a V-sync was accepted since the last unknown gap: rows may be drawn */
    int vs_miss;     /* field ends passed without an accepted V-sync */
    float click_rad; /* a phase step this large is an FM click, not video (4 MHz dev: <=1.7) */
    int declick;     /* clicks replaced by the previous discriminator value */
    /* field-granular load shed: when the decode cannot keep up with real time the daemon sets
     * behind=1; at a field boundary we then skip the whole next field's decode (sync still runs,
     * so the field clock stays aligned) and the daemon holds the last full field. Whole fields
     * only, never part of one, so the picture drops to a lower rate instead of tearing. A floor
     * of one rendered field per RK_SHED_MAX+1 keeps motion even under a lasting overload. */
    int behind;              /* daemon: decode is not keeping up with real time */
    int render;              /* decode this field (0 = sync-only, hold the last field) */
    int last_rendered;       /* the field that just finished was decoded (daemon commits it) */
    unsigned skip_run;       /* consecutive fields skipped */
    unsigned fields_skipped; /* total fields skipped (stat) */
    unsigned rendered_lines; /* active scanlines decoded in the current field */
    uint64_t vp_samp;        /* monotonic sample counter for 0.5H broad-pulse train validation */
    uint64_t last_vp_start;  /* sample index where previous >=13.5us broad pulse started */
    int      vp_armed;       /* 1 once at least one broad pulse has been seen */
    int      vp_in_broad;    /* 1 while inside the current >=13.5us broad pulse */
    uint64_t last_edge_samp; /* monotonic sample index of latest real H-sync falling edge */
    int      last_edge_valid;
    /* #21 auto standard from the field length: the time between V-sync trains, which does not
     * depend on the line count (in stream mode an NTSC line clock wraps at 263 and never reaches
     * a PAL field end). */
    uint64_t std_vs_samp;    /* sample index of the last V-sync train start (0 = none yet) */
    int      std_cand;       /* standard the last field lengths point to */
    int      std_votes;      /* consecutive field lengths that agree with std_cand */
    /* stream sample index (vp_samp units) of the current line's first sample: the pixel stage
     * reads the line's bytes back from the fed blocks (rk_feed_bytes) */
    uint64_t line_start;
    uint64_t hist_w;          /* the stream sample index of the next fed sample */
    uint64_t hist_valid;      /* real samples from here (after a gap) */
} g_st = { .click_rad = 2.4f, .declick = 1, .render = 1, .last_rendered = 1 };
/* Colour (cvbs_acc=1, the default): ACC, a colour killer on the burst's phase, NTSC setup. After
 * upstream tinkerglass mods/analog/view/fm_cvbs_demod.c (7c6f29f, AGPL-3.0-or-later, Zuim and
 * contributors; it credits FelipeCris, LAP87/OpenDJI PR #6, for the ACC): the FM link leaves the
 * burst anywhere from ~0.4x to over nominal, so the chroma is scaled by nominal / the burst's
 * running mean, and a line is in colour when its burst agrees in phase with the line before (PAL:
 * two before) for a few lines, which noise does not, instead of only when it is near nominal.
 * Phases are compared in the frame of a free-running subcarrier at the line's stream sample
 * index: a real camera's subcarrier runs continuously. cvbs_acc=0 is the old killer (amp2 0.014..
 * 0.16), no ACC, no setup, bit for bit. */
#define RK_ACC_NOM2_NTSC 0.0160f     /* burst amp2 of a nominal (20 IRE) NTSC burst after the LPF */
#define RK_ACC_NOM2_PAL  0.0130f     /* ... and a nominal PAL one */
#define RK_ACC_MIN_REL   0.2f        /* floor, of nominal amplitude */
#define RK_ACC_MAX_GAIN  4.0f
#ifndef RK_ACC_CAL
#define RK_ACC_CAL       1.56f       /* the chroma came out at 0.64 of its level: 75 % NTSC bars at a
                                        nominal burst now give their Cb/Cr (test_colour_*) */
#endif
#define RK_ACC_COHERENT  0.8f
#define RK_ACC_VOTES     3
#define RK_ACC_VOTE_MAX  8
#define RK_ACC_SETUP     0.075f      /* NTSC black above blanking, of the span */
static int g_acc_on = 1;
static struct {
    float ema;                       /* burst amplitude, 1/8 a coloured line */
    int vote;
    float pc[2], ps[2];              /* the last two lines' bursts, LO frame */
    uint64_t pstart[2];
    int pvalid[2];
} g_acc;

void rk_cvbs_set_acc(int on)
{
    g_acc_on = on ? 1 : 0;
    __builtin_memset(&g_acc, 0, sizeof(g_acc));
}

int rk_cvbs_acc(void)
{
    return g_acc_on;
}

static inline float fast_sinf(float x);
static inline float fast_cosf(float x);

/* The burst (line frame: amplitude a e^{j(w start + phi)} = acc_c - j acc_s) of the line starting at
 * stream sample `start`: colour or not; *gain is the ACC factor. */
static int rk_acc_burst(float acc_c, float acc_s, float amp2, uint64_t start, int is_pal, float fs,
                        float fsc, int line_len, float *gain)
{
    /* e^{-j w start}, w start taken modulo one subcarrier cycle in double (start < 2^40) */
    const double cyc = (double)start * ((double)fsc / (double)fs);
    const float ph = (float)(cyc - (double)(uint64_t)cyc) * 6.28318530717958647692f;
    const float cr = fast_cosf(ph), sr = fast_sinf(ph);
    const float ar = acc_c * cr - acc_s * sr;        /* (acc_c - j acc_s) e^{-j ph} */
    const float ai = -acc_s * cr - acc_c * sr;
    /* the line before (PAL: two before), if it is really that line */
    const int back = is_pal ? 1 : 0;
    float coh = 0.0f;
    int have = 0;
    if (g_acc.pvalid[back]) {
        const uint64_t want = (uint64_t)(back + 1) * (uint64_t)line_len;
        const uint64_t d = start - g_acc.pstart[back];
        if (start > g_acc.pstart[back] && d + (uint64_t)line_len / 16u > want &&
            d < want + (uint64_t)line_len / 16u) {
            const float pr = g_acc.pc[back], pi = g_acc.ps[back];
            /* a continuous subcarrier has one phase in this frame (the 180 deg NTSC turn is against
             * H-sync, not against it); PAL's +-45 deg swing repeats two lines apart */
            const float sr2 = ar + pr, si2 = ai + pi;
            coh = (sr2 * sr2 + si2 * si2) / (2.0f * (amp2 + pr * pr + pi * pi) + 1e-20f);
            have = 1;
        }
    }
    g_acc.pc[1] = g_acc.pc[0]; g_acc.ps[1] = g_acc.ps[0];
    g_acc.pstart[1] = g_acc.pstart[0]; g_acc.pvalid[1] = g_acc.pvalid[0];
    g_acc.pc[0] = ar; g_acc.ps[0] = ai; g_acc.pstart[0] = start; g_acc.pvalid[0] = 1;

    const float nom2 = is_pal ? RK_ACC_NOM2_PAL : RK_ACC_NOM2_NTSC;
    const int plausible = amp2 > RK_ACC_MIN_REL * RK_ACC_MIN_REL * nom2 && amp2 < 6.0f * nom2;
    if (have) {
        const int v = g_acc.vote;
        g_acc.vote = (plausible && coh >= RK_ACC_COHERENT) ? (v < RK_ACC_VOTE_MAX ? v + 1 : v)
                                                           : (v > 2 ? v - 2 : 0);
    }
    if (!plausible || g_acc.vote < RK_ACC_VOTES) return 0;
    float amp = amp2;
    for (int it = 0; it < 5; it++) amp = 0.5f * (amp + amp2 / (amp + 1e-9f));
    if (amp2 < 1e-12f) return 0;
    if (g_acc.ema <= 0.0f) g_acc.ema = amp;
    else g_acc.ema += 0.125f * (amp - g_acc.ema);
    float nom = nom2;
    for (int it = 0; it < 5; it++) nom = 0.5f * (nom + nom2 / nom);
    float g = nom / (g_acc.ema + 1e-9f);
    *gain = g > RK_ACC_MAX_GAIN ? RK_ACC_MAX_GAIN : g;
    return 1;
}
#define RK_SHED_MAX 2u       /* skip at most this many fields in a row (floor ~1/3 of fields) */

/* decide render/skip for the NEXT field at a real field boundary (not for gap-ended fields) */
static inline void rk_field_shed(void)
{
    g_st.last_rendered = g_st.render;
    g_st.rendered_lines = 0;
    if (!g_st.behind || g_st.skip_run >= RK_SHED_MAX) {
        g_st.render = 1;
        g_st.skip_run = 0;
    } else {
        g_st.render = 0;
        g_st.skip_run++;
        g_st.fields_skipped++;
    }
}

/* RECKED PROF: time per stream stage (rk_cvbs_prof_take), in counter ticks */
static uint64_t g_prof[RK_CVBS_PROF_COUNT];

static void rk_prof_add(enum rk_cvbs_prof_stage stage, uint64_t ticks)
{
    /* Each stage has one writer. Status readers only sample the totals. */
    uint64_t total = __atomic_load_n(&g_prof[stage], __ATOMIC_RELAXED);
    __atomic_store_n(&g_prof[stage], total + ticks, __ATOMIC_RELAXED);
}

static inline uint64_t rk_tick(void)
{
#if defined(__aarch64__)
    uint64_t v;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
#elif defined(__x86_64__)
    return __builtin_ia32_rdtsc();
#else
    return 0;
#endif
}

void rk_cvbs_prof_take(uint64_t out[RK_CVBS_PROF_COUNT], uint64_t *hz)
{
    static uint64_t last[RK_CVBS_PROF_COUNT];
    for (int i = 0; i < RK_CVBS_PROF_COUNT; i++) {
        uint64_t total = __atomic_load_n(&g_prof[i], __ATOMIC_RELAXED);
        out[i] = total - last[i];
        last[i] = total;
    }
#if defined(__aarch64__)
    uint64_t f;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    *hz = f;
#else
    *hz = 0;
#endif
}

#define PI_F          3.14159265358979323846f
#define TWO_PI_F      6.28318530717958647692f
#define INV_TWO_PI_F  0.15915494309189533577f
#define HALF_PI_F     1.57079632679489661923f

/* O(1) fast sin/cos approximation via Bhaskara/parabolic polynomial for chroma LO */
static inline float fast_sinf(float x)
{
    /* O(1) wrap to [-pi, pi] */
    float k = (float)(int)(x * INV_TWO_PI_F + (x >= 0.0f ? 0.5f : -0.5f));
    x -= k * TWO_PI_F;
    const float B = 4.0f / PI_F;
    const float C = -4.0f / (PI_F * PI_F);
    float y = B * x + C * x * (x < 0.0f ? -x : x);
    return 0.225f * (y * (y < 0.0f ? -y : y) - y) + y;
}

static inline float fast_cosf(float x)
{
    return fast_sinf(x + HALF_PI_F);
}

void fm_cvbs_init(fm_cvbs_demod_t *d, uint32_t sample_rate_hz, int enable_color)
{
    uint8_t *p = (uint8_t *)d;
    for (uint32_t i = 0; i < sizeof(*d); i++) p[i] = 0;

    if (sample_rate_hz == 0) sample_rate_hz = 15360000u;
    d->sample_rate_hz = sample_rate_hz;
    d->enable_color   = enable_color;
    d->force_std      = CVBS_STD_AUTO;
    d->detected_std   = CVBS_STD_NTSC;
    d->out_h          = 240;

    /* Nominal NTSC line period = 63.5555 us */
    d->nom_line_samples = (float)sample_rate_hz / 15734.2657f;

    /* 1-pole baseband LPF around ~5.5 MHz (or 0.38 * fs for lower rates) */
    float fc = (float)sample_rate_hz * 0.36f;
    if (fc > 5600000.0f) fc = 5600000.0f;
    float rc = 1.0f / (TWO_PI_F * fc);
    float dt = 1.0f / (float)sample_rate_hz;
    d->lpf_alpha = dt / (rc + dt);

    /* Dedicated ~450 kHz LM1881-style sync-separator LPF (crushes FM noise clicks!) */
    float rc_s = 1.0f / (TWO_PI_F * 450000.0f);
    d->sync_lpf_alpha = dt / (rc_s + dt);

    d->sync_level  = -1.0f;
    d->white_level =  1.0f;
    d->level_init  =  0.0f;
    d->line_pos    =  0.0f;
    d->cur_line    =  0;
}

/* Render one completed scanline into d->fb (packed YUV), or with an NV12 target
 * (rk_cvbs_set_nv12_target) straight into the target's NV12 rows (d->fb is not written).
 *
 * #6/#11 decode thread: a line is decoded in two parts. rk_line_begin_at runs on the sync thread:
 * the per-line sync-tip and back-porch levels, which also steer the sync threshold the sync loop
 * uses next (d->sync_thr_locked), so they must stay in line order with the sync loop. It records
 * everything the rest needs (where its samples are, the levels, the sink's view of the demod).
 * rk_line_decode_fx (chroma, pixels, the sink) needs only that record and may run later on another
 * thread (rk_cvbs_decode_async). Inline and queued decoding give the same rows bit for bit. */
static void (*g_line_sink)(const struct rk_cvbs_line *l);
static int (*g_nv12_target)(const struct rk_cvbs_line *l, uint8_t **y, uint8_t **uv);

void rk_cvbs_set_line_sink(void (*sink)(const struct rk_cvbs_line *l))
{
    g_line_sink = sink;
}

void rk_cvbs_set_nv12_target(int (*target)(const struct rk_cvbs_line *l, uint8_t **y, uint8_t **uv))
{
    g_nv12_target = target;
}

/* Phase B: native NV12 rows. The decoder writes each pixel's luma straight into the row the
 * target gave it and each horizontal chroma pair (rounded mean of two pixels) into the field's
 * NV12 chroma row row / 2. An even row keeps its chroma pairs in a one-row history; the odd row
 * of the same field writes the rounded mean of that history and its own pairs (the same numbers
 * the packed fb path gave after the sink's vertical average). A row whose partner row is missing
 * in this field writes its own pairs alone. Only the decode thread (or the sync thread in mode
 * 0, never both) touches the history. */
static uint8_t g_uv_hist[CVBS_OUT_W];
static struct { int row; uint32_t field; unsigned out_h; } g_uv_tag = { -1, 0, 0 };

struct rk_nv12_out {
    uint8_t *y, *uv, *hist;     /* hist: even row stores into it, odd row reads it (or 0) */
    int top;                    /* odd row with its even partner in g_uv_hist */
    uint32_t cb, cr;            /* the even pixel of the current pair */
};

/* Set up o for row r; returns 0 when the line has no destination (its pixels are skipped). */
static int rk_nv12_begin(struct rk_nv12_out *o, const struct rk_cvbs_line *v, uint8_t *y, uint8_t *uv)
{
    if (!y || !uv) {
        g_uv_tag.row = -1;
        return 0;
    }
    o->y = y;
    o->uv = uv;
    o->top = 0;
    o->hist = 0;
    o->cb = o->cr = 128u;
    if (!(v->row & 1u)) {
        o->hist = g_uv_hist;
        g_uv_tag.row = (int)v->row;
        g_uv_tag.field = v->frames_completed;
        g_uv_tag.out_h = v->out_h;
    } else if (g_uv_tag.row == (int)v->row - 1 && g_uv_tag.field == v->frames_completed &&
               g_uv_tag.out_h == v->out_h) {
        o->hist = g_uv_hist;
        o->top = 1;
        g_uv_tag.row = -1;
    } else {
        g_uv_tag.row = -1;
    }
    return 1;
}

/* A line as the sync stage hands it on. The pixel stage reads the line's FM_S8 bytes back from
 * the fed blocks at [start, start + line_len), so the record is only this descriptor. */
struct rk_line_rec {
    struct rk_cvbs_line v;         /* the sink's view, as the sync thread had it */
    uint32_t sample_rate_hz;
    int is_pal, line_len, enable_color, bp_s0, bp_s1;
    float blank_avg, inv_video_span;
    uint64_t start;                /* stream sample index of the line's first sample */
    uint64_t valid;                /* real samples from here (after a gap) */
    int invert;                    /* the FM sign */
    float glob_span, sync_level, white_level;   /* the envelope when the line ended */
};

#define RK_LQ_N 384u               /* queued lines: more than a field plus a job (263 + 160) */
static struct {
    struct rk_line_rec rec[RK_LQ_N];
    uint32_t w, r;                 /* lines queued / decoded (free-running) */
    int mode;                      /* 0 at once, 1 queued (caller drains), 2 queued + worker thread */
    int waiting_r, waiting_w;      /* a thread sleeps on r (drain, full) / w (idle worker) */
    void (*wait)(uint32_t *word, uint32_t seen);
    void (*wake)(uint32_t *word);
    fm_cvbs_demod_t *d;
} g_lq;
static struct rk_line_rec g_line_now;   /* the at-once record */

/* ---- Phase C: the fixed-point pixel stage ----
 *
 * The sync stage does not copy a line's samples: a line record is only a descriptor (start,
 * length, levels) and the FM_S8 bytes stay in the caller's blocks (rk_cvbs_feed).
 * rk_line_decode_fx reads the bytes back, declicks and
 * low-passes them in fixed point (radians in Q12, the same 1-pole video filter, started
 * RK_FX_WARM samples early: its memory is 0.31^n, so 16 samples reproduce the running filter),
 * measures the burst and decodes the 640 pixels with the float path's sample positions and
 * filters in integer arithmetic. They equalled the float path (removed in C4) within rounding;
 * integer only, so NEON and plain-C builds give the same bytes. */
#define RK_FX_WARM   16u
#define RK_FX_TAPS   8
#define RK_FX_BURST  256                   /* burst samples tabulated (cb1 at 15.36 MS/s: 119) */

static inline int32_t rk_fx_round(float v) { return (int32_t)(v + (v < 0.0f ? -0.5f : 0.5f)); }

static struct {
    uint32_t fs;
    int pal;
    float cr;                              /* click radius the click table was made for */
    float last;                            /* the last pixel's position: the line must reach it */
    int16_t i0[CVBS_OUT_W], ip[CVBS_OUT_W], in[CVBS_OUT_W];
    int16_t f0[CVBS_OUT_W], fp[CVBS_OUT_W], fn[CVBS_OUT_W];   /* Q15 fractions */
    int16_t c[CVBS_OUT_W], s[CVBS_OUT_W];                     /* Q14 subcarrier at the pixel */
    int16_t bc[RK_FX_BURST], bs[RK_FX_BURST];                 /* Q14 subcarrier at sample i */
    int32_t alpha;                                            /* video LPF, Q15 */
    int32_t taps[RK_FX_TAPS];                                 /* its first taps, Q15, sum 1 */
    uint8_t clk[256];
    int first_click;                                          /* smallest |code| that clicks */
} TX;

static inline int16_t rk_fx_q15(float f)
{
    int32_t v = rk_fx_round(f * 32768.0f);
    return (int16_t)(v > 32767 ? 32767 : v);
}

static inline int16_t rk_fx_q14(float f) { return (int16_t)rk_fx_round(f * 16384.0f); }

/* Pixel x's three sample positions (centre and +- half a subcarrier cycle), clamped to [lo, hi]
 * exactly as the float path does, and the subcarrier phase there. */
static void rk_fx_pixel(float fpos, float sc_half_f, float w_sc, int x, int16_t *i0, int16_t *f0,
                        int16_t *ip, int16_t *fp, int16_t *in, int16_t *fn, int16_t *c, int16_t *s)
{
    i0[x] = (int16_t)(int)fpos;
    f0[x] = rk_fx_q15(fpos - (float)(int)fpos);
    float p = fpos - sc_half_f, q = fpos + sc_half_f;
    ip[x] = (int16_t)(int)p;
    fp[x] = rk_fx_q15(p - (float)(int)p);
    in[x] = (int16_t)(int)q;
    fn[x] = rk_fx_q15(q - (float)(int)q);
    c[x] = rk_fx_q14(fast_cosf(w_sc * fpos));
    s[x] = rk_fx_q14(fast_sinf(w_sc * fpos));
}

static void rk_fx_gather_tables(void);
static void rk_fx_tables(const fm_cvbs_demod_t *d, uint32_t fs_hz, int is_pal)
{
    const float cr = g_st.click_rad;
    if (TX.cr != cr || !TX.alpha) {
        for (int c = 0; c < 256; c++) {
            /* the float path's click test on the same float value (rk_s4_fm) */
            float v = (float)(int8_t)c * (PI_F / 127.0f);
            TX.clk[c] = (uint8_t)((v > cr) | (v < -cr));
        }
        /* the test is symmetric and grows with |code| (code -c is exactly -(c pi / 127)) */
        TX.first_click = 256;
        for (int c = 128; c >= 0; c--)
            if (TX.clk[(uint8_t)-c]) TX.first_click = c;
        TX.cr = cr;
        TX.alpha = rk_fx_round(d->lpf_alpha * 32768.0f);
        /* a (1 - a)^t, scaled so the taps sum to exactly 1.0 (DC passes unchanged) */
        float w[RK_FX_TAPS], sum = 0.0f, g = d->lpf_alpha;
        for (int t = 0; t < RK_FX_TAPS; t++) { w[t] = g; sum += g; g *= 1.0f - d->lpf_alpha; }
        int32_t total = 0;
        for (int t = 1; t < RK_FX_TAPS; t++) { TX.taps[t] = rk_fx_round(w[t] / sum * 32768.0f); total += TX.taps[t]; }
        TX.taps[0] = 32768 - total;
    }
    if (TX.fs == fs_hz && TX.pal == is_pal) return;
    const float fs = (float)fs_hz, us_to_s = fs * 1e-6f;
    const float fsc = is_pal ? 4433618.75f : 3579545.45f;
    const float w_sc = TWO_PI_F * fsc / fs;
    const float act_start = (is_pal ? 10.6f : 9.75f) * us_to_s;
    const float act_dur = (is_pal ? 52.0f : 52.4f) * us_to_s;
    const float step = act_dur / (float)CVBS_OUT_W;
    const float sc_half_f = 0.5f * fs / fsc;
    const int sc_margin = (int)sc_half_f + 2;
    for (int x = 0; x < CVBS_OUT_W; x++) {
        float fpos = act_start + (float)x * step;
        if (fpos < (float)sc_margin) fpos = (float)sc_margin;
        rk_fx_pixel(fpos, sc_half_f, w_sc, x, TX.i0, TX.f0, TX.ip, TX.fp, TX.in, TX.fn, TX.c, TX.s);
        TX.last = fpos;
    }
    for (int i = 0; i < RK_FX_BURST; i++) {
        TX.bc[i] = rk_fx_q14(fast_cosf(w_sc * (float)i));
        TX.bs[i] = rk_fx_q14(fast_sinf(w_sc * (float)i));
    }
    TX.fs = fs_hz;
    TX.pal = is_pal;
    rk_fx_gather_tables();
}

static inline int32_t rk_fx_lerp(const int16_t *lb, int i, int32_t f)
{
    return lb[i] + (((lb[i + 1] - lb[i]) * f + 16384) >> 15);
}

/* The float path's BT.709 matrix (rk_video_yuv) on Q12 values times inv_span / 4096: integer
 * coefficients with the largest shift that keeps every product and sum in 32 bits. */
struct rk_fx_mat { int32_t ky, ku, kv, bu, bv, ru, rv, half; int shift; };

static void rk_fx_matrix(float inv_span, float chroma, struct rk_fx_mat *m)
{
    static const float K[7] = { 219.140625f, -29.38776f, -37.48998f, 260.53230f, 20.24660f,
                                19.89199f, 186.2118f };
    const float base = inv_span * (1.0f / 4096.0f);
    int shift = 15;
    for (; shift > 0; shift--) {
        float sc = base * (float)(1 << shift);
        int32_t k[7];
        int ok = 1;
        for (int i = 0; i < 7; i++) {
            k[i] = rk_fx_round(K[i] * (i ? chroma : 1.0f) * sc);
            if (k[i] > 32767 || k[i] < -32767) ok = 0;
        }
        /* |y| <= 2^15, |u|, |v| <= 2^17 (rk_line_decode_fx) */
        if (ok) {
            int64_t a = (int64_t)(k[0] < 0 ? -k[0] : k[0]) * 32768 +
                        ((int64_t)(k[1] < 0 ? -k[1] : k[1]) + (k[2] < 0 ? -k[2] : k[2])) * 131072;
            int64_t b = ((int64_t)(k[3] < 0 ? -k[3] : k[3]) + (k[4] < 0 ? -k[4] : k[4])) * 131072;
            int64_t c = ((int64_t)(k[5] < 0 ? -k[5] : k[5]) + (k[6] < 0 ? -k[6] : k[6])) * 131072;
            if (a < (1ll << 30) && b < (1ll << 30) && c < (1ll << 30)) {
                m->ky = k[0]; m->ku = k[1]; m->kv = k[2];
                m->bu = k[3]; m->bv = k[4]; m->ru = k[5]; m->rv = k[6];
                break;
            }
        }
    }
    if (!shift) {
        m->ky = m->ku = m->kv = m->bu = m->bv = m->ru = m->rv = 0;
    }
    m->shift = shift;
    m->half = shift ? 1 << (shift - 1) : 0;
}

static inline uint32_t rk_fx_level(int32_t acc, const struct rk_fx_mat *m, int32_t base, int32_t lo, int32_t hi)
{
    int32_t v = base + ((acc + m->half) >> m->shift);
    return (uint32_t)(v < lo ? lo : v > hi ? hi : v);
}

/* NEON gather tables (per standard): pixels 8g..8g+7 read their six samples (low and high of
 * the three positions) from lb[base[g] .. base[g] + 24) with one 48-byte table lookup each. */
static struct {
    uint32_t fs;
    int pal, ok;
    int16_t base[CVBS_OUT_W / 8];
    uint8_t idx[CVBS_OUT_W / 8][6][16];
} TN;

static void rk_fx_gather_tables(void)
{
    TN.ok = 1;
    for (int g = 0; g < CVBS_OUT_W / 8; g++) {
        int base = TX.ip[8 * g] < TX.i0[8 * g] ? TX.ip[8 * g] : TX.i0[8 * g];
        TN.base[g] = (int16_t)base;
        for (int k = 0; k < 8; k++) {
            const int x = 8 * g + k;
            const int pos[3] = { TX.i0[x], TX.ip[x], TX.in[x] };
            for (int j = 0; j < 3; j++) {
                for (int h = 0; h < 2; h++) {
                    int e = pos[j] + h - base;          /* element 0..23 of the window */
                    if (e < 0 || e > 23 || base + 24 > 2048) TN.ok = 0;
                    TN.idx[g][2 * j + h][2 * k] = (uint8_t)(2 * e);
                    TN.idx[g][2 * j + h][2 * k + 1] = (uint8_t)(2 * e + 1);
                }
            }
        }
    }
}

/* y = (2 raw + prev + next + 2) >> 2 - blank (saturated), c = raw - (y + blank), where raw,
 * prev and next are the line at the pixel's three positions, each (lo + ((hi - lo) f + 2^14)
 * >> 15). table: the positions are TX's (the NEON gathers apply). */
static void rk_fx_comb(const int16_t *lb, const int16_t *i0, const int16_t *f0, const int16_t *ip,
                       const int16_t *fp, const int16_t *in, const int16_t *fn, int32_t blank,
                       int table, int16_t *ycol, int16_t *ccol)
{
    int x = 0;
#if RK_NEON
    if (table && TN.ok) {
        const int16x8_t vb = vdupq_n_s16((int16_t)blank);
        for (int g = 0; g < CVBS_OUT_W / 8; g++, x += 8) {
            const uint8_t *w = (const uint8_t *)(lb + TN.base[g]);
            uint8x16x3_t t = { { vld1q_u8(w), vld1q_u8(w + 16), vld1q_u8(w + 32) } };
            int16x8_t v[6];
            for (int j = 0; j < 6; j++) v[j] = vreinterpretq_s16_u8(vqtbl3q_u8(t, vld1q_u8(TN.idx[g][j])));
            int16x8_t raw = vaddq_s16(v[0], vqrdmulhq_s16(vsubq_s16(v[1], v[0]), vld1q_s16(f0 + x)));
            int16x8_t rp = vaddq_s16(v[2], vqrdmulhq_s16(vsubq_s16(v[3], v[2]), vld1q_s16(fp + x)));
            int16x8_t rn = vaddq_s16(v[4], vqrdmulhq_s16(vsubq_s16(v[5], v[4]), vld1q_s16(fn + x)));
            int32x4_t sl = vaddq_s32(vaddl_s16(vget_low_s16(rp), vget_low_s16(rn)), vshll_n_s16(vget_low_s16(raw), 1));
            int32x4_t sh = vaddq_s32(vaddl_high_s16(rp, rn), vshll_high_n_s16(raw, 1));
            int16x8_t ya = vcombine_s16(vmovn_s32(vrshrq_n_s32(sl, 2)), vmovn_s32(vrshrq_n_s32(sh, 2)));
            vst1q_s16(ycol + x, vqsubq_s16(ya, vb));
            vst1q_s16(ccol + x, vsubq_s16(raw, ya));
        }
    }
#else
    (void)table;
#endif
    for (; x < CVBS_OUT_W; x++) {
        int32_t raw = rk_fx_lerp(lb, i0[x], f0[x]);
        int32_t rp = rk_fx_lerp(lb, ip[x], fp[x]);
        int32_t rn = rk_fx_lerp(lb, in[x], fn[x]);
        int32_t ya = (2 * raw + rp + rn + 2) >> 2;
        int32_t yv = ya - blank;
        ycol[x] = (int16_t)(yv > 32767 ? 32767 : yv < -32768 ? -32768 : yv);
        ccol[x] = (int16_t)(raw - ya);
    }
}

/* u, v before the chroma LPF: c x the burst-rotated subcarrier (Q12), within +-65535. */
static void rk_fx_chroma(const int16_t *cc, const int16_t *cs, const int16_t *ccol, int16_t bc2,
                         int16_t bs2, int32_t *ucol, int32_t *vcol)
{
    int x = 0;
#if RK_NEON
    const int32x4_t hi = vdupq_n_s32(65535), lo = vdupq_n_s32(-65535);
    for (; x + 8 <= CVBS_OUT_W; x += 8) {
        int16x8_t c = vld1q_s16(cc + x), s = vld1q_s16(cs + x), k = vld1q_s16(ccol + x);
        int32x4_t rul = vrshrq_n_s32(vmlal_n_s16(vmull_n_s16(vget_low_s16(c), bc2), vget_low_s16(s), bs2), 14);
        int32x4_t ruh = vrshrq_n_s32(vmlal_high_n_s16(vmull_high_n_s16(c, bc2), s, bs2), 14);
        int32x4_t rvl = vrshrq_n_s32(vmlsl_n_s16(vmull_n_s16(vget_low_s16(c), bs2), vget_low_s16(s), bc2), 14);
        int32x4_t rvh = vrshrq_n_s32(vmlsl_high_n_s16(vmull_high_n_s16(c, bs2), s, bc2), 14);
        int16x8_t ru = vcombine_s16(vmovn_s32(rul), vmovn_s32(ruh));
        int16x8_t rv = vcombine_s16(vmovn_s32(rvl), vmovn_s32(rvh));
        vst1q_s32(ucol + x, vminq_s32(hi, vmaxq_s32(lo, vrshrq_n_s32(vmull_s16(vget_low_s16(k), vget_low_s16(ru)), 12))));
        vst1q_s32(ucol + x + 4, vminq_s32(hi, vmaxq_s32(lo, vrshrq_n_s32(vmull_high_s16(k, ru), 12))));
        vst1q_s32(vcol + x, vminq_s32(hi, vmaxq_s32(lo, vrshrq_n_s32(vmull_s16(vget_low_s16(k), vget_low_s16(rv)), 12))));
        vst1q_s32(vcol + x + 4, vminq_s32(hi, vmaxq_s32(lo, vrshrq_n_s32(vmull_high_s16(k, rv), 12))));
    }
#endif
    for (; x < CVBS_OUT_W; x++) {
        int32_t ru = (cc[x] * bc2 + cs[x] * bs2 + 8192) >> 14;
        int32_t rv = (cc[x] * bs2 - cs[x] * bc2 + 8192) >> 14;
        int32_t u = (ccol[x] * (int16_t)ru + 2048) >> 12, v = (ccol[x] * (int16_t)rv + 2048) >> 12;
        /* +-16 rad: far beyond any chroma; keeps the filter and the matrix in 32 bits */
        ucol[x] = u > 65535 ? 65535 : u < -65535 ? -65535 : u;
        vcol[x] = v > 65535 ? 65535 : v < -65535 ? -65535 : v;
    }
}

/* The matrix to limited-range Y, Cb, Cr bytes (u, v 0: mono, Cb = Cr = 128). */
static void rk_fx_yuv(const int16_t *ycol, const int32_t *ucol, const int32_t *vcol,
                      const struct rk_fx_mat *m, uint8_t *y8, uint8_t *cb8, uint8_t *cr8)
{
    int x = 0;
#if RK_NEON
    const int32x4_t sh = vdupq_n_s32(-m->shift), half = vdupq_n_s32(m->half);
    const int32x4_t y16 = vdupq_n_s32(16), y235 = vdupq_n_s32(235), c128 = vdupq_n_s32(128);
    const int32x4_t c16 = vdupq_n_s32(16), c240 = vdupq_n_s32(240);
#define RK_FX_LEVEL(acc, base, lo, hi) \
    vminq_s32(hi, vmaxq_s32(lo, vaddq_s32(base, vshlq_s32(vaddq_s32(acc, half), sh))))
    for (; x + 8 <= CVBS_OUT_W; x += 8) {
        int16x8_t yy = vld1q_s16(ycol + x);
        int32x4_t al = vmull_n_s16(vget_low_s16(yy), (int16_t)m->ky), ah = vmull_high_n_s16(yy, (int16_t)m->ky);
        int32x4_t bl = vdupq_n_s32(0), bh = bl, cl = bl, ch = bl;
        if (ucol) {
            int32x4_t ul = vld1q_s32(ucol + x), uh = vld1q_s32(ucol + x + 4);
            int32x4_t vl = vld1q_s32(vcol + x), vh = vld1q_s32(vcol + x + 4);
            al = vmlaq_n_s32(vmlaq_n_s32(al, ul, m->ku), vl, m->kv);
            ah = vmlaq_n_s32(vmlaq_n_s32(ah, uh, m->ku), vh, m->kv);
            bl = vmlaq_n_s32(vmulq_n_s32(ul, m->bu), vl, m->bv);
            bh = vmlaq_n_s32(vmulq_n_s32(uh, m->bu), vh, m->bv);
            cl = vmlaq_n_s32(vmulq_n_s32(ul, m->ru), vl, m->rv);
            ch = vmlaq_n_s32(vmulq_n_s32(uh, m->ru), vh, m->rv);
        }
        uint16x8_t l = vcombine_u16(vmovn_u32(vreinterpretq_u32_s32(RK_FX_LEVEL(al, y16, y16, y235))),
                                    vmovn_u32(vreinterpretq_u32_s32(RK_FX_LEVEL(ah, y16, y16, y235))));
        vst1_u8(y8 + x, vmovn_u16(l));
        if (ucol) {
            uint16x8_t b = vcombine_u16(vmovn_u32(vreinterpretq_u32_s32(RK_FX_LEVEL(bl, c128, c16, c240))),
                                        vmovn_u32(vreinterpretq_u32_s32(RK_FX_LEVEL(bh, c128, c16, c240))));
            uint16x8_t c = vcombine_u16(vmovn_u32(vreinterpretq_u32_s32(RK_FX_LEVEL(cl, c128, c16, c240))),
                                        vmovn_u32(vreinterpretq_u32_s32(RK_FX_LEVEL(ch, c128, c16, c240))));
            vst1_u8(cb8 + x, vmovn_u16(b));
            vst1_u8(cr8 + x, vmovn_u16(c));
        } else {
            vst1_u8(cb8 + x, vdup_n_u8(128));
            vst1_u8(cr8 + x, vdup_n_u8(128));
        }
    }
#undef RK_FX_LEVEL
#endif
    for (; x < CVBS_OUT_W; x++) {
        int32_t yy = ycol[x], u = ucol ? ucol[x] : 0, v = vcol ? vcol[x] : 0;
        y8[x] = (uint8_t)rk_fx_level(m->ky * yy + m->ku * u + m->kv * v, m, 16, 16, 235);
        cb8[x] = ucol ? (uint8_t)rk_fx_level(m->bu * u + m->bv * v, m, 128, 16, 240) : 128u;
        cr8[x] = ucol ? (uint8_t)rk_fx_level(m->ru * u + m->rv * v, m, 128, 16, 240) : 128u;
    }
}

/* One NV12 row: luma as is, each horizontal chroma pair as its rounded mean; an odd row with
 * its even partner in g_uv_hist writes the rounded mean of both rows' pairs. */
static void rk_nv12_row(struct rk_nv12_out *o, const uint8_t *y8, const uint8_t *cb8, const uint8_t *cr8)
{
    __builtin_memcpy(o->y, y8, CVBS_OUT_W);
    int k = 0;
#if RK_NEON
    for (; k + 16 <= CVBS_OUT_W / 2; k += 16) {
        uint8x16x2_t b = vld2q_u8(cb8 + 2 * k), c = vld2q_u8(cr8 + 2 * k);
        uint8x16x2_t uv = { { vrhaddq_u8(b.val[0], b.val[1]), vrhaddq_u8(c.val[0], c.val[1]) } };
        if (o->top) {
            uint8x16x2_t h = vld2q_u8(o->hist + 2 * k);
            uv.val[0] = vrhaddq_u8(h.val[0], uv.val[0]);
            uv.val[1] = vrhaddq_u8(h.val[1], uv.val[1]);
        } else if (o->hist) {
            vst2q_u8(o->hist + 2 * k, uv);
        }
        vst2q_u8(o->uv + 2 * k, uv);
    }
#endif
    for (; k < CVBS_OUT_W / 2; k++) {
        uint32_t cb = (cb8[2 * k] + cb8[2 * k + 1] + 1u) >> 1, cr = (cr8[2 * k] + cr8[2 * k + 1] + 1u) >> 1;
        if (o->top) {
            o->uv[2 * k] = (uint8_t)((o->hist[2 * k] + cb + 1u) >> 1);
            o->uv[2 * k + 1] = (uint8_t)((o->hist[2 * k + 1] + cr + 1u) >> 1);
            continue;
        }
        o->uv[2 * k] = (uint8_t)cb;
        o->uv[2 * k + 1] = (uint8_t)cr;
        if (o->hist) {
            o->hist[2 * k] = (uint8_t)cb;
            o->hist[2 * k + 1] = (uint8_t)cr;
        }
    }
}

static const uint8_t *rk_feed_bytes(uint64_t a0, int cnt, uint8_t *buf);
static void rk_feed_forget(void);

static void rk_line_decode_fx(fm_cvbs_demod_t *d, const struct rk_line_rec *r, int nv12, uint8_t *ny, uint8_t *nuv)
{
    static int16_t lbuf[RK_FX_WARM + 2048 + 2], xbuf[RK_FX_WARM + 2048 + 2];
    static uint8_t bbuf[RK_FX_WARM + 2048];
    static int16_t ycol[CVBS_OUT_W], ccol[CVBS_OUT_W];
    static uint8_t y8[CVBS_OUT_W], cb8[CVBS_OUT_W], cr8[CVBS_OUT_W];
    static int32_t ucol[CVBS_OUT_W], vcol[CVBS_OUT_W];
    static int16_t ti0[CVBS_OUT_W], tip[CVBS_OUT_W], tin[CVBS_OUT_W];
    static int16_t tf0[CVBS_OUT_W], tfp[CVBS_OUT_W], tfn[CVBS_OUT_W], tc[CVBS_OUT_W], ts[CVBS_OUT_W];
    const int is_pal = r->is_pal;
    const int n = r->line_len;
    const float fs = (float)r->sample_rate_hz;
    const float us_to_s = fs * 1e-6f;
    uint32_t *row = nv12 ? 0 : &d->fb[r->v.row * CVBS_OUT_W];
    struct rk_nv12_out o;
    rk_fx_tables(d, r->sample_rate_hz, is_pal);
    const float fsc = is_pal ? 4433618.75f : 3579545.45f;
    const float sc_half_f = 0.5f * fs / fsc;

    /* 1. the line's samples: FM_S8 -> Q12 radians, declick, the video LPF. Only the stretch the
     * burst and the pixels read: [lo, hi). The 1-pole filter is applied as its first 8 taps
     * (RK_FX_TAPS: what is cut off weighs 0.307^8 = 8e-5), so no sample waits for the one
     * before it; the declick is a forward fill (a click repeats the last good value). */
    int16_t *lb = lbuf + RK_FX_WARM;
    const int declick = g_st.declick;
    const int32_t sgn = r->invert ? -25939 : 25939;            /* pi / 127 in Q20 (Q12 << 8) */
    /* from the sync tip: its level is measured again here (relevel) */
    int lo = (int)(0.8f * us_to_s);
    int hi = (int)(TX.last + sc_half_f) + 3;
    if (hi > n) hi = n;
    if (lo > hi) lo = hi;
    uint64_t a = r->start + (uint64_t)lo;
    uint64_t a0 = a >= r->valid + RK_FX_WARM ? a - RK_FX_WARM : r->valid;
    if (a0 > a) a0 = a;
    int16_t *xs = xbuf + RK_FX_WARM;                           /* xs[j]: sample lo + j */
    int head = (int)(a - a0);
    int32_t last = 0;
    int cnt = hi - lo + head;
    {
        const uint8_t *src = rk_feed_bytes(a0, cnt, bbuf);
        int16_t *dst = xs - head;
        int j = 0;
#if RK_NEON
        for (; j + 8 <= cnt; j += 8) {
            int16x8_t c = vmovl_s8(vld1_s8((const int8_t *)src + j));
            int32x4_t l = vmull_n_s16(vget_low_s16(c), (int16_t)sgn), h = vmull_high_n_s16(c, (int16_t)sgn);
            vst1q_s16(dst + j, vcombine_s16(vrshrn_n_s32(l, 8), vrshrn_n_s32(h, 8)));
        }
#endif
        for (; j < cnt; j++) dst[j] = (int16_t)(((int8_t)src[j] * sgn + 128) >> 8);
        if (declick && TX.first_click <= 255) {
            j = 0;
#if RK_NEON
            /* 16 codes at a time; a block with a click is stepped through below */
            const uint8x16_t thr = vdupq_n_u8((uint8_t)TX.first_click);
            for (; j + 16 <= cnt; j += 16) {
                uint8x16_t mag = vreinterpretq_u8_s8(vabsq_s8(vld1q_s8((const int8_t *)src + j)));
                if (vmaxvq_u8(vcgeq_u8(mag, thr)) == 0) {
                    last = dst[j + 15];
                    continue;
                }
                for (int t = j; t < j + 16; t++) {
                    if (TX.clk[src[t]]) dst[t] = (int16_t)last;
                    else last = dst[t];
                }
            }
#endif
            for (; j < cnt; j++) {
                if (TX.clk[src[j]]) dst[j] = (int16_t)last;
                else last = dst[j];
            }
        }
        for (int j = head; j < (int)RK_FX_WARM; j++) xs[-j - 1] = dst[0];   /* before a gap: hold */
    }
    {
        const int32_t *h = TX.taps;
        int j = 0;
#if RK_NEON
        for (; j + 8 <= hi - lo; j += 8) {
            int32x4_t al = vdupq_n_s32(0), ah = al;
            for (int t = 0; t < RK_FX_TAPS; t++) {
                int16x8_t v = vld1q_s16(xs + j - t);
                al = vmlal_n_s16(al, vget_low_s16(v), (int16_t)h[t]);
                ah = vmlal_high_n_s16(ah, v, (int16_t)h[t]);
            }
            vst1q_s16(lb + lo + j, vcombine_s16(vrshrn_n_s32(al, 15), vrshrn_n_s32(ah, 15)));
        }
#endif
        for (; j < hi - lo; j++) {
            int32_t acc = 16384;
            for (int t = 0; t < RK_FX_TAPS; t++) acc += h[t] * xs[j - t];
            lb[lo + j] = (int16_t)(acc >> 15);
        }
    }
    for (int j = hi; j < n + 2; j++) lb[j] = lb[hi - 1 > lo ? hi - 1 : lo];
    for (int j = 0; j < lo; j++) lb[j] = lb[lo];
    float blank_f = r->blank_avg, inv = r->inv_video_span;
    {
        /* C2: rk_line_begin's levels, on these samples (Q12) instead of the sync stage's
         * 3.84 MS/s means: the same windows and the same blend as the float path */
        int st_s0 = (int)(0.8f * us_to_s), st_s1 = (int)(3.9f * us_to_s);
        int bs0 = r->bp_s0, bs1 = r->bp_s1;
        if (st_s1 >= n) st_s1 = n - 1;
        int64_t ss = 0, sb = 0;
        for (int i = st_s0; i < st_s1; i++) ss += lb[i];
        for (int i = bs0; i < bs1; i++) sb += lb[i];
        float sync_avg = st_s1 > st_s0 ? (float)ss / (4096.0f * (float)(st_s1 - st_s0)) : r->sync_level;
        blank_f = bs1 > bs0 ? (float)sb / (4096.0f * (float)(bs1 - bs0))
                            : sync_avg + 0.286f * (r->white_level - r->sync_level);
        float line_sync_h = blank_f - sync_avg, glob_span = r->glob_span;
        float video_span = glob_span * 0.7143f;
        if (line_sync_h > glob_span * 0.14f && line_sync_h < glob_span * 0.45f)
            video_span = 0.65f * (line_sync_h * 2.5f) + 0.35f * video_span;
        if (video_span < 0.04f) video_span = 0.04f;
        inv = 1.0f / video_span;
    }
    int32_t blank = rk_fx_round(blank_f * 4096.0f);
    if (blank > 32767) blank = 32767;
    if (blank < -32768) blank = -32768;

    /* 2. the colour burst, as rk_line_decode (amplitudes from the integer sums) */
    const int bp_s0 = r->bp_s0, bp_s1 = r->bp_s1;
    int use_chroma = 0;
    float burst_cos = 1.0f, burst_sin = 0.0f, acc_gain = 1.0f;
    if (r->enable_color && fs >= 10000000.0f && bp_s1 > bp_s0 + 12) {
        int cb0 = (int)(5.3f * us_to_s);
        int cb1 = (int)(7.8f * us_to_s);
        if (cb1 > n - 1) cb1 = n - 1;
        if (cb1 > RK_FX_BURST) cb1 = RK_FX_BURST;
        int64_t sc = 0, ss = 0;
        int cn = 0;
        for (int i = cb0; i < cb1; i++) {
            int32_t v = lb[i] - blank;
            sc += (int64_t)v * TX.bc[i];
            ss += (int64_t)v * TX.bs[i];
            cn++;
        }
        if (cn > 8) {
            const float k = 2.0f * inv / (4096.0f * 16384.0f * (float)cn);
            float acc_c = (float)sc * k, acc_s = (float)ss * k;
            float amp2 = acc_c * acc_c + acc_s * acc_s;
            d->last_burst_amp = amp2;
            if (g_acc_on ? rk_acc_burst(acc_c, acc_s, amp2, r->start, is_pal, fs, fsc, n, &acc_gain)
                         : (amp2 > 0.014f && amp2 < 0.16f)) {
                float rr = amp2;
                for (int it = 0; it < 5; it++) rr = 0.5f * (rr + amp2 / (rr + 1e-9f));
                float inv_amp = 1.0f / (rr + 1e-6f);
                burst_cos = -acc_c * inv_amp;
                burst_sin = -acc_s * inv_amp;
                use_chroma = 1;
                d->color_locked = 1;
            } else {
                d->color_locked = 0;
            }
        }
    }
    if (nv12 && !rk_nv12_begin(&o, &r->v, ny, nuv)) return;   /* no slot: burst only */

    /* 3. pixel positions: the table, or clamped to this short line (as the float path) */
    const int16_t *i0 = TX.i0, *ip = TX.ip, *in = TX.in, *f0 = TX.f0, *fp = TX.fp, *fn = TX.fn;
    const int16_t *cc = TX.c, *cs = TX.s;
    const int sc_margin = (int)sc_half_f + 2;
    if (TX.last > (float)(n - sc_margin - 2)) {
        const float w_sc = TWO_PI_F * fsc / fs;
        const float act_start = (is_pal ? 10.6f : 9.75f) * us_to_s;
        const float step = ((is_pal ? 52.0f : 52.4f) * us_to_s) / (float)CVBS_OUT_W;
        for (int x = 0; x < CVBS_OUT_W; x++) {
            float fpos = act_start + (float)x * step;
            if (fpos < (float)sc_margin) fpos = (float)sc_margin;
            if (fpos > (float)(n - sc_margin - 2)) fpos = (float)(n - sc_margin - 2);
            if (fpos < 0.0f) fpos = 0.0f;
            rk_fx_pixel(fpos, sc_half_f, w_sc, x, ti0, tf0, tip, tfp, tin, tfn, tc, ts);
            if (tip[x] < 0) { tip[x] = 0; tfp[x] = 0; }
            if (tin[x] > n) { tin[x] = (int16_t)n; tfn[x] = 0; }
        }
        i0 = ti0; ip = tip; in = tin; f0 = tf0; fp = tfp; fn = tfn; cc = tc; cs = ts;
    }

    /* 4. luma comb and chroma at each pixel, the matrix, the row */
    if (g_acc_on && !is_pal) {
        /* NTSC setup: black is 7.5 % of the span above blanking (the burst read blanking itself) */
        int32_t b2 = blank + rk_fx_round(RK_ACC_SETUP / inv * 4096.0f);
        blank = b2 > 32767 ? 32767 : b2;
        inv *= 1.0f / (1.0f - RK_ACC_SETUP);
    }
    rk_fx_comb(lb, i0, f0, ip, fp, in, fn, blank, cc == TX.c, ycol, ccol);
    struct rk_fx_mat m;
    /* cvbs_acc: the ACC gain and the calibration go into the matrix (its shift has the room) */
    rk_fx_matrix(inv, g_acc_on && use_chroma ? acc_gain * RK_ACC_CAL : 1.0f, &m);
    if (use_chroma) {
        /* 2.45 x the burst reference in Q12 (x the ACC gain), the float path's 1-pole chroma LPF
         * (0.70 / 0.30) */
        const float cg = 2.45f * (g_acc_on && !is_pal ? 1.0f - RK_ACC_SETUP : 1.0f);
        const int32_t bc2 = rk_fx_round(cg * burst_cos * 4096.0f);
        const int32_t bs2 = rk_fx_round(cg * burst_sin * 4096.0f);
        rk_fx_chroma(cc, cs, ccol, (int16_t)bc2, (int16_t)bs2, ucol, vcol);
        int32_t uf = 0, vf = 0;
        for (int x = 0; x < CVBS_OUT_W; x++) {
            uf += ((ucol[x] - uf) * 9830 + 16384) >> 15;
            vf += ((vcol[x] - vf) * 9830 + 16384) >> 15;
            ucol[x] = uf;
            vcol[x] = vf;
        }
    }
    rk_fx_yuv(ycol, use_chroma ? ucol : 0, use_chroma ? vcol : 0, &m, y8, cb8, cr8);
    if (nv12) {
        rk_nv12_row(&o, y8, cb8, cr8);
    } else {
        for (int x = 0; x < CVBS_OUT_W; x++)
            row[x] = (uint32_t)y8[x] | (uint32_t)cb8[x] << 8 | (uint32_t)cr8[x] << 16;
    }
}

/* The sink after the pixels: one stage each for the profile, wherever the line runs. */
static uint64_t g_decode_ticks, g_scale_ticks;   /* decoded on the sync thread itself */
static uint64_t g_wait_ticks;                    /* the sync thread waited for the decode thread */
static void rk_line_finish(fm_cvbs_demod_t *d, struct rk_line_rec *r, int on_sync_thread)
{
    uint64_t t = rk_tick();
    uint8_t *ny = 0, *nuv = 0;
    int nv12 = g_nv12_target != 0;
    if (nv12 && !g_nv12_target(&r->v, &ny, &nuv)) ny = nuv = 0;
    rk_line_decode_fx(d, r, nv12, ny, nuv);
    r->v.color_locked = d->color_locked;
    uint64_t decoded = rk_tick();
    uint64_t scale = 0;
    if (g_line_sink) {
        g_line_sink(&r->v);
        scale = rk_tick() - decoded;
    }
    rk_prof_add(RK_CVBS_PROF_DECODE, decoded - t);
    rk_prof_add(RK_CVBS_PROF_SCALE, scale);
    if (on_sync_thread) {
        g_decode_ticks += decoded - t;
        g_scale_ticks += scale;
    }
}

static void rk_lq_run_one(void)
{
    uint32_t r = __atomic_load_n(&g_lq.r, __ATOMIC_RELAXED);
    rk_line_finish(g_lq.d, &g_lq.rec[r % RK_LQ_N], g_lq.mode == 1);
    __atomic_store_n(&g_lq.r, r + 1u, __ATOMIC_SEQ_CST);
    if (g_lq.mode == 2 && __atomic_load_n(&g_lq.waiting_r, __ATOMIC_SEQ_CST)) g_lq.wake(&g_lq.r);
}

/* Sleep until *word moves on from seen (flag: who sleeps; the waker checks it after its store). */
static void rk_lq_sleep(uint32_t *word, uint32_t seen, int *flag)
{
    __atomic_store_n(flag, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(word, __ATOMIC_SEQ_CST) == seen) g_lq.wait(word, seen);
    __atomic_store_n(flag, 0, __ATOMIC_SEQ_CST);
}

/* The sync thread sleeps on r (queue full, or a drain): the time is the WAIT stage. */
static void rk_lq_sleep_sync(uint32_t r)
{
    uint64_t t = rk_tick();
    rk_lq_sleep(&g_lq.r, r, &g_lq.waiting_r);
    t = rk_tick() - t;
    g_wait_ticks += t;
    rk_prof_add(RK_CVBS_PROF_WAIT, t);
}

static struct rk_line_rec *rk_lq_slot(void)
{
    if (!g_lq.mode) return &g_line_now;
    for (;;) {
        uint32_t r = __atomic_load_n(&g_lq.r, __ATOMIC_SEQ_CST);
        if (g_lq.w - r < RK_LQ_N) return &g_lq.rec[g_lq.w % RK_LQ_N];
        if (g_lq.mode == 1) rk_lq_run_one();        /* full: decode the oldest here */
        else rk_lq_sleep_sync(r);
    }
}

/* Phase C2: the sync stage's own window means (rk_fs_mean), from its 3.84 MS/s history. */
static float rk_fs_mean(uint64_t from, uint64_t to, float fallback);

/* The line comes from the 3.84 MS/s sync stage (rk_fs_run): its length is line_len, the level
 * windows come from the sync stage's history, and the pixel stage measures them again on its own
 * samples (relevel). */
static void rk_line_begin_at(fm_cvbs_demod_t *d, int line_len)
{
    const int is_pal = (d->detected_std == CVBS_STD_PAL);
    const int first_active = is_pal ? 23 : 20;
    const int active_h     = is_pal ? 288 : 240;
    d->out_h = active_h;

    int y = d->cur_line - first_active;
    /* RECKED STREAM: before the field origin is known (#18 raw video) the line is drawn anyway
     * on the flywheel's line count: static and a not-yet-placed field beat a blank screen. */
    if (y < 0 || y >= active_h || line_len < 64) return;

    const float fs = (float)d->sample_rate_hz;
    const float us_to_s = fs * 1e-6f;

    /* Standard video line geometry (measured from H-sync falling edge = 0 us):
     *   Sync tip:    0.0 ..  4.7 us
     *   Back porch:  4.7 ..  9.4 us  (color burst ~5.3 .. 7.8 us)
     *   Active video: 9.4 .. 62.0 us (NTSC, 52.6 us) / 10.5 .. 62.5 us (PAL, 52.0 us)
     */
    int bp_s0 = (int)(5.0f * us_to_s);
    int bp_s1 = (int)(8.8f * us_to_s);
    int st_s0 = (int)(0.8f * us_to_s);
    int st_s1 = (int)(3.9f * us_to_s);
    if (bp_s1 >= line_len) bp_s1 = line_len - 1;
    if (st_s1 >= line_len) st_s1 = line_len - 1;

    /* Per-line DC clamping using this line's sync-tip and back-porch averages */
    const uint64_t s0 = g_st.line_start;
    float sync_avg = rk_fs_mean(s0 + (uint64_t)st_s0, s0 + (uint64_t)st_s1, d->sync_level);
    float blank_avg = rk_fs_mean(s0 + (uint64_t)bp_s0, s0 + (uint64_t)bp_s1,
                                 sync_avg + 0.286f * (d->white_level - d->sync_level));

    /* Sync pulse height = 0.2857 of full composite swing (40 IRE / 140 IRE).
     * Blend per-line sync height with global envelope for noise immunity. */
    float line_sync_h = blank_avg - sync_avg;
    float glob_span   = d->white_level - d->sync_level;
    if (glob_span < 0.05f) glob_span = 0.05f;
    float video_span = glob_span * 0.7143f;
    if (line_sync_h > glob_span * 0.14f && line_sync_h < glob_span * 0.45f) {
        /* 40 IRE sync -> 100 IRE white = 2.5 * sync_h */
        video_span = 0.65f * (line_sync_h * 2.5f) + 0.35f * video_span;
        /* Anchor sync_thr_locked at exact 50% sync-to-blanking midpoint (20 IRE, bright-scene invariant) */
        if (d->hsync_locked) {
            float mid = 0.5f * (sync_avg + blank_avg);
            d->sync_thr_locked = (d->sync_thr_locked == 0.0f) ? mid : (0.75f * d->sync_thr_locked + 0.25f * mid);
        }
    }
    if (video_span < 0.04f) video_span = 0.04f;
    float inv_video_span = 1.0f / video_span;

    g_st.rendered_lines++;

    struct rk_line_rec *r = rk_lq_slot();
    r->v.fb = d->fb;
    r->v.row = (unsigned)y;
    r->v.out_h = (unsigned)d->out_h;
    r->v.frames_completed = d->frames_completed;
    r->v.hsync_locked = d->hsync_locked;
    r->v.missed_hsync = d->missed_hsync;
    r->v.cur_line = d->cur_line;
    r->v.sample_rate_hz = d->sample_rate_hz;
    r->v.edge_valid = g_st.last_edge_valid;
    r->v.edge_samp = g_st.last_edge_samp;
    r->sample_rate_hz = d->sample_rate_hz;
    r->is_pal = is_pal;
    r->line_len = line_len;
    r->enable_color = d->enable_color;
    r->glob_span = glob_span;
    r->sync_level = d->sync_level;
    r->white_level = d->white_level;
    r->bp_s0 = bp_s0;
    r->bp_s1 = bp_s1;
    r->blank_avg = blank_avg;
    r->inv_video_span = inv_video_span;
    r->invert = d->invert_fm;
    r->start = g_st.line_start;
    r->valid = g_st.hist_valid;
    if (!g_lq.mode) {
        rk_line_finish(d, r, 1);
        return;
    }
    g_lq.d = d;
    __atomic_store_n(&g_lq.w, g_lq.w + 1u, __ATOMIC_SEQ_CST);
    if (g_lq.mode == 2 && __atomic_load_n(&g_lq.waiting_w, __ATOMIC_SEQ_CST)) g_lq.wake(&g_lq.w);
}


void rk_cvbs_decode_drain(void)
{
    for (;;) {
        uint32_t r = __atomic_load_n(&g_lq.r, __ATOMIC_SEQ_CST);
        if (r == g_lq.w) return;
        if (g_lq.mode == 2) rk_lq_sleep_sync(r);
        else rk_lq_run_one();
    }
}

int rk_cvbs_decode_async(int mode, void (*wait)(uint32_t *word, uint32_t seen), void (*wake)(uint32_t *word))
{
    rk_cvbs_decode_drain();
    if (mode == 2 && (!wait || !wake)) return -1;
    g_lq.wait = wait;
    g_lq.wake = wake;
    __atomic_store_n(&g_lq.mode, mode == 2 ? 2 : mode ? 1 : 0, __ATOMIC_SEQ_CST);
    return 0;
}

unsigned rk_cvbs_decode_pending(void)
{
    return __atomic_load_n(&g_lq.w, __ATOMIC_SEQ_CST) - __atomic_load_n(&g_lq.r, __ATOMIC_SEQ_CST);
}

void rk_cvbs_decode_worker(volatile int *quit)
{
    while (!*quit) {
        uint32_t w = __atomic_load_n(&g_lq.w, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&g_lq.r, __ATOMIC_RELAXED) == w) {
            rk_lq_sleep(&g_lq.w, w, &g_lq.waiting_w);
            continue;
        }
        rk_lq_run_one();
    }
}


/* RECKED STREAM: jump over n samples that must not be demodulated (blanked by the power gate),
 * keeping the line count running on the flywheel so rows after the gap stay at the right
 * height. Sync detection restarts after the gap; nothing inside the gap is drawn. */
/* #21: one vote per V-sync train, from the time since the previous one. A field lasts 16.68 ms
 * (NTSC, 262.5 lines) or 20.00 ms (PAL, 312.5 lines); either within 0.6 ms is a vote for that
 * standard, anything else (a missed V-sync, interference) clears the votes. Three agreeing
 * fields that disagree with the current standard switch it; the switch makes the next V-sync
 * count wherever the old line clock stands, so the new standard starts on a field boundary. */
#define RK_STD_VOTES 3
static void rk_std_from_field_length(fm_cvbs_demod_t *d, float fs)
{
    uint64_t now = g_st.vp_samp;
    float dt = g_st.std_vs_samp ? (float)(now - g_st.std_vs_samp) / fs : 0.0f;
    if (g_st.std_vs_samp && dt < 0.010f) return;        /* the same train, or a stray pulse */
    g_st.std_vs_samp = now;
    int cand = -1;
    if (dt > 0.016083f && dt < 0.017283f) cand = CVBS_STD_NTSC;
    else if (dt > 0.0194f && dt < 0.0206f) cand = CVBS_STD_PAL;
    if (cand < 0) { g_st.std_votes = 0; return; }
    g_st.std_votes = cand == g_st.std_cand ? g_st.std_votes + 1 : 1;
    g_st.std_cand = cand;
    if (g_st.std_votes < RK_STD_VOTES || cand == (int)d->detected_std) return;
    d->detected_std = (cvbs_std_t)cand;
    d->nom_line_samples = fs / (cand == CVBS_STD_PAL ? 15625.0f : 15734.2657f);
    d->out_h = cand == CVBS_STD_PAL ? 288 : 240;
    d->vsync_cooldown = 0;
    if (g_st.on) g_st.vs_miss = 2;
}

static void rk_cvbs_skip(fm_cvbs_demod_t *d, uint32_t n)
{
    g_st.vp_samp += (uint64_t)n;
    g_st.vp_in_broad = 0;
    const int wrap = (d->detected_std == CVBS_STD_PAL) ? 313 : 263;
    float pos = d->line_pos + (float)n;
    int lines = (int)(pos / d->nom_line_samples);
    d->line_pos = pos - (float)lines * d->nom_line_samples;
    d->cur_line += lines;
    while (d->cur_line >= wrap) {
        d->cur_line -= wrap;
        if (g_st.on) {
            d->frames_completed++;
            g_st.vs_miss++;
            if (g_st.render && g_st.rendered_lines >= 60u) {
                rk_field_shed();
            } else {
                g_st.last_rendered = 0;
                g_st.rendered_lines = 0;
            }
        }
    }
    d->vsync_cooldown = d->vsync_cooldown > lines ? d->vsync_cooldown - lines : 0;
    d->line_len = 0;
    g_st.line_start = g_st.vp_samp;
    d->in_sync = 0;
    d->sync_int = 0.0f;
    d->sync_run = 0;
    if (lines > 8) {
        d->hsync_locked = 0;
        d->sync_thr_locked = 0.0f;
        d->missed_hsync = 0;
    }
    d->prev_i = 0;
    d->prev_q = 0;
}

/* ---- Phase C2: the sync stage at 3.84 MS/s ----
 *
 * The float sync (removed in C4) ran a 450 kHz low-pass, a level tracker and a leaky pulse
 * integrator on every one of the 15.36 M samples a second. Here each block's FM_S8 bytes become Q12 radians once (the
 * same declick), every 4 samples are averaged (a boxcar: the group, at 3.84 MS/s) and the same
 * state machine runs on the groups in integer arithmetic: the sync low-pass at the group rate
 * (the same pole over the same time), the levels (the same time constants), the threshold (the
 * locked 50 % sync/blank point or 14.5 % of the span), the integrator in full-rate units (+4 for
 * a group under the threshold, -8 over), the flywheel, the broad-pulse V-sync check and the
 * field-length standard vote. The H-sync edge is where the filtered groups cross the threshold,
 * interpolated between the two groups and moved back by the filter delay (RK_FS_DELAY), so it is
 * finer than the 4-sample group. Groups are counted from the stream start or the last gap; a
 * group a job boundary cuts waits for the next job, so jobs can end anywhere (#21 F11). */
#define RK_FS_RING  4096u            /* groups kept for the line level windows (~4.3 ms) */
#define RK_FS_DELAY 3.15f            /* full-rate samples: the float path's edge (calibrated) */
static struct {
    int32_t sl, prev_sl;             /* sync low-pass, Q12 */
    int32_t slev, wlev;              /* sync tip and white, Q20 */
    int32_t init;                    /* level warm-up groups */
    int32_t a4;                      /* the 450 kHz pole at the group rate, Q15 */
    int32_t run;                     /* the pulse integrator, full-rate samples */
    uint64_t edge;                   /* stream index of the current run's threshold crossing,
                                      * rounded: integer, as a float loses whole samples past
                                      * 2^24 (~1.1 s) and its round-up could pass `now` */
    int16_t tail[3];                 /* samples of a group a job boundary cut */
    unsigned ntail;
    int32_t last;                    /* declick: the last good Q12 value */
    int16_t ring[RK_FS_RING];        /* group means: group k covers base + 4k .. base + 4k + 3 */
    uint64_t base;                   /* stream index of group 0 (the stream start or a gap's end) */
    uint32_t groups;                 /* groups since base */
    int rebase;                      /* a gap: base moves to the next group */
    float thr_f;                     /* d->sync_thr_locked the Q12 copy was made from */
    int32_t thr_q;
    /* per standard (rk_fs_consts): the float path's limits, in samples */
    float k_nom, k_fly, k_ph_lock, k_ph_free, k_vp_lo, k_vp_hi;
    int32_t k_min_hsync, k_broad, k_rearm, k_train;
    uint32_t k_fs;
} g_fs = { .a4 = 0, .rebase = 1 };
#define RK_FS_CHUNK (4u * 32736u)   /* samples the sync stage takes per call (4 blocks) */
static int16_t g_fs_q[RK_FS_CHUNK + 4];

/* Mean of the group means whose 4 samples lie in [from, to), in radians. */
static float rk_fs_mean(uint64_t from, uint64_t to, float fallback)
{
    if (g_fs.rebase || to <= from || to < g_fs.base + 4u) return fallback;
    uint64_t k0 = from > g_fs.base ? (from - g_fs.base + 3u) >> 2 : 0u;
    uint64_t k1 = (to - g_fs.base) >> 2;
    if (k1 > g_fs.groups) k1 = g_fs.groups;
    if (g_fs.groups > RK_FS_RING && k0 < g_fs.groups - RK_FS_RING) k0 = g_fs.groups - RK_FS_RING;
    if (k0 >= k1) return fallback;
    int32_t sum = 0;
    for (uint64_t k = k0; k < k1; k++) sum += g_fs.ring[k & (RK_FS_RING - 1u)];
    return (float)sum / (4096.0f * (float)(k1 - k0));
}

static void rk_fs_reset(void)
{
    g_fs.rebase = 1;
    g_fs.ntail = 0;
    g_fs.last = 0;
    g_fs.run = 0;
}

/* FM_S8 -> Q12 radians with the declick (the pixel stage's conversion). */
static void rk_fx_q12(const uint8_t *src, int16_t *dst, int cnt, int32_t sgn, int declick, int32_t *lastp)
{
    int j = 0;
#if RK_NEON
    for (; j + 8 <= cnt; j += 8) {
        int16x8_t c = vmovl_s8(vld1_s8((const int8_t *)src + j));
        int32x4_t l = vmull_n_s16(vget_low_s16(c), (int16_t)sgn), h = vmull_high_n_s16(c, (int16_t)sgn);
        vst1q_s16(dst + j, vcombine_s16(vrshrn_n_s32(l, 8), vrshrn_n_s32(h, 8)));
    }
#endif
    for (; j < cnt; j++) dst[j] = (int16_t)(((int8_t)src[j] * sgn + 128) >> 8);
    if (!declick || TX.first_click > 255) {
        if (cnt) *lastp = dst[cnt - 1];
        return;
    }
    int32_t last = *lastp;
    j = 0;
#if RK_NEON
    const uint8x16_t thr = vdupq_n_u8((uint8_t)TX.first_click);
    for (; j + 16 <= cnt; j += 16) {
        uint8x16_t mag = vreinterpretq_u8_s8(vabsq_s8(vld1q_s8((const int8_t *)src + j)));
        if (vmaxvq_u8(vcgeq_u8(mag, thr)) == 0) {
            last = dst[j + 15];
            continue;
        }
        for (int t = j; t < j + 16; t++) {
            if (TX.clk[src[t]]) dst[t] = (int16_t)last;
            else last = dst[t];
        }
    }
#endif
    for (; j < cnt; j++) {
        if (TX.clk[src[j]]) dst[j] = (int16_t)last;
        else last = dst[j];
    }
    *lastp = last;
}

/* The float path's limits for this rate and line length (they change with the standard). */
static void rk_fs_consts(const fm_cvbs_demod_t *d)
{
    if (g_fs.k_nom == d->nom_line_samples && g_fs.k_fs == d->sample_rate_hz) return;
    const float fs = (float)d->sample_rate_hz, nom = d->nom_line_samples;
    g_fs.k_nom = nom;
    g_fs.k_fs = d->sample_rate_hz;
    g_fs.k_fly = nom * 1.06f;
    g_fs.k_ph_lock = nom * 0.78f;
    g_fs.k_ph_free = nom * 0.55f;
    g_fs.k_vp_lo = nom * 0.35f;
    g_fs.k_vp_hi = nom * 1.65f;
    g_fs.k_min_hsync = (int)(fs * 2.0e-6f);
    g_fs.k_broad = (int)(fs * 13.5e-6f);
    g_fs.k_rearm = (int)(fs * 9.0e-6f);
    g_fs.k_train = (int)(fs * 32.0e-6f);
}

/* A line ends at stream index end: hand it to the pixel stage. */
static void rk_fs_line(fm_cvbs_demod_t *d, uint64_t end)
{
    uint64_t len = end > g_st.line_start ? end - g_st.line_start : 0u;
    if (len > 2048u) len = 2048u;
    rk_line_begin_at(d, (int)len);
}

/* The sync low-pass and the level trackers for one group; returns the slice threshold. All
 * state in the caller's locals (rk_fs_groups keeps them in registers). */
static inline int32_t rk_fs_filter(int32_t x, int32_t *slp, int32_t *slevp, int32_t *wlevp, int32_t a4,
                                   int32_t thr_lock)
{
    int32_t sl = *slp + (((x - *slp) * a4 + 16384) >> 15);
    *slp = sl;
    const int32_t vs20 = sl * 256;
    int32_t slev = *slevp, wlev = *wlevp;
    /* levels: the float path's per-sample constants over 4 samples (Q24) */
    if (__builtin_expect(g_fs.init < 32, 0)) {
        if (g_fs.init == 0) {
            slev = vs20;
            wlev = vs20 + (int32_t)(0.2f * 1048576.0f);
        } else {
            if (vs20 < slev) slev = vs20;
            if (vs20 > wlev) wlev = vs20;
        }
        g_fs.init++;
    } else {
        int64_t ds = vs20 - slev;
        if (ds < -367002) ds = -367002;                       /* -0.35 rad, Q20 */
        slev += (int32_t)((ds * (vs20 < slev ? 1924460 : 2013)) >> 24);
        int64_t dw = vs20 - wlev;
        if (dw > 367002) dw = 367002;
        wlev += (int32_t)((dw * (vs20 > wlev ? 984155 : 1342)) >> 24);
    }
    *slevp = slev;
    *wlevp = wlev;
    if (thr_lock != INT32_MIN) return thr_lock;
    int32_t span = wlev - slev;
    if (span < 83886) span = 83886;                           /* 0.08 rad */
    return (int32_t)(((int64_t)slev + (((int64_t)span * 9503) >> 16)) >> 8);
}

/* The locked 50 % sync/blank threshold in Q12, or INT32_MIN when the tracked one applies. */
static inline int32_t rk_fs_thr_lock(const fm_cvbs_demod_t *d)
{
    if (!d->hsync_locked || d->sync_thr_locked == 0.0f) return INT32_MIN;
    if (d->sync_thr_locked != g_fs.thr_f) {
        g_fs.thr_f = d->sync_thr_locked;
        g_fs.thr_q = rk_fx_round(d->sync_thr_locked * 4096.0f);
    }
    return g_fs.thr_q;
}

/* The rest of one group, after rk_fs_filter (g_fs.sl, prev_sl, slev, wlev and g_st.vp_samp
 * already advanced): the pulse integrator, H-sync, V-sync and the flywheel. */
static void rk_fs_event(fm_cvbs_demod_t *d, int32_t thr)
{
    const uint64_t now = g_st.vp_samp;
    const int32_t vs = g_fs.sl;

    if (vs < thr) {
        if (g_fs.run == 0) {
            /* the run starts: where the filtered groups crossed the threshold */
            float t = 1.0f;
            if (g_fs.prev_sl > thr && g_fs.prev_sl != vs)
                t = (float)(g_fs.prev_sl - thr) / (float)(g_fs.prev_sl - vs);
            /* the crossing relative to now - 4, rounded to the nearest sample (floor of +0.5) */
            const float rel = 4.0f * t - 2.5f - RK_FS_DELAY + 0.5f;
            int32_t k = (int32_t)rel;
            if ((float)k > rel) k--;
            const uint64_t back = (uint64_t)(4 - k);   /* rel in -5.15..-1.15: back 6..10 */
            g_fs.edge = now >= back ? now - back : 0u;
        }
        g_fs.run += 4;
        d->sync_run = g_fs.run;
        if (!d->in_sync && g_fs.run >= g_fs.k_min_hsync) {
            d->in_sync = 1;
            int min_phase_ok = d->line_pos > (d->hsync_locked ? g_fs.k_ph_lock : g_fs.k_ph_free);
            uint64_t edge = g_fs.edge;
            if (edge < g_st.line_start) edge = g_st.line_start;
            if (edge > now) edge = now;
            if (min_phase_ok) {
                g_st.last_edge_samp = edge;
                g_st.last_edge_valid = 1;
                d->sync_level = (float)g_fs.slev * (1.0f / 1048576.0f);
                d->white_level = (float)g_fs.wlev * (1.0f / 1048576.0f);
                if (d->hsync_locked && g_st.render) rk_fs_line(d, edge);
                g_st.line_start = edge;
                d->line_pos = (float)(now - edge) - 4.0f;     /* +4 below */
                d->cur_line++;
                if (g_st.on && d->cur_line >= (d->detected_std == CVBS_STD_PAL ? 313 : 263)) {
                    d->cur_line = 0;
                    g_st.vs_miss++;
                    d->frames_completed++;
                    rk_field_shed();
                }
                d->hsync_count++;
                d->hsync_locked = 1;
                d->missed_hsync = 0;
                if (d->vsync_cooldown > 0) d->vsync_cooldown--;
            } else if (!d->hsync_locked) {
                d->line_pos = (float)(now - edge) - 4.0f;     /* re-phase the flywheel (RECKED FIX) */
            }
        }
        int vsync_hit = (g_fs.run >= g_fs.k_train);
        if (!g_st.vp_in_broad && g_fs.run >= g_fs.k_broad) {
            g_st.vp_in_broad = 1;
            uint64_t p0 = now >= (uint64_t)g_fs.run ? now - (uint64_t)g_fs.run : 0u;
            if (g_st.vp_armed && p0 > g_st.last_vp_start) {
                float dt = (float)(p0 - g_st.last_vp_start);
                if (dt >= g_fs.k_vp_lo && dt <= g_fs.k_vp_hi) vsync_hit = 1;
            }
            g_st.last_vp_start = p0;
            g_st.vp_armed = 1;
        }
        if (vsync_hit && d->force_std == CVBS_STD_AUTO) {
            const float fs = (float)d->sample_rate_hz;
            rk_std_from_field_length(d, fs);
            rk_fs_consts(d);
        }
        if (vsync_hit && d->vsync_cooldown == 0 &&
            (!g_st.on || g_st.vs_miss >= 2 ||
             d->cur_line >= (d->detected_std == CVBS_STD_PAL ? 312 : 262) - 12)) {
            if (g_st.on) { g_st.synced = 1; g_st.vs_miss = 0; }
            d->vsync_count++;
            d->lines_last_field = d->cur_line;
            if (d->force_std == CVBS_STD_AUTO && d->cur_line > 200 && d->cur_line < 350) {
                const float fs = (float)d->sample_rate_hz;
                if (d->cur_line > 285) {
                    d->detected_std = CVBS_STD_PAL;
                    d->nom_line_samples = fs / 15625.0f;
                    d->out_h = 288;
                } else {
                    d->detected_std = CVBS_STD_NTSC;
                    d->nom_line_samples = fs / 15734.2657f;
                    d->out_h = 240;
                }
            }
            if (d->cur_line > 100) {
                d->frames_completed++;
                rk_field_shed();
            }
            d->cur_line = 0;
            d->vsync_cooldown = 180;
            rk_fs_consts(d);
        }
    } else {
        g_fs.run -= 8;
        if (g_fs.run <= 0) {
            g_fs.run = 0;
            d->in_sync = 0;
            g_st.vp_in_broad = 0;
        } else if (g_fs.run < g_fs.k_rearm) {
            g_st.vp_in_broad = 0;
        }
        d->sync_run = g_fs.run;
    }
    d->sync_int = (float)g_fs.run;

    /* the flywheel: a line without an H-sync ends at 1.06 lines */
    d->line_pos += 4.0f;
    if (d->line_pos >= g_fs.k_fly) {
        g_st.last_edge_valid = 0;
        d->sync_level = (float)g_fs.slev * (1.0f / 1048576.0f);
        d->white_level = (float)g_fs.wlev * (1.0f / 1048576.0f);
        if (g_st.render) rk_fs_line(d, now);
        g_st.line_start = now;
        d->line_pos -= d->nom_line_samples;
        d->cur_line++;
        d->missed_hsync++;
        if (d->missed_hsync >= 10) {
            d->hsync_locked = 0;
            d->sync_thr_locked = 0.0f;
        }
        if (d->vsync_cooldown > 0) d->vsync_cooldown--;
        if (d->cur_line >= (d->detected_std == CVBS_STD_PAL ? 313 : 263)) {
            d->cur_line = 0;
            if (g_st.on) g_st.vs_miss++;
            d->frames_completed++;
            rk_field_shed();
        }
    }
}

/* ng groups of 4 Q12 samples. The common group (no pulse running, above the threshold, the
 * flywheel not due) only filters and counts; anything else goes through rk_fs_event. */
static void rk_fs_groups(fm_cvbs_demod_t *d, const int16_t *q, uint32_t ng)
{
    int32_t sl = g_fs.sl, slev = g_fs.slev, wlev = g_fs.wlev;
    const int32_t a4 = g_fs.a4;
    int32_t thr_lock = rk_fs_thr_lock(d);
    float line_pos = d->line_pos;
    float fly = g_fs.k_fly - 4.0f;
    uint32_t gi = g_fs.groups;
    uint64_t vp = g_st.vp_samp;
    int quiet = g_fs.run == 0;
    for (uint32_t i = 0; i < ng; i++, q += 4) {
        const int32_t x = (q[0] + q[1] + q[2] + q[3] + 2) >> 2;
        g_fs.ring[gi++ & (RK_FS_RING - 1u)] = (int16_t)x;
        vp += 4u;
        const int32_t prev = sl;
        const int32_t thr = rk_fs_filter(x, &sl, &slev, &wlev, a4, thr_lock);
        if (quiet && sl >= thr && line_pos < fly) {
            line_pos += 4.0f;
            continue;
        }
        g_fs.sl = sl;
        g_fs.prev_sl = prev;
        g_fs.slev = slev;
        g_fs.wlev = wlev;
        g_fs.groups = gi;
        g_st.vp_samp = vp;
        d->line_pos = line_pos;
        rk_fs_event(d, thr);
        line_pos = d->line_pos;
        thr_lock = rk_fs_thr_lock(d);
        fly = g_fs.k_fly - 4.0f;   /* the standard can change */
        quiet = g_fs.run == 0;
    }
    g_fs.sl = sl;
    g_fs.slev = slev;
    g_fs.wlev = wlev;
    g_fs.groups = gi;
    g_st.vp_samp = vp;
    d->line_pos = line_pos;
}

/* A job's FM_S8 bytes through the C2 sync stage. */
static void rk_fs_run(fm_cvbs_demod_t *d, const uint8_t *p, uint32_t n)
{
    uint64_t t0 = rk_tick();
    rk_fx_tables(d, d->sample_rate_hz, d->detected_std == CVBS_STD_PAL);
    if (!g_fs.a4) {
        const float pole = 1.0f - d->sync_lpf_alpha;
        g_fs.a4 = rk_fx_round((1.0f - pole * pole * pole * pole) * 32768.0f);
    }
    rk_fx_q12(p, g_fs_q, (int)n, d->invert_fm ? -25939 : 25939, g_st.declick, &g_fs.last);
    rk_prof_add(RK_CVBS_PROF_FM, rk_tick() - t0);
    uint64_t td = rk_tick();
    uint64_t decode_before = g_decode_ticks, scale_before = g_scale_ticks, wait_before = g_wait_ticks;
    if (g_fs.rebase) {   /* the stream start or a gap: the ring starts again here */
        g_fs.rebase = 0;
        g_fs.base = g_st.vp_samp;
        g_fs.groups = 0;
    }
    rk_fs_consts(d);
    uint32_t k = 0;
    if (g_fs.ntail) {
        int16_t grp[4];
        unsigned t = g_fs.ntail;
        for (unsigned i = 0; i < t; i++) grp[i] = g_fs.tail[i];
        while (t < 4u && k < n) grp[t++] = g_fs_q[k++];
        if (t < 4u) {
            for (unsigned i = g_fs.ntail; i < t; i++) g_fs.tail[i] = grp[i];
            g_fs.ntail = t;
            return;
        }
        g_fs.ntail = 0;
        rk_fs_groups(d, grp, 1);
    }
    rk_fs_groups(d, g_fs_q + k, (n - k) / 4u);
    k += (n - k) & ~3u;
    for (; k < n; k++) g_fs.tail[g_fs.ntail++] = g_fs_q[k];
    uint64_t total = rk_tick() - td;
    rk_prof_add(RK_CVBS_PROF_SYNC, total - (g_decode_ticks - decode_before) - (g_scale_ticks - scale_before) -
                                       (g_wait_ticks - wait_before));
}

/* ---- RECKED STREAM: the continuous stream (rk_cvbs_stream.h) ---- */
void rk_cvbs_stream_begin(fm_cvbs_demod_t *d)
{
    rk_cvbs_decode_drain();   /* queued lines belong to the stream that ends here */
    __builtin_memset(&g_acc, 0, sizeof(g_acc));   /* the colour killer's votes and the ACC mean */
    g_st.behind = 0;
    g_st.render = 1;
    g_st.last_rendered = 1;
    g_st.skip_run = 0;
    g_st.rendered_lines = 0;
    g_st.vp_samp = 0;
    g_st.last_vp_start = 0;
    g_st.vp_armed = 0;
    g_st.vp_in_broad = 0;
    g_st.last_edge_samp = 0;
    g_st.last_edge_valid = 0;
    g_st.std_vs_samp = 0;
    g_st.std_votes = 0;
    rk_fs_reset();
    g_fs.init = 0;
    rk_feed_forget();
    g_st.on = 1;
    g_st.synced = 0;
    g_st.vs_miss = 99;
    d->hsync_locked = 0;
    d->sync_thr_locked = 0.0f;
    d->missed_hsync = 0;
    d->line_pos = 0.0f;
    d->line_len = 0;
    g_st.line_start = 0;
    g_st.hist_w = 0;
    g_st.hist_valid = 0;
    d->in_sync = 0;
    d->sync_int = 0.0f;
    d->sync_run = 0;
    d->vsync_cooldown = 0;
    d->cur_line = 0;
}

int rk_cvbs_stream_synced(void)
{
    return g_st.on && g_st.synced;
}

/* ---- Phase C3: the caller's blocks are the history (rk_cvbs_feed) ----
 *
 * The sync stage runs on each block where the caller received it, and the pixel stage reads a
 * line's bytes from the blocks by pointer: no job copy, no history copy. g_fmap lists the blocks
 * fed since the stream start, by stream sample index; a block is released (rk_cvbs_feed_released)
 * once the line in progress and every queued line start after it. Only the sync thread writes
 * the map; the decode thread reads entries no queued line can have released. */
#define RK_FEED_MAP 64u
static struct rk_fmap { uint64_t start; uint32_t n; const uint8_t *p; } g_fmap[RK_FEED_MAP];
static uint32_t g_fmap_w, g_fmap_r;   /* blocks fed / released (free-running) */

static void rk_feed_forget(void)
{
    __atomic_store_n(&g_fmap_r, g_fmap_w, __ATOMIC_SEQ_CST);
}

static const uint8_t *rk_feed_bytes(uint64_t a0, int cnt, uint8_t *buf)
{
    const uint32_t w = __atomic_load_n(&g_fmap_w, __ATOMIC_ACQUIRE);
    const uint32_t r = __atomic_load_n(&g_fmap_r, __ATOMIC_ACQUIRE);
    uint32_t k = w;
    while (k != r && g_fmap[(k - 1u) % RK_FEED_MAP].start > a0) k--;   /* newest at or before a0 */
    int got = 0;
    for (k = k != r ? k - 1u : w; k != w && got < cnt; k++) {
        const struct rk_fmap *b = &g_fmap[k % RK_FEED_MAP];
        uint64_t at = a0 + (uint64_t)got;
        if (at < b->start || at >= b->start + b->n) break;   /* not there: a bug, see below */
        uint32_t off = (uint32_t)(at - b->start), take = b->n - off;
        if (take > (uint32_t)(cnt - got)) take = (uint32_t)(cnt - got);
        if (!got && take == (uint32_t)cnt) return b->p + off;   /* inside one block */
        __builtin_memcpy(buf + got, b->p + off, take);
        got += (int)take;
    }
    /* Lines never reach past the sync stage or before a gap, so this does not happen; if it
     * did, the missing bytes read as 0 (blank-ish) rather than another block's memory. */
    if (got < cnt) __builtin_memset(buf + got, 0, (unsigned long)(cnt - got));
    return buf;
}

/* The first stream sample a line still needs: the one in progress and the oldest queued. */
static uint64_t rk_feed_need(void)
{
    uint64_t need = g_st.line_start;
    uint32_t r = __atomic_load_n(&g_lq.r, __ATOMIC_SEQ_CST);
    if (r != g_lq.w) {
        const struct rk_line_rec *o = &g_lq.rec[r % RK_LQ_N];
        if (o->start < need) need = o->start;
    }
    return need > RK_FX_WARM ? need - RK_FX_WARM : 0u;
}

uint32_t rk_cvbs_feed_released(void)
{
    const uint64_t need = rk_feed_need();
    uint32_t r = g_fmap_r;
    while (r != g_fmap_w) {
        const struct rk_fmap *b = &g_fmap[r % RK_FEED_MAP];
        if (b->start + b->n > need) break;
        r++;
    }
    __atomic_store_n(&g_fmap_r, r, __ATOMIC_RELEASE);
    return r;
}

uint32_t rk_cvbs_feed_count(void) { return g_fmap_w; }

int rk_cvbs_feed(fm_cvbs_demod_t *d, const uint8_t *p, uint32_t n, int begin, uint32_t gap)
{
    int f0 = d->frames_completed;
    if (begin || !g_st.on) {
        rk_cvbs_stream_begin(d);
    } else if (gap) {
        uint32_t tail = g_fs.ntail;   /* a cut group is dropped with the gap */
        rk_fs_reset();
        rk_cvbs_skip(d, gap + tail);
        g_st.hist_w += gap;
        g_st.hist_valid = g_st.hist_w;
    }
    if (n) {
        /* room in the map: lines still queued may need the oldest block */
        while (g_fmap_w - rk_cvbs_feed_released() >= RK_FEED_MAP) {
            uint32_t r = __atomic_load_n(&g_lq.r, __ATOMIC_SEQ_CST);
            if (r == g_lq.w) break;   /* only the line in progress: a block shorter than a line */
            if (g_lq.mode == 1) rk_lq_run_one();
            else rk_lq_sleep_sync(r);
        }
        if (g_fmap_w - g_fmap_r >= RK_FEED_MAP) {
            /* one line spans the whole map (tiny blocks): end it here as at a gap */
            rk_cvbs_skip(d, g_fs.ntail);
            rk_fs_reset();
            g_st.hist_valid = g_st.hist_w;
            rk_cvbs_feed_released();
        }
        struct rk_fmap *b = &g_fmap[g_fmap_w % RK_FEED_MAP];
        b->start = g_st.hist_w;
        b->n = n;
        b->p = p;
        __atomic_store_n(&g_fmap_w, g_fmap_w + 1u, __ATOMIC_RELEASE);
        g_st.hist_w += n;
        for (uint32_t at = 0; at < n; at += RK_FS_CHUNK)   /* g_fs_q holds RK_FS_CHUNK samples */
            rk_fs_run(d, p + at, n - at < RK_FS_CHUNK ? n - at : RK_FS_CHUNK);
    }
    if (d->frames_completed != (uint32_t)f0) rk_cvbs_decode_drain();
    rk_cvbs_feed_released();
    return d->frames_completed - f0;
}

void rk_cvbs_feed_flush(fm_cvbs_demod_t *d)
{
    rk_cvbs_decode_drain();
    if (g_st.on) {
        rk_cvbs_skip(d, g_fs.ntail);   /* the line in progress ends here, as at a gap */
        rk_fs_reset();
        g_st.hist_valid = g_st.hist_w;
    }
    rk_feed_forget();
}

void rk_cvbs_stream_declick(int on)
{
    g_st.declick = on;
}

void rk_cvbs_stream_tune(float click_rad)
{
    g_st.click_rad = click_rad;
}

void rk_cvbs_set_load(int behind)
{
    g_st.behind = behind ? 1 : 0;
}

int rk_cvbs_last_rendered(void)
{
    return g_st.last_rendered;
}

unsigned rk_cvbs_fields_skipped(void)
{
    return g_st.fields_skipped;
}

int rk_cvbs_last_line_edge(uint64_t *out_sample)
{
    if (!g_st.last_edge_valid) return 0;
    if (out_sample) *out_sample = g_st.last_edge_samp;
    return 1;
}
