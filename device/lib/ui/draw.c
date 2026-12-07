/*
 * tg_ui drawing: fonts (pre-rendered .tgf atlases), anti-aliased rounded
 * rectangles, text, and the standard list screen. Pure CPU on the BGRA canvas.
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ui_internal.h"

/* ---- palette (the app's dark theme) ------------------------------------ */
#define C_BG_TOP     0xff0c1416u
#define C_BG_BOTTOM  0xff050a0bu
#define C_PANEL      0xff131e21u
#define C_ROW        0xff172427u
#define C_ROW_SEL    0xff1d2e31u
#define C_LINE       0x30ffffffu
#define C_TEXT       0xffe8f1f1u
#define C_MUTED      0xffa3b5b7u
#define C_ACCENT     0xff5fd4c4u
#define C_ACCENT_INK 0xff062320u
#define C_ACCENT_BACK 0x735fd4c4u   /* the accent at 45 %: the mark's back lens */
#define C_OFF        0xff3a4b4eu
#define C_DANGER     0xffff6b6bu

/* ---- fonts ------------------------------------------------------------- */

static const char *const FONT_FILES[TG_FONT_COUNT] = { "body.tgf", "strong.tgf", "small.tgf", "title.tgf" };

static int load_font(ui_font *f, const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;
    fseek(fp, 0, SEEK_END);
    long n = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (n < 16 || n > (4 << 20)) { fclose(fp); return -1; }
    uint8_t *b = malloc((size_t)n);
    if (!b || fread(b, 1, (size_t)n, fp) != (size_t)n) { fclose(fp); free(b); return -1; }
    fclose(fp);
    if (memcmp(b, "TGF1", 4)) { free(b); return -1; }
    f->blob = b;
    f->px = b[4] | b[5] << 8;
    f->line_h = b[6] | b[7] << 8;
    f->ascent = b[8] | b[9] << 8;
    f->count = b[10] | b[11] << 8;
    f->table = b + 16;
    f->data = f->table + (size_t)f->count * 20;
    if ((long)(f->data - b) > n) { free(b); f->blob = NULL; return -1; }
    f->size = (size_t)n;
    return 0;
}

int ui_fonts_load(tg_ui *ui, const char *dir) {
    for (int i = 0; i < TG_FONT_COUNT; i++) {
        char p[512];
        snprintf(p, sizeof p, "%s/%s", dir, FONT_FILES[i]);
        if (load_font(&ui->font[i], p) < 0) { ui_log(ui, 'E', "font %s missing or invalid", p); return -1; }
    }
    return 0;
}

void ui_fonts_free(tg_ui *ui) {
    for (int i = 0; i < TG_FONT_COUNT; i++) { free(ui->font[i].blob); ui->font[i].blob = NULL; }
}

typedef struct { uint32_t cp; uint16_t w, h; int16_t xo, yo; uint16_t adv; uint32_t off; } glyph_t;

static int glyph(const ui_font *f, uint32_t cp, glyph_t *g) {
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < f->count; i++) {
            const uint8_t *e = f->table + (size_t)i * 20;
            uint32_t c = e[0] | e[1] << 8 | e[2] << 16 | (uint32_t)e[3] << 24;
            if (c != cp) continue;
            g->cp = c;
            g->w = (uint16_t)(e[4] | e[5] << 8);
            g->h = (uint16_t)(e[6] | e[7] << 8);
            g->xo = (int16_t)(e[8] | e[9] << 8);
            g->yo = (int16_t)(e[10] | e[11] << 8);
            g->adv = (uint16_t)(e[12] | e[13] << 8);
            g->off = e[16] | e[17] << 8 | e[18] << 16 | (uint32_t)e[19] << 24;
            if (f->data + g->off + (size_t)g->w * g->h > f->blob + f->size) return -1;
            return 0;
        }
        cp = '?';
    }
    return -1;
}

/* next code point of a UTF-8 string (invalid bytes count as '?') */
static uint32_t utf8_next(const char **s) {
    const uint8_t *p = (const uint8_t *)*s;
    uint32_t c = *p++;
    int more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
    if (c >= 0x80 && !more) { *s = (const char *)p; return '?'; }
    if (more) c &= 0x3f >> more;
    while (more--) {
        if ((*p & 0xc0) != 0x80) { *s = (const char *)p; return '?'; }
        c = c << 6 | (*p++ & 0x3f);
    }
    *s = (const char *)p;
    return c;
}

/* ---- pixels ------------------------------------------------------------ */

/* source over destination, both with straight alpha (the popup's canvas starts transparent) */
static inline void blend(uint32_t *d, uint32_t argb, unsigned cov) {
    unsigned a = ((argb >> 24) * cov + 127) / 255;
    if (!a) return;
    uint32_t s = *d;
    unsigned da = s >> 24;
    if (da == 255) {                       /* opaque destination: the common case */
        unsigned ia = 255 - a;
        unsigned r = (((argb >> 16) & 255) * a + ((s >> 16) & 255) * ia + 127) / 255;
        unsigned g = (((argb >> 8) & 255) * a + ((s >> 8) & 255) * ia + 127) / 255;
        unsigned b = ((argb & 255) * a + (s & 255) * ia + 127) / 255;
        *d = 0xff000000u | r << 16 | g << 8 | b;
        return;
    }
    unsigned dw = da * (255 - a) / 255;    /* what is left of the destination */
    unsigned oa = a + dw;
    unsigned r = (((argb >> 16) & 255) * a + ((s >> 16) & 255) * dw + oa / 2) / oa;
    unsigned g = (((argb >> 8) & 255) * a + ((s >> 8) & 255) * dw + oa / 2) / oa;
    unsigned b = ((argb & 255) * a + (s & 255) * dw + oa / 2) / oa;
    *d = oa << 24 | r << 16 | g << 8 | b;
}

void tg_ui_gradient(tg_ui *ui, uint32_t top, uint32_t bottom) {
    for (int y = 0; y < TG_UI_H; y++) {
        unsigned t = (unsigned)y * 255 / (TG_UI_H - 1);
        uint32_t c = 0xff000000u;
        for (int sh = 0; sh < 24; sh += 8) {
            unsigned a = (top >> sh) & 255, b = (bottom >> sh) & 255;
            c |= ((a * (255 - t) + b * t) / 255) << sh;
        }
        uint32_t *row = ui->px + (size_t)y * TG_UI_W;
        for (int x = 0; x < TG_UI_W; x++) row[x] = c;
    }
}

/* coverage of pixel (px,py) by a rounded rect, 0..255 (only called near corners) */
static unsigned corner_cov(int px, int py, int x, int y, int w, int h, int r) {
    float cx = px + 0.5f, cy = py + 0.5f, ox, oy;
    if (cx < x + r) ox = x + r - cx; else if (cx > x + w - r) ox = cx - (x + w - r); else ox = 0;
    if (cy < y + r) oy = y + r - cy; else if (cy > y + h - r) oy = cy - (y + h - r); else oy = 0;
    if (ox <= 0 || oy <= 0) return 255;
    float c = (float)r + 0.5f - sqrtf(ox * ox + oy * oy);
    return c <= 0 ? 0 : c >= 1 ? 255 : (unsigned)(c * 255);
}

void tg_ui_rect(tg_ui *ui, int x, int y, int w, int h, int r, uint32_t argb) {
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = x + w > TG_UI_W ? TG_UI_W : x + w, y1 = y + h > TG_UI_H ? TG_UI_H : y + h;
    for (int py = y0; py < y1; py++) {
        uint32_t *row = ui->px + (size_t)py * TG_UI_W;
        int corner_row = py < y + r || py >= y + h - r;
        for (int px = x0; px < x1; px++) {
            unsigned cov = 255;
            if (corner_row && (px < x + r || px >= x + w - r)) cov = corner_cov(px, py, x, y, w, h, r);
            if (cov) blend(&row[px], argb, cov);
        }
    }
}

void tg_ui_outline(tg_ui *ui, int x, int y, int w, int h, int r, int t, uint32_t argb) {
    /* ring = outer rounded rect minus inner one, done per pixel near the edge */
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = x + w > TG_UI_W ? TG_UI_W : x + w, y1 = y + h > TG_UI_H ? TG_UI_H : y + h;
    int ir = r > t ? r - t : 0;
    for (int py = y0; py < y1; py++) {
        uint32_t *row = ui->px + (size_t)py * TG_UI_W;
        int edge_row = py < y + t + r || py >= y + h - t - r;
        for (int px = x0; px < x1; px++) {
            int inner = px >= x + t && px < x + w - t && py >= y + t && py < y + h - t;
            if (inner && !edge_row && px >= x + t + r && px < x + w - t - r) { px = x + w - t - r - 1; continue; }
            unsigned o = corner_cov(px, py, x, y, w, h, r);
            unsigned i = inner ? corner_cov(px, py, x + t, y + t, w - 2 * t, h - 2 * t, ir) : 0;
            unsigned cov = o > i ? o - i : 0;
            if (cov) blend(&row[px], argb, cov);
        }
    }
}

int tg_ui_line_height(tg_ui *ui, int font) {
    return font >= 0 && font < TG_FONT_COUNT ? ui->font[font].line_h : 0;
}

int tg_ui_text_width(tg_ui *ui, int font, const char *s) {
    if (font < 0 || font >= TG_FONT_COUNT || !s) return 0;
    int w = 0;
    glyph_t g;
    while (*s) if (glyph(&ui->font[font], utf8_next(&s), &g) == 0) w += g.adv;
    return w;
}

int tg_ui_text(tg_ui *ui, int font, int x, int y, const char *s, uint32_t argb) {
    if (font < 0 || font >= TG_FONT_COUNT || !s) return 0;
    const ui_font *f = &ui->font[font];
    int pen = x;
    glyph_t g;
    while (*s) {
        if (glyph(f, utf8_next(&s), &g) < 0) continue;
        const uint8_t *a = f->data + g.off;
        for (int gy = 0; gy < g.h; gy++) {
            int py = y + g.yo + gy;
            if (py < 0 || py >= TG_UI_H) continue;
            uint32_t *row = ui->px + (size_t)py * TG_UI_W;
            for (int gx = 0; gx < g.w; gx++) {
                int px = pen + g.xo + gx;
                if (px < 0 || px >= TG_UI_W) continue;
                unsigned cov = a[gy * g.w + gx];
                if (cov) blend(&row[px], argb, cov);
            }
        }
        pen += g.adv;
    }
    return pen - x;
}

/* text cut to max_w with "…" */
static int text_fit(tg_ui *ui, int font, int x, int y, const char *s, int max_w, uint32_t argb) {
    if (tg_ui_text_width(ui, font, s) <= max_w) { return tg_ui_text(ui, font, x, y, s, argb); }
    char buf[256];
    size_t n = strlen(s);
    if (n >= sizeof buf - 4) n = sizeof buf - 4;
    while (n > 0) {
        memcpy(buf, s, n);
        while (n > 0 && ((uint8_t)buf[n] & 0xc0) == 0x80) n--;   /* don't split a character */
        memcpy(buf + n, "…", sizeof "…");
        if (tg_ui_text_width(ui, font, buf) <= max_w) break;
        n--;
    }
    return tg_ui_text(ui, font, x, y, buf, argb);
}

