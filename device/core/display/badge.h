/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef BADGE_H
#define BADGE_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tg_status.h"

typedef enum { BADGE_SHOW_ALL = 0, BADGE_SHOW_ACTIVE, BADGE_SHOW_OFF } badge_show;

enum { BADGE_SIGNAL, BADGE_ROUTER, BADGE_FAULT, BADGE_CAST, BADGE_PERSON, BADGE_DOT };

typedef struct {
    int glyph, tone, count, level;     /* count -1: none; level: the signal glyph's bars */
} badge_pill;

typedef struct {
    badge_pill p[TG_STATUS_BADGE_MAX];
    int n;
} badge_state;

static inline int badge_glyph_of(const char *name) {
    static const char *const names[] = { "signal", "router", "fault", "cast", "person" };
    for (int i = 0; i < 5; i++)
        if (!strcmp(name, names[i])) return i;
    return BADGE_DOT;
}

/* one mod's pills, in Home order: what its live status writes, else its declared glyphs in grey.
 * st is NULL while the mod writes no live status. */
static inline void badge_add(badge_state *s, const char decl[][16], int ndecl, const tg_status *st) {
    for (int i = 0; i < ndecl && s->n < TG_STATUS_BADGE_MAX; i++) {
        badge_pill *p = &s->p[s->n++];
        const tg_status_pill *live = st && i < st->npill ? &st->pill[i] : NULL;
        p->glyph = badge_glyph_of(live && *live->glyph ? live->glyph : decl[i]);
        p->tone = live ? live->tone : TG_TONE_GREY;
        p->count = live ? live->count : -1;
        p->level = live ? live->level : 0;
    }
}

static inline int badge_same(const badge_state *a, const badge_state *b) {
    return a->n == b->n && !memcmp(a->p, b->p, sizeof a->p[0] * (size_t)a->n);
}

static inline int badge_slot_on(badge_show show, const badge_pill *p) {
    return show == BADGE_SHOW_ALL || (show == BADGE_SHOW_ACTIVE && p->tone != TG_TONE_GREY);
}

static inline int badge_shown(badge_show show, const badge_state *s, int lease, int ui_busy) {
    int any = 0;
    for (int i = 0; i < s->n; i++) any |= badge_slot_on(show, &s->p[i]);
    return any && !lease && !ui_busy;
}

static inline badge_show badge_show_of(const char *v) {
    return !v ? BADGE_SHOW_ALL : !strcmp(v, "off") ? BADGE_SHOW_OFF : !strcmp(v, "active") ? BADGE_SHOW_ACTIVE : BADGE_SHOW_ALL;
}

static const uint32_t badge_fill[] = { 0xa0161c1eu, 0xff3ec46du, 0xffffb020u, 0xffe5484du, 0xff3b8cf6u };
#define BADGE_INK 0xff0a1012u
#define BADGE_MUTED 0xff8a979au
#define BADGE_EDGE 0xff4c585bu

#define BADGE_GAP 8
#define BADGE_PAD 10
#define BADGE_GLYPH 36
#define BADGE_DIGIT 14

static inline void badge_put(uint32_t *o, int w, int h, int x, int y, uint32_t argb, unsigned cov) {
    if (x < 0 || y < 0 || x >= w || y >= h) return;
    unsigned a = ((argb >> 24) * cov + 127) / 255;
    if (!a) return;
    uint32_t d = o[(size_t)y * w + x];
    unsigned ia = 255 - a, out = a + ((d >> 24) * ia + 127) / 255;
    unsigned r = (((argb >> 16) & 255) * a + ((d >> 16) & 255) * ia + 127) / 255;
    unsigned g = (((argb >> 8) & 255) * a + ((d >> 8) & 255) * ia + 127) / 255;
    unsigned b = ((argb & 255) * a + (d & 255) * ia + 127) / 255;
    o[(size_t)y * w + x] = out << 24 | r << 16 | g << 8 | b;
}

static inline void badge_rect(uint32_t *o, int w, int h, int x0, int y0, int x1, int y1, uint32_t c) {
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) badge_put(o, w, h, x, y, c, 255);
}

