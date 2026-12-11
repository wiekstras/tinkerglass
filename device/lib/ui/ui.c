/*
 * tg_ui platform part: the screen (NV12 frames on the video plane through
 * DJI's display HAL, the same path the PC Display bridge uses for decoded
 * video), the GUI-hide lease, the buttons, and screenshots. In popup mode the
 * frames go to core.display instead (a shared file the UI itself shows). Host builds
 * (-DTG_HOST) write frames to files and read keys from $TG_UI_KEYS.
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#if defined(__aarch64__) && !defined(TG_UI_SCALAR)
#include <arm_neon.h>
#endif
#ifndef TG_HOST
#include <linux/input.h>
#endif

#include "tgc.h"
#include "ui_internal.h"

static volatile sig_atomic_t g_stop;
static void on_stop(int sig) { (void)sig; g_stop = 1; }

void ui_log(tg_ui *ui, char level, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    tgc_vlog(level, ui ? ui->app : "ui", fmt, ap);
    va_end(ap);
}

uint32_t *tg_ui_pixels(tg_ui *ui) { return ui->px; }

/* ---- NV12 (BT.709, limited range), 2048-byte stride ---------------------- */

#define STRIDE 2048                     /* the video plane wants 256-aligned NV12 strides */
#define LUMA (STRIDE * TG_UI_H)
#define FRAME_BYTES (LUMA + LUMA / 2)

__attribute__((unused)) static void to_nv12(const uint32_t *px, uint8_t *out) {
    uint8_t *uv = out + LUMA;
    for (int y = 0; y < TG_UI_H; y += 2) {
        const uint32_t *r0 = px + (size_t)y * TG_UI_W, *r1 = r0 + TG_UI_W;
        uint8_t *y0 = out + (size_t)y * STRIDE, *y1 = y0 + STRIDE, *c = uv + (size_t)(y / 2) * STRIDE;
        for (int x = 0; x < TG_UI_W; x += 2) {
            int rs = 0, gs = 0, bs = 0;
            const uint32_t q[4] = { r0[x], r0[x + 1], r1[x], r1[x + 1] };
            uint8_t *dst[4] = { &y0[x], &y0[x + 1], &y1[x], &y1[x + 1] };
            for (int k = 0; k < 4; k++) {
                int r = (q[k] >> 16) & 255, g = (q[k] >> 8) & 255, b = q[k] & 255;
                *dst[k] = (uint8_t)(16 + ((47 * r + 157 * g + 16 * b + 128) >> 8));
                rs += r; gs += g; bs += b;
            }
            rs >>= 2; gs >>= 2; bs >>= 2;
            c[x] = (uint8_t)(128 + ((-26 * rs - 87 * gs + 112 * bs + 128) >> 8));
            c[x + 1] = (uint8_t)(128 + ((112 * rs - 102 * gs - 10 * bs + 128) >> 8));
        }
    }
}

/* ---- video + OSD ---------------------------------------------------------- */

void tg_ui_osd_commit(tg_ui *ui, int clear) {
    memset(ui->osd_row, 0, sizeof ui->osd_row);
    if (clear) return;
    if (!ui->osd_y) {
        ui->osd_y = malloc((size_t)TG_UI_W * TG_UI_H);
        ui->osd_a = malloc((size_t)TG_UI_W * TG_UI_H);
        ui->osd_uv = malloc((size_t)TG_UI_W * TG_UI_H / 2);
        ui->osd_uva = malloc((size_t)TG_UI_W * TG_UI_H / 4);
        if (!ui->osd_y || !ui->osd_a || !ui->osd_uv || !ui->osd_uva) { ui_log(ui, 'E', "OSD: no memory"); return; }
    }
    for (int y = 0; y < TG_UI_H; y += 2) {
        const uint32_t *r0 = ui->px + (size_t)y * TG_UI_W, *r1 = r0 + TG_UI_W;
        uint8_t *y0 = ui->osd_y + (size_t)y * TG_UI_W, *a0 = ui->osd_a + (size_t)y * TG_UI_W;
        uint8_t *c = ui->osd_uv + (size_t)(y / 2) * TG_UI_W, *ca = ui->osd_uva + (size_t)(y / 2) * (TG_UI_W / 2);
        int any = 0;
        for (int x = 0; x < TG_UI_W; x += 2) {
            const uint32_t q[4] = { r0[x], r0[x + 1], r1[x], r1[x + 1] };
            const size_t at[4] = { (size_t)x, (size_t)x + 1, (size_t)x + TG_UI_W, (size_t)x + 1 + TG_UI_W };
            unsigned rs = 0, gs = 0, bs = 0, as = 0;
            for (int k = 0; k < 4; k++) {
                unsigned a = q[k] >> 24, r = (q[k] >> 16) & 255, g = (q[k] >> 8) & 255, b = q[k] & 255;
                y0[at[k]] = (uint8_t)(16 + ((47 * r + 157 * g + 16 * b + 128) >> 8));
                a0[at[k]] = (uint8_t)a;
                rs += r * a; gs += g * a; bs += b * a; as += a;   /* chroma: the colour that shows */
            }
            ca[x / 2] = (uint8_t)(as / 4);
            if (!as) { c[x] = c[x + 1] = 128; continue; }
            any = 1;
            int r = (int)(rs / as), g = (int)(gs / as), b = (int)(bs / as);
            c[x] = (uint8_t)(128 + ((-26 * r - 87 * g + 112 * b + 128) >> 8));
            c[x + 1] = (uint8_t)(128 + ((112 * r - 102 * g - 10 * b + 128) >> 8));
        }
        ui->osd_row[y] = ui->osd_row[y + 1] = (uint8_t)any;
    }
}