/* ---- screens ----------------------------------------------------------- */

#define PANEL_X 400
#define PANEL_W 1120
#define ROW_H 104
#define ROW_GAP 12
#define LIST_Y 300
#define LIST_BOTTOM 924

/* popup card: opaque (only its rounded corners let the UI show); the edge is the accent
 * at 23 % over the card, mixed in advance */
#define C_CARD       0xff0b1315u
#define C_CARD_EDGE  0xff1e3f3du

static void chrome(tg_ui *ui, const char *title, const char *subtitle) {
    if (ui->popup) {
        memset(ui->px, 0, (size_t)TG_UI_W * TG_UI_H * 4);
        tg_ui_rect(ui, POP_X, POP_Y, POP_W, POP_H, 40, C_CARD);
        tg_ui_outline(ui, POP_X, POP_Y, POP_W, POP_H, 40, 2, C_CARD_EDGE);
    } else {
        tg_ui_gradient(ui, C_BG_TOP, C_BG_BOTTOM);
    }
    /* brand mark: the two lenses of docs/images/mark.svg at 56 px, the back one at 45 %
     * (drawn first: where they overlap the front lens wins, as in the SVG) */
    int bx = PANEL_X, by = 150;
    tg_ui_outline(ui, bx + 30, by + 4, 56, 56, 28, 9, C_ACCENT_BACK);
    tg_ui_outline(ui, bx, by + 4, 56, 56, 28, 9, C_ACCENT);
    tg_ui_rect(ui, bx + 19, by + 23, 18, 18, 9, C_ACCENT);
    /* the note (tg_ui_note) at the right end of the title line; the title is cut short of it */
    int title_end = PANEL_X + PANEL_W;
    if (ui->note && *ui->note) {
        int lh = tg_ui_line_height(ui, TG_FONT_STRONG);
        int w = tg_ui_text_width(ui, TG_FONT_STRONG, ui->note) + 48, h = lh + 16;
        int x = title_end - w, y = by + (64 - h) / 2;
        tg_ui_rect(ui, x, y, w, h, h / 2, C_ACCENT);
        tg_ui_text(ui, TG_FONT_STRONG, x + 24, y + 8, ui->note, C_ACCENT_INK);
        title_end = x - 24;
    }
    ui->note = NULL;
    text_fit(ui, TG_FONT_TITLE, bx + 114, by - 2, title, title_end - (bx + 114), C_TEXT);
    if (subtitle && *subtitle) tg_ui_text(ui, TG_FONT_BODY, bx + 114, by + 66, subtitle, C_MUTED);
}

static void hint_line(tg_ui *ui, const char *hint) {
    if (!hint || !*hint) return;
    tg_ui_rect(ui, PANEL_X, 940, PANEL_W, 1, 0, C_LINE);
    tg_ui_text(ui, TG_FONT_SMALL, PANEL_X, 962, hint, C_MUTED);
}

/* A switch with its state in words: on the goggles' small, dim picture the knob's side alone is
 * easy to misread, so "ON" (accent) or "OFF" (muted) stands left of it and the off track gets an
 * edge. Returns the width used, ending at x_end. */
#define SWITCH_W 92
#define SWITCH_H 48
static int toggle(tg_ui *ui, int x_end, int y, int on) {
    int x = x_end - SWITCH_W;
    if (on) {
        tg_ui_rect(ui, x, y, SWITCH_W, SWITCH_H, SWITCH_H / 2, C_ACCENT);
        tg_ui_rect(ui, x + 48, y + 4, 40, 40, 20, C_ACCENT_INK);
    } else {
        tg_ui_rect(ui, x, y, SWITCH_W, SWITCH_H, SWITCH_H / 2, C_OFF);
        tg_ui_outline(ui, x, y, SWITCH_W, SWITCH_H, SWITCH_H / 2, 3, C_MUTED);
        tg_ui_rect(ui, x + 6, y + 6, 36, 36, 18, C_MUTED);
    }
    /* the words right-aligned on the wider one, so every row's switch and word line up */
    int ww = tg_ui_text_width(ui, TG_FONT_STRONG, "OFF");
    const char *w = on ? "ON" : "OFF";
    int lh = tg_ui_line_height(ui, TG_FONT_STRONG);
    tg_ui_text(ui, TG_FONT_STRONG, x - 20 - tg_ui_text_width(ui, TG_FONT_STRONG, w), y + (SWITCH_H - lh) / 2 + 2, w,
               on ? C_ACCENT : C_MUTED);
    return SWITCH_W + 20 + ww;
}

static int row_h(const tg_ui_item *it) {
    if (it->kind == TG_ITEM_HEADER) return 64;
    if (it->kind == TG_ITEM_TEXT) return it->detail ? 92 : 64;
    return ROW_H;
}

static int row_gap(const tg_ui_item *it) {
    return it->kind == TG_ITEM_HEADER ? 0 : it->kind == TG_ITEM_TEXT ? 4 : ROW_GAP;
}

int tg_ui_selectable(const tg_ui_item *it) {
    return it->kind != TG_ITEM_TEXT && it->kind != TG_ITEM_HEADER && it->kind != TG_ITEM_TILE &&
           it->kind != TG_ITEM_HERO && it->kind != TG_ITEM_ROW && it->kind != TG_ITEM_NOTE;
}

int tg_ui_move(const tg_ui_item *items, int n, int sel, int dir) {
    if (sel < 0 || sel >= n) sel = dir < 0 ? 0 : n - 1;
    if (!dir) {
        for (int i = 0; i < n; i++) if (tg_ui_selectable(&items[(sel + i) % n])) return (sel + i) % n;
        return -1;
    }
    for (int i = 1; i <= n; i++) {
        int j = ((sel + dir * i) % n + n) % n;
        if (tg_ui_selectable(&items[j])) return j;
    }
    return -1;
}

static void dot(tg_ui *ui, int x, int y, uint32_t c) { tg_ui_rect(ui, x, y, 20, 20, 10, c); }

static const char *keys_of(const tg_ui_item *it) {
    switch (it->kind) {
    case TG_ITEM_SUBMENU: return "OK  open";
    case TG_ITEM_TOGGLE: return "OK  switch on/off";
    case TG_ITEM_CHOICE: return "Left/Right  change";
    case TG_ITEM_PICKER: return "OK  choose";
    case TG_ITEM_OPTION: return "OK  pick";
    case TG_ITEM_SLIDER: return "Left/Right  adjust";
    case TG_ITEM_ACTION: return "OK  run";
    default: return NULL;
    }
}

static void draw_row(tg_ui *ui, const tg_ui_item *it, int y, int sel) {
    int h = row_h(it), lh = tg_ui_line_height(ui, TG_FONT_STRONG), bh = tg_ui_line_height(ui, TG_FONT_BODY);
    int rx = PANEL_X + PANEL_W - 36, lx = PANEL_X + 36;
    if (it->kind == TG_ITEM_HEADER) {
        int sh = tg_ui_line_height(ui, TG_FONT_SMALL), ty = y + h - sh - 8;
        int w = tg_ui_text(ui, TG_FONT_SMALL, PANEL_X + 8, ty, it->label, C_ACCENT);
        tg_ui_rect(ui, PANEL_X + 8 + w + 20, ty + sh / 2, PANEL_W - w - 28, 2, 0, C_LINE);
        return;
    }
    if (it->kind == TG_ITEM_TEXT) {
        int tx = PANEL_X + 24, ty = it->detail ? y + 8 : y + (h - bh) / 2;
        if (it->dot) { dot(ui, tx, ty + (bh - 20) / 2, it->dot); tx += 36; }
        int vw = 0;
        if (it->value) {
            vw = tg_ui_text_width(ui, TG_FONT_STRONG, it->value);
            int max = (PANEL_W - 48) / 2;
            if (vw > max) vw = max;
            text_fit(ui, TG_FONT_STRONG, PANEL_X + PANEL_W - 24 - vw, ty, it->value, vw, C_TEXT);
        }
        int max_w = PANEL_X + PANEL_W - 24 - vw - 24 - tx;
        text_fit(ui, TG_FONT_BODY, tx, ty, it->label, max_w, C_MUTED);
        if (it->detail) text_fit(ui, TG_FONT_SMALL, tx, ty + bh + 2, it->detail, PANEL_X + PANEL_W - 24 - tx, C_MUTED);
        tg_ui_rect(ui, PANEL_X + 24, y + h + 1, PANEL_W - 48, 1, 0, C_LINE);
        return;
    }
    if (it->kind == TG_ITEM_ACTION) {
        uint32_t edge = it->danger ? C_DANGER : sel ? C_ACCENT : C_MUTED;
        tg_ui_rect(ui, PANEL_X, y, PANEL_W, h, h / 2, sel ? C_ROW_SEL : C_PANEL);
        tg_ui_outline(ui, PANEL_X, y, PANEL_W, h, h / 2, sel ? 4 : 2, edge);
        if (sel && it->danger) tg_ui_outline(ui, PANEL_X - 5, y - 5, PANEL_W + 10, h + 10, h / 2 + 5, 3, C_ACCENT);
        int ty = it->detail ? y + 14 : y + (h - lh) / 2 + 2;
        int w = tg_ui_text_width(ui, TG_FONT_STRONG, it->label);
        tg_ui_text(ui, TG_FONT_STRONG, PANEL_X + (PANEL_W - w) / 2, ty, it->label, it->danger ? C_DANGER : C_TEXT);
        if (it->detail) {
            int dw = tg_ui_text_width(ui, TG_FONT_SMALL, it->detail);
            tg_ui_text(ui, TG_FONT_SMALL, PANEL_X + (PANEL_W - dw) / 2, ty + lh + 2, it->detail, C_MUTED);
        }
        return;
    }
    tg_ui_rect(ui, PANEL_X, y, PANEL_W, h, 20, sel ? C_ROW_SEL : C_ROW);
    if (sel) tg_ui_outline(ui, PANEL_X - 3, y - 3, PANEL_W + 6, h + 6, 23, 4, C_ACCENT);
    int ty = it->detail ? y + 16 : y + (h - lh) / 2 + 2;
    int value_w = 0;
    if (it->kind == TG_ITEM_TOGGLE) {
        value_w = toggle(ui, rx, y + (h - SWITCH_H) / 2, it->value && it->value[0] == '1');
    } else if (it->kind == TG_ITEM_CHOICE && it->value) {
        int aw = tg_ui_text_width(ui, TG_FONT_STRONG, "‹");
        int vw = tg_ui_text_width(ui, TG_FONT_STRONG, it->value), cw = vw + 48, ch = lh + 12;
        int cy = y + (h - ch) / 2, vy = y + (h - lh) / 2 + 2;
        uint32_t arrows = sel ? C_ACCENT : C_MUTED;
        value_w = aw + 16 + cw + 16 + aw;
        tg_ui_text(ui, TG_FONT_STRONG, rx - value_w, vy, "‹", arrows);
        tg_ui_rect(ui, rx - aw - 16 - cw, cy, cw, ch, ch / 2, C_OFF);
        tg_ui_text(ui, TG_FONT_STRONG, rx - aw - 16 - cw + 24, vy, it->value, sel ? C_ACCENT : C_TEXT);
        tg_ui_text(ui, TG_FONT_STRONG, rx - aw, vy, "›", arrows);
    } else if (it->kind == TG_ITEM_PICKER && it->value) {
        int vw = tg_ui_text_width(ui, TG_FONT_STRONG, it->value), cw = vw + 24 + 20 + 24 + 20, ch = lh + 12;
        int max = PANEL_W / 2;
        if (cw > max) { vw -= cw - max; cw = max; }
        int cx = rx - cw, cy = y + (h - ch) / 2, vy = y + (h - lh) / 2 + 2;
        tg_ui_rect(ui, cx, cy, cw, ch, 14, sel ? C_ROW : C_OFF);
        tg_ui_outline(ui, cx, cy, cw, ch, 14, 2, sel ? C_ACCENT : C_MUTED);
        text_fit(ui, TG_FONT_STRONG, cx + 24, vy, it->value, vw, sel ? C_ACCENT : C_TEXT);
        int tx = cx + cw - 24 - 20, ty = cy + ch / 2 - 5;
        for (int r = 0; r < 10; r++) tg_ui_rect(ui, tx + r, ty + r, 20 - 2 * r, 1, 0, sel ? C_ACCENT : C_MUTED);
        value_w = cw;
    } else if (it->kind == TG_ITEM_OPTION) {
        int r = 34, ox = lx, oy = y + (h - r) / 2;
        tg_ui_outline(ui, ox, oy, r, r, r / 2, 4, sel ? C_ACCENT : C_MUTED);
        if (it->value && it->value[0] == '1') tg_ui_rect(ui, ox + 9, oy + 9, r - 18, r - 18, (r - 18) / 2, C_ACCENT);
        lx += r + 24;
    } else if (it->kind == TG_ITEM_SLIDER) {
        int bw = 320, sbh = 12, bx = rx - bw, by = y + (h - sbh) / 2;
        int span = it->max > it->min ? it->max - it->min : 1;
        int p = it->pos < it->min ? it->min : it->pos > it->max ? it->max : it->pos;
        int fill = (int)((long)(p - it->min) * bw / span);
        tg_ui_rect(ui, bx, by, bw, sbh, sbh / 2, C_OFF);
        if (fill > 0) tg_ui_rect(ui, bx, by, fill, sbh, sbh / 2, C_ACCENT);
        tg_ui_rect(ui, bx + fill - 18, by + sbh / 2 - 18, 36, 36, 18, sel ? C_ACCENT : 0xffc9d4d5u);
        const char *v = it->value ? it->value : "";
        int tw = tg_ui_text_width(ui, TG_FONT_BODY, v);
        tg_ui_text(ui, TG_FONT_BODY, bx - 40 - tw, y + (h - bh) / 2 + 2, v, sel ? C_ACCENT : C_TEXT);
        value_w = bw + 40 + tw + 18;
    } else if (it->kind == TG_ITEM_SUBMENU) {
        int tl = tg_ui_line_height(ui, TG_FONT_TITLE), cw = tg_ui_text_width(ui, TG_FONT_TITLE, "›");
        tg_ui_text(ui, TG_FONT_TITLE, rx - cw, y + (h - tl) / 2, "›", sel ? C_ACCENT : C_MUTED);
        value_w = cw;
        if (it->value && *it->value) {
            int vw = tg_ui_text_width(ui, TG_FONT_BODY, it->value), max = PANEL_W / 2 - cw;
            if (vw > max) vw = max;
            text_fit(ui, TG_FONT_BODY, rx - cw - 24 - vw, y + (h - bh) / 2 + 2, it->value, vw, C_MUTED);
            value_w += 24 + vw;
        }
    }
    if (it->dot) { dot(ui, lx, ty + (lh - 20) / 2, it->dot); lx += 36; }
    int max_w = PANEL_X + PANEL_W - 36 - value_w - 32 - lx;
    text_fit(ui, sel ? TG_FONT_STRONG : TG_FONT_BODY, lx, ty, it->label, max_w, C_TEXT);
    if (it->detail) text_fit(ui, TG_FONT_SMALL, lx, ty + lh + 2, it->detail, max_w, C_MUTED);
}