static inline void badge_frame(uint32_t *o, int w, int h, int x0, int y0, int x1, int y1, int t, uint32_t c) {
    badge_rect(o, w, h, x0, y0, x1, y0 + t, c);
    badge_rect(o, w, h, x0, y1 - t, x1, y1, c);
    badge_rect(o, w, h, x0, y0 + t, x0 + t, y1 - t, c);
    badge_rect(o, w, h, x1 - t, y0 + t, x1, y1 - t, c);
}

static inline unsigned badge_round_cov(int px, int py, int x0, int y0, int x1, int y1, int r) {
    int in = 0;
    for (int sy = 0; sy < 4; sy++)
        for (int sx = 0; sx < 4; sx++) {
            int X = px * 8 + sx * 2 + 1, Y = py * 8 + sy * 2 + 1;
            int cx = X < (x0 + r) * 8 ? (x0 + r) * 8 : X > (x1 - r) * 8 ? (x1 - r) * 8 : X;
            int cy = Y < (y0 + r) * 8 ? (y0 + r) * 8 : Y > (y1 - r) * 8 ? (y1 - r) * 8 : Y;
            in += (X - cx) * (X - cx) + (Y - cy) * (Y - cy) <= r * r * 64;
        }
    return (unsigned)in * 255 / 16;
}

static inline void badge_pill_fill(uint32_t *o, int w, int h, int x0, int y0, int x1, int y1, int r, uint32_t c) {
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) {
            int corner = (x < x0 + r || x >= x1 - r) && (y < y0 + r || y >= y1 - r);
            unsigned cov = corner ? badge_round_cov(x, y, x0, y0, x1, y1, r) : 255;
            if (cov) badge_put(o, w, h, x, y, c, cov);
        }
}

static inline void badge_pill_edge(uint32_t *o, int w, int h, int x0, int y0, int x1, int y1, int r, int t, uint32_t c) {
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) {
            unsigned outer = badge_round_cov(x, y, x0, y0, x1, y1, r);
            unsigned inner = x >= x0 + t && x < x1 - t && y >= y0 + t && y < y1 - t
                           ? badge_round_cov(x, y, x0 + t, y0 + t, x1 - t, y1 - t, r - t) : 0;
            if (outer > inner) badge_put(o, w, h, x, y, c, outer - inner);
        }
}

static inline void badge_arc(uint32_t *o, int w, int h, int cx, int cy, int r, int thick, int sides, uint32_t c) {
    int lo = (r - thick) * (r - thick), hi = r * r;
    for (int y = cy - r; y <= cy + r; y++)
        for (int x = cx - r; x <= cx + r; x++) {
            int dx = x - cx, dy = y - cy, d2 = dx * dx + dy * dy;
            int ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;
            int in = sides ? ay * 3 <= ax * 2 : dy < 0 && ax <= ay;
            if (in && d2 >= lo && d2 <= hi) badge_put(o, w, h, x, y, c, 255);
        }
}

static const uint8_t badge_glyph[10][5] = {
    { 7, 5, 5, 5, 7 }, { 2, 6, 2, 2, 7 }, { 7, 1, 7, 4, 7 }, { 7, 1, 7, 1, 7 }, { 5, 5, 7, 1, 1 },
    { 7, 4, 7, 1, 7 }, { 7, 4, 7, 5, 7 }, { 7, 1, 2, 2, 2 }, { 7, 5, 7, 5, 7 }, { 7, 5, 7, 1, 7 },
};

static inline void badge_digit(uint32_t *o, int w, int h, int x0, int y0, int d, int scale, uint32_t c) {
    for (int r = 0; r < 5; r++)
        for (int b = 0; b < 3; b++)
            if (badge_glyph[d][r] & (4 >> b))
                badge_rect(o, w, h, x0 + b * scale, y0 + r * scale, x0 + (b + 1) * scale, y0 + (r + 1) * scale, c);
}

static inline int badge_ndigits(int v) {
    return v >= 100 ? 3 : v >= 10 ? 2 : 1;
}

static inline int badge_slot_w(const badge_pill *p) {
    return BADGE_PAD * 2 + BADGE_GLYPH + (p->count >= 0 ? 2 + badge_ndigits(p->count) * BADGE_DIGIT : 0);
}

