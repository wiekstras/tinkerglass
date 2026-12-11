#include "quad.h"

static inline int32_t i_part(uint32_t word) { return (int16_t)word; }
static inline int32_t q_part(uint32_t word) { return (int16_t)(word >> 16); }

#ifndef RK_CLASSIC_ONLY
static inline uint32_t pack(int32_t i, int32_t q)
{
    return (uint32_t)(uint16_t)i | ((uint32_t)(uint16_t)q << 16);
}

#endif

static inline uint32_t abs32(int32_t x)
{
    return (uint32_t)(x < 0 ? -x : x);
}

#ifndef RK_CLASSIC_ONLY
static inline int32_t dot(uint32_t a, uint32_t b)
{
#if defined(__ARM_FEATURE_DSP)
    int32_t result;
    __asm__("smuad %0, %1, %2" : "=r"(result) : "r"(a), "r"(b));
    return result;
#else
    return i_part(a) * i_part(b) + q_part(a) * q_part(b);
#endif
}

static inline int32_t cross(uint32_t a, uint32_t b)
{
#if defined(__ARM_FEATURE_DSP)
    int32_t result;
    __asm__("smusdx %0, %1, %2" : "=r"(result) : "r"(a), "r"(b));
    return result;
#else
    return i_part(a) * q_part(b) - q_part(a) * i_part(b);
#endif
}

#endif

/* The input is below 2^25. Newton steps start from a power-of-two ceiling. */
static uint32_t root(uint32_t value)
{
    if (!value)
        return 0;
    uint32_t x = 1u << ((33u - (unsigned)__builtin_clz(value)) >> 1);
    for (;;) {
        uint32_t next = (x + value / x) >> 1;
        if (next >= x)
            return x;
        x = next;
    }
}

#ifndef RK_CLASSIC_ONLY
enum { QUAD_POINTS = 32 };

static uint32_t quad_weights_probes(struct quad_state *state, uint32_t probes[QUAD_POINTS][4],
                                    uint32_t peak_input);

static uint32_t quad_seed(struct quad_state *state)
{
    if (!(state->weights[0] | state->weights[1] | state->weights[2] | state->weights[3]))
        state->weights[0] = 8192;
    return 0;
}

#ifdef QUAD_IQ16
uint32_t quad_weights(struct quad_state *state, const uint32_t *iq,
                      unsigned samples, unsigned stride_words)
{
    enum { POINTS = QUAD_POINTS };
    if (samples < POINTS)
        return quad_seed(state);

    uint32_t probes[POINTS][4];
    uint32_t peak_input = 0;
    unsigned interval = samples / POINTS;
    unsigned step = interval * stride_words;
    const uint32_t *sample = iq + (interval / 2) * stride_words;
    for (unsigned k = 0; k < POINTS; ++k) {
        for (unsigned a = 0; a < 4; ++a) {
            uint32_t word = sample[k * step + a];
            int32_t i = i_part(word), q = q_part(word);
            probes[k][a] = word;
            peak_input |= (uint32_t)((i ^ (i >> 31)) | (q ^ (q >> 31)));
        }
    }
    return quad_weights_probes(state, probes, peak_input);
}

#endif

#ifdef QUAD_IQ8
/* IQ8X4 (Phase D): one 8-byte record per sample instant, chain a's I in byte 2a and its Q
 * in byte 2a + 1 (QUAD8_* in quad.h). The probes are widened to the IQ16 scale (value << 8),
 * so the estimator below, its fixed-point ranges and the reported level are shared unchanged. */
#ifdef QUAD8_BIAS_TUNABLE
int32_t quad8_bias_q8 = QUAD8_BIAS_Q8;
#endif

uint32_t quad8_weights(struct quad_state *state, const uint32_t *rec,
                       unsigned samples, unsigned stride_words)
{
    enum { POINTS = QUAD_POINTS };
    if (samples < POINTS)
        return quad_seed(state);

    uint32_t probes[POINTS][4];
    uint32_t peak_input = 0;
    unsigned interval = samples / POINTS;
    unsigned step = interval * stride_words;
    const uint32_t *sample = rec + (interval / 2) * stride_words;
    for (unsigned k = 0; k < POINTS; ++k) {
        for (unsigned a = 0; a < 4; ++a) {
            uint32_t word = sample[k * step + (a >> 1)] >> (16u * (a & 1u));
            int32_t i = (int32_t)(int8_t)word * 256 + quad8_bias_q8;
            int32_t q = (int32_t)(int8_t)(word >> 8) * 256 + quad8_bias_q8;
            probes[k][a] = pack(i, q);
            peak_input |= (uint32_t)((i ^ (i >> 31)) | (q ^ (q >> 31)));
        }
    }
    return quad_weights_probes(state, probes, peak_input);
}