static inline uint8_t mix(uint8_t over, uint8_t under, unsigned a) {
    return (uint8_t)((over * a + under * (255 - a) + 127) / 255);
}

/* the picture scaled into ui->nv12 (bilinear luma, nearest chroma), black bars, OSD over all */
static int compose_video(tg_ui *ui, const uint8_t *src, int w, int h, int stride, int aw, int ah) {
    if (!src || w < 2 || h < 2 || (w | h) & 1 || stride < w || aw <= 0 || ah <= 0) return -1;
    int dw = (int)((int64_t)TG_UI_H * aw / ah) & ~1;
    if (dw > TG_UI_W) dw = TG_UI_W;
    int dx = ((TG_UI_W - dw) / 2) & ~1;
    if (ui->vx_w != w || ui->vx_dw != dw) {
        free(ui->vx);
        ui->vx = malloc((size_t)dw * sizeof *ui->vx);
        if (!ui->vx) { ui->vx_w = 0; return -1; }
        for (int x = 0; x < dw; x++) {       /* pixel centres: (x + 0.5) * w / dw - 0.5, in 1/256 */
            int64_t s = ((int64_t)(2 * x + 1) * w * 256) / (2 * dw) - 128;
            if (s < 0) s = 0;
            if (s > (int64_t)(w - 1) * 256) s = (int64_t)(w - 1) * 256;
            ui->vx[x] = (int32_t)s;
        }
        ui->vx_w = w;
        ui->vx_dw = dw;
    }
    uint8_t *Y = ui->nv12, *UV = ui->nv12 + LUMA;
    const uint8_t *suv = src + (size_t)stride * h;
    for (int y = 0; y < TG_UI_H; y++) {
        uint8_t *d = Y + (size_t)y * STRIDE;
        memset(d, 16, (size_t)dx);
        memset(d + dx + dw, 16, (size_t)(TG_UI_W - dx - dw));
        int64_t sy = ((int64_t)(2 * y + 1) * h * 256) / (2 * TG_UI_H) - 128;
        if (sy < 0) sy = 0;
        int y0 = (int)(sy >> 8), fy = (int)(sy & 255), y1 = y0 + 1 < h ? y0 + 1 : h - 1;
        const uint8_t *r0 = src + (size_t)y0 * stride, *r1 = src + (size_t)y1 * stride;
        for (int x = 0; x < dw; x++) {
            int s = ui->vx[x], x0 = s >> 8, fx = s & 255, x1 = x0 + 1 < w ? x0 + 1 : w - 1;
            int top = r0[x0] * (256 - fx) + r0[x1] * fx, bot = r1[x0] * (256 - fx) + r1[x1] * fx;
            d[dx + x] = (uint8_t)((top * (256 - fy) + bot * fy + 32768) >> 16);
        }
        if (ui->osd_row[y]) {
            const uint8_t *oy = ui->osd_y + (size_t)y * TG_UI_W, *oa = ui->osd_a + (size_t)y * TG_UI_W;
            for (int x = 0; x < TG_UI_W; x++) if (oa[x]) d[x] = mix(oy[x], d[x], oa[x]);
        }
    }
    for (int cy = 0; cy < TG_UI_H / 2; cy++) {
        uint8_t *d = UV + (size_t)cy * STRIDE;
        memset(d, 128, (size_t)dx);
        memset(d + dx + dw, 128, (size_t)(TG_UI_W - dx - dw));
        int sy = (int)(((int64_t)(2 * cy + 1) * (h / 2)) / TG_UI_H);
        const uint8_t *s = suv + (size_t)sy * stride;
        for (int k = 0; k < dw / 2; k++) {
            int sx = (int)(((int64_t)(2 * k + 1) * (w / 2)) / dw);
            d[dx + 2 * k] = s[2 * sx];
            d[dx + 2 * k + 1] = s[2 * sx + 1];
        }
        if (ui->osd_row[2 * cy]) {
            const uint8_t *oc = ui->osd_uv + (size_t)cy * TG_UI_W, *oa = ui->osd_uva + (size_t)cy * (TG_UI_W / 2);
            for (int k = 0; k < TG_UI_W / 2; k++)
                if (oa[k]) { d[2 * k] = mix(oc[2 * k], d[2 * k], oa[k]); d[2 * k + 1] = mix(oc[2 * k + 1], d[2 * k + 1], oa[k]); }
        }
    }
    return 0;
}

/* Full-panel 3x scale for an already composited NV12 canvas. Keep the same
 * sample centres and rounding as compose_video. Luma's vertical weights
 * are shared by all three output columns. */
static int video_3x_eligible(const tg_ui *ui, const uint8_t *src, int w, int h,
                            int stride, int aw, int ah) {
    return src && w == TG_UI_W / 3 && h == TG_UI_H / 3 && stride >= w &&
           aw == 16 && ah == 9 && !ui->osd_y;
}

