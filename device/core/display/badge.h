/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef BADGE_H
#define BADGE_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tg_status.h"
#include "../../lib/ui/icons.h"

typedef enum { BADGE_SHOW_ALL = 0, BADGE_SHOW_ACTIVE, BADGE_SHOW_OFF } badge_show;

typedef struct {
    int glyph, tone, count, level;     /* count -1: none; level: the signal glyph's bars */
} badge_pill;

typedef struct {
    badge_pill p[TG_STATUS_BADGE_MAX];
    int n;
} badge_state;

typedef struct {
    const char *id, *file;
    char glyph[TG_HOME_PILLS][16];
    int order, n;
} badge_decl;

/* Mods whose pills the badge reads, lowest Home order first. More than the badge's four pills:
 * show active drops idle ones, so a later mod's coloured pill must still be read. */
#define BADGE_SOURCES_MAX 32

static inline int badge_declarations(char *text, badge_decl out[BADGE_SOURCES_MAX]) {
    badge_decl home = {0};
    int n = 0;
    char *save = NULL;
    for (char *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *cols[5];
        int k = 0;
        do cols[k++] = strsep(&line, "\t"); while (line && k < 5);
        if (!strcmp(cols[0], "mod")) home.id = NULL;
        if (!strcmp(cols[0], "home") && k == 5)
            home = (badge_decl){ .id = cols[1], .order = atoi(cols[2]), .file = cols[4] };
        if (k != 3 || strcmp(cols[0], "pills") || !home.id || strcmp(cols[1], home.id)) continue;
        char *glyph = cols[2];
        while (glyph && home.n < TG_HOME_PILLS)
            snprintf(home.glyph[home.n++], sizeof home.glyph[0], "%s", strsep(&glyph, "|"));
        int at = n;
        while (at && out[at - 1].order > home.order) at--;
        if (at == BADGE_SOURCES_MAX) continue;
        if (n < BADGE_SOURCES_MAX) n++;
        for (int i = n - 1; i > at; i--) out[i] = out[i - 1];
        out[at] = home;
    }
    return n;
}

static inline int badge_slot_on(badge_show show, const badge_pill *p) {
    return show == BADGE_SHOW_ALL || (show == BADGE_SHOW_ACTIVE && p->tone != TG_TONE_GREY);
}

/* one mod's pills, in Home order: what its live status writes, else its declared glyphs in grey.
 * st is NULL while the mod writes no live status. Pills that show leaves out take no slot, so
 * idle mods cannot crowd out a coloured pill. */
static inline void badge_add(badge_state *s, const char decl[][16], int ndecl, const tg_status *st, badge_show show) {
    for (int i = 0; i < ndecl && s->n < TG_STATUS_BADGE_MAX; i++) {
        const tg_status_pill *live = st && i < st->npill ? &st->pill[i] : NULL;
        badge_pill p = { .glyph = tg_ui_icon_named(live && *live->glyph ? live->glyph : decl[i]),
                         .tone = live ? live->tone : TG_TONE_GREY, .count = live ? live->count : -1 };
        p.level = live && p.glyph == TG_ICON_SIGNAL ? live->level : 0;
        if (badge_slot_on(show, &p)) s->p[s->n++] = p;
    }
}

static inline int badge_same(const badge_state *a, const badge_state *b) {
    return a->n == b->n && !memcmp(a->p, b->p, sizeof a->p[0] * (size_t)a->n);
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

static const uint8_t badge_digits[10][5] = {
    { 7, 5, 5, 5, 7 }, { 2, 6, 2, 2, 7 }, { 7, 1, 7, 4, 7 }, { 7, 1, 7, 1, 7 }, { 5, 5, 7, 1, 1 },
    { 7, 4, 7, 1, 7 }, { 7, 4, 7, 5, 7 }, { 7, 1, 2, 2, 2 }, { 7, 5, 7, 5, 7 }, { 7, 5, 7, 1, 7 },
};

static inline void badge_digit(uint32_t *o, int w, int h, int x0, int y0, int d, int scale, uint32_t c) {
    for (int r = 0; r < 5; r++)
        for (int b = 0; b < 3; b++)
            if (badge_digits[d][r] & (4 >> b))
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

/* Compare only pills that can reach the bitmap; hidden, clipped or non-signal levels don't dirty it. */
static inline badge_state badge_visible(const badge_state *s, badge_show show, int width, int hidden) {
    if (hidden || show == BADGE_SHOW_OFF) return (badge_state){0};
    int x[TG_STATUS_BADGE_MAX];
    badge_slots(show, s, width, x);
    badge_state out = {0};
    for (int i = 0; i < s->n; i++) if (x[i] >= 0) out.p[out.n++] = s->p[i];
    return out;
}

static inline void badge_draw_glyph(uint32_t *out, int w, int h, int gx, int gy, const badge_pill *p, uint32_t ink) {
    const int size = 28;
    int left = gx + (BADGE_GLYPH - size) / 2;
    if (!p->glyph) {
        badge_pill_fill(out, w, h, left + 9, gy + 9, left + 19, gy + 19, 5, ink);
        return;
    }
    for (int y = 0; y < size; y++)
        for (int x = 0; x < size; x++)
            badge_put(out, w, h, left + x, gy + y, ink, icon_coverage(p->glyph, p->level, x, y, size));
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