void tg_ui_list(tg_ui *ui, const char *title, const char *subtitle, const tg_ui_item *items, int n,
                int selected, const char *hint) {
    chrome(ui, title, subtitle);
    int top = subtitle && *subtitle ? LIST_Y : LIST_Y - 30, avail = LIST_BOTTOM - top;
    int first = 0;
    if (selected >= 0 && selected < n) {
        for (;;) {
            int end = 0;
            for (int i = first; i <= selected; i++) end += row_h(&items[i]) + (i < selected ? row_gap(&items[i]) : 0);
            if (end <= avail || first == selected) break;
            first++;
        }
    }
    int y = top, last = first;
    for (int i = first; i < n; i++) {
        if (y + row_h(&items[i]) > top + avail) break;
        draw_row(ui, &items[i], y, i == selected);
        y += row_h(&items[i]) + row_gap(&items[i]);
        last = i + 1;
    }
    if (first > 0) tg_ui_text(ui, TG_FONT_SMALL, PANEL_X + PANEL_W / 2, top - 36, "···", C_MUTED);
    if (last < n) tg_ui_text(ui, TG_FONT_SMALL, PANEL_X + PANEL_W / 2, LIST_BOTTOM - 4, "···", C_MUTED);
    const char *k = selected >= 0 && selected < n ? keys_of(&items[selected]) : NULL;
    char line[200];
    if (k && hint && *hint) snprintf(line, sizeof line, "%s   ·   %s", k, hint);
    else snprintf(line, sizeof line, "%s", k ? k : hint ? hint : "");
    hint_line(ui, line);
}

int tg_ui_pick(tg_ui *ui, const char *title, const char *const *options, int n, int current) {
    enum { MAX = 64 };
    tg_ui_item it[MAX];
    if (n > MAX) n = MAX;
    for (int i = 0; i < n; i++) it[i] = (tg_ui_item){ .label = options[i], .value = i == current ? "1" : "0", .kind = TG_ITEM_OPTION };
    int sel = current >= 0 && current < n ? current : 0;
    for (;;) {
        tg_ui_list(ui, title, "Choose one", it, n, sel, "Back  cancel");
        tg_ui_present(ui);
        int k = tg_ui_key(ui, -1);
        if (k == TG_UI_UP) sel = (sel + n - 1) % n;
        else if (k == TG_UI_DOWN) sel = (sel + 1) % n;
        else if (k == TG_UI_OK || k == TG_UI_RIGHT) return sel;
        else if (k == TG_UI_BACK || k == TG_UI_LEFT) return -1;
        else if (k == TG_UI_EXIT) return -2;
    }
}

int tg_ui_confirm(tg_ui *ui, const char *title, const char *text, const char *ok, int danger) {
    chrome(ui, title, NULL);
    if (text) tg_ui_text(ui, TG_FONT_BODY, PANEL_X, LIST_Y, text, C_MUTED);
    int lh = tg_ui_line_height(ui, TG_FONT_STRONG), bw = (PANEL_W - 40) / 2, y = LIST_Y + 140;
    char a[96];
    snprintf(a, sizeof a, "OK   %s", ok);
    tg_ui_rect(ui, PANEL_X, y, bw, ROW_H, ROW_H / 2, danger ? C_DANGER : C_ACCENT);
    int w = tg_ui_text_width(ui, TG_FONT_STRONG, a);
    tg_ui_text(ui, TG_FONT_STRONG, PANEL_X + (bw - w) / 2, y + (ROW_H - lh) / 2 + 2, a, danger ? 0xffffffffu : C_ACCENT_INK);
    tg_ui_outline(ui, PANEL_X + bw + 40, y, bw, ROW_H, ROW_H / 2, 3, C_MUTED);
    w = tg_ui_text_width(ui, TG_FONT_STRONG, "Back   Cancel");
    tg_ui_text(ui, TG_FONT_STRONG, PANEL_X + bw + 40 + (bw - w) / 2, y + (ROW_H - lh) / 2 + 2, "Back   Cancel", C_TEXT);
    tg_ui_present(ui);
    for (;;) {
        int k = tg_ui_key(ui, -1);
        if (k == TG_UI_OK) return 1;
        if (k == TG_UI_BACK) return 0;
        if (k == TG_UI_EXIT) return -1;
    }
}

void tg_ui_message(tg_ui *ui, const char *title, const char *text) {
    chrome(ui, title, NULL);
    if (text) tg_ui_text(ui, TG_FONT_BODY, PANEL_X, LIST_Y + 20, text, C_MUTED);
}

void tg_ui_note(tg_ui *ui, const char *text) { ui->note = text; }

/* ---- the two-pane screen ----------------------------------------------- */

#define PAD 26
#define RAIL_W 300
#define PANE_GAP 24
#define TAB_H 100
#define TAB_GAP 10
#define P_ROW 96
#define P_ROW_GAP 10
#define P_TILE 190
#define P_TILE_GAP 16
#define P_HERO 152
#define P_HERO_GAP 12
#define P_HEAD 40
#define P_HEAD_GAP 6
#define P_LIVE 48
#define P_LIVE_GAP 6
#define P_SLIM 36
#define P_SLIM_GAP 2
#define P_ALERT 38
#define P_ALERT_GAP 3
#define P_NOTE 30
#define P_STRIP 52
#define P_STRIP_GAP 14
#define P_BAR 84

#define C_RAIL        0xff091113u
#define C_RAIL_ROW    0xff101d20u
#define C_PANE_TILE   0xff122226u
#define C_PANE_SEL    0xff1a2f33u
#define C_PANE_CHIP   0xff1c2d30u
#define C_ACCENT_DEEP 0xff123a35u
#define C_SCRIM       0xc0000000u

typedef struct { int x, y, w, h; } pb;

static pb cbox(tg_ui *ui) {
    return ui->popup ? (pb){ POP_X, POP_Y, POP_W, POP_H } : (pb){ 0, 0, TG_UI_W, TG_UI_H };
}

static void arc_dots(tg_ui *ui, int cx, int cy, int r, int a0, int a1, uint32_t c) {
    for (int a = a0; a <= a1; a += 7) {
        float t = (float)a * 3.14159265f / 180.0f;
        int x = cx + (int)lroundf(cosf(t) * (float)r), y = cy - (int)lroundf(sinf(t) * (float)r);
        tg_ui_rect(ui, x - 3, y - 3, 7, 7, 3, c);
    }
}

static void person_icon(tg_ui *ui, int x, int y, int s, uint32_t c) {
    tg_ui_outline(ui, x + s / 2 - 6, y, 12, 12, 6, 3, c);
    tg_ui_rect(ui, x + 1, y + 16, s - 2, s - 16, (s - 16) / 2, c);
}

