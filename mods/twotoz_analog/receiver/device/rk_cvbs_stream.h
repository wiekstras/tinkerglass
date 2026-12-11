/* Recked Analog: continuous-stream interface of the FM-CVBS demodulator (rk_cvbs_demod.c).
 *
 * The hook sends the stream as 32 KB blocks with headers; the daemon feeds each block's FM_S8
 * samples to the demodulator where they lie (rk_cvbs_feed), which finds sync, places rows and
 * decodes the picture in fixed point. A gap of known length keeps the line count running on the
 * flywheel; a gap of unknown length restarts it.
 * One demodulator per process uses stream mode (the anchor state is file-static).
 *
 * Copyright (C) 2026 the Recked Analog authors. AGPL-3.0-or-later (see ../NOTICE).
 */
#ifndef RK_CVBS_STREAM_H
#define RK_CVBS_STREAM_H

#include "fm_cvbs_demod.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- The hook's CMD_IQ_STREAM_BLK stream ----
 * fmt 5 (FM_S8): one byte per sample, the signed FM discriminator output of the M7, 127 codes per
 * pi radians. It is the only stream format the decoder takes. */
#define RK_FMT_FM_S8 5u

/* Start (or restart after a gap of unknown length). rk_cvbs_feed calls it for begin. */
void rk_cvbs_stream_begin(fm_cvbs_demod_t *d);
/* Declick threshold: a phase step beyond click_rad is an FM click (default 2.4 rad). */
void rk_cvbs_stream_tune(float click_rad);
/* 1 once a V-sync was accepted since the last stream_begin. */
int rk_cvbs_stream_synced(void);
/* Field-granular load shed: behind=1 makes the demod skip whole fields' decode (sync keeps
 * running) so the picture drops to a lower rate instead of tearing when the decode saturates. */
void rk_cvbs_set_load(int behind);
/* Colour: ACC, phase colour killer, NTSC setup (1, default) or the old colour path (0). */
void rk_cvbs_set_acc(int on);
int rk_cvbs_acc(void);
/* 1 if the field that just completed was decoded (the caller should commit it to the display). */
int rk_cvbs_last_rendered(void);
/* Total fields skipped by the load shed. */
unsigned rk_cvbs_fields_skipped(void);
/* Optional sink called after an active line has finished decoding. Without an NV12 target, fb
 * holds packed limited-range Y, U and V byte samples (Y | U << 8 | V << 16). The sink gets the demod
 * state as it was when the line ended (with queued decoding the demod has moved on since). */
struct rk_cvbs_line {
    const uint32_t *fb;             /* the demod's framebuffer; the row is fb + row * CVBS_OUT_W
                                     * (not written in NV12 target mode) */
    unsigned row, out_h;
    uint32_t frames_completed;
    int hsync_locked, missed_hsync, cur_line;
    uint32_t sample_rate_hz;
    int edge_valid;                 /* edge_samp: H-sync edge that ended the line (else flywheel) */
    uint64_t edge_samp;
    int color_locked;               /* after this line's burst */
};
void rk_cvbs_set_line_sink(void (*sink)(const struct rk_cvbs_line *l));
/* Phase B: native NV12 output. With a target set, the decoder asks target(l, &y, &uv) for each
 * line's destination on the thread that decodes it (before the sink): y is the 640-byte luma row,
 * uv the 640-byte interleaved Cb/Cr row (row / 2) of the same NV12 field. It writes them directly
 * (BT.709 limited range, chroma = rounded mean of the pixel pair and of the field's even/odd row
 * pair; a row whose partner is missing writes its own chroma alone) and never writes fb. Return
 * 0 for no destination: the line's burst is still measured, its pixels are skipped. 0 = off
 * (the packed YUV fb path, kept for the tests). */
void rk_cvbs_set_nv12_target(int (*target)(const struct rk_cvbs_line *l, uint8_t **y, uint8_t **uv));

/* #6/#11 decode thread. mode 0 (default): each line is decoded where it ends, in the sync loop.
 * mode 1: lines are queued and decoded by rk_cvbs_decode_drain on the caller's thread (tests).
 * mode 2: a worker thread runs rk_cvbs_decode_worker; wait(word, seen) sleeps while *word ==
 * seen (a futex), wake(word) wakes it. Rows are bit-identical in all modes. A feed that completes
 * a field (rk_cvbs_feed returns > 0) drains first, so fb and the sink are complete for it;
 * otherwise call rk_cvbs_decode_drain before touching what the sink writes. */
int rk_cvbs_decode_async(int mode, void (*wait)(uint32_t *word, uint32_t seen), void (*wake)(uint32_t *word));
void rk_cvbs_decode_drain(void);
unsigned rk_cvbs_decode_pending(void);
void rk_cvbs_decode_worker(volatile int *quit);
/* Monotonic stream sample index of the H-sync falling edge that terminated the most recently
 * decoded scanline (returns 1 when driven by a real H-sync pulse, 0 on flywheel free-run). */
int rk_cvbs_last_line_edge(uint64_t *out_sample);
/* Declick (default on): a click (phase step beyond click_rad) holds the previous discriminator
 * value instead of a full-height spike in the video. */
void rk_cvbs_stream_declick(int on);

/* The stream API (Phase C3): the caller's receive blocks are the decoder's history. rk_cvbs_feed runs the sync stage on one block of n FM_S8 samples where
 * it lies, after a restart (begin) or a known gap of gap samples, and returns fields completed.
 * The decoder keeps a pointer to the block: its bytes must stay unchanged until it is released.
 * Blocks are released in feed order; rk_cvbs_feed_released returns how many of the blocks fed so
 * far (rk_cvbs_feed_count, free-running) are released. Call it from the feeding thread; feed
 * updates it too. rk_cvbs_feed_flush ends the line in progress (as at a gap), decodes every
 * queued line and releases every block. */
int rk_cvbs_feed(fm_cvbs_demod_t *d, const uint8_t *p, uint32_t n, int begin, uint32_t gap);
uint32_t rk_cvbs_feed_released(void);
uint32_t rk_cvbs_feed_count(void);
void rk_cvbs_feed_flush(fm_cvbs_demod_t *d);

enum rk_cvbs_prof_stage {
    RK_CVBS_PROF_FM,
    RK_CVBS_PROF_GATE,
    RK_CVBS_PROF_SYNC,
    RK_CVBS_PROF_DECODE,
    RK_CVBS_PROF_SCALE,
    RK_CVBS_PROF_WAIT,              /* sync thread waiting for the decode thread */
    RK_CVBS_PROF_COUNT
};

/* One status reader samples work completed since its last call. Tick rate is 0 when unknown. */
void rk_cvbs_prof_take(uint64_t out[RK_CVBS_PROF_COUNT], uint64_t *hz);

#ifdef __cplusplus
}
#endif

#endif /* RK_CVBS_STREAM_H */