#endif

static uint32_t quad_weights_probes(struct quad_state *state, uint32_t probes[QUAD_POINTS][4],
                                    uint32_t peak_input)
{
    enum { POINTS = QUAD_POINTS };
    // Normalize sparsely sampled input before estimating envelope statistics.
    // Large and small ADC readings use the same fixed-point precision.
    unsigned gain_shift = (unsigned)__builtin_clz(peak_input | 1u) - 1;
    uint32_t power[4] = {0};
    uint32_t fourth[4] = {0};
    for (unsigned k = 0; k < POINTS; ++k) {
        for (unsigned a = 0; a < 4; ++a) {
            uint32_t word = probes[k][a];
            int32_t i = (int32_t)((uint32_t)i_part(word) << gain_shift) >> 21;
            int32_t q = (int32_t)((uint32_t)q_part(word) << gain_shift) >> 21;
            uint32_t reduced = pack(i, q);
            probes[k][a] = reduced;
            uint32_t envelope = (uint32_t)dot(reduced, reduced) >> 9;
            power[a] += envelope;
            fourth[a] += envelope * envelope;
        }
    }

    unsigned ref = 0;
    uint32_t best = 0;
    uint32_t signal[4], reciprocal[4];
    for (unsigned a = 0; a < 4; ++a) {
        uint32_t m2 = power[a] / POINTS;
        uint32_t m4 = fourth[a] / POINTS;
        uint32_t discriminant = 2 * m2 * m2;
        signal[a] = discriminant > m4 ? root(discriminant - m4) : 0;
        if (signal[a] > m2)
            signal[a] = m2;
        // A 1/32 power floor bounds the effect of envelope-estimation noise.
        uint32_t noise = m2 - signal[a] + (m2 >> 5) + 1;
        reciprocal[a] = 32768 / noise;
        uint32_t quality = signal[a] * reciprocal[a];
        if (quality > best) {
            best = quality;
            ref = a;
        }
    }
    unsigned level_ref = best ? ref : 0;
    if (!best)
        for (unsigned a = 1; a < 4; ++a)
            if (power[a] > power[level_ref])
                level_ref = a;
    unsigned level_shift = 2 * (gain_shift - 16u);
    uint32_t level = ((power[level_ref] / POINTS) << 19) >> level_shift;

    if (!best) {
        quad_seed(state);
        return level;
    }

    int32_t re[4] = {0, 0, 0, 0};
    int32_t im[4] = {0, 0, 0, 0};
    for (unsigned k = 0; k < POINTS; ++k) {
        uint32_t anchor = probes[k][ref];
        for (unsigned a = 0; a < 4; ++a) {
            re[a] += dot(probes[k][a], anchor);
            im[a] += cross(probes[k][a], anchor);
        }
    }

    // Scale correlation by inverse noise and downweight near-zero envelope SNR.
    // Products stay signed-32: correlations are reduced to at most 16384 first.
    re[ref] = (int32_t)(signal[ref] << 14); /* POINTS(32) << 9 */
    im[ref] = 0;
    uint32_t magnitude = 0;
    for (unsigned a = 0; a < 4; ++a) {
        uint32_t reliability = signal[a] * reciprocal[a];
        uint32_t gain = reliability < 8192 ? (reciprocal[a] * reliability) >> 13 : reciprocal[a];
        re[a] = (re[a] >> 11) * (int32_t)gain;
        im[a] = (im[a] >> 11) * (int32_t)gain;
        magnitude |= abs32(re[a]) | abs32(im[a]);
    }
    unsigned shrink = 21u - (unsigned)__builtin_clz(magnitude | 2048u);
    int32_t align_i = 0;
    int32_t align_q = 0;
    for (unsigned a = 0; a < 4; ++a) {
        re[a] >>= shrink;
        im[a] >>= shrink;
        uint32_t candidate = pack(re[a], im[a]);
        align_i += dot(candidate, state->weights[a]);
        align_q += cross(candidate, state->weights[a]);
    }
    uint32_t peak = abs32(align_i) | abs32(align_q);
    if (peak) {
        unsigned shift = 21u - (unsigned)__builtin_clz(peak | 2048u);
        align_i >>= shift;
        align_q >>= shift;
    } else {
        align_i = 1024;
    }

    // Keep the output phase consistent as the strongest antenna changes.
    uint32_t norm = 0;
    for (unsigned a = 0; a < 4; ++a) {
        int32_t real = re[a];
        int32_t imag = im[a];
        re[a] = (real * align_i - imag * align_q) >> 11;
        im[a] = (real * align_q + imag * align_i) >> 11;
        norm += abs32(re[a]) + abs32(im[a]);
    }
    if (!norm)
        return level;

    // Truncate magnitudes before restoring sign so sum(abs(weights)) <= 8192.
    uint32_t scale = (8192u << 16) / norm;
    for (unsigned a = 0; a < 4; ++a) {
        int32_t real = (int32_t)((abs32(re[a]) * scale) >> 16);
        int32_t imag = (int32_t)((abs32(im[a]) * scale) >> 16);
        state->weights[a] = pack(re[a] < 0 ? -real : real, im[a] < 0 ? -imag : imag);
    }
    return level;
}