int tg_ui_icon_named(const char *name) {
    static const struct { const char *name; int icon; } named[] = {
        { "signal", TG_ICON_SIGNAL }, { "router", TG_ICON_ROUTER }, { "wifi", TG_ICON_WIFI },
        { "cast", TG_ICON_CAST }, { "display", TG_ICON_DISPLAY }, { "picture", TG_ICON_PICTURE },
        { "person", TG_ICON_PERSON }, { "devices", TG_ICON_DEVICES }, { "fault", TG_ICON_FAULT },
        { "settings", TG_ICON_SETTINGS },
    };
    for (size_t i = 0; name && i < sizeof named / sizeof named[0]; i++)
        if (!strcmp(name, named[i].name)) return named[i].icon;
    return TG_ICON_NONE;
}

static void tg_icon(tg_ui *ui, int kind, int x, int y, int s, int level, uint32_t c, uint32_t bg) {
    int cx = x + s / 2;
    switch (kind) {
    case TG_ICON_HOME: {
        int d = s - 14;
        tg_ui_outline(ui, x + 8, y + 6, d, d, d / 2, 4, c);
        tg_ui_outline(ui, x + 2, y + 2, d, d, d / 2, 4, c);
        tg_ui_rect(ui, cx + 1, y + s / 2 + 1, 7, 7, 4, c);
        break;
    }
    case TG_ICON_WIFI:
        tg_ui_rect(ui, cx - 3, y + s - 9, 7, 7, 4, c);
        arc_dots(ui, cx, y + s - 6, 11, 32, 148, c);
        arc_dots(ui, cx, y + s - 6, 21, 34, 146, c);
        break;
    case TG_ICON_CAST:
        tg_ui_outline(ui, x + 2, y + 2, s - 4, s - 13, 5, 3, c);
        tg_ui_rect(ui, cx - 5, y + s - 11, 10, 4, 2, c);
        tg_ui_rect(ui, cx - 10, y + s - 5, 20, 3, 2, c);
        arc_dots(ui, x + 4, y + s - 4, 9, 0, 70, c);
        arc_dots(ui, x + 4, y + s - 4, 17, 0, 55, c);
        break;
    case TG_ICON_APPS: {
        int q = (s - 9) / 2;
        tg_ui_rect(ui, x + 1, y + 4, q, q, 4, c);
        tg_ui_rect(ui, x + q + 8, y + 4, q, q, 4, c);
        tg_ui_rect(ui, x + 1, y + q + 12, q, q, 4, c);
        tg_ui_rect(ui, x + q + 8, y + q + 12, q, q, 4, c);
        break;
    }
    case TG_ICON_SETTINGS:
        for (int i = 0; i < 3; i++) {
            int ly = y + 7 + i * 11;
            tg_ui_rect(ui, x + 2, ly + 3, s - 4, 4, 2, c);
            int kx = x + 5 + (i == 0 ? 3 : i == 1 ? s / 2 - 4 : s - 17);
            tg_ui_rect(ui, kx - 2, ly - 2, 13, 14, 5, bg);
            tg_ui_rect(ui, kx, ly, 9, 10, 4, c);
        }
        break;
    case TG_ICON_SYSTEM: {
        int d = s - 12;
        tg_ui_outline(ui, x + 6, y + 6, d, d, d / 2, 4, c);
        tg_ui_rect(ui, cx - 7, y + 1, 14, 13, 5, bg);
        tg_ui_rect(ui, cx - 2, y + 7, 4, d / 2 + 3, 2, c);
        break;
    }
    case TG_ICON_SIGNAL: {
        static const int hs[4] = { 8, 14, 20, 26 };
        int n = level < 0 ? 0 : level > 4 ? 4 : level;
        for (int i = 0; i < 4; i++) {
            int bw = s * 5 / 36, bh = s * hs[i] / 36, bx = x + s * 4 / 36 + i * s * 8 / 36;
            tg_ui_rect(ui, bx, y + s * 27 / 36 - bh, bw < 2 ? 2 : bw, bh < 2 ? 2 : bh, 1,
                       i < n ? c : (c & 0xffffff) | 0x55000000u);
        }
        break;
    }
    case TG_ICON_ROUTER: {
        int cy = y + s * 9 / 36, dot = s * 3 / 36 < 2 ? 2 : s * 3 / 36;
        tg_ui_rect(ui, cx - dot, cy - dot, dot * 2, dot * 2, dot, c);
        arc_dots(ui, cx, cy, s * 10 / 36, 30, 150, c);
        arc_dots(ui, cx, cy, s * 16 / 36, 32, 148, c);
        tg_ui_rect(ui, cx - s / 18, cy, s / 9 < 2 ? 2 : s / 9, y + s * 28 / 36 - cy, 1, c);
        tg_ui_rect(ui, cx - s * 7 / 36, y + s * 25 / 36, s * 14 / 36, s * 3 / 36 < 2 ? 2 : s * 3 / 36, 1, c);
        break;
    }
    case TG_ICON_DEVICES:
        person_icon(ui, x + 2, y + 3, s - 8, c);
        person_icon(ui, x + s / 2 + 2, y + 9, s - 14, c);
        break;
    case TG_ICON_FAULT:
        tg_ui_rect(ui, cx - s / 12, y + s / 18, s / 6 < 3 ? 3 : s / 6, s * 17 / 36, s / 12, c);
        tg_ui_rect(ui, cx - s / 12, y + s * 23 / 36, s / 6 < 3 ? 3 : s / 6, s * 5 / 36, s / 12, c);
        break;
    case TG_ICON_PERSON:
        person_icon(ui, x + 2, y + 2, s - 4, c);
        break;
    case TG_ICON_DISPLAY:
        tg_ui_outline(ui, x + 2, y + 2, s - 4, s - 13, 5, 3, c);
        tg_ui_rect(ui, cx - 5, y + s - 11, 10, 4, 2, c);
        tg_ui_rect(ui, cx - 10, y + s - 5, 20, 3, 2, c);
        break;
    case TG_ICON_PICTURE:
        tg_ui_outline(ui, x + 2, y + 4, s - 4, s - 10, 5, 3, c);
        tg_ui_rect(ui, x + 8, y + 11, 7, 7, 4, c);
        tg_ui_rect(ui, x + 9, y + s - 16, s - 18, s / 2, 2, c);
        break;
    case TG_ICON_LOGS:
        tg_ui_outline(ui, x + 2, y + 5, s - 4, s - 10, 6, 3, c);
        tg_ui_text(ui, TG_FONT_SMALL, x + 7, y + 9, "›", c);
        tg_ui_rect(ui, x + 18, y + 21, s - 25, 3, 1, c);
        tg_ui_rect(ui, x + 18, y + 28, s - 30, 3, 1, c);
        break;
    default: break;
    }
}

static void chip_at(tg_ui *ui, int x, int y, const char *text, uint32_t fg, uint32_t bg) {
    int w = tg_ui_text_width(ui, TG_FONT_SMALL, text) + 22, h = 34;
    tg_ui_rect(ui, x, y, w, h, h / 2, bg);
    tg_ui_text(ui, TG_FONT_SMALL, x + 11, y + 3, text, fg);
}

static int chip_right(tg_ui *ui, int x_right, int y, const char *text, int icon, int level, uint32_t fg,
                      uint32_t bg) {
    int iw = icon ? 30 : 0, tw = text && *text ? tg_ui_text_width(ui, TG_FONT_SMALL, text) : 0;
    int w = 16 + iw + (iw && tw ? 8 : 0) + tw + 18, h = 34;
    int x = x_right - w;
    tg_ui_rect(ui, x, y, w, h, h / 2, bg);
    if (icon) tg_icon(ui, icon, x + 12, y + (h - 26) / 2, 26, level, fg, bg);
    if (tw) tg_ui_text(ui, TG_FONT_SMALL, x + 12 + iw + (iw ? 8 : 0), y + 3, text, fg);
    return w;
}

static void draw_tab(tg_ui *ui, const tg_ui_tab *t, pb r, int active, int rail_focus, int dim) {
    uint32_t bg, fg;
    if (dim && active) { bg = 0xff12262au; fg = 0xff6fb3adu; }
    else if (dim) { bg = C_RAIL_ROW; fg = 0xff657678u; }
    else if (active && rail_focus) { bg = C_ACCENT; fg = C_ACCENT_INK; }
    else if (active) { bg = C_ACCENT_DEEP; fg = C_ACCENT; }
    else { bg = C_RAIL_ROW; fg = C_MUTED; }
    tg_ui_rect(ui, r.x, r.y, r.w, r.h, 20, bg);
    if (active && rail_focus && !dim) tg_ui_outline(ui, r.x - 2, r.y - 2, r.w + 4, r.h + 4, 22, 2, C_ACCENT);
    else if (!active) tg_ui_outline(ui, r.x, r.y, r.w, r.h, 20, 1, 0x14ffffff);
    tg_icon(ui, t->icon, r.x + 14, r.y + (r.h - 34) / 2, 34, 4, fg, bg);
    int vw = t->value ? tg_ui_text_width(ui, TG_FONT_SMALL, t->value) : 0;
    int max = r.w - 62 - 16 - (vw ? vw + 12 : 0);
    text_fit(ui, TG_FONT_STRONG, r.x + 62, r.y + (r.h - 48) / 2 + 2, t->label, max, fg);
    if (t->value) {
        int vy = r.y + (r.h - 37) / 2;
        if (t->dot) dot(ui, r.x + r.w - 14 - vw - 24, vy + 10, t->dot);
        tg_ui_text(ui, TG_FONT_SMALL, r.x + r.w - 14 - vw, vy, t->value, active && !dim ? fg : C_MUTED);
    } else if (t->dot) {
        dot(ui, r.x + r.w - 30, r.y + (r.h - 20) / 2, t->dot);
    }
}

static void draw_live(tg_ui *ui, const tg_ui_screen *s, pb r) {
    int n = s->nlive > 2 ? 2 : s->nlive;
    if (n <= 0) return;
    int y = r.y + r.h - 22 - n * 42 - 26;
    tg_ui_rect(ui, r.x + 22, y - 26, r.w - 44, 1, 0, C_LINE);
    tg_ui_text(ui, TG_FONT_SMALL, r.x + 22, y - 60, "LIVE", C_ACCENT);
    for (int i = 0; i < n; i++) {
        const tg_ui_line *l = &s->live[i];
        int ly = y + i * 42;
        if (l->dot) dot(ui, r.x + 24, ly + 11, l->dot);
        text_fit(ui, TG_FONT_SMALL, r.x + 52, ly, l->label, 110, C_MUTED);
        if (l->value) {
            int vw = tg_ui_text_width(ui, TG_FONT_SMALL, l->value);
            if (vw > 150) vw = 150;
            text_fit(ui, TG_FONT_SMALL, r.x + r.w - 20 - vw, ly, l->value, vw, C_TEXT);
        }
    }
}

