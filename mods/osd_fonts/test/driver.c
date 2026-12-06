/* Host driver for osd_fonts' pack code (dpf.h, the overlay) and atlas code (ofa.h, the goggles'
 * own text). stdin, one tab-separated command per line; every answer ends with "--":
 *   parse <file>                          "ok <sheets>" or "bad"
 *   compose <text> <icons> <atlas>        the atlas as the mod builds it from a text pack and an
 *                                         icons pack: "ok <w> <h> <text cells that differ from
 *                                         the icons layer's>", "nofit" or "bad"; every cell is
 *                                         checked against the layer it must come from
 *   unpack <file> <sheet> <bytes>         decode a sheet into a buffer of exactly <bytes>:
 *                                         "ok" or "bad" (with TG_ASAN=1, a write past it aborts)
 *   repack <file> <sheet>                 decode, encode with ew_pack, decode: "same" or "differ"
 *   check <file>                          an .ofa: "ok <glyphs of face 0..3>" or "bad"
 *   glyph <file> <face> <code>            "<ox> <oy> <w> <h> <advance> <sum of coverage>" or "none"
 *                                         (with TG_ASAN=1, a read past the file aborts)
 *   load <file>                           pack_load as the mod calls it on a settings change: "none",
 *                                         or "<cached|loaded> <bytes> <fnv1a of the bytes, hex>"
 *                                         (cached = the entry the previous load of this path gave)
 *   put <src> <dst>                       overwrite <dst> in place with <src>'s bytes: "ok"
 *   rm <file>                             delete it: "ok"
 * SPDX-License-Identifier: AGPL-3.0-or-later */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../dpf.h"
#include "../ofa.h"

static unsigned char *slurp(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *buf = malloc(n > 0 ? (size_t)n : 1);
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); buf = NULL; }
    fclose(f);
    *len = (size_t)n;
    return buf;
}

static dpack *load(const char *path) {
    size_t len;
    unsigned char *buf = slurp(path, &len);
    dpack *p = calloc(1, sizeof *p);
    if (!buf || !p || dpf_parse(p, buf, len) != 0) { free(buf); free(p); return NULL; }
    return p;
}

static void drop(dpack *p) {
    if (p) free(p->file);
    free(p);
}

static void compose_cmd(const char *tpath, const char *ipath, const char *name) {
    dpack *tp = load(tpath), *ip = load(ipath);
    dsheet *ts = NULL, *s = NULL;
    unsigned char *text = tp ? sheet_pixels(tp, name, &ts, 1) : NULL;
    unsigned char *icons = ip ? sheet_pixels(ip, name, &s, 0) : NULL;
    if (!text || !icons) {
        printf("bad\n");
    } else if (!text_fits(ts, s)) {
        printf("nofit\n");
    } else {
        size_t row = (size_t)s->frame_w * 4, cell = (size_t)s->cell_w * 4;
        size_t trow = (size_t)ts->frame_w * 4;
        unsigned char *out = malloc(row * s->frame_h);
        compose(out, text, ts, icons, s);
        int differ = 0, wrong = -1;
        for (int code = 0; code < s->cols * s->rows && wrong < 0; code++) {
            int t = ts->rows == 4 ? code - TEXT_LO : code;
            for (int y = 0; y < s->cell_h; y++) {
                const unsigned char *o = out + ((size_t)(code / 16) * s->cell_h + y) * row + (size_t)(code % 16) * cell;
                const unsigned char *ic = icons + ((size_t)(code / 16) * s->cell_h + y) * row + (size_t)(code % 16) * cell;
                const unsigned char *want = ic;
                if (is_text(code)) {
                    want = text + ((size_t)(t / 16) * s->cell_h + y) * trow + (size_t)(t % 16) * cell;
                    if (memcmp(want, ic, cell)) differ++;
                }
                if (memcmp(o, want, cell)) { wrong = code; break; }
            }
        }
        if (wrong >= 0) printf("wrong cell 0x%02x\n", wrong);
        else printf("ok %u %u %d\n", s->frame_w, s->frame_h, differ);
        free(out);
    }
    free(text);
    free(icons);
    drop(tp);
    drop(ip);
}

static void unpack_cmd(const char *path, const char *name, size_t bytes) {
    dpack *p = load(path);
    dsheet *s = p ? pack_sheet(p, name) : NULL;
    unsigned char *dst = malloc(bytes ? bytes : 1);
    printf("%s\n", s && ew_unpack(p->file + s->off, s->end - s->off, dst, bytes) == 0 ? "ok" : "bad");
    free(dst);
    drop(p);
}