#ifdef QUAD_IQ16
uint64_t quad_ring(struct quad_state *state, const uint32_t *ring, unsigned ring_n,
                   unsigned *position, uint8_t *fm, unsigned samples, unsigned stride_words)
{
    unsigned pos = *position;
    uint64_t power = 0;
    for (unsigned done = 0; done < samples;) {
        unsigned count = samples - done;
        if (count > QUAD_BLOCK)
            count = QUAD_BLOCK;
        if (count > ring_n - pos)
            count = ring_n - pos;
        const uint32_t *iq = ring + pos * stride_words;
        uint32_t level = quad_weights(state, iq, count, stride_words);
        if (stride_words == 8)
            quad_fm_dup(iq, fm + done, count, state->weights, &state->previous);
        else
            quad_fm(iq, fm + done, count, state->weights, &state->previous);
        power += (uint64_t)level * (count / 4u);
        done += count;
        pos += count;
        if (pos == ring_n)
            pos = 0;
    }
    *position = pos;
    return power;
}

#endif

#ifdef QUAD_IQ8
void quad8_lanes(const uint32_t weights[4], uint32_t lanes[5])
{
    int32_t si = 0, sq = 0;
    for (unsigned half = 0; half < 2; ++half) {
        uint32_t lo = weights[2 * half], hi = weights[2 * half + 1];
        lanes[2 * half] = (lo & 0xffffu) | (hi << 16);               /* wI(a), wI(a+1) */
        lanes[2 * half + 1] = (lo >> 16) | (hi & 0xffff0000u);       /* wQ(a), wQ(a+1) */
    }
    for (unsigned a = 0; a < 4; ++a) {
        si += (int16_t)weights[a];
        sq += (int16_t)(weights[a] >> 16);
    }
    /* (x + b(1 + j)) w = x w + b((wI - wQ) + j(wI + wQ)); the kernel's output is the sum >> 6,
     * b is in 1/256 LSB: >> 14 with rounding. */
    int32_t re = (quad8_bias_q8 * (si - sq) + 8192) >> 14;
    int32_t im = (quad8_bias_q8 * (si + sq) + 8192) >> 14;
    lanes[4] = (uint32_t)(uint16_t)re | ((uint32_t)(uint16_t)im << 16);
}

uint64_t quad8_ring(struct quad_state *state, const uint32_t *ring, unsigned ring_n,
                    unsigned *position, uint8_t *fm, unsigned samples, unsigned stride_words)
{
    unsigned pos = *position;
    uint64_t power = 0;
    uint32_t lanes[5];
    for (unsigned done = 0; done < samples;) {
        unsigned count = samples - done;
        if (count > QUAD_BLOCK)
            count = QUAD_BLOCK;
        if (count > ring_n - pos)
            count = ring_n - pos;
        const uint32_t *rec = ring + pos * stride_words;
        uint32_t level = quad8_weights(state, rec, count, stride_words);
        quad8_lanes(state->weights, lanes);
        if (stride_words == 4)
            quad8_fm_dup(rec, fm + done, count, lanes, &state->previous);
        else
            quad8_fm(rec, fm + done, count, lanes, &state->previous);
        power += (uint64_t)level * (count / 4u);
        done += count;
        pos += count;
        if (pos == ring_n)
            pos = 0;
    }
    *position = pos;
    return power;
}

#endif

/* Classic's assembly consumes one word per sample. The unused argument keeps
 * the Thumb loop's calling convention shared with the quad discriminator. */