static void draw_head(tg_ui *ui, const tg_ui_screen *s, pb c, int px, int pw) {
    int y = c.y + PAD, tend = px + pw;
    if (s->head.crumb) tg_ui_text(ui, TG_FONT_SMALL, px, y - 2, s->head.crumb, C_ACCENT);
    if (s->head.note && *s->head.note) {
        int nw = tg_ui_text_width(ui, TG_FONT_STRONG, s->head.note) + 44, nh = 60;
        int nx = tend - nw, ny = y + 34 + (74 - nh) / 2;
        tg_ui_rect(ui, nx, ny, nw, nh, nh / 2, C_ACCENT);
        tg_ui_text(ui, TG_FONT_STRONG, nx + 22, ny + (nh - 48) / 2 + 2, s->head.note, C_ACCENT_INK);
        tend = nx - 22;
    }
    text_fit(ui, TG_FONT_TITLE, px, y + 34, s->head.title ? s->head.title : "", tend - px, C_TEXT);
    if (s->head.subtitle)
        text_fit(ui, TG_FONT_SMALL, px, y + 112, s->head.subtitle, pw - (s->head.status ? 380 : 0), C_MUTED);
    if (s->head.status) {
        int sw = tg_ui_text_width(ui, TG_FONT_SMALL, s->head.status);
        if (sw > 360) sw = 360;
        text_fit(ui, TG_FONT_SMALL, px + pw - sw, y + 112, s->head.status, sw, C_MUTED);
    }
    tg_ui_rect(ui, px, y + 152, pw, 1, 0, C_LINE);
}

static void row_shell(tg_ui *ui, pb r, int focused, int danger) {
    tg_ui_rect(ui, r.x, r.y, r.w, r.h, 18, focused ? C_PANE_SEL : C_PANE_TILE);
    if (focused) {
        uint32_t e = danger ? C_DANGER : C_ACCENT;
        tg_ui_outline(ui, r.x, r.y, r.w, r.h, 18, 2, e);
        tg_ui_rect(ui, r.x + 2, r.y + (r.h - 40) / 2, 5, 40, 3, e);
    } else if (danger) {
        tg_ui_outline(ui, r.x, r.y, r.w, r.h, 18, 1, 0x55ff6b6b);
    }
}

static void draw_tile(tg_ui *ui, const tg_ui_item *it, pb r) {
    tg_ui_rect(ui, r.x, r.y, r.w, r.h, 22, C_PANE_TILE);
    tg_ui_outline(ui, r.x, r.y, r.w, r.h, 22, 1, 0x18ffffff);
    int lx = r.x + 24;
    if (it->icon) {
        tg_icon(ui, it->icon, r.x + 22, r.y + 9, 30, it->level, it->dot ? it->dot : C_ACCENT, C_PANE_TILE);
        lx += 44;
    } else if (it->dot) {
        dot(ui, r.x + 24, r.y + 22, it->dot);
        lx += 34;
    }
    tg_ui_text(ui, TG_FONT_SMALL, lx, r.y + 14, it->label, C_MUTED);
    if (it->tag || it->icon)
        chip_right(ui, r.x + r.w - 24, r.y + 14, it->tag, it->icon, it->level, C_ACCENT, C_ACCENT_DEEP);
    text_fit(ui, TG_FONT_TITLE, r.x + 24, r.y + 56, it->value ? it->value : "", r.w - 48, C_TEXT);
    if (it->detail) text_fit(ui, TG_FONT_SMALL, r.x + 24, r.y + r.h - 46, it->detail, r.w - 48, C_MUTED);
}

static void draw_hero(tg_ui *ui, const tg_ui_item *it, pb r) {
    tg_ui_rect(ui, r.x, r.y, r.w, r.h, 20, C_PANE_TILE);
    tg_ui_outline(ui, r.x, r.y, r.w, r.h, 20, 1, 0x18ffffff);
    if (it->dot) dot(ui, r.x + 22, r.y + 9, it->dot);
    int lx = r.x + 22 + (it->dot ? 32 : 0);
    tg_ui_text(ui, TG_FONT_SMALL, lx, r.y + 2, it->label, C_MUTED);
    if (it->tag && *it->tag)
        chip_right(ui, r.x + r.w - 20, r.y + 6, it->tag, it->icon, it->level, C_ACCENT, C_ACCENT_DEEP);
    text_fit(ui, TG_FONT_TITLE, r.x + 22, r.y + 34, it->value ? it->value : "", r.w - 44, C_TEXT);
    if (it->detail) text_fit(ui, TG_FONT_SMALL, r.x + 22, r.y + r.h - 42, it->detail, r.w - 44, C_MUTED);
}

static int mini_toggle(tg_ui *ui, int x_end, int y, int on) {
    int w = 54, h = 30, x = x_end - w;
    if (on) {
        tg_ui_rect(ui, x, y, w, h, h / 2, C_ACCENT);
        tg_ui_rect(ui, x + w - h + 2, y + 2, h - 4, h - 4, (h - 4) / 2, C_ACCENT_INK);
    } else {
        tg_ui_rect(ui, x, y, w, h, h / 2, C_OFF);
        tg_ui_outline(ui, x, y, w, h, h / 2, 2, C_MUTED);
        tg_ui_rect(ui, x + 2, y + 2, h - 4, h - 4, (h - 4) / 2, C_MUTED);
    }
    const char *word = on ? "ON" : "OFF";
    int ww = tg_ui_text_width(ui, TG_FONT_SMALL, "OFF");
    tg_ui_text(ui, TG_FONT_SMALL, x - 10 - ww, y + (h - 37) / 2 + 3, word, on ? C_ACCENT : C_MUTED);
    return w + 10 + ww;
}