static void repack_cmd(const char *path, const char *name) {
    dpack *p = load(path);
    dsheet *s = NULL;
    unsigned char *px = p ? sheet_pixels(p, name, &s, 0) : NULL;
    int same = 0;
    if (px) {
        size_t bytes = (size_t)s->frame_w * s->frame_h * 4, len = 0;
        unsigned char *stream = ew_pack(px, bytes, &len);
        unsigned char *back = malloc(bytes);
        same = stream && back && ew_unpack(stream, len, back, bytes) == 0 && !memcmp(px, back, bytes);
        free(stream);
        free(back);
    }
    printf("%s\n", same ? "same" : "differ");
    free(px);
    drop(p);
}

static void ofa_cmd(const char *path, const char *face_s, const char *code_s) {
    size_t len = 0;
    unsigned char *buf = slurp(path, &len);
    ofa_face face[OFA_FACES];
    int ok = buf && ofa_parse(buf, len, face) == 0;
    if (!face_s) {
        if (ok) printf("ok %u %u %u %u\n", face[0].count, face[1].count, face[2].count, face[3].count);
        else printf("bad\n");
    } else {
        ofa_glyph g;
        int k = atoi(face_s);
        if (ok && k >= 0 && k < OFA_FACES && ofa_find(&face[k], (unsigned short)strtoul(code_s, NULL, 0), &g)) {
            unsigned long sum = 0;
            for (int i = 0; i < g.w * g.h; i++) sum += face[k].blob[g.off + (unsigned)i];
            printf("%d %d %u %u %u %lu\n", g.ox, g.oy, g.w, g.h, g.advance, sum);
        } else {
            printf("none\n");
        }
    }
    free(buf);
}

static void load_cmd(const char *path) {
    static dpack *last[MAX_PACKS];              /* per slot, the entry the previous load gave */
    dpack *displaced = NULL;
    dpack *p = pack_load(path, &displaced);
    if (!p) {
        printf("none\n");
    } else {
        int slot = 0;
        while (g_pack[slot] != p) slot++;
        unsigned h = 2166136261u;
        for (size_t i = 0; i < p->len; i++) h = (h ^ p->file[i]) * 16777619u;
        printf("%s %zu %08x\n", last[slot] == p ? "cached" : "loaded", p->len, h);
        last[slot] = p;
    }
    drop(displaced);                            /* the mod keeps it; the driver need not */
}

static void put_cmd(const char *src, const char *dst) {
    size_t len;
    unsigned char *buf = slurp(src, &len);
    FILE *f = buf ? fopen(dst, "wb") : NULL;
    int ok = f && fwrite(buf, 1, len, f) == len;
    if (f && fclose(f) != 0) ok = 0;
    printf("%s\n", ok ? "ok" : "bad");
    free(buf);
}

int main(void) {
    char line[4096];
    while (fgets(line, sizeof line, stdin)) {
        line[strcspn(line, "\n")] = 0;
        char *f[5] = { line };
        for (int i = 1; i < 5 && f[i - 1]; i++) {
            char *t = strchr(f[i - 1], '\t');
            if (t) { *t = 0; f[i] = t + 1; }
        }
        if (!strcmp(f[0], "parse") && f[1]) {
            dpack *p = load(f[1]);
            if (p) printf("ok %d\n", p->count); else printf("bad\n");
            drop(p);
        } else if (!strcmp(f[0], "compose") && f[3]) {
            compose_cmd(f[1], f[2], f[3]);
        } else if (!strcmp(f[0], "unpack") && f[3]) {
            unpack_cmd(f[1], f[2], (size_t)strtoul(f[3], NULL, 10));
        } else if (!strcmp(f[0], "repack") && f[2]) {
            repack_cmd(f[1], f[2]);
        } else if (!strcmp(f[0], "check") && f[1]) {
            ofa_cmd(f[1], NULL, NULL);
        } else if (!strcmp(f[0], "glyph") && f[3]) {
            ofa_cmd(f[1], f[2], f[3]);
        } else if (!strcmp(f[0], "load") && f[1]) {
            load_cmd(f[1]);
        } else if (!strcmp(f[0], "put") && f[2]) {
            put_cmd(f[1], f[2]);
        } else if (!strcmp(f[0], "rm") && f[1]) {
            printf("%s\n", unlink(f[1]) == 0 ? "ok" : "bad");
        }
        printf("--\n");
        fflush(stdout);
    }
    for (int i = 0; i < g_npack; i++) drop(g_pack[i]);
    return 0;
}
