/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef BADGE_H
#define BADGE_H

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
    BADGE_NET_OFF = 0,
    BADGE_NET_STARTING,
    BADGE_NET_UP,
    BADGE_NET_STOPPING,
} badge_net;

typedef enum { BADGE_SHOW_ALL = 0, BADGE_SHOW_ACTIVE, BADGE_SHOW_OFF } badge_show;

typedef struct {
    badge_net net;
    int ap;
    int failed;
    char ifname[16];
    long pid;
    unsigned long long start;
    int have_rssi;
    int rssi_dbm;
    int cast_on;
    int viewers;
    int clients;
} badge_state;

static inline const char *badge_value(const char *text, const char *key) {
    size_t kl = strlen(key);
    for (const char *p = text; p && *p;) {
        while (*p == '\n' || *p == '\r') p++;
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len > kl && !memcmp(p, key, kl) && p[kl] == '=') return p + kl + 1;
        if (!e) break;
        p = e + 1;
    }
    return NULL;
}

static inline int badge_get(const char *text, const char *key, char *out, int n) {
    const char *v = badge_value(text, key);
    int i = 0;
    if (!v || n <= 0) return 0;
    while (v[i] && v[i] != '\n' && v[i] != '\r' && i < n - 1) {
        out[i] = v[i];
        i++;
    }
    out[i] = 0;
    return i > 0 || v[0] == '\n' || v[0] == '\r';
}

static inline int badge_get_num(const char *text, const char *key, long long *out) {
    const char *v = badge_value(text, key);
    char *end;
    if (!v) return 0;
    long long n = strtoll(v, &end, 10);
    if (end == v) return 0;
    *out = n;
    return 1;
}

static inline void badge_parse_state(const char *text, badge_state *s) {
    char b[32];
    long long n;
    s->net = BADGE_NET_OFF;
    s->ap = 0;
    s->pid = 0;
    s->start = 0;
    s->have_rssi = 0;
    s->ifname[0] = 0;
    if (!text || !badge_get(text, "state", b, sizeof b)) return;
    badge_net net = !strcmp(b, "up") ? BADGE_NET_UP : !strcmp(b, "starting") ? BADGE_NET_STARTING
                  : !strcmp(b, "stopping") ? BADGE_NET_STOPPING : BADGE_NET_OFF;
    if (net == BADGE_NET_OFF || !badge_get(text, "mode", b, sizeof b)) return;
    if (strcmp(b, "ap") && strcmp(b, "join")) return;
    s->net = net;
    s->ap = !strcmp(b, "ap");
    badge_get(text, "interface", s->ifname, sizeof s->ifname);
    if (badge_get_num(text, "pid", &n) && n > 1 && n < 0x7fffffff) s->pid = (long)n;
    if (badge_get_num(text, "start", &n) && n > 0) s->start = (unsigned long long)n;
}

static inline unsigned long long badge_stat_start(const char *stat, const char *want, long want_pid) {
    char comm[32];
    const char *lp, *rp, *p;
    char *end;
    unsigned long long pid, start = 0;
    int field;
    if (!stat) return 0;
    lp = strchr(stat, '(');
    rp = strrchr(stat, ')');
    if (!lp || !rp || rp < lp) return 0;
    size_t n = (size_t)(rp - lp - 1);
    if (n >= sizeof comm) return 0;
    memcpy(comm, lp + 1, n);
    comm[n] = 0;
    if (strcmp(comm, want)) return 0;
    pid = strtoull(stat, &end, 10);
    if (end == stat || (long)pid != want_pid) return 0;
    p = rp + 1;
    while (*p == ' ') p++;
    if (!*p || *p == 'Z') return 0;
    p++;
    for (field = 4; field <= 22 && *p; field++) {
        unsigned long long v;
        while (*p == ' ') p++;
        if (!*p) break;
        v = strtoull(p, &end, 10);
        if (end == p) {
            p++;
            continue;
        }
        if (field == 22) start = v;
        p = end;
    }
    return start;
}

static inline int badge_holder_alive(const badge_state *s, const char *stat) {
    return s->start && badge_stat_start(stat, "network", s->pid) == s->start;
}

static inline void badge_resolve_bridge(badge_state *s, const char *stat, long pid) {
    if (s->cast_on && !badge_stat_start(stat, "screencast_brid", pid)) {
        s->cast_on = 0;
        s->viewers = 0;
    }
}

static inline void badge_resolve_holder(badge_state *s, const char *stat) {
    if (s->net != BADGE_NET_OFF && !badge_holder_alive(s, stat)) {
        s->net = BADGE_NET_OFF;
        s->have_rssi = 0;
    }
}