static void pane_row(tg_ui *ui, const tg_ui_item *it, pb r, int focused) {
    int lh = tg_ui_line_height(ui, TG_FONT_STRONG);
    if (it->kind == TG_ITEM_HEADER) {
        int sh = tg_ui_line_height(ui, TG_FONT_SMALL), w = tg_ui_text(ui, TG_FONT_SMALL, r.x, r.y + 2, it->label, C_ACCENT);
        tg_ui_rect(ui, r.x + w + 18, r.y + 2 + sh / 2, r.w - w - 18, 1, 0, C_LINE);
        return;
    }
    if (it->kind == TG_ITEM_TEXT) {
        int vw = 0, bh = tg_ui_line_height(ui, TG_FONT_BODY);
        if (it->value) {
            vw = tg_ui_text_width(ui, TG_FONT_STRONG, it->value);
            if (vw > r.w / 2) vw = r.w / 2;
            text_fit(ui, TG_FONT_STRONG, r.x + r.w - 8 - vw, r.y + (r.h - 48) / 2 + 2, it->value, vw, C_TEXT);
        }
        int ty = it->detail ? r.y + 6 : r.y + (r.h - bh) / 2 + 2;
        text_fit(ui, TG_FONT_SMALL, r.x + 8, ty, it->label, r.w - 16 - vw - 20, C_MUTED);
        if (it->detail) text_fit(ui, TG_FONT_SMALL, r.x + 8, ty + 38, it->detail, r.w - 16, 0xff66797bu);
        return;
    }
    if (it->kind == TG_ITEM_NOTE) {
        int vw = 0;
        if (it->value) {
            vw = tg_ui_text_width(ui, TG_FONT_SMALL, it->value);
            if (vw > r.w / 2) vw = r.w / 2;
            text_fit(ui, TG_FONT_SMALL, r.x + r.w - vw, r.y + (r.h - 37) / 2 + 1, it->value, vw, C_MUTED);
        }
        text_fit(ui, TG_FONT_SMALL, r.x, r.y + (r.h - 37) / 2 + 1, it->label, r.w - 20 - vw, C_MUTED);
        return;
    }
    if (it->kind == TG_ITEM_LIVE) {
        row_shell(ui, r, focused, it->danger);
        int lx = r.x + 22, ih = r.h - 18 > 30 ? 30 : r.h - 18;
        if (it->icon) {
            tg_icon(ui, it->icon, lx, r.y + (r.h - ih) / 2, ih, it->level, it->dot ? it->dot : C_MUTED, C_PANE_TILE);
            lx += ih + 14;
        } else if (it->dot) {
            dot(ui, lx, r.y + (r.h - 20) / 2, it->dot);
            lx += 30;
        }
        int rx = r.x + r.w - 20, cw = 0;
        if (it->sw >= 0) cw = mini_toggle(ui, rx, r.y + (r.h - 30) / 2, it->sw);
        else {
            int aw = tg_ui_text_width(ui, TG_FONT_TITLE, "›");
            tg_ui_text(ui, TG_FONT_TITLE, rx - aw, r.y + (r.h - 74) / 2, "›", focused ? C_ACCENT : C_MUTED);
            cw = aw;
        }
        int vw = 0;
        if (it->value) {
            vw = tg_ui_text_width(ui, TG_FONT_SMALL, it->value);
            int max = rx - cw - 32 - (r.x + 22 + (it->icon ? 44 : it->dot ? 30 : 0)) - 180;
            if (max < 200) max = 200;
            if (vw > max) vw = max;
            text_fit(ui, TG_FONT_SMALL, rx - cw - 16 - vw, r.y + (r.h - 37) / 2 + 2, it->value, vw, C_MUTED);
        }
        int maxw = rx - cw - 16 - vw - 16 - lx;
        text_fit(ui, focused ? TG_FONT_STRONG : TG_FONT_BODY, lx, r.y + (r.h - 48) / 2 + 2, it->label, maxw,
                 it->danger ? C_DANGER : C_TEXT);
        return;
    }
    if (it->kind == TG_ITEM_ROW) {
        int lx = r.x + 22, ih = 24;
        if (it->icon) {
            tg_icon(ui, it->icon, lx, r.y + (r.h - ih) / 2, ih, it->level, it->dot ? it->dot : C_MUTED, C_PANE_TILE);
            lx += ih + 12;
        } else if (it->dot) {
            dot(ui, lx, r.y + (r.h - 20) / 2, it->dot);
            lx += 28;
        }
        int rx = r.x + r.w - 14, tw = 0;
        if (it->tag) {
            tw = tg_ui_text_width(ui, TG_FONT_SMALL, it->tag) + 24;
            chip_at(ui, rx - tw, r.y + (r.h - 34) / 2, it->tag, C_ACCENT, C_ACCENT_DEEP);
        }
        int vw = 0;
        if (it->value) {
            vw = tg_ui_text_width(ui, TG_FONT_SMALL, it->value);
            int max = (r.w - tw) / 2;
            if (vw > max) vw = max;
            text_fit(ui, TG_FONT_SMALL, rx - tw - 14 - vw, r.y + (r.h - 37) / 2 + 1, it->value, vw, C_MUTED);
        }
        text_fit(ui, TG_FONT_SMALL, lx, r.y + (r.h - 37) / 2 + 1, it->label, rx - tw - vw - 28 - lx,
                 focused ? C_ACCENT : C_TEXT);
        return;
    }
    if (it->kind == TG_ITEM_ALERT) {
        int lvl = it->pos < 0 ? 0 : it->pos > 2 ? 2 : it->pos;
        uint32_t lc = lvl == 2 ? C_DANGER : lvl == 1 ? TG_UI_DOT_AMBER : C_MUTED;
        if (focused) {
            tg_ui_rect(ui, r.x, r.y, r.w, r.h, 12, C_PANE_SEL);
            tg_ui_rect(ui, r.x + 2, r.y + 3, 4, r.h - 6, 2, lc);
        }
        chip_at(ui, r.x + 14, r.y + (r.h - 34) / 2, lvl == 2 ? "E" : lvl == 1 ? "W" : "I", lc, C_PANE_CHIP);
        int cx = tg_ui_text_width(ui, TG_FONT_TITLE, "›"), tx = r.x + r.w - 12 - cx;
        tg_ui_text(ui, TG_FONT_TITLE, tx, r.y + (r.h - 74) / 2, "›", focused ? C_ACCENT : C_MUTED);
        int tw = it->value ? tg_ui_text_width(ui, TG_FONT_SMALL, it->value) : 0;
        if (it->value) tg_ui_text(ui, TG_FONT_SMALL, tx - 14 - tw, r.y + (r.h - 37) / 2 + 1, it->value, 0xff819698u);
        int max = tx - 14 - tw - 16 - (r.x + 34 + 16);
        text_fit(ui, TG_FONT_SMALL, r.x + 34 + 16, r.y + (r.h - 37) / 2 + 1, it->label, max, lvl == 2 ? 0xffe5858au : C_TEXT);
        return;
    }
    if (it->kind == TG_ITEM_LOG) {
        int lvl = it->pos < 0 ? 0 : it->pos > 2 ? 2 : it->pos;
        uint32_t lc = lvl == 2 ? C_DANGER : lvl == 1 ? TG_UI_DOT_AMBER : C_MUTED;
        if (focused) {
            tg_ui_rect(ui, r.x, r.y, r.w, r.h, 12, C_PANE_SEL);
            tg_ui_rect(ui, r.x + 2, r.y + 5, 4, r.h - 10, 2, C_ACCENT);
        }
        int lh = tg_ui_line_height(ui, TG_FONT_STRONG), sh = tg_ui_line_height(ui, TG_FONT_SMALL);
        tg_ui_text(ui, TG_FONT_STRONG, r.x + 20, r.y + (r.h - lh) / 2 + 1,
                   lvl == 2 ? "E" : lvl == 1 ? "W" : "I", lc);
        int tx = r.x + 54;
        if (it->value && *it->value) {
            text_fit(ui, TG_FONT_SMALL, tx, r.y + (r.h - sh) / 2 + 2, it->value, 118, 0xff819698u);
            tx += 128;
        }
        text_fit(ui, TG_FONT_BODY, tx, r.y + (r.h - 48) / 2 + 1, it->label, r.x + r.w - 18 - tx, C_TEXT);
        return;
    }
    int rx = r.x + r.w - 24;
    row_shell(ui, r, focused, it->danger);
    int lx = r.x + 26, vw = 0;
    switch (it->kind) {
    case TG_ITEM_TOGGLE:
        vw = toggle(ui, rx, r.y + (r.h - SWITCH_H) / 2, it->value && *it->value == '1');
        break;
    case TG_ITEM_CHOICE: {
        int aw = tg_ui_text_width(ui, TG_FONT_STRONG, "‹");
        int cw = (it->value ? tg_ui_text_width(ui, TG_FONT_STRONG, it->value) : 0) + 44;
        int ch = lh + 12, cy = r.y + (r.h - ch) / 2, vy = r.y + (r.h - lh) / 2 + 2;
        vw = aw + 16 + cw + 16 + aw;
        tg_ui_text(ui, TG_FONT_STRONG, rx - vw, vy, "‹", focused ? C_ACCENT : C_MUTED);
        tg_ui_rect(ui, rx - aw - 16 - cw, cy, cw, ch, ch / 2, C_PANE_CHIP);
        text_fit(ui, TG_FONT_STRONG, rx - aw - 16 - cw + 22, vy, it->value ? it->value : "", cw - 44, focused ? C_ACCENT : C_TEXT);
        tg_ui_text(ui, TG_FONT_STRONG, rx - aw, vy, "›", focused ? C_ACCENT : C_MUTED);
        break;
    }
    case TG_ITEM_PICKER: {
        int tw = it->value ? tg_ui_text_width(ui, TG_FONT_STRONG, it->value) : 0;
        int cw = tw + 70, ch = lh + 14, max = r.w / 2;
        if (cw > max) { tw -= cw - max; cw = max; }
        int cx = rx - cw, cy = r.y + (r.h - ch) / 2, vy = r.y + (r.h - lh) / 2 + 2;
        tg_ui_rect(ui, cx, cy, cw, ch, 14, C_PANE_CHIP);
        tg_ui_outline(ui, cx, cy, cw, ch, 14, 2, focused ? C_ACCENT : C_MUTED);
        text_fit(ui, TG_FONT_STRONG, cx + 22, vy, it->value ? it->value : "", tw, focused ? C_ACCENT : C_TEXT);
        int tx = cx + cw - 24 - 18, ty = cy + ch / 2 - 4;
        for (int k = 0; k < 9; k++) tg_ui_rect(ui, tx + k, ty + k, 18 - 2 * k, 1, 0, focused ? C_ACCENT : C_MUTED);
        vw = cw;
        break;
    }
    case TG_ITEM_SLIDER: {
        int bw = 280, sbh = 12, bx = rx - bw, by = r.y + (r.h - sbh) / 2;
        int span = it->max > it->min ? it->max - it->min : 1;
        int p = it->pos < it->min ? it->min : it->pos > it->max ? it->max : it->pos;
        int fill = (int)((long)(p - it->min) * bw / span);
        tg_ui_rect(ui, bx, by, bw, sbh, sbh / 2, C_OFF);
        if (fill > 0) tg_ui_rect(ui, bx, by, fill, sbh, sbh / 2, C_ACCENT);
        tg_ui_rect(ui, bx + fill - 16, by + sbh / 2 - 16, 32, 32, 16, focused ? C_ACCENT : 0xffc9d4d5u);
        const char *v = it->value ? it->value : "";
        int tw = tg_ui_text_width(ui, TG_FONT_BODY, v);
        tg_ui_text(ui, TG_FONT_BODY, bx - 32 - tw, r.y + (r.h - 48) / 2 + 2, v, focused ? C_ACCENT : C_TEXT);
        vw = bw + 32 + tw + 16;
        break;
    }
    case TG_ITEM_SUBMENU: {
        int tl = tg_ui_line_height(ui, TG_FONT_TITLE), cw = tg_ui_text_width(ui, TG_FONT_TITLE, "›");
        tg_ui_text(ui, TG_FONT_TITLE, rx - cw, r.y + (r.h - tl) / 2, "›", focused ? C_ACCENT : C_MUTED);
        vw = cw;
        if (it->value && *it->value) {
            int tw = tg_ui_text_width(ui, TG_FONT_BODY, it->value), max = r.w / 2 - cw;
            if (tw > max) tw = max;
            text_fit(ui, TG_FONT_BODY, rx - cw - 20 - tw, r.y + (r.h - 48) / 2 + 2, it->value, tw, C_MUTED);
            vw += 20 + tw;
        }
        break;
    }
    case TG_ITEM_ACTION: {
        int cw = tg_ui_text_width(ui, TG_FONT_STRONG, "OK");
        tg_ui_text(ui, TG_FONT_STRONG, rx - cw, r.y + (r.h - lh) / 2 + 2, "OK", focused ? C_ACCENT : C_MUTED);
        vw = cw;
        break;
    }
    default: break;
    }
    int ty = it->detail ? r.y + 8 : r.y + (r.h - lh) / 2 + 2;
    if (it->dot) { dot(ui, lx, ty + (lh - 20) / 2, it->dot); lx += 32; }
    int maxw = rx - vw - 24 - lx;
    int tagw = it->tag ? tg_ui_text_width(ui, TG_FONT_SMALL, it->tag) + 34 : 0;
    int lw = text_fit(ui, focused ? TG_FONT_STRONG : TG_FONT_BODY, lx, ty, it->label, maxw - tagw,
                      it->danger ? C_DANGER : C_TEXT);
    if (it->tag) chip_at(ui, lx + lw + 14, ty + (lh - 34) / 2, it->tag, it->danger ? C_DANGER : C_MUTED, C_PANE_CHIP);
    if (it->detail) text_fit(ui, TG_FONT_SMALL, lx, ty + 46, it->detail, maxw, C_MUTED);
}

static void draw_bar(tg_ui *ui, const tg_ui_item *it, pb r, int focused) {
    int n = it->value ? atoi(it->value) : 0, dirty = n > 0;
    uint32_t bg = !dirty ? C_PANE_TILE : focused ? C_ACCENT : C_ACCENT_DEEP;
    uint32_t fg = !dirty ? C_MUTED : focused ? C_ACCENT_INK : C_ACCENT;
    int lh = tg_ui_line_height(ui, TG_FONT_STRONG);
    tg_ui_rect(ui, r.x, r.y, r.w, r.h, 20, bg);
    tg_ui_outline(ui, r.x, r.y, r.w, r.h, 20, 2, dirty ? C_ACCENT : C_LINE);
    if (focused) {
        tg_ui_outline(ui, r.x - 3, r.y - 3, r.w + 6, r.h + 6, 23, 3, C_ACCENT);
        tg_ui_outline(ui, r.x - 3, r.y - 3, r.w + 6, r.h + 6, 23, 2, C_ACCENT);
    }
    dot(ui, r.x + 26, r.y + (r.h - 20) / 2, dirty ? (focused ? C_ACCENT_INK : C_ACCENT) : C_MUTED);
    int lw = tg_ui_text(ui, TG_FONT_STRONG, r.x + 56, r.y + (r.h - lh) / 2 + 2, it->label, fg);
    if (it->detail) text_fit(ui, TG_FONT_SMALL, r.x + 56 + lw + 22, r.y + (r.h - 37) / 2,
                             it->detail, r.w - 56 - lw - 22 - 200, dirty && !focused ? 0xff9fc7c2u : fg);
    if (it->value && dirty) {
        int vw = tg_ui_text_width(ui, TG_FONT_STRONG, it->value);
        tg_ui_text(ui, TG_FONT_STRONG, r.x + r.w - 26 - vw, r.y + (r.h - lh) / 2 + 2, it->value, fg);
    }
}

static int row_box(tg_ui *ui, int *x, int *y, int *w, int *h) {
    if (!ui->row_box_ok) return -1;
    if (x) *x = ui->row_box[0];
    if (y) *y = ui->row_box[1];
    if (w) *w = ui->row_box[2];
    if (h) *h = ui->row_box[3];
    return 0;
}

static int item_h(const tg_ui_item *it) {
    if (it->h > 0) return it->h;
    switch (it->kind) {
    case TG_ITEM_HEADER: return P_HEAD;
    case TG_ITEM_TILE: return P_TILE;
    case TG_ITEM_HERO: return P_HERO;
    case TG_ITEM_LIVE: return P_LIVE;
    case TG_ITEM_ROW: return P_SLIM;
    case TG_ITEM_ALERT: return P_ALERT;
    case TG_ITEM_NOTE: return P_NOTE;
    case TG_ITEM_LOG: return 54;
    case TG_ITEM_SEGMENT: case TG_ITEM_FILTER: return P_STRIP;
    case TG_ITEM_TEXT: return it->detail ? 78 : 58;
    default: return P_ROW;
    }
}

