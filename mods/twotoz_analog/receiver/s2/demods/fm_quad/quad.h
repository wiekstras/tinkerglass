#ifndef QUAD_H
#define QUAD_H

#include <stdint.h>

/* The quad path's record format is a build choice (the hook's ITCM holds one of them):
 * IQ16 words by default, native IQ8X4 with -DRK_QUAD_IQ8X4 (Phase D). QUAD_ALL builds both
 * (host tests, qemu checks). quad_fm.S repeats this condition. */
#if !defined(RK_CLASSIC_ONLY) && (defined(QUAD_ALL) || !defined(RK_QUAD_IQ8X4))
#define QUAD_IQ16 1
#endif
#if !defined(RK_CLASSIC_ONLY) && (defined(QUAD_ALL) || defined(RK_QUAD_IQ8X4))
#define QUAD_IQ8 1
#endif

enum { QUAD_BLOCK = 1024, QUAD_LUT_BITS = 6 };

struct quad_state {
    uint32_t previous;
    uint32_t weights[4];
};

/* Each sample starts with four synchronous words, signed I low and signed Q high.
 * The stride is four words, or eight with a duplicated record. Reset state
 * to zero at stream start and after discontinuities. Samples and position
 * are multiples of four. Returns the sum of sampled powers. */
uint64_t quad_ring(struct quad_state *state, const uint32_t *ring, unsigned ring_n,
                   unsigned *position, uint8_t *fm, unsigned samples, unsigned stride_words);

void quad_fm(const uint32_t *iq, uint8_t *fm, unsigned n,
             const uint32_t weights[4], uint32_t *previous);

void quad_fm_dup(const uint32_t *iq, uint8_t *fm, unsigned n,
                 const uint32_t weights[4], uint32_t *previous);

/* IQ8X4 (Phase D, g3_1600 only): four chains of native signed 8-bit I/Q, one 8-byte record
 * per sample instant at bw=4 (16 bytes at bw=5: stride 4 words, two samples of which the
 * kernel uses the first). Byte order chain a's I in byte 2a, Q in byte 2a + 1: reported by
 * upstream tinkerglass (IQP_FMT_IQ8X4, fw 1600, 2026-12-09), not yet seen on our unit.
 * quad8_layout_matches is the gate that rejects anything else seen so far (IQ16 words). */
enum { QUAD8_RECORD_BYTES = 8 };

uint64_t quad8_ring(struct quad_state *state, const uint32_t *ring, unsigned ring_n,
                    unsigned *position, uint8_t *fm, unsigned samples, unsigned stride_words);

uint32_t quad8_weights(struct quad_state *state, const uint32_t *rec,
                       unsigned samples, unsigned stride_words);

/* The dump engine's 8-bit samples are the 16-bit ones >> 4, rounded down: each byte sits about
 * 0.47 LSB low (upstream tinkerglass mods/analog view/view.c, measured on recordings
 * 2026-12-10; reported by another implementation). quad8_weights adds it back to its probes and
 * quad8_lanes turns it into one packed correction per block (lanes[4]). In 1/256 LSB; 0 = off. */
#define QUAD8_BIAS_Q8 120   /* 0.47 LSB */
#ifdef QUAD8_BIAS_TUNABLE   /* host and qemu tests: a variable; the hook: a constant (no .data) */
extern int32_t quad8_bias_q8;
#else
#define quad8_bias_q8 QUAD8_BIAS_Q8
#endif

/* Regroup per-chain weights (wI | wQ << 16) into the kernel's lane pairs:
 * {wI0|wI1, wQ0|wQ1, wI2|wI3, wQ2|wQ3}, and lanes[4] = the bias correction of the combined
 * sample at the kernel's output scale (Im << 16 | Re, added with saturation). */
void quad8_lanes(const uint32_t weights[4], uint32_t lanes[5]);

/* out = phase step of sum_a x_a * w_a (complex), x_a from the int8 record, same output
 * scale and discriminator as quad_fm. */
void quad8_fm(const uint32_t *rec, uint8_t *fm, unsigned n,
              const uint32_t lanes[5], uint32_t *previous);
void quad8_fm_dup(const uint32_t *rec, uint8_t *fm, unsigned n,
                  const uint32_t lanes[5], uint32_t *previous);

unsigned quad8_stride_from_rate(uint32_t bytes, unsigned ms);
unsigned quad8_stride_from_cycles(uint32_t bytes, uint32_t cycles, uint32_t cpt);
int quad8_layout_matches(const uint32_t *buffer, unsigned stride_words);

/* Per-block estimator. Exposed for benchmarks and scalar reference tests. */
uint32_t quad_weights(struct quad_state *state, const uint32_t *iq,
                      unsigned samples, unsigned stride_words);
struct classic_state {
    uint32_t previous;
    unsigned antenna;
};

struct classic4_state {
    uint32_t previous;
    uint32_t p[4];
    uint32_t last_ticks[4];
    uint8_t  antenna;
    uint8_t  lane;
    uint8_t  stay;
    uint8_t  started;
    uint32_t lane_known;
    uint32_t switches;
};

uint64_t classic_ring(struct classic_state *state, const uint32_t *ring, unsigned ring_n,
                      unsigned *position, uint8_t *fm, unsigned samples, unsigned stride_words);

unsigned classic4_select(struct classic4_state *state, const uint32_t ticks[4],
                         const uint32_t power[4]);

uint64_t classic4_ring(struct classic4_state *state, const uint32_t *ring, unsigned ring_n,
                       unsigned *position, uint8_t *fm, unsigned samples, unsigned wsel);

enum { QUAD_LAYOUT_RECORDS = 64 };
unsigned quad_stride_from_rate(uint32_t bytes, unsigned ms);
unsigned quad_stride_from_cycles(uint32_t bytes, uint32_t cycles, uint32_t cpt);
int quad_layout_matches(const uint32_t *buffer, unsigned stride_words);

extern const uint8_t quad_angle[1 << (2 * QUAD_LUT_BITS)];

#endif