static inline void badge_parse_viewers(const char *text, badge_state *s) {
    char *end;
    long n;
    s->cast_on = 0;
    s->viewers = 0;
    if (!text) return;
    while (*text == ' ' || *text == '\t' || *text == '\n' || *text == '\r') text++;
    if (!*text) return;
    n = strtol(text, &end, 10);
    if (end == text || n < 0) return;
    if (n > 999) n = 999;
    s->cast_on = 1;
    s->viewers = (int)n;
}

static inline int badge_parse_wireless(const char *text, const char *ifname, badge_state *s) {
    size_t il;
    if (!text || !ifname || !*ifname) return 0;
    il = strlen(ifname);
    for (const char *p = text; p && *p;) {
        const char *e = strchr(p, '\n');
        const char *f;
        char *end;
        while (*p == ' ') p++;
        if (!strncmp(p, ifname, il) && p[il] == ':') {
            f = p + il + 1;
            strtol(f, &end, 16);
            if (end == f) return 0;
            strtod(end, &end);
            while (*end == ' ') end++;
            double level = strtod(end, &end);
            int v = (int)level;
            if (*end != '.' && v >= 1 && v <= 255) v -= 256;
            if (v < -127 || v > 0) return 0;
            s->rssi_dbm = v;
            s->have_rssi = 1;
            return 1;
        }
        if (!e) break;
        p = e + 1;
    }
    return 0;
}

static inline int badge_parse_arp(const char *text, const char *ifname) {
    int n = 0;
    if (!text || !ifname || !*ifname) return 0;
    for (const char *p = text; p && *p;) {
        const char *e = strchr(p, '\n');
        char ip[48], type[16], flags[16], mac[32], mask[16], dev[32];
        char line[160];
        size_t len = e ? (size_t)(e - p) : strlen(p);
        if (len < sizeof line) {
            memcpy(line, p, len);
            line[len] = 0;
            if (sscanf(line, "%47s %15s %15s %31s %15s %31s", ip, type, flags, mac, mask, dev) == 6 &&
                !strcmp(dev, ifname) && (strtoul(flags, NULL, 16) & 2))
                n++;
        }
        if (!e) break;
        p = e + 1;
    }
    return n > 999 ? 999 : n;
}

enum { BADGE_GREY, BADGE_GREEN, BADGE_AMBER, BADGE_RED, BADGE_BLUE };
enum { BADGE_NET, BADGE_CAST, BADGE_DEV, BADGE_SLOTS };

static inline int badge_tone(int slot, const badge_state *s, int weak_dbm) {
    if (slot == BADGE_NET) {
        if (s->net == BADGE_NET_UP) return !s->ap && s->have_rssi && s->rssi_dbm < weak_dbm ? BADGE_AMBER : BADGE_GREEN;
        if (s->net != BADGE_NET_OFF) return BADGE_AMBER;
        return s->failed ? BADGE_RED : BADGE_GREY;
    }
    if (slot == BADGE_CAST) return !s->cast_on ? BADGE_GREY : s->viewers > 0 ? BADGE_GREEN : BADGE_BLUE;
    return s->net == BADGE_NET_UP && s->ap && s->clients > 0 ? BADGE_GREEN : BADGE_GREY;
}

static inline int badge_count(int slot, const badge_state *s) {
    if (slot == BADGE_CAST) return s->cast_on ? s->viewers : -1;
    if (slot == BADGE_DEV) return s->net == BADGE_NET_UP && s->ap ? s->clients : -1;
    return -1;
}

/* the bars the joined link's glyph shows, 1..4; 0 when it has no reading */
static inline int badge_strength(const badge_state *s) {
    if (!s->have_rssi) return 0;
    return s->rssi_dbm >= -55 ? 4 : s->rssi_dbm >= -65 ? 3 : s->rssi_dbm >= -75 ? 2 : 1;
}

static inline int badge_same(const badge_state *a, const badge_state *b, int weak_dbm) {
    for (int i = 0; i < BADGE_SLOTS; i++)
        if (badge_tone(i, a, weak_dbm) != badge_tone(i, b, weak_dbm) || badge_count(i, a) != badge_count(i, b)) return 0;
    return a->ap == b->ap && badge_strength(a) == badge_strength(b);
}

static inline int badge_slot_on(badge_show show, int slot, const badge_state *s, int weak_dbm) {
    return show == BADGE_SHOW_ALL || (show == BADGE_SHOW_ACTIVE && badge_tone(slot, s, weak_dbm) != BADGE_GREY);
}

