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
#define C_LINE       0x22ffffffu
#define C_TEXT       0xffe2ececu
#define C_MUTED      0xff91a6a8u
#define C_ACCENT     0xff5fd4c4u
#define C_ACCENT_INK 0xff062320u
#define C_ACCENT_BACK 0x735fd4c4u   /* the accent at 45 %: the mark's back lens */
#define C_OFF        0xff3a4b4eu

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
static void text_fit(tg_ui *ui, int font, int x, int y, const char *s, int max_w, uint32_t argb) {
    if (tg_ui_text_width(ui, font, s) <= max_w) { tg_ui_text(ui, font, x, y, s, argb); return; }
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
    tg_ui_text(ui, font, x, y, buf, argb);
}

/* ---- screens ----------------------------------------------------------- */

#define PANEL_X 400
#define PANEL_W 1120
#define ROW_H 112
#define ROW_GAP 14
#define LIST_Y 300
#define VISIBLE 5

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

void tg_ui_list(tg_ui *ui, const char *title, const char *subtitle, const tg_ui_item *items, int n,
                int selected, const char *hint) {
    chrome(ui, title, subtitle);
    int first = 0;
    if (selected >= VISIBLE) first = selected - VISIBLE + 1;
    for (int i = first; i < n && i < first + VISIBLE; i++) {
        const tg_ui_item *it = &items[i];
        int y = LIST_Y + (i - first) * (ROW_H + ROW_GAP);
        int sel = i == selected;
        tg_ui_rect(ui, PANEL_X, y, PANEL_W, ROW_H, 20, sel ? C_ROW_SEL : C_ROW);
        if (sel) tg_ui_outline(ui, PANEL_X - 3, y - 3, PANEL_W + 6, ROW_H + 6, 23, 4, C_ACCENT);
        int lh = tg_ui_line_height(ui, TG_FONT_STRONG);
        int ty = it->detail ? y + 16 : y + (ROW_H - lh) / 2 + 2;
        int value_w = 0;
        /* value on the right */
        int rx = PANEL_X + PANEL_W - 36;
        if (it->kind == TG_ITEM_TOGGLE) {
            value_w = toggle(ui, rx, y + (ROW_H - SWITCH_H) / 2, it->value && it->value[0] == '1');
        } else if (it->kind == TG_ITEM_CHOICE && it->value) {
            /* the value bright and strong between dim arrows: it reads as the current choice */
            int lw = tg_ui_text_width(ui, TG_FONT_BODY, "‹   "), rw = tg_ui_text_width(ui, TG_FONT_BODY, "   ›");
            int vw = tg_ui_text_width(ui, TG_FONT_STRONG, it->value);
            int vy = y + (ROW_H - tg_ui_line_height(ui, TG_FONT_STRONG)) / 2 + 2;
            int by = y + (ROW_H - tg_ui_line_height(ui, TG_FONT_BODY)) / 2 + 2;
            uint32_t arrows = sel ? C_ACCENT : C_MUTED;
            value_w = lw + vw + rw;
            tg_ui_text(ui, TG_FONT_BODY, rx - value_w, by, "‹", arrows);
            tg_ui_text(ui, TG_FONT_STRONG, rx - rw - vw, vy, it->value, sel ? C_ACCENT : C_TEXT);
            tg_ui_text(ui, TG_FONT_BODY, rx - tg_ui_text_width(ui, TG_FONT_BODY, "›"), by, "›", arrows);
        } else if (it->kind == TG_ITEM_SLIDER) {
            /* track, filled part, knob; the value (e.g. "120%") left of it */
            int bw = 320, bh = 12, bx = rx - bw, by = y + (ROW_H - bh) / 2;
            int span = it->max > it->min ? it->max - it->min : 1;
            int p = it->pos < it->min ? it->min : it->pos > it->max ? it->max : it->pos;
            int fill = (int)((long)(p - it->min) * bw / span);
            tg_ui_rect(ui, bx, by, bw, bh, bh / 2, C_OFF);
            if (fill > 0) tg_ui_rect(ui, bx, by, fill, bh, bh / 2, C_ACCENT);
            tg_ui_rect(ui, bx + fill - 18, by + bh / 2 - 18, 36, 36, 18, sel ? C_ACCENT : 0xffc9d4d5u);
            const char *v = it->value ? it->value : "";
            int tw = tg_ui_text_width(ui, TG_FONT_BODY, v);
            tg_ui_text(ui, TG_FONT_BODY, bx - 40 - tw, y + (ROW_H - tg_ui_line_height(ui, TG_FONT_BODY)) / 2 + 2,
                       v, sel ? C_ACCENT : C_TEXT);
            value_w = bw + 40 + tw + 18;
        } else if (it->kind == TG_ITEM_LINK) {
            const char *v = it->value ? it->value : "";
            char buf[160];
            snprintf(buf, sizeof buf, "%s%s›", v, *v ? "   " : "");
            value_w = tg_ui_text_width(ui, TG_FONT_BODY, buf);
            tg_ui_text(ui, TG_FONT_BODY, rx - value_w, y + (ROW_H - tg_ui_line_height(ui, TG_FONT_BODY)) / 2 + 2,
                       buf, C_MUTED);
        } else if (it->value) {
            value_w = tg_ui_text_width(ui, TG_FONT_BODY, it->value);
            tg_ui_text(ui, TG_FONT_BODY, rx - value_w, y + (ROW_H - tg_ui_line_height(ui, TG_FONT_BODY)) / 2 + 2,
                       it->value, C_MUTED);
        }
        int max_w = PANEL_W - 72 - value_w - 32;
        text_fit(ui, sel ? TG_FONT_STRONG : TG_FONT_BODY, PANEL_X + 36, ty, it->label, max_w, C_TEXT);
        if (it->detail) text_fit(ui, TG_FONT_SMALL, PANEL_X + 36, ty + lh + 2, it->detail, max_w, C_MUTED);
    }
    /* scroll marks */
    if (first > 0) tg_ui_text(ui, TG_FONT_SMALL, PANEL_X + PANEL_W / 2, LIST_Y - 40, "···", C_MUTED);
    if (first + VISIBLE < n) tg_ui_text(ui, TG_FONT_SMALL, PANEL_X + PANEL_W / 2, LIST_Y + VISIBLE * (ROW_H + ROW_GAP) - 6, "···", C_MUTED);
    hint_line(ui, hint);
}

void tg_ui_message(tg_ui *ui, const char *title, const char *text) {
    chrome(ui, title, NULL);
    if (text) tg_ui_text(ui, TG_FONT_BODY, PANEL_X, LIST_Y + 20, text, C_MUTED);
}

void tg_ui_note(tg_ui *ui, const char *text) { ui->note = text; }