/* right-aligned in order; the leftmost that no longer fit in w get -1 */
static inline void badge_slots(badge_show show, const badge_state *s, int w, int x[TG_STATUS_BADGE_MAX]) {
    int at = w;
    for (int i = s->n - 1; i >= 0; i--) {
        x[i] = -1;
        if (!badge_slot_on(show, &s->p[i])) continue;
        int left = at - badge_slot_w(&s->p[i]);
        if (left < 0) {
            for (int j = i - 1; j >= 0; j--) x[j] = -1;
            break;
        }
        x[i] = left;
        at = left - BADGE_GAP;
    }
}

/* four bars: how strong a joined link is (the tone says how healthy it is) */
static inline void badge_bars(uint32_t *o, int w, int h, int gx, int gy, int strength, uint32_t ink) {
    static const int hs[4] = { 8, 14, 20, 26 };
    for (int i = 0; i < 4; i++) {
        uint32_t c = i < strength ? ink : ((ink & 0x00ffffffu) | 0x55000000u);
        int x0 = gx + 4 + i * 8;
        badge_rect(o, w, h, x0, gy + 27 - hs[i], x0 + 5, gy + 27, c);
    }
}

static inline void badge_draw_glyph(uint32_t *o, int w, int h, int gx, int gy, const badge_pill *p, uint32_t ink) {
    switch (p->glyph) {
    case BADGE_FAULT:
        badge_rect(o, w, h, gx + 14, gy + 2, gx + 22, gy + 19, ink);
        badge_rect(o, w, h, gx + 14, gy + 23, gx + 22, gy + 28, ink);
        break;
    case BADGE_ROUTER: {
        int cx = gx + 18, cy = gy + 9;
        badge_rect(o, w, h, cx - 3, cy - 3, cx + 3, cy + 3, ink);
        badge_arc(o, w, h, cx, cy, 10, 3, 1, ink);
        badge_arc(o, w, h, cx, cy, 16, 3, 1, ink);
        badge_rect(o, w, h, cx - 2, cy, cx + 2, gy + 28, ink);
        badge_rect(o, w, h, cx - 7, gy + 25, cx + 7, gy + 28, ink);
        break;
    }
    case BADGE_SIGNAL:
        badge_bars(o, w, h, gx, gy, p->level ? p->level : 1, ink);
        break;
    case BADGE_CAST:
        badge_frame(o, w, h, gx + 2, gy, gx + 34, gy + 21, 3, ink);
        badge_rect(o, w, h, gx + 15, gy + 21, gx + 21, gy + 25, ink);
        badge_rect(o, w, h, gx + 9, gy + 25, gx + 27, gy + 28, ink);
        if (p->tone != TG_TONE_GREY) badge_rect(o, w, h, gx + 25, gy + 4, gx + 31, gy + 10, ink);
        break;
    case BADGE_PERSON:
        badge_pill_fill(o, w, h, gx + 7, gy + 2, gx + 23, gy + 17, 7, ink);
        badge_pill_fill(o, w, h, gx + 2, gy + 18, gx + 28, gy + 28, 5, ink);
        break;
    default:
        badge_pill_fill(o, w, h, gx + 8, gy + 4, gx + 28, gy + 24, 10, ink);
    }
}

static inline void badge_render(uint32_t *out, int w, int h, badge_show show, const badge_state *s) {
    int x[TG_STATUS_BADGE_MAX];
    memset(out, 0, (size_t)w * (size_t)h * 4);
    badge_slots(show, s, w, x);
    for (int i = 0; i < s->n; i++) {
        if (x[i] < 0) continue;
        const badge_pill *p = &s->p[i];
        int sw = badge_slot_w(p);
        uint32_t ink = p->tone == TG_TONE_GREY ? BADGE_MUTED : BADGE_INK;
        badge_pill_fill(out, w, h, x[i], 0, x[i] + sw, h, 10, badge_fill[p->tone]);
        if (p->tone == TG_TONE_GREY) badge_pill_edge(out, w, h, x[i], 0, x[i] + sw, h, 10, 2, BADGE_EDGE);
        int gx = x[i] + BADGE_PAD, gy = (h - 28) / 2;
        badge_draw_glyph(out, w, h, gx, gy, p, ink);
        if (p->count < 0) continue;
        int nd = badge_ndigits(p->count), dx = gx + BADGE_GLYPH + 2;
        for (int k = 0, d = p->count; k < nd; k++, d /= 10)
            badge_digit(out, w, h, dx + (nd - 1 - k) * BADGE_DIGIT, (h - 20) / 2, d % 10, 4, ink);
    }
}

#endif