static int item_gap(const tg_ui_item *it) {
    switch (it->kind) {
    case TG_ITEM_SEGMENT: case TG_ITEM_FILTER: return 0;
    case TG_ITEM_LOG: return 6;
    case TG_ITEM_HEADER: return P_HEAD_GAP;
    case TG_ITEM_LIVE: return P_LIVE_GAP;
    case TG_ITEM_HERO: return P_HERO_GAP;
    case TG_ITEM_ROW: return P_SLIM_GAP;
    case TG_ITEM_ALERT: return P_ALERT_GAP;
    case TG_ITEM_NOTE: return P_SLIM_GAP;
    default: return P_ROW_GAP;
    }
}

static int is_card(int kind) { return kind == TG_ITEM_TILE || kind == TG_ITEM_HERO; }

static int row_y_of(const tg_ui_item *items, int n, int first, int target) {
    int y = 0;
    for (int i = first; i < n;) {
        if (items[i].kind == TG_ITEM_BAR) { i++; continue; }
        if (is_card(items[i].kind)) {
            int k = 1, kind = items[i].kind;
            while (i + k < n && items[i + k].kind == kind) k++;
            if (target >= i && target < i + k) return y;
            y += item_h(&items[i]) + item_gap(&items[i]);
            i += k;
            continue;
        }
        if (items[i].kind == TG_ITEM_SEGMENT || items[i].kind == TG_ITEM_FILTER) {
            int k = 1;
            while (i + k < n && (items[i + k].kind == TG_ITEM_SEGMENT || items[i + k].kind == TG_ITEM_FILTER)) k++;
            if (target >= i && target < i + k) return y;
            y += P_STRIP + P_STRIP_GAP;
            i += k;
            continue;
        }
        if (i == target) return y;
        y += item_h(&items[i]) + item_gap(&items[i]);
        i++;
    }
    return y;
}

static const char *pane_keys(const tg_ui_item *it) {
    if (it->keys) return it->keys;
    switch (it->kind) {
    case TG_ITEM_SUBMENU: return "OK  open";
    case TG_ITEM_TOGGLE: return "OK  switch   ·   ‹ ›  on/off";
    case TG_ITEM_CHOICE: return "‹ ›  change";
    case TG_ITEM_PICKER: return "‹ ›  change   ·   OK  list";
    case TG_ITEM_SLIDER: return "‹ ›  adjust   ·   OK  step";
    case TG_ITEM_ACTION: return "OK  run";
    case TG_ITEM_BAR: return "OK  apply";
    case TG_ITEM_LIVE:
        return it->sw >= 0 ? "OK  switch   ·   ‹ ›  on/off" : "OK  open";
    case TG_ITEM_ALERT: return "OK  open";
    case TG_ITEM_LOG: return "UP/DOWN  scroll";
    case TG_ITEM_SEGMENT: return "UP/DOWN  move   ·   ‹ ›  source   ·   OK  pick";
    case TG_ITEM_FILTER: return "UP/DOWN  move   ·   ‹ ›  change   ·   OK  list";
    default: return NULL;
    }
}

static int strip_pill_w(tg_ui *ui, const tg_ui_item *it) {
    int w = tg_ui_text_width(ui, TG_FONT_SMALL, it->label ? it->label : "");
    return it->kind == TG_ITEM_FILTER ? w + 54 : w + 32;
}

static void draw_strip(tg_ui *ui, const tg_ui_item *items, int n, pb r, int sel, int focus, int bx[16], int wx[16]) {
    int ws[16], total = 0, k = n < 16 ? n : 16;
    for (int i = 0; i < k; i++) {
        ws[i] = strip_pill_w(ui, &items[i]);
        total += ws[i];
        total += items[i].kind == TG_ITEM_SEGMENT && i ? 8 : items[i].kind == TG_ITEM_FILTER && i ? 10 : 0;
    }
    for (int over = total - r.w; over > 0;) {
        int big = -1, min = 0;
        for (int i = 0; i < k; i++) {
            min = items[i].kind == TG_ITEM_FILTER ? 96 : 78;
            if (ws[i] > min && (big < 0 || ws[i] > ws[big])) big = i;
        }
        if (big < 0) break;
        int cut = ws[big] - min < over ? ws[big] - min : over;
        ws[big] -= cut;
        over -= cut;
    }
    int fx = r.x + r.w;
    for (int i = k - 1; i >= 0; i--)
        if (items[i].kind == TG_ITEM_FILTER) { fx -= ws[i]; bx[i] = fx; fx -= 10; }
    int x = r.x;
    for (int i = 0; i < k; i++)
        if (items[i].kind == TG_ITEM_SEGMENT) { bx[i] = x; x += ws[i] + 8; }
    int h = 46, y = r.y + (r.h - h) / 2, sh = tg_ui_line_height(ui, TG_FONT_SMALL);
    for (int i = 0; i < k; i++) {
        int on = items[i].kind == TG_ITEM_SEGMENT && items[i].value && items[i].value[0] == '1';
        uint32_t bg = on ? C_ACCENT : C_PANE_CHIP;
        uint32_t ink = on ? C_ACCENT_INK : C_TEXT;
        int hot = i == sel && focus;
        tg_ui_rect(ui, bx[i], y, ws[i], h, h / 2, bg);
        if (hot) tg_ui_outline(ui, bx[i], y, ws[i], h, h / 2, 2, C_ACCENT);
        else if (!on) tg_ui_outline(ui, bx[i], y, ws[i], h, h / 2, 1, 0x50ffffff);
        int max = ws[i] - (items[i].kind == TG_ITEM_FILTER ? 52 : 32);
        text_fit(ui, TG_FONT_SMALL, bx[i] + 16, y + (h - sh) / 2 + 2,
                 items[i].label ? items[i].label : "", max, ink);
        if (items[i].kind == TG_ITEM_FILTER) {
            int tx = bx[i] + ws[i] - 24, ty = y + h / 2 - 4;
            for (int j = 0; j < 9; j++) tg_ui_rect(ui, tx + j, ty + j, 18 - 2 * j, 1, 0, ink);
        }
        wx[i] = ws[i];
    }
}

#ifdef TG_HOST
/* host tests read what each screen says from $TG_UI_TEXT: a block of tab-separated lines per frame */
static void pane_text(const tg_ui_screen *s) {
    const char *path = getenv("TG_UI_TEXT");
    FILE *f = path ? fopen(path, "a") : NULL;
    if (!f) return;
#define TXT_OF(v) ((v) ? (v) : "")
    fprintf(f, "screen\t%s\t%s\n", TXT_OF(s->head.title), TXT_OF(s->head.note));
    for (int i = 0; i < s->nlive; i++)
        fprintf(f, "live\t%s\t%s\t%08x\n", TXT_OF(s->live[i].label), TXT_OF(s->live[i].value), s->live[i].dot);
    for (int i = 0; i < s->n; i++) {
        const tg_ui_item *it = &s->items[i];
        fprintf(f, "item\t%d\t%s\t%s\t%s\t%s\t%d\t%08x\t%d\t%d\t%s%s\n", it->kind, TXT_OF(it->label), TXT_OF(it->value),
                TXT_OF(it->detail), TXT_OF(it->tag), it->sw, it->dot, it->icon, it->level, TXT_OF(it->keys),
                i == s->sel ? "\t*" : "");
    }
#undef TXT_OF
    fclose(f);
}
#endif

void tg_ui_pane(tg_ui *ui, const tg_ui_screen *s) {
    pb c = cbox(ui);
#ifdef TG_HOST
    pane_text(s);
#endif
    memset(ui->px, 0, (size_t)TG_UI_W * TG_UI_H * 4);
    tg_ui_rect(ui, c.x, c.y, c.w, c.h, 40, C_CARD);
    tg_ui_outline(ui, c.x, c.y, c.w, c.h, 40, 2, C_CARD_EDGE);
    pb rail = { c.x + PAD, c.y + PAD, RAIL_W, c.h - 2 * PAD };
    int px = rail.x + rail.w + PANE_GAP;
    int pw = c.x + c.w - PAD - px;
    int top = c.y + PAD + 160;
    int hints_y = c.y + c.h - PAD - 37;
    int bar_index = -1;
    for (int i = 0; i < s->n; i++) if (s->items[i].kind == TG_ITEM_BAR) { bar_index = i; break; }
    int bar_y = hints_y - 12 - P_BAR;
    int bottom = bar_index >= 0 ? bar_y - 12 : hints_y - 12;

    tg_ui_rect(ui, rail.x, rail.y, rail.w, rail.h, 28, C_RAIL);
    tg_ui_outline(ui, rail.x, rail.y, rail.w, rail.h, 28, 1, C_LINE);
    int bx = rail.x + 22, by = rail.y + 18, bs = 32;
    tg_ui_outline(ui, bx + 18, by + 3, bs - 8, bs - 8, (bs - 8) / 2, 5, C_ACCENT_BACK);
    tg_ui_outline(ui, bx, by + 3, bs - 8, bs - 8, (bs - 8) / 2, 5, C_ACCENT);
    tg_ui_rect(ui, bx + 9, by + 13, 11, 11, 5, C_ACCENT);
    tg_ui_text(ui, TG_FONT_STRONG, bx + 46, by - 2, "Tinkerglass", C_TEXT);
    tg_ui_rect(ui, rail.x + 22, rail.y + 74, rail.w - 44, 1, 0, C_LINE);
    for (int i = 0; i < s->ntabs && i < 8; i++) {
        pb t = { rail.x + 12, rail.y + 92 + i * (TAB_H + TAB_GAP), rail.w - 24, TAB_H };
        draw_tab(ui, &s->tabs[i], t, i == s->tab, s->focus == 0, s->dim_rail);
    }
    draw_live(ui, s, rail);

    draw_head(ui, s, c, px, pw);
    ui->row_box_ok = 0;
    int sel = s->sel;
    int last_row = -1;
    for (int i = 0; i < s->n; i++) if (s->items[i].kind != TG_ITEM_BAR) last_row = i;
    int target = sel >= 0 && sel < s->n && s->items[sel].kind != TG_ITEM_BAR ? sel : last_row;
    int first = 0;
    if (target >= 0) {
        while (first < target && row_y_of(s->items, s->n, first, target) + item_h(&s->items[target]) > bottom - top)
            first++;
    }
    int y = top, more = 0;
    for (int i = first; i < s->n;) {
        const tg_ui_item *it = &s->items[i];
        if (it->kind == TG_ITEM_BAR) { i++; continue; }
        if (is_card(it->kind)) {
            int k = 1, kind = it->kind, h = item_h(it);
            while (i + k < s->n && s->items[i + k].kind == kind) k++;
            if (y + h > bottom) { more = 1; break; }
            int tw = (pw - P_TILE_GAP * (k - 1)) / k;
            for (int j = 0; j < k; j++) {
                pb r = { px + j * (tw + P_TILE_GAP), y, tw, h };
                if (kind == TG_ITEM_HERO) draw_hero(ui, &s->items[i + j], r);
                else draw_tile(ui, &s->items[i + j], r);
            }
            y += h + item_gap(it);
            i += k;
            continue;
        }
        if (it->kind == TG_ITEM_SEGMENT || it->kind == TG_ITEM_FILTER) {
            int k = 1;
            while (i + k < s->n && (s->items[i + k].kind == TG_ITEM_SEGMENT || s->items[i + k].kind == TG_ITEM_FILTER)) k++;
            if (y + P_STRIP > bottom) { more = 1; break; }
            pb r = { px, y, pw, P_STRIP };
            int bx[16], wx[16];
            int at = sel - i;
            draw_strip(ui, &s->items[i], k, r, at >= 0 && at < k ? at : -1, s->focus == 1, bx, wx);
            if (at >= 0 && at < k) {
                ui->row_box[0] = bx[at]; ui->row_box[1] = r.y; ui->row_box[2] = wx[at]; ui->row_box[3] = P_STRIP;
                ui->row_box_ok = 1;
            }
            y += P_STRIP + P_STRIP_GAP;
            i += k;
            continue;
        }
        int h = item_h(it);
        if (y + h > bottom) { more = 1; break; }
        pb r = { px, y, pw, h };
        pane_row(ui, it, r, i == sel && s->focus == 1);
        if (i == sel) {
            ui->row_box[0] = r.x; ui->row_box[1] = r.y; ui->row_box[2] = r.w; ui->row_box[3] = r.h;
            ui->row_box_ok = 1;
        }
        y += h + item_gap(it);
        i++;
    }
    if (first > 0) tg_ui_text(ui, TG_FONT_SMALL, px + pw / 2, top - 28, "···", C_MUTED);
    if (bar_index >= 0) {
        pb r = { px, bar_y, pw, P_BAR };
        draw_bar(ui, &s->items[bar_index], r, sel == bar_index && s->focus == 1);
        if (sel == bar_index) {
            ui->row_box[0] = r.x; ui->row_box[1] = r.y; ui->row_box[2] = r.w; ui->row_box[3] = r.h;
            ui->row_box_ok = 1;
        }
    }
    char line[400];
    if (s->focus == 0) {
        snprintf(line, sizeof line, "UP/DOWN  categories   ·   RIGHT  open   ·   Back  close");
    } else {
        const char *k = sel >= 0 && sel < s->n ? pane_keys(&s->items[sel]) : NULL;
        if (k && s->hint && *s->hint) snprintf(line, sizeof line, "%s   ·   %s", k, s->hint);
        else snprintf(line, sizeof line, "%s", k ? k : s->hint ? s->hint : "");
    }
    int morew = more ? tg_ui_text_width(ui, TG_FONT_SMALL, "···  more") : 0;
    if (more) tg_ui_text(ui, TG_FONT_SMALL, px + pw - morew, hints_y, "···  more", C_ACCENT);
    text_fit(ui, TG_FONT_SMALL, px, hints_y, line, pw - (morew ? morew + 18 : 0), C_MUTED);
}