#if defined(__aarch64__) && !defined(TG_UI_SCALAR)
static inline uint16x8_t luma_vertical(const uint8_t *row, const uint8_t *other,
                                        unsigned a, unsigned b) {
    return vmlaq_n_u16(vmulq_n_u16(vmovl_u8(vld1_u8(row)), a),
                      vmovl_u8(vld1_u8(other)), b);
}

static inline uint8x8_t luma_horizontal(uint16x8_t a, uint16x8_t b,
                                       unsigned wa, unsigned wb) {
    uint32x4_t lo = vmlal_n_u16(vmull_n_u16(vget_low_u16(a), wa), vget_low_u16(b), wb);
    uint32x4_t hi = vmlal_high_n_u16(vmull_high_n_u16(a, wa), b, wb);
    return vmovn_u16(vrshrn_high_n_u32(vrshrn_n_u32(lo, 16), hi, 16));
}
#endif

static void scale_luma_3x(uint8_t *out, const uint8_t *row, const uint8_t *other,
                          int width, unsigned a) {
    unsigned b = 256 - a;
    int x = 0;
#if defined(__aarch64__) && !defined(TG_UI_SCALAR)
    unsigned first = a * row[0] + b * other[0];
    unsigned second = a * row[1] + b * other[1];
    out[0] = out[1] = (first + 128) >> 8;
    out[2] = (171 * first + 85 * second + 32768) >> 16;
    // Leave the clamped last pixel to the scalar loop.
    for (x = 1; x + 8 < width; x += 8) {
        uint16x8_t prev = luma_vertical(row + x - 1, other + x - 1, a, b);
        uint16x8_t cur = luma_vertical(row + x, other + x, a, b);
        uint16x8_t next = luma_vertical(row + x + 1, other + x + 1, a, b);
        uint8x8x3_t pixels = {{
            luma_horizontal(prev, cur, 86, 170),
            vrshrn_n_u16(cur, 8),
            luma_horizontal(cur, next, 171, 85),
        }};
        vst3_u8(out + 3 * x, pixels);
    }
#endif
    unsigned cur = a * row[x] + b * other[x];
    int prev_x = x ? x - 1 : x;
    unsigned prev = a * row[prev_x] + b * other[prev_x];
    for (; x < width; ++x) {
        unsigned next = cur;
        if (x + 1 < width)
            next = a * row[x + 1] + b * other[x + 1];
        out[3 * x] = (86 * prev + 170 * cur + 32768) >> 16;
        out[3 * x + 1] = (cur + 128) >> 8;
        out[3 * x + 2] = (171 * cur + 85 * next + 32768) >> 16;
        prev = cur;
        cur = next;
    }
}

static void scale_video_3x(uint8_t *dst, const uint8_t *src, int stride) {
    enum { W = TG_UI_W / 3, H = TG_UI_H / 3 };
    static const unsigned weights[] = {170, 256, 171};

    for (int y = 0; y < H; ++y) {
        const uint8_t *row = src + (size_t)y * stride;
        const uint8_t *above = y ? row - stride : row;
        const uint8_t *below = y + 1 < H ? row + stride : row;
        const uint8_t *neighbour[] = {above, row, below};
        for (int phase = 0; phase < 3; ++phase) {
            uint8_t *out = dst + (size_t)(3 * y + phase) * STRIDE;
            scale_luma_3x(out, row, neighbour[phase], W, weights[phase]);
        }
    }

    const uint8_t *uv = src + (size_t)stride * H;
    uint8_t expanded[TG_UI_W];
    for (int y = 0; y < H / 2; ++y) {
        const uint8_t *row = uv + (size_t)y * stride;
        for (int x = 0; x < W; x += 2) {
            for (int k = 0; k < 3; ++k) {
                expanded[3 * x + 2 * k] = row[x];
                expanded[3 * x + 2 * k + 1] = row[x + 1];
            }
        }
        for (int k = 0; k < 3; ++k)
            memcpy(dst + LUMA + (size_t)(3 * y + k) * STRIDE, expanded, sizeof expanded);
    }
}

/* ---- screenshots (tg dev snap) while the app is in front --------------------- */

static void answer_screencap(tg_ui *ui) {
    if (ui->popup) return;        /* the UI is in front and core.display answers */
    char req[TGC_PATH_MAX], out[TGC_PATH_MAX], buf[16] = "";
    tgc_join(req, sizeof req, TG_PATH_RUN, TG_FILE_SCREENCAP_REQ);
    if (access(req, F_OK) != 0) return;
    long n = tgc_read(req, buf, sizeof buf);
    unlink(req);
    int s = n > 0 ? atoi(buf) : 1;
    if (s != 2 && s != 4) s = 1;
    int w = TG_UI_W / s, h = TG_UI_H / s;
    uint32_t *o = malloc((size_t)w * h * 4);
    if (!o) return;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            unsigned sum[4] = { 0, 0, 0, 0 };
            for (int dy = 0; dy < s; dy++)
                for (int dx = 0; dx < s; dx++) {
                    uint32_t p = ui->px[(size_t)(y * s + dy) * TG_UI_W + x * s + dx];
                    for (int c = 0; c < 4; c++) sum[c] += (p >> (8 * c)) & 255;
                }
            uint32_t v = 0;
            for (int c = 0; c < 4; c++) v |= (sum[c] / (unsigned)(s * s)) << (8 * c);
            o[(size_t)y * w + x] = v;
        }
    tgc_join(out, sizeof out, TG_PATH_RUN, TG_FILE_SCREENCAP);
    tgc_write_atomic(out, o, (size_t)w * h * 4, 0644);
    free(o);
}