static inline int badge_shown(badge_show show, const badge_state *s, int weak_dbm, int lease, int ui_busy) {
    int any = 0;
    for (int i = 0; i < BADGE_SLOTS; i++) any |= badge_slot_on(show, i, s, weak_dbm);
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

static inline void badge_pill(uint32_t *o, int w, int h, int x0, int y0, int x1, int y1, int r, uint32_t c) {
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

static inline int badge_slot_w(int slot, const badge_state *s) {
    int n = badge_count(slot, s);
    return BADGE_PAD * 2 + BADGE_GLYPH + (n >= 0 ? 2 + badge_ndigits(n) * BADGE_DIGIT : 0);
}

static inline void badge_slots(badge_show show, const badge_state *s, int weak_dbm, int w, int x[BADGE_SLOTS]) {
    int total = 0;
    for (int i = 0; i < BADGE_SLOTS; i++)
        if (badge_slot_on(show, i, s, weak_dbm)) total += (total ? BADGE_GAP : 0) + badge_slot_w(i, s);
    int at = w - total;
    for (int i = 0; i < BADGE_SLOTS; i++) {
        int on = badge_slot_on(show, i, s, weak_dbm);
        x[i] = on ? at : -1;
        if (on) at += badge_slot_w(i, s) + BADGE_GAP;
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

static inline void badge_person(uint32_t *o, int w, int h, int gx, int gy, uint32_t ink) {
    badge_pill(o, w, h, gx + 7, gy + 2, gx + 23, gy + 17, 7, ink);
    badge_pill(o, w, h, gx + 2, gy + 18, gx + 28, gy + 28, 5, ink);
}

static inline void badge_bang(uint32_t *o, int w, int h, int gx, int gy, uint32_t ink) {
    badge_rect(o, w, h, gx + 14, gy + 2, gx + 22, gy + 19, ink);
    badge_rect(o, w, h, gx + 14, gy + 23, gx + 22, gy + 28, ink);
}

static inline void badge_render(uint32_t *out, int w, int h, badge_show show, const badge_state *s, int weak_dbm) {
    int x[BADGE_SLOTS];
    memset(out, 0, (size_t)w * (size_t)h * 4);
    badge_slots(show, s, weak_dbm, w, x);
    for (int i = 0; i < BADGE_SLOTS; i++) {
        if (x[i] < 0) continue;
        int tone = badge_tone(i, s, weak_dbm), sw = badge_slot_w(i, s);
        uint32_t ink = tone == BADGE_GREY ? BADGE_MUTED : BADGE_INK;
        badge_pill(out, w, h, x[i], 0, x[i] + sw, h, 10, badge_fill[tone]);
        if (tone == BADGE_GREY) badge_pill_edge(out, w, h, x[i], 0, x[i] + sw, h, 10, 2, BADGE_EDGE);
        int gx = x[i] + BADGE_PAD, gy = (h - 28) / 2;
        if (i == BADGE_NET && s->failed) {
            badge_bang(out, w, h, gx, gy, ink);
        } else if (i == BADGE_NET && s->ap) {
            int cx = gx + 18, cy = gy + 9;
            badge_rect(out, w, h, cx - 3, cy - 3, cx + 3, cy + 3, ink);
            badge_arc(out, w, h, cx, cy, 10, 3, 1, ink);
            badge_arc(out, w, h, cx, cy, 16, 3, 1, ink);
            badge_rect(out, w, h, cx - 2, cy, cx + 2, gy + 28, ink);
            badge_rect(out, w, h, cx - 7, gy + 25, cx + 7, gy + 28, ink);
        } else if (i == BADGE_NET) {
            badge_bars(out, w, h, gx, gy, !s->have_rssi ? 1 : badge_strength(s), ink);
        } else if (i == BADGE_CAST) {
            badge_frame(out, w, h, gx + 2, gy, gx + 34, gy + 21, 3, ink);
            badge_rect(out, w, h, gx + 15, gy + 21, gx + 21, gy + 25, ink);
            badge_rect(out, w, h, gx + 9, gy + 25, gx + 27, gy + 28, ink);
            if (s->cast_on) badge_rect(out, w, h, gx + 25, gy + 4, gx + 31, gy + 10, ink);
        } else {
            badge_person(out, w, h, gx, gy, ink);
        }
        int n = badge_count(i, s);
        if (n < 0) continue;
        int nd = badge_ndigits(n), dx = gx + BADGE_GLYPH + 2;
        for (int k = 0, d = n; k < nd; k++, d /= 10)
            badge_digit(out, w, h, dx + (nd - 1 - k) * BADGE_DIGIT, (h - 20) / 2, d % 10, 4, ink);
    }
}

#endif