/* ---- the overlays ------------------------------------------------------- */

static void restore(tg_ui *ui, const uint32_t *save, pb r) {
    for (int y = 0; y < r.h; y++)
        memcpy(ui->px + (size_t)(r.y + y) * TG_UI_W + r.x, save + (size_t)y * r.w, (size_t)r.w * 4);
}

static void scrim(tg_ui *ui) {
    pb c = cbox(ui);
    tg_ui_rect(ui, c.x, c.y, c.w, c.h, 40, C_SCRIM);
}

static int wrap_lines(tg_ui *ui, int font, const char *text, int max_w, char out[3][160], int *n) {
    int lines = 0;
    const char *p = text;
    while (p && *p && lines < 3) {
        int take = (int)strlen(p);
        char buf[160];
        for (;;) {
            if (take > 159) take = 159;
            memcpy(buf, p, (size_t)take);
            buf[take] = 0;
            char *sp = strrchr(buf, ' ');
            if (tg_ui_text_width(ui, font, buf) <= max_w) break;
            if (!sp) { if (take > 1) take--; else break; continue; }
            take = (int)(sp - buf);
            if (take <= 0) break;
        }
        memcpy(out[lines], buf, (size_t)take + 1);
        out[lines][take] = 0;
        p += take;
        while (*p == ' ') p++;
        lines++;
    }
    *n = lines;
    return lines;
}

int tg_ui_dialog(tg_ui *ui, const char *title, const char *text, const char *ok, const char *alt, int danger) {
    pb c = cbox(ui);
    int w = 720, h = 410, x = c.x + (c.w - w) / 2, y = c.y + (c.h - h) / 2;
    pb box = { x, y, w, h };
    uint32_t *base = malloc((size_t)w * (size_t)h * 4);
    if (!base) return -1;
    scrim(ui);
    for (int r = 0; r < h; r++)
        memcpy(base + (size_t)r * w, ui->px + (size_t)(y + r) * TG_UI_W + x, (size_t)w * 4);
    int focus = danger ? 1 : 0;
    for (;;) {
        restore(ui, base, box);
        tg_ui_rect(ui, x, y, w, h, 32, C_CARD);
        tg_ui_outline(ui, x, y, w, h, 32, 2, danger ? 0x99ff6b6bu : C_CARD_EDGE);
        tg_ui_text(ui, TG_FONT_STRONG, x + 40, y + 30, title, C_TEXT);
        if (text) {
            char lines[3][160];
            int nl = 0;
            wrap_lines(ui, TG_FONT_BODY, text, w - 80, lines, &nl);
            for (int i = 0; i < nl; i++) tg_ui_text(ui, TG_FONT_BODY, x + 40, y + 92 + i * 48, lines[i], C_MUTED);
        }
        int bw = (w - 3 * 28) / 2, by = y + h - 40 - 84, bh = 84;
        int hw = tg_ui_text_width(ui, TG_FONT_SMALL, "‹ ›  choose   ·   OK  run   ·   Back  cancel");
        tg_ui_text(ui, TG_FONT_SMALL, x + (w - hw) / 2, by - 40, "‹ ›  choose   ·   OK  run   ·   Back  cancel", C_MUTED);
        int bxx[2] = { x + 28, x + 28 + bw + 28 };
        const char *labels[2] = { ok, alt ? alt : "Cancel" };
        for (int i = 0; i < 2; i++) {
            int sel = i == focus;
            uint32_t fill = i == 0 ? (danger ? C_DANGER : C_ACCENT) : 0;
            if (sel) tg_ui_rect(ui, bxx[i], by, bw, bh, bh / 2, fill ? fill : C_ACCENT_DEEP);
            tg_ui_outline(ui, bxx[i], by, bw, bh, bh / 2, sel ? 3 : 2, i == 0 ? (danger ? C_DANGER : C_ACCENT) : C_MUTED);
            int lw = tg_ui_text_width(ui, TG_FONT_STRONG, labels[i]);
            uint32_t ink = !sel ? (i == 0 ? (danger ? C_DANGER : C_ACCENT) : C_TEXT)
                               : fill ? (danger ? 0xffffffffu : C_ACCENT_INK) : C_ACCENT;
            tg_ui_text(ui, TG_FONT_STRONG, bxx[i] + (bw - lw) / 2, by + (bh - 48) / 2 + 2, labels[i], ink);
        }
        tg_ui_present(ui);
        int k = tg_ui_key(ui, -1);
        if (k == TG_UI_LEFT || k == TG_UI_RIGHT) { focus ^= 1; continue; }
        if (k == TG_UI_OK) { free(base); return focus == 0 ? 1 : 0; }
        if (k == TG_UI_BACK) { free(base); return 0; }
        if (k == TG_UI_EXIT) { free(base); return -1; }
    }
}

int tg_ui_dropdown(tg_ui *ui, const char *title, const char *const *options, int n, int current) {
    pb c = cbox(ui);
    if (n <= 0) return -1;
    int vis = n > 8 ? 8 : n;
    int w = 520, rowh = 62, h = 16 + 37 + 10 + vis * rowh + 16 + 52;
    int x = c.x + c.w - PAD - w, y = c.y + 214;
    int rx = 0, ry = 0, rw = 0, rh = 0;
    if (row_box(ui, &rx, &ry, &rw, &rh) == 0) {
        x = rx + rw - w;
        if (x < c.x + PAD) x = c.x + PAD;
        if (x + w > c.x + c.w - PAD) x = c.x + c.w - PAD - w;
        y = ry + rh + 8;
        if (y + h > c.y + c.h - PAD) y = ry - h - 8;
        if (y < c.y + PAD) y = c.y + PAD;
    }
    pb box = { x, y, w, h };
    uint32_t *base = malloc((size_t)w * (size_t)h * 4);
    if (!base) return -1;
    scrim(ui);
    for (int r = 0; r < h; r++)
        memcpy(base + (size_t)r * w, ui->px + (size_t)(y + r) * TG_UI_W + x, (size_t)w * 4);
    int sel = current >= 0 && current < n ? current : 0, start = 0;
    for (;;) {
        if (sel < start) start = sel;
        if (sel >= start + vis) start = sel - vis + 1;
        restore(ui, base, box);
        tg_ui_rect(ui, x, y, w, h, 24, C_CARD);
        tg_ui_outline(ui, x, y, w, h, 24, 2, C_CARD_EDGE);
        tg_ui_text(ui, TG_FONT_SMALL, x + 22, y + 12, title ? title : "Choose one", C_ACCENT);
        for (int j = 0; j < vis && start + j < n; j++) {
            int i = start + j, oy = y + 16 + 37 + j * rowh;
            if (i == sel) {
                tg_ui_rect(ui, x + 12, oy, w - 24, rowh - 6, 14, C_PANE_SEL);
                tg_ui_outline(ui, x + 12, oy, w - 24, rowh - 6, 14, 2, C_ACCENT);
            }
            text_fit(ui, TG_FONT_STRONG, x + 32, oy + (rowh - 6 - 48) / 2 + 2, options[i], w - 100,
                     i == current ? C_ACCENT : C_TEXT);
            if (i == current) dot(ui, x + w - 40, oy + (rowh - 6 - 14) / 2, C_ACCENT);
        }
        int hw = tg_ui_text_width(ui, TG_FONT_SMALL, "UP/DOWN  choose   ·   OK  pick   ·   Back");
        tg_ui_text(ui, TG_FONT_SMALL, x + (w - hw) / 2, y + h - 42, "UP/DOWN  choose   ·   OK  pick   ·   Back", C_MUTED);
        tg_ui_present(ui);
        int k = tg_ui_key(ui, -1);
        if (k == TG_UI_UP) sel = (sel + n - 1) % n;
        else if (k == TG_UI_DOWN) sel = (sel + 1) % n;
        else if (k == TG_UI_OK || k == TG_UI_RIGHT) { free(base); return sel; }
        else if (k == TG_UI_BACK || k == TG_UI_LEFT) { free(base); return -1; }
        else if (k == TG_UI_EXIT) { free(base); return -2; }
    }
}