/* ---- popup mode: frames for core.display ---------------------------------- */

static int popup_open(tg_ui *ui) {
    char p[TGC_PATH_MAX], l[TGC_PATH_MAX];
    tgc_join(p, sizeof p, TG_PATH_RUN, TG_FILE_POPUP);
    tgc_join(l, sizeof l, TG_PATH_RUN, TG_FILE_POPUP_LOCK);
    ui->popup_lock = open(l, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (ui->popup_lock < 0 || flock(ui->popup_lock, LOCK_EX | LOCK_NB) < 0) {
        ui_log(ui, 'W', "popup: another app has one open");
        return -1;
    }
    ui->popup_len = sizeof(tg_popup_hdr) + (size_t)POP_W * POP_H * 4;
    ui->popup_fd = open(p, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (ui->popup_fd < 0 || ftruncate(ui->popup_fd, (off_t)ui->popup_len) < 0) return -1;
    void *m = mmap(NULL, ui->popup_len, PROT_READ | PROT_WRITE, MAP_SHARED, ui->popup_fd, 0);
    if (m == MAP_FAILED) return -1;
    ui->popup_map = m;
    *ui->popup_map = (tg_popup_hdr){ .magic = TG_POPUP_MAGIC, .x = POP_X, .y = POP_Y, .w = POP_W, .h = POP_H };
    ui->popup = 1;
    return 0;
}

static void popup_close(tg_ui *ui) {
    if (ui->popup_map) munmap(ui->popup_map, ui->popup_len);
    ui->popup_map = NULL;
    if (ui->popup_fd >= 0) close(ui->popup_fd);
    if (ui->popup_lock >= 0) {
        char p[TGC_PATH_MAX];
        tgc_join(p, sizeof p, TG_PATH_RUN, TG_FILE_POPUP);
        unlink(p);
        close(ui->popup_lock);   /* core.display removes the view */
    }
    ui->popup_fd = ui->popup_lock = -1;
    ui->popup = 0;
}

/* the card's changed pixels, premultiplied (the UI's bitmaps are), published with the changed
 * area so core.display copies and redraws only that (tg_popup.h) */
static int popup_present(tg_ui *ui) {
    if (tg_popup_write(ui->popup_map, ui->px, TG_UI_W) && !ui->pushed++) ui_log(ui, 'I', "first popup frame");
    return 0;
}

/* core.display's answer: it showed the first frame */
__attribute__((unused)) static int popup_shown(void) {
    char p[TGC_PATH_MAX];
    tgc_join(p, sizeof p, TG_PATH_RUN, TG_FILE_POPUP);
    strncat(p, ".shown", sizeof p - strlen(p) - 1);
    return access(p, F_OK) == 0;
}

#ifndef TG_HOST
/* ---- device: DJI display HAL ------------------------------------------- */

typedef struct { const char *name; void *attach, *detach, *rsv; } hal_dev_t;
typedef int (*pop_cb_t)(void *inst, int8_t plane, void *fb, void *user);

static struct {
    int (*initialize)(hal_dev_t *tbl);
    int (*device_open)(const char *name, void *cfg, void **h);
    int (*device_start)(void *h, void *cfg);
    int (*mem_alloc)(void *ion, void **mem, uint32_t size, uint32_t align, uint32_t a5, uint32_t a6);
    int (*mem_map)(void *mem, void **va);
    int (*display_open)(void *dev, void **disp, uint8_t vop);
    int (*aquire_plane)(void *disp, uint8_t mode, int8_t *plane);
    int (*release_plane)(void *disp, int8_t plane);
    int (*register_frame_cycle_callback)(void *disp, int8_t plane, pop_cb_t cb, void *user);
    int (*push_frame)(void *disp, int8_t plane, void *fb);
    int (*blending_set)(void *disp, int8_t plane, void *cfg);
} H;
static hal_dev_t g_devs[3];

/* frame descriptor (duss_frame_buffer) fields, as the decoder fills them */
#define FRM_DESC_SZ 0x330
#define FRM_MEM 0x20
#define U32(p, o) (*(uint32_t *)((uint8_t *)(p) + (o)))
#define PTR(p, o) (*(void **)((uint8_t *)(p) + (o)))

typedef struct __attribute__((packed)) {
    uint8_t enable, glb_alpha_en, pre_blend, _pad0;
    uint32_t glb_alpha_val;
    uint8_t alg, order, _pad1[2];
    uint32_t pos;
    int32_t hoffset, voffset;
} disp_blend_t;

static int hal_load(void) {
    static int done;
    if (done) return done > 0 ? 0 : -1;
    done = -1;
    void *h = dlopen("libduml_hal.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h) return -1;
#define L(f, n) do { *(void **)&H.f = dlsym(h, n); if (!H.f) return -1; } while (0)
    L(initialize, "duss_hal_initialize");
    L(device_open, "duss_hal_device_open");
    L(device_start, "duss_hal_device_start");
    L(mem_alloc, "duss_hal_mem_alloc");
    L(mem_map, "duss_hal_mem_map");
    L(display_open, "duss_hal_display_open");
    L(aquire_plane, "duss_hal_display_aquire_plane");
    L(release_plane, "duss_hal_display_release_plane");
    L(register_frame_cycle_callback, "duss_hal_display_register_frame_cycle_callback");
    L(push_frame, "duss_hal_display_push_frame");
    L(blending_set, "duss_hal_display_plane_blending_set");
#undef L
    void *ai = dlsym(h, "duss_hal_attach_ion_mem"), *di = dlsym(h, "duss_hal_detach_ion_mem");
    void *ad = dlsym(h, "duss_hal_attach_disp"), *dd = dlsym(h, "duss_hal_detach_disp");
    if (!ai || !di || !ad || !dd) return -1;
    g_devs[0] = (hal_dev_t){ "/dev/ion0", ai, di, NULL };
    g_devs[1] = (hal_dev_t){ "/dev/dji_display", ad, dd, NULL };
    g_devs[2] = (hal_dev_t){ NULL, NULL, NULL, NULL };
    if (H.initialize(g_devs) != 0) return -1;
    done = 1;
    return 0;
}

static int on_pop(void *inst, int8_t plane, void *fb, void *user) {
    (void)inst; (void)plane;
    tg_ui *ui = user;
    pthread_mutex_lock(&ui->mu);
    for (int i = 0; i < UI_FRAMES; i++) if (ui->desc[i] == fb) ui->busy[i] = 0;
    pthread_mutex_unlock(&ui->mu);
    return 0;
}

static int screen_open(tg_ui *ui) {
    if (hal_load() < 0) { ui_log(ui, 'E', "display HAL not available"); return -1; }
    uint32_t zero = 0;
    if (H.device_open("/dev/ion0", &zero, &ui->ion) != 0 || H.device_start(ui->ion, &zero) != 0) {
        ui_log(ui, 'E', "ion0 unavailable");
        return -1;
    }
    for (int i = 0; i < UI_FRAMES; i++) {
        void *d = calloc(1, FRM_DESC_SZ);
        if (!d || H.mem_alloc(ui->ion, (void **)((uint8_t *)d + FRM_MEM), FRAME_BYTES, 0x80, 0, 0) != 0) {
            ui_log(ui, 'E', "frame %d: no memory", i);
            return -1;
        }
        void *va = NULL;
        H.mem_map(PTR(d, FRM_MEM), &va);
        if (!va) { ui_log(ui, 'E', "frame %d: map failed", i); return -1; }
        U32(d, 0x28) = 2;                       /* NV12 */
        U32(d, 0x38) = TG_UI_W;
        U32(d, 0x3c) = TG_UI_H;
        U32(d, 0x40) = STRIDE;
        U32(d, 0x4c) = TG_UI_H;                 /* luma height */
        U32(d, 0x50) = LUMA;                    /* luma bytes */
        U32(d, 0x5c) = STRIDE;                  /* chroma stride */
        U32(d, 0x60) = LUMA;                    /* chroma offset */
        U32(d, 0x68) = TG_UI_H / 2;             /* chroma height */
        U32(d, 0x6c) = LUMA / 2;                /* chroma bytes */
        U32(d, 0xb0) = 2;                       /* planes */
        ui->desc[i] = d;
        ui->va[i] = va;
    }
    if (H.device_open("/dev/dji_display", &zero, &ui->dev) != 0 || H.display_open(ui->dev, &ui->disp, 0) != 0) {
        ui_log(ui, 'E', "display unavailable");
        return -1;
    }
    ui->plane = 4;                               /* VIDEO0 */
    if (H.aquire_plane(ui->disp, 6, &ui->plane) != 0) {
        ui_log(ui, 'E', "video plane busy (another app or live view?)");
        ui->disp = NULL;   /* no display_close: see screen_close */
        return -1;
    }
    /* without blending the plane stays "enabled, no input frame" and drops every frame */
    disp_blend_t b = { .enable = 1, .glb_alpha_en = 1, .glb_alpha_val = 255 };
    if (H.blending_set(ui->disp, ui->plane, &b) != 0) ui_log(ui, 'W', "blending_set failed");
    if (H.register_frame_cycle_callback(ui->disp, ui->plane, on_pop, ui) != 0) ui_log(ui, 'W', "no frame-cycle callback");
    return 0;
}

static void screen_close(tg_ui *ui) {
    if (ui->disp) {
        H.release_plane(ui->disp, ui->plane);
        /* no duss_hal_display_close: it dereferences NULL inside the HAL when the
         * HAL was initialised by this process (fw 01.00.1600); the process ends
         * right after and the kernel closes the display with its descriptors. */
        ui->disp = NULL;
        /* Frame memory and descriptors are not freed: duss_hal_mem_free after the
         * display was closed crashes inside the HAL (seen on fw 01.00.1600), and the
         * driver may still reference them. The process exits right after; the
         * kernel releases the buffers with its file descriptors. */
    }
}

static int reserve_frame(tg_ui *ui) {
    int slot = -1;
    for (int t = 0; t < 50 && slot < 0; t++) {   /* the display returns a frame once the next one shows */
        pthread_mutex_lock(&ui->mu);
        for (int i = 0; i < UI_FRAMES; i++) if (!ui->busy[i]) { slot = i; break; }
        if (slot >= 0) ui->busy[slot] = 1;
        pthread_mutex_unlock(&ui->mu);
        if (slot < 0) usleep(10000);
    }
    if (slot < 0) ui_log(ui, 'W', "no free frame");
    return slot;
}

static int push_slot(tg_ui *ui, int slot) {
    if (H.push_frame(ui->disp, ui->plane, ui->desc[slot]) != 0) {
        pthread_mutex_lock(&ui->mu);
        ui->busy[slot] = 0;
        pthread_mutex_unlock(&ui->mu);
        ui_log(ui, 'W', "push_frame failed");
        return -1;
    }
    if (!ui->pushed++) ui_log(ui, 'I', "first frame on the video plane");
    return 0;
}

static int push_staged(tg_ui *ui) {
    int slot = reserve_frame(ui);
    if (slot < 0) return -1;
    memcpy(ui->va[slot], ui->nv12, FRAME_BYTES);
    return push_slot(ui, slot);
}

int tg_ui_present(tg_ui *ui) {
    if (ui->popup) return popup_present(ui);
    if (!ui->disp) return -1;
    to_nv12(ui->px, ui->nv12);
    return push_staged(ui);
}

int tg_ui_present_video(tg_ui *ui, const uint8_t *nv12, int w, int h, int stride, int aspect_w, int aspect_h) {
    if (ui->popup || !ui->disp) return -1;
    if (video_3x_eligible(ui, nv12, w, h, stride, aspect_w, aspect_h)) {
        int slot = reserve_frame(ui);
        if (slot < 0) return -1;
        scale_video_3x(ui->va[slot], nv12, stride);
        return push_slot(ui, slot);
    }
    if (compose_video(ui, nv12, w, h, stride, aspect_w, aspect_h) < 0) return -1;
    return push_staged(ui);
}

/* ---- device: GUI-hide lease (core.display) ----------------------------- */

static int lease_take(tg_ui *ui) {
    char p[TGC_PATH_MAX], ack[TGC_PATH_MAX];
    tgc_join(p, sizeof p, TG_PATH_RUN, TG_FILE_GUI_HIDE);
    tgc_join(ack, sizeof ack, TG_PATH_RUN, TG_FILE_GUI_HIDDEN);
    /* core.display removes a lease file nobody holds, possibly between our open and our lock
     * (right after the previous holder let go): the lock counts only while the path still names
     * the locked file */
    int fd = -1;
    for (int tries = 0; tries < 10 && fd < 0; tries++) {
        fd = open(p, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (fd < 0 || flock(fd, LOCK_EX | LOCK_NB) < 0) {
            ui_log(ui, 'E', "GUI-hide lease unavailable (another app in front?)");
            if (fd >= 0) close(fd);
            return -1;
        }
        struct stat locked, named;
        if (fstat(fd, &locked) != 0 || stat(p, &named) != 0 ||
            locked.st_dev != named.st_dev || locked.st_ino != named.st_ino) {
            close(fd);
            fd = -1;
        }
    }
    if (fd < 0) {
        ui_log(ui, 'E', "GUI-hide lease file keeps disappearing");
        return -1;
    }
    char b[16];
    int n = snprintf(b, sizeof b, "%d\n", (int)getpid());
    if (ftruncate(fd, 0) == 0) (void)!pwrite(fd, b, (size_t)n, 0);
    for (int i = 0; i < 100; i++) {              /* core.display checks every 20 ms */
        if (access(ack, F_OK) == 0) { ui->lease_fd = fd; return 0; }
        usleep(20000);
    }
    ui_log(ui, 'E', "the GUI did not hide (is a session with core.display running?)");
    unlink(p);
    close(fd);
    return -1;
}

static void lease_give(tg_ui *ui) {
    if (ui->lease_fd < 0) return;
    char p[TGC_PATH_MAX], ack[TGC_PATH_MAX];
    tgc_join(p, sizeof p, TG_PATH_RUN, TG_FILE_GUI_HIDE);
    tgc_join(ack, sizeof ack, TG_PATH_RUN, TG_FILE_GUI_HIDDEN);
    unlink(p);
    close(ui->lease_fd);
    ui->lease_fd = -1;
    for (int i = 0; i < 25 && access(ack, F_OK) == 0; i++) usleep(20000);
}

/* ---- device: buttons ----------------------------------------------------- */

static const struct { const char *dev; int code; int key; } KEYMAP[] = {
    { TG_KEY_UP_DEV, TG_KEY_UP_CODE, TG_UI_UP },       { TG_KEY_DOWN_DEV, TG_KEY_DOWN_CODE, TG_UI_DOWN },
    { TG_KEY_LEFT_DEV, TG_KEY_LEFT_CODE, TG_UI_LEFT }, { TG_KEY_RIGHT_DEV, TG_KEY_RIGHT_CODE, TG_UI_RIGHT },
    { TG_KEY_OK_DEV, TG_KEY_OK_CODE, TG_UI_OK },       { TG_KEY_BACK_DEV, TG_KEY_BACK_CODE, TG_UI_BACK },
};

static int keys_open(tg_ui *ui) {
    const char *devs[2] = { TG_KEY_BACK_DEV, TG_KEY_UP_DEV };
    for (int i = 0; i < 2; i++) {
        char p[64];
        snprintf(p, sizeof p, "%s/%s", TG_PATH_INPUT_DIR, devs[i]);
        ui->key_fd[i] = open(p, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        if (ui->key_fd[i] < 0) { ui_log(ui, 'E', "cannot open %s: %s", p, strerror(errno)); return -1; }
        /* exclusive where the policy allows it (permissive, as sessions are); under
         * enforcing the grab is refused and core.display keeps the keys from the hidden UI */
        if (ioctl(ui->key_fd[i], EVIOCGRAB, 1) < 0) ui_log(ui, 'I', "no grab on %s (%s): core.display filters the UI's keys", p, strerror(errno));
    }
    return 0;
}

static void keys_close(tg_ui *ui) {
    for (int i = 0; i < 2; i++) if (ui->key_fd[i] >= 0) { close(ui->key_fd[i]); ui->key_fd[i] = -1; }
}

int tg_ui_key_or_fd(tg_ui *ui, int timeout_ms, int wake_fd) {
    int64_t end = timeout_ms < 0 ? -1 : tgc_mono_ms() + timeout_ms;
    const char *devs[2] = { TG_KEY_BACK_DEV, TG_KEY_UP_DEV };
    for (int first = 1; !g_stop; first = 0) {
        answer_screencap(ui);
        int64_t now = tgc_mono_ms();
        if (ui->back_down_ms && now - ui->back_down_ms >= 1500) { ui->back_down_ms = 0; return TG_UI_EXIT; }
        /* wake at least every 100 ms (screenshots, the back hold), never past the caller's
         * deadline; a deadline already reached still reads what is queued once (video loops) */
        int wait = 100;
        if (end >= 0) {
            if (now >= end && !first) return TG_UI_NONE;
            if (end - now < wait) wait = end > now ? (int)(end - now) : 0;
        }
        if (ui->back_down_ms && 1500 - (now - ui->back_down_ms) < wait) wait = (int)(1500 - (now - ui->back_down_ms));
        struct pollfd pf[3] = { { ui->key_fd[0], POLLIN, 0 }, { ui->key_fd[1], POLLIN, 0 },
                                { wake_fd, POLLIN, 0 } };
        int r = poll(pf, wake_fd < 0 ? 2 : 3, wait);
        if (r < 0 && errno != EINTR) return TG_UI_EXIT;
        if (r <= 0) continue;
        for (int i = 0; i < 2; i++) {
            if (!(pf[i].revents & POLLIN)) continue;
            struct input_event ev;
            while (read(ui->key_fd[i], &ev, sizeof ev) == (ssize_t)sizeof ev) {
                if (ev.type != EV_KEY) continue;
                if (tgc_mono_ms() - ui->opened_ms < 400) continue;   /* the press that opened us */
                for (size_t k = 0; k < sizeof KEYMAP / sizeof KEYMAP[0]; k++) {
                    if (strcmp(KEYMAP[k].dev, devs[i]) || KEYMAP[k].code != ev.code) continue;
                    if (KEYMAP[k].key == TG_UI_BACK) {
                        if (ev.value == 1) ui->back_down_ms = tgc_mono_ms();
                        else if (ev.value == 0 && ui->back_down_ms) { ui->back_down_ms = 0; return TG_UI_BACK; }
                    } else if (ev.value == 1 || ev.value == 2) {
                        return KEYMAP[k].key;               /* 2 = auto-repeat: scrolling */
                    }
                }
            }
        }
        if (wake_fd >= 0 && pf[2].revents) return TG_UI_NONE;
    }
    return TG_UI_EXIT;
}

int tg_ui_key(tg_ui *ui, int timeout_ms) {
    return tg_ui_key_or_fd(ui, timeout_ms, -1);
}

#else
/* ---- host builds: frames to files, keys from $TG_UI_KEYS ------------------ */

static int screen_open(tg_ui *ui) { (void)ui; return 0; }
static void screen_close(tg_ui *ui) { (void)ui; }
static int lease_take(tg_ui *ui) { ui->lease_fd = -1; return 0; }
static void lease_give(tg_ui *ui) { (void)ui; }
static int keys_open(tg_ui *ui) { (void)ui; return 0; }
static void keys_close(tg_ui *ui) { (void)ui; }

int tg_ui_present(tg_ui *ui) {
    if (ui->popup) popup_present(ui);
    const char *pat = getenv("TG_UI_DUMP");      /* e.g. /tmp/x/frame-%03d.ppm */
    ui->pushed++;
    if (!pat) return 0;
    char p[512];
    snprintf(p, sizeof p, pat, ui->dump_n++);
    FILE *f = fopen(p, "wb");
    if (!f) return -1;
    fprintf(f, "P6\n%d %d\n255\n", TG_UI_W, TG_UI_H);
    for (size_t i = 0; i < (size_t)TG_UI_W * TG_UI_H; i++) {
        uint8_t rgb[3] = { (uint8_t)(ui->px[i] >> 16), (uint8_t)(ui->px[i] >> 8), (uint8_t)ui->px[i] };
        fwrite(rgb, 1, 3, f);
    }
    fclose(f);
    return 0;
}

/* the composed NV12 frame as a PPM, through the same $TG_UI_DUMP pattern */
int tg_ui_present_video(tg_ui *ui, const uint8_t *nv12, int w, int h, int stride, int aspect_w, int aspect_h) {
    if (ui->popup) return -1;
    if (video_3x_eligible(ui, nv12, w, h, stride, aspect_w, aspect_h))
        scale_video_3x(ui->nv12, nv12, stride);
    else if (compose_video(ui, nv12, w, h, stride, aspect_w, aspect_h) < 0)
        return -1;
    const char *pat = getenv("TG_UI_DUMP");
    ui->pushed++;
    if (!pat) return 0;
    char p[512];
    snprintf(p, sizeof p, pat, ui->dump_n++);
    FILE *f = fopen(p, "wb");
    if (!f) return -1;
    fprintf(f, "P6\n%d %d\n255\n", TG_UI_W, TG_UI_H);
    for (int y = 0; y < TG_UI_H; y++)
        for (int x = 0; x < TG_UI_W; x++) {
            int c = ui->nv12[(size_t)y * STRIDE + x] - 16;
            const uint8_t *uv = ui->nv12 + LUMA + (size_t)(y / 2) * STRIDE + (x & ~1);
            int u = uv[0] - 128, v = uv[1] - 128;
            int r = (298 * c + 459 * v + 128) >> 8, g = (298 * c - 55 * u - 136 * v + 128) >> 8, b = (298 * c + 541 * u + 128) >> 8;
            uint8_t rgb[3] = { (uint8_t)(r < 0 ? 0 : r > 255 ? 255 : r), (uint8_t)(g < 0 ? 0 : g > 255 ? 255 : g),
                               (uint8_t)(b < 0 ? 0 : b > 255 ? 255 : b) };
            fwrite(rgb, 1, 3, f);
        }
    fclose(f);
    return 0;
}

/* TIMEOUT in $TG_UI_KEYS is a wait that ran out: TG_UI_NONE when the app waits with a timeout,
 * skipped when it waits forever (such a wait never runs out). */
int tg_ui_key(tg_ui *ui, int timeout_ms) {
    static const char *names[] = { "", "UP", "DOWN", "LEFT", "RIGHT", "OK", "BACK", "EXIT" };
    static char *keys, *pos;
    answer_screencap(ui);
    if (!keys) { const char *k = getenv("TG_UI_KEYS"); keys = strdup(k ? k : ""); pos = keys; }
    while (pos && *pos) {
        char *tok = pos;
        pos = strchr(pos, ',');
        if (pos) *pos++ = 0;
        if (!strcmp(tok, "TIMEOUT") && timeout_ms >= 0) return TG_UI_NONE;
        for (int i = 1; i < 8; i++) if (!strcmp(tok, names[i])) return i;
    }
    return TG_UI_EXIT;
}

int tg_ui_key_or_fd(tg_ui *ui, int timeout_ms, int wake_fd) {
    (void)wake_fd;
    return tg_ui_key(ui, timeout_ms);
}
#endif

/* ---- open / close -------------------------------------------------------- */

static tg_ui *open_common(const char *app, int popup) {
    tg_ui *ui = calloc(1, sizeof *ui);
    if (!ui) return NULL;
    snprintf(ui->app, sizeof ui->app, "%s", app ? app : "ui");
    ui->lease_fd = ui->key_fd[0] = ui->key_fd[1] = ui->popup_fd = ui->popup_lock = -1;
    pthread_mutex_init(&ui->mu, NULL);
    ui->opened_ms = tgc_mono_ms();
    signal(SIGTERM, on_stop);
    signal(SIGINT, on_stop);
    signal(SIGHUP, SIG_IGN);

    char fonts[TGC_PATH_MAX];
    const char *fe = getenv("TG_UI_FONTS");      /* host previews: the repo's font dir */
    if (fe && *fe) snprintf(fonts, sizeof fonts, "%s", fe);
    else tgc_join(fonts, sizeof fonts, TG_PATH_CURRENT, TG_FILE_UI_FONTS);
    ui->px = calloc((size_t)TG_UI_W * TG_UI_H, 4);
    ui->nv12 = malloc(FRAME_BYTES);
    if (!ui->px || !ui->nv12 || ui_fonts_load(ui, fonts) < 0) goto fail;
    if (popup) {
        /* the UI shows the card over itself; wait for core.display to say so */
        if (popup_open(ui) == 0) {
            tg_ui_message(ui, "", NULL);
            tg_ui_present(ui);
#ifdef TG_HOST
            int ok = 1;
#else
            int ok = 0;
            for (int i = 0; i < 50 && !(ok = popup_shown()); i++) usleep(20000);
#endif
            if (ok && keys_open(ui) == 0) { ui_log(ui, 'I', "popup in front"); return ui; }
            ui_log(ui, 'W', "core.display did not show the popup: full screen instead");
        }
        popup_close(ui);
        ui->pushed = 0;
    }
    if (screen_open(ui) < 0) goto fail;
    /* our first frame goes under the GUI before the GUI hides: no flash of the video plane */
    tg_ui_message(ui, "", NULL);
    tg_ui_present(ui);
    if (lease_take(ui) < 0 || keys_open(ui) < 0) goto fail;
    ui_log(ui, 'I', "in front");
    return ui;
fail:
    tg_ui_close(ui);
    return NULL;
}

tg_ui *tg_ui_open(const char *app) { return open_common(app, 0); }
tg_ui *tg_ui_open_popup(const char *app) { return open_common(app, 1); }

void tg_ui_close(tg_ui *ui) {
    if (!ui) return;
    keys_close(ui);
    popup_close(ui);
    lease_give(ui);              /* the GUI comes back on top first */
    screen_close(ui);
    ui_log(ui, 'I', "closed");
    ui_fonts_free(ui);
    free(ui->px);
    free(ui->nv12);
    free(ui->osd_y);
    free(ui->osd_a);
    free(ui->osd_uv);
    free(ui->osd_uva);
    free(ui->vx);
    free(ui);
}