#endif

void classic_fm(const uint32_t *, uint8_t *, unsigned, const uint32_t *, uint32_t *);
void classic_fm_dup(const uint32_t *, uint8_t *, unsigned, const uint32_t *, uint32_t *);

static uint32_t classic_score(const uint32_t *iq, unsigned count, unsigned stride,
                              uint32_t *level)
{
    enum { POINTS = 16 };
    unsigned step = count / POINTS * stride;
    const uint32_t *probe = iq + (count / POINTS / 2) * stride;
    uint32_t words[POINTS];
    uint32_t peak = 0;
    for (unsigned k = 0; k < POINTS; ++k) {
        uint32_t word = probe[k * step];
        int32_t i = i_part(word), q = q_part(word);
        peak |= (uint32_t)((i ^ (i >> 31)) | (q ^ (q >> 31)));
        words[k] = word;
    }

    unsigned shift = (unsigned)__builtin_clz(peak | 1u) - 1;
    uint32_t power = 0, fourth = 0;
    for (unsigned k = 0; k < POINTS; ++k) {
        int32_t i = (int32_t)((uint32_t)i_part(words[k]) << shift) >> 21;
        int32_t q = (int32_t)((uint32_t)q_part(words[k]) << shift) >> 21;
        uint32_t env = (uint32_t)(i * i + q * q) >> 9;
        power += env;
        fourth += env * env;
    }

    uint32_t m2 = power / POINTS;
    uint32_t m4 = fourth / POINTS;
    uint32_t d = 2 * m2 * m2;
    uint32_t signal = d > m4 ? root(d - m4) : 0;
    if (signal > m2)
        signal = m2;
    *level = (m2 << 19) >> (2 * (shift - 16u));
    return (signal << 10) / (m2 - signal + (m2 >> 5) + 1);
}

uint64_t classic_ring(struct classic_state *state, const uint32_t *ring, unsigned ring_n,
                      unsigned *position, uint8_t *fm, unsigned samples, unsigned stride_words)
{
    uint64_t power = 0;
    unsigned pos = *position;
    for (unsigned done = 0; done < samples;) {
        unsigned count = samples - done;
        if (count > QUAD_BLOCK)
            count = QUAD_BLOCK;
        if (count > ring_n - pos)
            count = ring_n - pos;
        const uint32_t *iq = ring + pos * stride_words;
        uint32_t level[2] = {0, 0};
        if (count >= 16) {
            uint32_t a = classic_score(iq, count, stride_words, &level[0]);
            uint32_t b = classic_score(iq + 1, count, stride_words, &level[1]);
            unsigned want = state->antenna;
            if (!state->antenna && b * 7u > a * 8u) want = 1u;
            else if (state->antenna && a * 7u > b * 8u) want = 0u;
            if (want != state->antenna) {
                state->antenna = want;
                state->previous = 0;   /* start with zero FM at a phase discontinuity */
            }
        }
        iq += state->antenna;
        if (stride_words == 4)
            classic_fm_dup(iq, fm + done, count, 0, &state->previous);
        else
            classic_fm(iq, fm + done, count, 0, &state->previous);
        power += (uint64_t)level[state->antenna] * (count / 4u);
        done += count;
        pos += count;
        if (pos == ring_n)
            pos = 0;
    }
    *position = pos;
    return power;
}

unsigned classic4_select(struct classic4_state *state, const uint32_t ticks[4],
                         const uint32_t power[4])
{
    uint32_t x[4];
    unsigned best = state->antenna & 3u;
    unsigned peak = best;
    for (unsigned i = 0; i < 4u; ++i) {
        int active = state->started ? ticks[i] != state->last_ticks[i] : ticks[i] != 0u;
        state->last_ticks[i] = ticks[i];
        uint32_t level = power[i] & 0xffffffu;
        x[i] = active && level != 0xffffffu ? level : 0u;
        state->p[i] = (state->started && x[i]) ? ((state->p[i] + x[i]) >> 1) : x[i];
        if (state->p[i] > state->p[best])
            best = i;
        if (x[i] > x[peak])
            peak = i;
    }
    state->started = 1u;
    if (state->stay)
        state->stay--;

    unsigned cur = state->antenna & 3u;
    if (peak != cur && x[peak] > x[cur] * 4u) {
        state->antenna = (uint8_t)peak;
        state->stay = 4u;
        state->switches++;
        return peak;
    }
    if (!state->stay && best != cur && state->p[best] * 5u > state->p[cur] * 7u) {
        state->antenna = (uint8_t)best;
        state->stay = 4u;
        state->switches++;
        return best;
    }
    return cur;
}

uint64_t classic4_ring(struct classic4_state *state, const uint32_t *ring, unsigned ring_n,
                       unsigned *position, uint8_t *fm, unsigned samples, unsigned wsel)
{
    uint64_t power = 0;
    unsigned pos = *position;
    for (unsigned done = 0; done < samples;) {
        unsigned count = samples - done;
        if (count > QUAD_BLOCK)
            count = QUAD_BLOCK;
        if (count > ring_n - pos)
            count = ring_n - pos;
        const uint32_t *base_iq = ring + pos * 2u;
        /* RXDFE0..3 may place their active IQ word in word 0 or word 1 of the 8-byte pair */
        unsigned lane = state->lane_known ? state->lane : (wsel & 1u);
        uint32_t e0 = 0u, e1 = 0u;
        if (count >= 16) {
            unsigned step = (count / 8u) * 2u;
            for (unsigned k = 0; k < 8u; ++k) {
                uint32_t w0 = base_iq[k * step];
                uint32_t w1 = base_iq[k * step + 1u];
                e0 += abs32(i_part(w0)) + abs32(q_part(w0));
                e1 += abs32(i_part(w1)) + abs32(q_part(w1));
            }
            if (e0 > 2u * e1) lane = 0u;
            if (e1 > 2u * e0) lane = 1u;
            if (state->lane_known && lane != state->lane) state->previous = 0;
            state->lane = (uint8_t)lane;
            state->lane_known = 1u;
        }
        const uint32_t *iq = base_iq + lane;
        /* Sparse mean square is used for the level header only. The antenna policy
         * uses hardware meters, so this path has no per-span fourth moment or sqrt. */
        uint64_t sum = 0u;
        unsigned probes = count < 8u ? count : 8u;
        unsigned step = count / probes * 2u;
        for (unsigned k = 0; k < probes; ++k) {
            uint32_t word = iq[k * step];
            int32_t i = i_part(word), q = q_part(word);
            sum += (uint32_t)(i * i) + (uint32_t)(q * q);
        }
        uint32_t level = (uint32_t)(sum >> 3);
        classic_fm(iq, fm + done, count, 0, &state->previous);
        power += (uint64_t)level * (count / 4u);
        done += count;
        pos += count;
        if (pos == ring_n)
            pos = 0;
    }
    *position = pos;
    return power;
}

#ifndef RK_CLASSIC_ONLY
#ifdef QUAD_IQ8
/* compact = bytes per sample instant of the compact record (16 IQ16 quad, 8 IQ8X4) */
static unsigned stride_from(uint64_t actual, uint64_t compact_per_unit, unsigned compact_words)
{
    uint64_t dup = compact_per_unit * 2u;
    if (actual >= (compact_per_unit * 3u) / 4u && actual <= (compact_per_unit * 5u) / 4u)
        return compact_words;
    if (actual >= (dup * 3u) / 4u && actual <= (dup * 5u) / 4u)
        return compact_words * 2u;
    return 0;
}

unsigned quad8_stride_from_rate(uint32_t bytes, unsigned ms)
{
    if (ms < 1 || ms > 3)
        return 0;
    return stride_from(bytes, (uint64_t)15360u * QUAD8_RECORD_BYTES * ms, QUAD8_RECORD_BYTES / 4u);
}

unsigned quad8_stride_from_cycles(uint32_t bytes, uint32_t cycles, uint32_t cpt)
{
    if (!cpt || !cycles)
        return 0;
    return stride_from((uint64_t)bytes * cpt, (uint64_t)15360u * QUAD8_RECORD_BYTES * cycles,
                       QUAD8_RECORD_BYTES / 4u);
}

/* An IQ8X4 record has the same size as a compact dual IQ16 record (two I/Q words), so the
 * rate cannot tell them apart. The bytes can: in IQ16 the odd bytes are the high halves of
 * the samples and stay small at any gain short of clipping, while the low bytes look uniform;
 * in IQ8X4 every byte is a sample. Also reject repeated compact records, a lane that never
 * changes and two chains that are always identical. A 16-byte record (stride 4) is bw=5's
 * 30.72 Msps: two consecutive samples (upstream tinkerglass averages them; the kernel here
 * takes the first), or a duplicate; both pass. rk_analogd streams at bw=4 (stride 2). */
int quad8_layout_matches(const uint32_t *words, unsigned stride)
{
    if (stride != 2 && stride != 4)
        return 0;
    unsigned repeated = 0;
    unsigned changes[8] = {0};
    unsigned identical[6] = {0};
    uint32_t magnitude[8] = {0};
    const uint8_t *first = (const uint8_t *)words;
    for (unsigned k = 0; k < QUAD_LAYOUT_RECORDS; ++k) {
        const uint32_t *rec = words + k * stride;
        const uint32_t *next = rec + 2;
        repeated += rec[0] == next[0] && rec[1] == next[1];
        const uint8_t *bytes = (const uint8_t *)rec;
        for (unsigned b = 0; b < 8; ++b) {
            int32_t v = (int8_t)bytes[b];
            magnitude[b] += (uint32_t)(v < 0 ? -v : v);
            changes[b] += bytes[b] != first[b];
        }
        unsigned pair = 0;
        for (unsigned a = 0; a < 4; ++a)
            for (unsigned c = a + 1; c < 4; ++c)
                identical[pair++] += bytes[2 * a] == bytes[2 * c] && bytes[2 * a + 1] == bytes[2 * c + 1];
    }
    if (stride == 2 && repeated > 4)
        return 0;
    uint32_t low = UINT32_MAX, high = 0;
    for (unsigned b = 0; b < 8; ++b) {
        if (changes[b] < 8)
            return 0;
        if (magnitude[b] < low) low = magnitude[b];
        if (magnitude[b] > high) high = magnitude[b];
    }
    /* mean |byte| >= 1 on every lane; no lane below 1/8 of the strongest (IQ16 high bytes) */
    if (low < QUAD_LAYOUT_RECORDS || low * 8u < high)
        return 0;
    for (unsigned pair = 0; pair < 6; ++pair)
        if (identical[pair] >= 60)
            return 0;
    return 1;
}

#endif

#ifdef QUAD_IQ16
unsigned quad_stride_from_rate(uint32_t bytes, unsigned ms)
{
    // Reject rates outside +/- 25%. A stalled writer or an ambiguous rate
    // must not reach the FM loop with an assumed stride. ms=1 is valid and
    // unambiguous even in a 983,040 B (2 ms at 491.52 MB/s) ring.
    if (ms < 1 || ms > 3)
        return 0;
    uint32_t compact = 15360u * 16u * ms;
    uint32_t duplicate = compact * 2u;
    if (bytes >= compact * 3u / 4u && bytes <= compact * 5u / 4u)
        return 4;
    if (bytes >= duplicate * 3u / 4u && bytes <= duplicate * 5u / 4u)
        return 8;
    return 0;
}

unsigned quad_stride_from_cycles(uint32_t bytes, uint32_t cycles, uint32_t cpt)
{
    if (!cpt || !cycles)
        return 0;
    uint64_t actual = (uint64_t)bytes * cpt;
    uint64_t compact = (uint64_t)15360u * 16u * cycles;
    uint64_t dup = compact * 2u;
    if (actual >= (compact * 3u) / 4u && actual <= (compact * 5u) / 4u)
        return 4;
    if (actual >= (dup * 3u) / 4u && actual <= (dup * 5u) / 4u)
        return 8;
    return 0;
}

int quad_layout_matches(const uint32_t *words, unsigned stride)
{
    // The sample is copied into local storage before analysis. Count exact
    // word matches. Correlation is normal across lanes receiving the same RF.
    unsigned repeated = 0;
    unsigned changes[4] = {0};
    unsigned identical[6] = {0};
    for (unsigned k = 0; k < QUAD_LAYOUT_RECORDS; ++k) {
        const uint32_t *iq = words + k * stride;
        const uint32_t *next = iq + (stride == 8 ? 4 : stride);
        repeated += iq[0] == next[0] && iq[1] == next[1] &&
                    iq[2] == next[2] && iq[3] == next[3];
        unsigned pair = 0;
        for (unsigned a = 0; a < 4; ++a) {
            changes[a] += words[a] != iq[a];
            for (unsigned b = a + 1; b < 4; ++b)
                identical[pair++] += iq[a] == iq[b];
        }
    }
    if (stride == 8 ? repeated < 60 : repeated > 4)
        return 0;
    for (unsigned a = 0; a < 4; ++a)
        if (changes[a] < 8)
            return 0;
    for (unsigned pair = 0; pair < 6; ++pair)
        if (identical[pair] >= 60)
            return 0;
    return 1;
}
#endif
#endif
