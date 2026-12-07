/*
 * core.display — display services inside dji_glasses (based on natartos' overlay, see NOTICE).
 *
 *  - Atomic detour of duss_hal_display_push_frame: counts the GUI's frames
 *    (health check) and learns the GUI plane and display handle.
 *  - GUI lease: an app (e.g. the PC display) holds flock(LOCK_EX) on
 *    run/display/gui_hide, whose one line says "<pid> [alpha=N] [keys=C,C...]".
 *    While the lock is held the GUI plane gets global alpha N (default 0:
 *    hidden), so the app's own planes below show through. Above 0 the UI's
 *    background layer (the home picture without a drone) is suppressed, so the
 *    UI's controls show over the app's picture. The app may rewrite the line
 *    any time; gui_hidden is the acknowledgement ("alpha=N" once applied). The
 *    lock disappears with the app (also when it crashes) and the stock
 *    blending comes back. Only the plane's owner may change its blending, so
 *    this must run in dji_glasses.
 *  - UI busy: run/display/ui_busy exists while the UI shows something that
 *    takes the buttons (its menu, a panel, a quick bar, a dialog), found by
 *    class (exported __vmt_ symbols), no offsets. Published while a lease is held.
 *  - EVIOCGRAB is refused for dji_glasses, so apps can grab the buttons where
 *    the policy lets them (sessions are permissive).
 *  - Key filter: while an app hides the GUI (alpha 0), the UI's own reads of
 *    the input devices lose the button presses (keyfilter.h), so the hidden
 *    UI can't navigate behind the app. While the GUI shows (alpha above 0) the
 *    UI loses only the lease's keys, and only while the UI is not busy, so
 *    its menus keep working. Needed for apps that don't EVIOCGRAB the
 *    buttons (under enforcing none may).
 *  - Screenshot on request: write a scale (1, 2 or 4; empty = 1) to
 *    run/display/screencap.req, the GUI's scanout buffer appears as
 *    run/display/screencap.bgra (BGRA, 1920x1080 / scale, box-filtered).
 *  - ui_post: runs a module's function on the UI thread. EwProcessSignals,
 *    which the UI's main loop (EwGuiRun in libew_gls) calls once per round
 *    through the PLT, is interposed; queued functions run after it.
 *  - Popups (tg_ui's popup mode, e.g. the settings): an app holds
 *    flock(LOCK_EX) on run/display/popup.lock and draws into the shared file
 *    run/display/popup (tg_popup.h: header + premultiplied BGRA). The UI itself
 *    shows it: a group with an image view, added to the UI's root group (the
 *    root is what the main loop passes to CoreRoot__DoesNeedUpdate) and raised
 *    to the top. Each new frame's changed part is copied from the file into the
 *    image's bitmap on the UI thread, and only that part is redrawn.
 *    The GUI stays visible around it; the buttons are kept from
 *    the UI as with the GUI-hide lease. The view goes when the lock does.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <linux/major.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#include "tg_popup.h"
#include "tg.h"
#include "keyfilter.h"
#include "bgsupp.h"
#include "badge.h"

TG_MOD("core.display");

#define FRAME_SIZE ((long)TG_SCREEN_W * TG_SCREEN_H * 4)
#define MAX_FRAMEBUFFERS 4

static const tg_host *H;
static char g_hide[256], g_hidden[256], g_req[256], g_cap[256], g_busy_path[256];

typedef int (*push_frame_fn)(void *, int, void *);
static push_frame_fn g_real_push_frame;
static volatile unsigned long g_frames;
static void *volatile g_gui_handle;
static volatile int g_gui_plane = -1;
static void *volatile g_gui_last;   /* frame descriptor the GUI pushed last (screenshots) */
static volatile int g_hidden_now;    /* a lease is applied (GUI at the lease's alpha) */
static volatile int g_alpha_now;     /* the applied lease's GUI alpha (0: hidden) */
static volatile int g_popup_now;     /* an app's popup is shown (keys kept from the UI) */
static volatile int g_ui_busy;       /* the UI shows something that takes the buttons (UI thread) */
#define MAX_CLAIM 6
static unsigned g_claim[MAX_CLAIM];  /* the lease's keys, kept from a shown UI while it is not busy */
static volatile int g_nclaim;
static volatile int g_active;        /* tg_mod_init ran: this is the modded dji_glasses */

/* ---- atomic entry detour (proven on hardware, see git history) ------------
 * push_frame is a small leaf whose first instruction is position independent.
 * Only that one aligned 4-byte word is replaced by `B <veneer>`, once; a
 * concurrent render thread can never see a torn instruction.
 *   veneer:    LDR X16,[PC,#8]; BR X16; .quad hook
 *   call-orig: <orig insn0>; LDR X16,[PC,#8]; BR X16; .quad target+4      */

static void flush_icache(void *addr, long size) {
#if defined(__aarch64__)
    __builtin___clear_cache((char *)addr, (char *)addr + size);
#else
    (void)addr; (void)size;
#endif
}

#define STUB_RANGE 0x7000000L   /* B reaches ±128 MB; keep a margin */

/* One page at `hint` (the kernel takes the hint when that range is free), or
 * NULL when it landed out of branch range of `near`. */
static void *try_stub(unsigned long hint, unsigned long near) {
    void *p = mmap((void *)(hint & ~0xFFFUL), 0x1000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return NULL;
    long off = (long)((unsigned long)p - near);
    if (off > -STUB_RANGE && off < STUB_RANGE) return p;
    munmap(p, 0x1000);
    return NULL;
}

static void *map_stub_near(unsigned long near) {
    static const long deltas[] = { -0x200000L, 0x200000L, -0x2000000L, 0x2000000L, -0x6000000L, 0x6000000L };
    for (int i = 0; i < 6; i++) {
        void *p = try_stub(near + (unsigned long)deltas[i], near);
        if (p) return p;
    }
    /* the guesses were taken (address layout differs per start): use a free
     * gap between two mappings, the part of it nearest to `near` */
    FILE *f = fopen("/proc/self/maps", "re");
    if (!f) return NULL;
    unsigned long hints[16];
    int nh = 0;
    unsigned long prev = 0x10000;
    char line[512];
    while (nh < 16 && fgets(line, sizeof line, f)) {
        unsigned long start, end;
        if (sscanf(line, "%lx-%lx", &start, &end) != 2) continue;
        if (start >= prev + 0x3000) {        /* a free gap, one guard page each side */
            unsigned long lo = prev + 0x1000, hi = start - 0x2000;
            unsigned long hint = near < lo ? lo : near > hi ? hi : near;
            long off = (long)(hint - near);
            if (off > -STUB_RANGE && off < STUB_RANGE) hints[nh++] = hint;
        }
        if (end > prev) prev = end;
    }
    fclose(f);                             /* map only after reading: maps changes */
    for (int i = 0; i < nh; i++) {
        void *p = try_stub(hints[i], near);
        if (p) return p;
    }
    return NULL;
}

static push_frame_fn install_detour(void *target, void *hook) {
    unsigned int *t = target;
    unsigned int insn0 = t[0];
    void *stub = map_stub_near((unsigned long)target);
    if (!stub) { TG_LOG(H, TG_WARN, "detour: no stub page in range"); return NULL; }
    unsigned int *s = stub;
    int i = 0;
    push_frame_fn call_orig = (push_frame_fn)(void *)&s[i];
    s[i++] = insn0;
    s[i++] = 0x58000050;                       /* ldr x16,[pc,#8] */
    s[i++] = 0xD61F0200;                       /* br  x16         */
    *(unsigned long *)&s[i] = (unsigned long)target + 4; i += 2;
    unsigned int *veneer = &s[i];
    s[i++] = 0x58000050;
    s[i++] = 0xD61F0200;
    *(unsigned long *)&s[i] = (unsigned long)hook; i += 2;
    mprotect(stub, 0x1000, PROT_READ | PROT_EXEC);
    flush_icache(stub, i * 4);

    long off = (long)((unsigned long)veneer - (unsigned long)target);
    if (off <= -0x8000000L || off >= 0x8000000L) { TG_LOG(H, TG_WARN, "detour: veneer out of range"); munmap(stub, 0x1000); return NULL; }
    unsigned int b = 0x14000000u | ((unsigned int)(off >> 2) & 0x03FFFFFFu);
    unsigned long page = (unsigned long)target & ~0xFFFUL;
    if (mprotect((void *)page, 0x2000, PROT_READ | PROT_WRITE | PROT_EXEC) < 0) {
        TG_LOG(H, TG_WARN, "detour: mprotect failed: %s", strerror(errno));
        return NULL;
    }
    __atomic_store_n(t, b, __ATOMIC_RELEASE);
    flush_icache(target, 4);
    return call_orig;
}

/* Exported: LD_PRELOAD interposition catches calls that go through the PLT;
 * the detour catches the rest. */
__attribute__((visibility("default")))
int duss_hal_display_push_frame(void *handle, int plane, void *frame) {
    __atomic_fetch_add(&g_frames, 1, __ATOMIC_RELAXED);
    if (g_gui_plane < 0 && plane >= 0 && plane < 8) {
        g_gui_handle = handle;
        g_gui_plane = plane;
    }
    if (plane == g_gui_plane) __atomic_store_n(&g_gui_last, frame, __ATOMIC_RELAXED);
    if (!g_real_push_frame)   /* preloaded into a process where we were never initialised */
        g_real_push_frame = (push_frame_fn)dlsym(RTLD_NEXT, "duss_hal_display_push_frame");
    return g_real_push_frame ? g_real_push_frame(handle, plane, frame) : 0;
}

/* ---- EVIOCGRAB block ------------------------------------------------------ */

__attribute__((visibility("default")))
int ioctl(int fd, int request, ...) {
    va_list ap;
    va_start(ap, request);
    unsigned long arg = va_arg(ap, unsigned long);
    va_end(ap);
    /* only in the initialised dji_glasses: its children may inherit LD_PRELOAD */
    if ((unsigned int)request == (unsigned int)EVIOCGRAB && __atomic_load_n(&g_active, __ATOMIC_RELAXED)) return 0;
    return (int)syscall(__NR_ioctl, fd, request, arg);
}

/* ---- key filter (keyfilter.h) ---------------------------------------------
 * read() and __read_chk() of the whole process come through here (fortified
 * callers use the latter; libewplatform_unity.so imports both). Inactive (one
 * load) in processes where tg_mod_init never ran: dji_glasses' children may
 * inherit LD_PRELOAD. In dji_glasses only reads that return whole input_event
 * records from an evdev node are looked at. */
static kf_state g_kf;
static unsigned long g_kf_dropped;   /* button events kept from the UI, logged per app */
static const unsigned g_kf_codes[] = {
    TG_KEY_BACK_CODE, TG_KEY_OK_CODE, TG_KEY_UP_CODE, TG_KEY_DOWN_CODE, TG_KEY_LEFT_CODE, TG_KEY_RIGHT_CODE,
};

static int is_evdev(int fd) {
    struct stat st;
    return fstat(fd, &st) == 0 && S_ISCHR(st.st_mode) && major(st.st_rdev) == INPUT_MAJOR &&
           minor(st.st_rdev) >= 64;   /* event0.. ; mice/js have lower minors */
}

static ssize_t ui_read(int fd, void *buf, size_t count) {
    for (;;) {
        ssize_t r = (ssize_t)syscall(__NR_read, fd, buf, count);
        if (r <= 0 || !__atomic_load_n(&g_active, __ATOMIC_RELAXED) ||
            (size_t)r % sizeof(struct input_event) || !is_evdev(fd))
            return r;
        size_t in = (size_t)r / sizeof(struct input_event);
        const int ncodes = (int)(sizeof g_kf_codes / sizeof g_kf_codes[0]);
        /* all buttons behind a popup or a hidden GUI; a shown GUI loses only the lease's keys,
         * and none while it is busy (its menu needs them) */
        const unsigned *drop = g_kf_codes;
        int ndrop = 0;
        if (__atomic_load_n(&g_popup_now, __ATOMIC_RELAXED) ||
            (__atomic_load_n(&g_hidden_now, __ATOMIC_RELAXED) && !__atomic_load_n(&g_alpha_now, __ATOMIC_RELAXED)))
            ndrop = ncodes;
        else if (__atomic_load_n(&g_hidden_now, __ATOMIC_RELAXED) && !__atomic_load_n(&g_ui_busy, __ATOMIC_RELAXED)) {
            drop = g_claim;
            ndrop = __atomic_load_n(&g_nclaim, __ATOMIC_ACQUIRE);
        }
        size_t n = kf_filter(&g_kf, (struct input_event *)buf, in, drop, ndrop, g_kf_codes, ncodes);
        if (n < in) __atomic_fetch_add(&g_kf_dropped, in - n, __ATOMIC_RELAXED);
        if (n) return (ssize_t)(n * sizeof(struct input_event));
        /* only filtered keys: a non-blocking reader is told "nothing yet", a
         * blocking one waits for the next events */
        int fl = fcntl(fd, F_GETFL);
        if (fl < 0 || (fl & O_NONBLOCK)) { errno = EAGAIN; return -1; }
    }
}

__attribute__((visibility("default")))
ssize_t read(int fd, void *buf, size_t count) { return ui_read(fd, buf, count); }

__attribute__((visibility("default")))
ssize_t __read_chk(int fd, void *buf, size_t count, size_t buf_size) {
    if (count > buf_size) abort();           /* what bionic's own check does */
    return ui_read(fd, buf, count);
}

/* ---- GUI-hide lease ------------------------------------------------------- */

typedef struct __attribute__((packed)) {
    unsigned char enable, glb_alpha_en, pre_blend, pad0;
    unsigned int glb_alpha_val;
    unsigned char alg, order, pad1[2];
    unsigned int pos;
    int hoffset, voffset;
} gui_blend_t;
typedef int (*blending_set_fn)(void *disp, signed char plane, void *cfg);

/* 1 while an app holds LOCK_EX on `path`; a stale file is removed */
static int lock_held(const char *path, const char *what) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    int held = flock(fd, LOCK_SH | LOCK_NB) != 0;   /* the owner holds LOCK_EX */
    if (!held) {
        flock(fd, LOCK_UN);
        unlink(path);                                /* stale: owner is gone */
        TG_LOG(H, TG_INFO, "%s: owner gone, request removed", what);
    }
    close(fd);
    return held;
}

/* The lease: -1 when no app holds it, else its GUI alpha (0..255); its keys go to g_claim.
 * A line is "<pid> [alpha=N] [keys=C,C...]"; anything else in it is ignored. */
static int lease_read(void) {
    if (!lock_held(g_hide, "gui_hide")) return -1;
    char b[160] = "";
    int fd = open(g_hide, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) { ssize_t r = pread(fd, b, sizeof b - 1, 0); if (r > 0) b[r] = 0; close(fd); }
    int alpha = 0;
    const char *a = strstr(b, "alpha=");
    if (a) { alpha = atoi(a + 6); if (alpha < 0) alpha = 0; if (alpha > 255) alpha = 255; }
    unsigned claim[MAX_CLAIM];
    int n = 0;
    const char *k = strstr(b, "keys=");
    for (const char *p = k ? k + 5 : NULL; p && *p >= '0' && *p <= '9' && n < MAX_CLAIM;) {
        claim[n++] = (unsigned)strtoul(p, (char **)&p, 10);
        if (*p == ',') p++;
    }
    /* readers take the count first (acquire), so a shrink is published before the codes change */
    if (n != g_nclaim || memcmp(claim, g_claim, (size_t)n * sizeof claim[0])) {
        __atomic_store_n(&g_nclaim, 0, __ATOMIC_RELEASE);
        memcpy(g_claim, claim, sizeof claim);
        __atomic_store_n(&g_nclaim, n, __ATOMIC_RELEASE);
    }
    return alpha;
}

/* ---- popups: an app's frames shown by the UI itself ------------------------ */

static int api_ui_post(void (*fn)(void *), void *arg);

typedef struct { int x, y; } XPoint;
typedef struct { int x1, y1, x2, y2; } XRect;
#define EW_FMT_RGBA 0

static char g_pop[256], g_pop_lock[256];
static void *volatile g_root;                /* the UI's root group (CoreRoot) */
static struct {
    void *(*create_bmp)(int fmt, XPoint size, XPoint delay, int frames);
    void *(*lock_bmp)(void *bmp, int frame, XRect area, int rd, int wr);
    void (*unlock_bmp)(void *lock);
    void *(*new_obj)(void *vmt, int dummy);
    void *vmt_res_bmp, *vmt_image, *vmt_group;
    void (*set_bounds)(void *view, XRect r);
    void (*set_bitmap)(void *image, void *bitmap);
    void (*add)(void *group, void *view, int order);
    void (*remove)(void *group, void *view);
    void (*invalidate)(void *group, XRect r);
    void (*set_enabled)(void *view, int on);
} E;
static int g_ew_ok = -1;
/* The mapped frame file of one popup. The worker creates it; popup_remove (UI thread, posted
 * after every apply that uses it) unmaps and frees it. */
typedef struct { tg_popup_hdr *map; size_t len; int fd; ino_t ino; } popmap;
static popmap *g_pm;                         /* worker only */
static volatile int g_pop_pending;           /* an apply is queued */
static volatile uint32_t g_pop_have;         /* the frame the bitmap holds (0: none usable) */
/* UI thread only */
static void *g_pop_view, *g_pop_raw, *g_pop_group, *g_pop_parent;
static popmap *g_pop_pm;                     /* the popup the view shows */

typedef int (*needs_update_fn)(void *root);
__attribute__((visibility("default"))) int CoreRoot__DoesNeedUpdate(void *root) {
    static needs_update_fn real;
    if (!real) real = (needs_update_fn)dlsym(RTLD_NEXT, "CoreRoot__DoesNeedUpdate");
    __atomic_store_n(&g_root, root, __ATOMIC_RELAXED);
    return real ? real(root) : 0;
}

static int ew_load(void) {
    if (g_ew_ok >= 0) return g_ew_ok;
#define S(f, n) (*(void **)&E.f = dlsym(RTLD_DEFAULT, n))
    g_ew_ok = S(create_bmp, "EwCreateBitmap") && S(lock_bmp, "EwLockBitmap") && S(unlock_bmp, "EwUnlockBitmap") &&
              S(new_obj, "EwNewObjectIndirect") && S(vmt_res_bmp, "__vmt_ResourcesBitmap") &&
              S(vmt_image, "__vmt_ViewsImage") && S(set_bounds, "CoreRectView__OnSetBounds") &&
              S(set_bitmap, "ViewsImage_OnSetBitmap") && S(add, "CoreGroup__Add") &&
              S(remove, "CoreGroup__Remove") && S(invalidate, "CoreGroup__InvalidateArea") &&
              S(vmt_group, "__vmt_CoreGroup");
    E.set_enabled = (void (*)(void *, int))dlsym(RTLD_DEFAULT, "CoreGroup_OnSetEnabled");
#undef S
    if (!g_ew_ok) TG_LOG(H, TG_WARN, "popup: UI symbols missing; popups unavailable");
    return g_ew_ok;
}

static void popup_ack(int on) {
    char p[300];
    snprintf(p, sizeof p, "%s.shown", g_pop);
    if (!on) { unlink(p); return; }
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd >= 0) close(fd);
}

static void popup_remove(void *arg) {
    popmap *pm = arg;
    if (pm == g_pop_pm) {
        popup_ack(0);
        if (g_pop_group && g_pop_parent) E.remove(g_pop_parent, g_pop_group);
        /* the group, the view, its ResourcesBitmap and the bitmap are the UI's garbage now */
        g_pop_group = g_pop_view = g_pop_raw = NULL;
        g_pop_pm = NULL;
        __atomic_store_n(&g_pop_have, 0, __ATOMIC_RELAXED);
    }
    munmap(pm->map, pm->len);
    close(pm->fd);
    free(pm);
}

/* Copy `a` of the frame straight from the frame file into the bitmap (BGRA in memory on both
 * sides). The lock's pixel pointer is the area's first pixel. */
static int popup_copy(void *raw, const tg_popup_hdr *hd, tg_popup_rect a) {
    XRect area = { a.x0, a.y0, a.x1, a.y1 };
    unsigned char *lk = E.lock_bmp(raw, 0, area, 0, 1);
    if (!lk) return -1;
    unsigned char *px = *(unsigned char **)lk;
    int pitch_x = *(int *)(lk + 8), pitch_y = *(int *)(lk + 12);
    size_t row = (size_t)(a.x1 - a.x0) * 4;
    int ok = px && pitch_x == 4 && (size_t)pitch_y >= row;
    const uint32_t *src = tg_popup_pixels((tg_popup_hdr *)hd);
    for (int y = a.y0; ok && y < a.y1; y++)
        memcpy(px + (size_t)(y - a.y0) * pitch_y, src + (size_t)y * hd->w + a.x0, row);
    E.unlock_bmp(lk);
    return ok ? 0 : -1;
}

/* UI thread: show the popup's newest frame, copying only what changed since the one the
 * bitmap holds */
static void popup_apply(void *arg) {
    popmap *pm = arg;
    const tg_popup_hdr *hd = pm->map;
    void *root = __atomic_load_n(&g_root, __ATOMIC_RELAXED);
    uint32_t seq = tg_popup_begin(hd);
    if (!root || ew_load() <= 0 || !seq) goto out;
    if (g_pop_view && g_pop_pm != pm) goto out;   /* not reached: the old popup's remove runs first */
    tg_popup_rect a = { 0, 0, hd->w, hd->h };
    if (!g_pop_view) {
        XPoint sz = { hd->w, hd->h }, dl = { 0, 0 };
        void *raw = E.create_bmp(EW_FMT_RGBA, sz, dl, 1);
        unsigned char *res = raw ? E.new_obj(E.vmt_res_bmp, 0) : NULL;
        void *view = res ? E.new_obj(E.vmt_image, 0) : NULL;
        void *group = view ? E.new_obj(E.vmt_group, 0) : NULL;
        /* a failure is not retried for this frame (no log line every 20 ms); no ack, so the app
         * goes full screen */
        if (!group) { TG_LOG(H, TG_WARN, "popup: no bitmap, view or group"); goto failed; }
        if (popup_copy(raw, hd, a) < 0) { TG_LOG(H, TG_WARN, "popup: bitmap not writable"); goto failed; }
        /* a ResourcesBitmap around the raw bitmap, as core.menu does for its icons */
        unsigned char *rb = raw;
        *(void **)(res + 40) = raw;
        *(int *)(res + 48) = *(int *)(rb + 12);
        *(int *)(res + 52) = *(int *)(rb + 20);
        memcpy(res + 56, rb + 4, 8);
        res[65] = 1;
        XRect r = { hd->x, hd->y, hd->x + hd->w, hd->y + hd->h }, local = { 0, 0, hd->w, hd->h };
        E.set_bounds(group, r);
        E.set_bounds(view, local);
        E.set_bitmap(view, res);
        E.add(group, view, 0);
        E.add(root, group, 0);
        g_pop_parent = root;
        g_pop_group = group; g_pop_view = view; g_pop_raw = raw; g_pop_pm = pm;
        TG_LOG(H, TG_INFO, "popup shown (%dx%d at %d,%d)", hd->w, hd->h, hd->x, hd->y);
        popup_ack(1);
    } else {
        a = tg_popup_area(hd, seq, __atomic_load_n(&g_pop_have, __ATOMIC_RELAXED));
        if (popup_copy(g_pop_raw, hd, a) < 0) goto out;
    }
    /* torn (the app wrote meanwhile): the next frame is copied whole */
    __atomic_store_n(&g_pop_have, tg_popup_end(hd, seq) ? seq : 0, __ATOMIC_RELAXED);
    { void (*top)(void *, void *) = dlsym(RTLD_DEFAULT, "CoreGroup__RestackTop");
      if (top) top(g_pop_parent, g_pop_group); }
    XRect dirty = { a.x0, a.y0, a.x1, a.y1 };
    E.invalidate(g_pop_group, dirty);
    goto out;
failed:
    __atomic_store_n(&g_pop_have, seq, __ATOMIC_RELAXED);
out:
    __atomic_store_n(&g_pop_pending, 0, __ATOMIC_RELEASE);
}

/* worker: open the frame file of a new popup (NULL: none, or not a valid one yet) */
static popmap *popup_map(void) {
    int fd = open(g_pop, O_RDONLY | O_CLOEXEC);
    struct stat st;
    if (fd < 0) return NULL;
    if (fstat(fd, &st) < 0 || (size_t)st.st_size < sizeof(tg_popup_hdr)) { close(fd); return NULL; }
    tg_popup_hdr *m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) { close(fd); return NULL; }
    tg_popup_hdr h = *m;             /* magic and placement never change after the app opened it */
    if (h.magic != TG_POPUP_MAGIC || h.w <= 0 || h.h <= 0 || h.x < 0 || h.y < 0 ||
        h.x + h.w > TG_SCREEN_W || h.y + h.h > TG_SCREEN_H ||
        sizeof h + (size_t)h.w * h.h * 4 > (size_t)st.st_size) {
        munmap(m, (size_t)st.st_size);
        close(fd);
        return NULL;
    }
    popmap *pm = malloc(sizeof *pm);
    if (!pm) { munmap(m, (size_t)st.st_size); close(fd); return NULL; }
    *pm = (popmap){ m, (size_t)st.st_size, fd, st.st_ino };
    return pm;
}

/* worker: the popup lock, and new frames (posted to the UI thread one at a time) */
static void popup_poll(void) {
    int held = lock_held(g_pop_lock, "popup");
    struct stat st;
    /* a mapping of a file that is gone (closed, or replaced by the next app's) ends */
    if (g_pm && (!held || stat(g_pop, &st) < 0 || st.st_ino != g_pm->ino)) {
        if (api_ui_post(popup_remove, g_pm) < 0) return;   /* queue full: next round */
        g_pm = NULL;
    }
    if (held != g_popup_now) {
        __atomic_store_n(&g_popup_now, held, __ATOMIC_RELAXED);
        if (!held) {
            unsigned long kept = __atomic_exchange_n(&g_kf_dropped, 0, __ATOMIC_RELAXED);
            TG_LOG(H, TG_INFO, "popup closed (%lu button events kept from the UI)", kept);
        }
    }
    if (!held) return;
    if (!g_pm && !(g_pm = popup_map())) return;
    uint32_t seq = tg_popup_begin(g_pm->map);
    if (!seq || seq == __atomic_load_n(&g_pop_have, __ATOMIC_RELAXED) ||
        __atomic_load_n(&g_pop_pending, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&g_pop_pending, 1, __ATOMIC_RELAXED);
    if (api_ui_post(popup_apply, g_pm) < 0) __atomic_store_n(&g_pop_pending, 0, __ATOMIC_RELAXED);
}

typedef struct {
    int show;
    uint32_t px[TG_STATUS_BADGE_W * TG_STATUS_BADGE_H];
} badge_job;

/* the mods that declare pills (the settings file's home and pills lines), in Home order */
static struct {
    char path[300], glyph[TG_HOME_PILLS][16];
    int n, order;
} g_bsrc[TG_STATUS_BADGE_MAX];
static int g_nbsrc;
static badge_state g_badge;
static int g_badge_ver;
static badge_show g_badge_show;
static int g_badge_posted_mode = -1;
static int g_badge_posted_show, g_badge_posted_ver = -1;
static volatile int g_badge_retry;
static void *g_badge_group, *g_badge_parent;

static int file_read(const char *path, char *b, int n) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t r = pread(fd, b, (size_t)(n - 1), 0);
    close(fd);
    if (r < 0) return -1;
    b[r] = 0;
    return (int)r;
}

static void badge_load(void) {
    static char text[65536];
    char p[300];
    snprintf(p, sizeof p, "%s/%s", TG_PATH_CURRENT, TG_FILE_SETTINGS);
    if (file_read(p, text, sizeof text) < 0) return;
    /* every home line, not only those with pills: the pills line names one of them */
    enum { HOMES = 32 };
    char status[HOMES][96] = { { 0 } }, ids[HOMES][64] = { { 0 } };
    int order[HOMES] = { 0 }, nhome = 0;
    char *save = NULL;
    for (char *l = strtok_r(text, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        char kind[8], id[64], a[16], b[16], c[96], g[2 * 16 + 2];
        if (sscanf(l, "home\t%63[^\t]\t%15[^\t]\t%15[^\t]\t%95[^\t]", id, a, b, c) == 4 ||
            sscanf(l, "home\t%63[^\t]\t%15[^\t]\t\t%95[^\t]", id, a, c) == 3) {
            if (nhome >= HOMES) continue;
            snprintf(ids[nhome], sizeof ids[0], "%s", id);
            snprintf(status[nhome], sizeof status[0], "%s", c);
            order[nhome++] = atoi(a);
        } else if (sscanf(l, "%7[^\t]\t%63[^\t]\t%33s", kind, id, g) == 3 && !strcmp(kind, "pills")) {
            int h = -1;
            for (int i = 0; i < nhome; i++) if (!strcmp(ids[i], id)) h = i;
            if (h < 0 || g_nbsrc >= TG_STATUS_BADGE_MAX) continue;
            int at = g_nbsrc++;
            while (at > 0 && g_bsrc[at - 1].order > order[h]) { g_bsrc[at] = g_bsrc[at - 1]; at--; }
            memset(&g_bsrc[at], 0, sizeof g_bsrc[at]);
            g_bsrc[at].order = order[h];
            snprintf(g_bsrc[at].path, sizeof g_bsrc[at].path, "%s/%s/%s", TG_PATH_RUN, strncmp(id, "core.", 5) ? id : id + 5, status[h]);
            for (char *gs = NULL, *t = strtok_r(g, "|", &gs); t && g_bsrc[at].n < TG_HOME_PILLS; t = strtok_r(NULL, "|", &gs))
                snprintf(g_bsrc[at].glyph[g_bsrc[at].n++], 16, "%s", t);
        }
    }
    TG_LOG(H, TG_INFO, "status badge: pills from %d mod%s", g_nbsrc, g_nbsrc == 1 ? "" : "s");
}

static void badge_sample(void) {
    char b[TG_HOME_STATUS_MAX], v[16], p[64], stat[512];
    badge_state s;
    if (__atomic_exchange_n(&g_badge_retry, 0, __ATOMIC_RELAXED)) g_badge_posted_show = -1;
    memset(&s, 0, sizeof s);
    g_badge_show = badge_show_of(H->cfg_get(NULL, "status_icons", v, sizeof v) < 0 ? NULL : v);
    for (int i = 0; i < g_nbsrc; i++) {
        tg_status st;
        int live = file_read(g_bsrc[i].path, b, sizeof b) >= 0;
        if (live) {
            tg_status_parse(b, &st);
            snprintf(p, sizeof p, "/proc/%ld/stat", st.pid);
            live = tg_status_alive(&st, st.pid > 1 && file_read(p, stat, sizeof stat) >= 0 ? stat : NULL);
        }
        badge_add(&s, (const char (*)[16])g_bsrc[i].glyph, g_bsrc[i].n, live ? &st : NULL);
    }
    if (!badge_same(&g_badge, &s)) {
        g_badge = s;
        g_badge_ver++;
    }
}

static void *badge_card(void *root, const uint32_t *src) {
    XPoint sz = { TG_STATUS_BADGE_W, TG_STATUS_BADGE_H }, dl = { 0, 0 };
    XRect area = { 0, 0, TG_STATUS_BADGE_W, TG_STATUS_BADGE_H };
    void *raw = E.create_bmp(EW_FMT_RGBA, sz, dl, 1);
    unsigned char *res = raw ? E.new_obj(E.vmt_res_bmp, 0) : NULL;
    void *view = res ? E.new_obj(E.vmt_image, 0) : NULL;
    void *group = view ? E.new_obj(E.vmt_group, 0) : NULL;
    if (!group) return NULL;
    unsigned char *lk = E.lock_bmp(raw, 0, area, 0, 1);
    if (!lk) return NULL;
    unsigned char *px = *(unsigned char **)lk;
    int pitch_x = *(int *)(lk + 8), pitch_y = *(int *)(lk + 12);
    int ok = px && pitch_x == 4 && pitch_y >= TG_STATUS_BADGE_W * 4;
    for (int y = 0; ok && y < TG_STATUS_BADGE_H; y++)
        memcpy(px + (size_t)y * pitch_y, src + (size_t)y * TG_STATUS_BADGE_W, (size_t)TG_STATUS_BADGE_W * 4);
    E.unlock_bmp(lk);
    if (!ok) return NULL;
    unsigned char *rb = raw;
    *(void **)(res + 40) = raw;
    *(int *)(res + 48) = *(int *)(rb + 12);
    *(int *)(res + 52) = *(int *)(rb + 20);
    memcpy(res + 56, rb + 4, 8);
    res[65] = 1;
    XRect r = { TG_STATUS_BADGE_X, TG_STATUS_BADGE_Y, TG_STATUS_BADGE_X + TG_STATUS_BADGE_W,
                TG_STATUS_BADGE_Y + TG_STATUS_BADGE_H };
    E.set_bounds(group, r);
    E.set_bounds(view, area);
    E.set_bitmap(view, res);
    E.add(group, view, 0);
    E.set_enabled(group, 0);
    E.add(root, group, 0);
    E.invalidate(group, area);
    return group;
}

static void badge_apply(void *arg) {
    badge_job *j = arg;
    void *root = __atomic_load_n(&g_root, __ATOMIC_RELAXED);
    int was = g_badge_group != NULL;
    if (g_badge_group) E.remove(g_badge_parent, g_badge_group);
    g_badge_group = NULL;
    if (j->show && root && ew_load() > 0 && E.set_enabled) {
        g_badge_group = badge_card(root, j->px);
        static int warned;
        if (!g_badge_group && !warned++) TG_LOG(H, TG_WARN, "status badge: no bitmap, view or group");
    }
    if (g_badge_group) {
        g_badge_parent = root;
        void (*top)(void *, void *) = dlsym(RTLD_DEFAULT, "CoreGroup__RestackTop");
        if (g_pop_group && g_pop_parent == root && top) top(g_pop_parent, g_pop_group);
    } else if (j->show) {
        __atomic_store_n(&g_badge_retry, 1, __ATOMIC_RELAXED);
    }
    if (was != (g_badge_group != NULL)) TG_LOG(H, TG_INFO, "status badge %s", g_badge_group ? "shown" : "hidden");
    free(j);
}

static void badge_sync(void) {
    int show = badge_shown(g_badge_show, &g_badge, __atomic_load_n(&g_hidden_now, __ATOMIC_RELAXED),
                           __atomic_load_n(&g_ui_busy, __ATOMIC_RELAXED));
    if (show == g_badge_posted_show &&
        (!show || (g_badge_ver == g_badge_posted_ver && g_badge_show == g_badge_posted_mode))) return;
    badge_job *j = malloc(sizeof *j);
    if (!j) return;
    j->show = show;
    if (show) badge_render(j->px, TG_STATUS_BADGE_W, TG_STATUS_BADGE_H, g_badge_show, &g_badge);
    if (api_ui_post(badge_apply, j) < 0) { free(j); return; }
    g_badge_posted_show = show;
    g_badge_posted_mode = g_badge_show;
    g_badge_posted_ver = g_badge_ver;
}

/* ---- the UI's state: busy, and its background (UI thread) ------------------
 * The root's layers are found by class: each Embedded Wizard object starts with its class's
 * method table, and those are exported as __vmt_<Class>. Observed on the goggles (home screen,
 * no drone): the OSD layer is hidden while the menu (OK, Right) or the camera panel (Up) shows;
 * the quick bar (Down) appears as a Du* child of the drawer container; DJI's dialogs are on the
 * global dialog layer. Any of these means the UI is busy: it needs its buttons. */
static struct {
    int (*count_views)(void *);
    void *(*view_at)(void *, int);
    unsigned char (*get_visible)(void *);
    int (*get_opacity)(void *);
    void (*set_opacity)(void *, int);
    void *vmt_osd, *vmt_dialogs, *vmt_drawer, *vmt_bg, *vmt_gripper;
} U;
static int g_u_ok = -1;
static int readable(const void *p, unsigned long len);
static void *g_ul_root, *g_ul_osd, *g_ul_dialogs, *g_ul_drawer, *g_ul_bg;
static volatile int g_bg_want;       /* worker: suppress the background (lease with alpha > 0) */

static int ui_load(void) {
    if (g_u_ok >= 0) return g_u_ok;
#define S(f, n) (*(void **)&U.f = dlsym(RTLD_DEFAULT, n))
    g_u_ok = S(count_views, "CoreGroup_CountViews") && S(view_at, "CoreGroup_GetViewAtIndex") &&
             S(get_visible, "CoreGroup_OnGetVisible") &&
             S(vmt_osd, "__vmt_DuOSDOALayer") && S(vmt_dialogs, "__vmt_DuGlobalDialogsGlobalDialogLayer") &&
             S(vmt_drawer, "__vmt_DuDrawerContainer") && S(vmt_bg, "__vmt_DuBackgroundBackgroundLayer") &&
             S(vmt_gripper, "__vmt_DuThemedControlsDrawerGripper");
    /* optional: without them the background simply stays */
    if (g_u_ok && !(S(get_opacity, "CoreGroup_OnGetOpacity") && S(set_opacity, "CoreGroup_OnSetOpacity")))
        TG_LOG(H, TG_WARN, "UI layers: no opacity setter; no background suppression");
#undef S
    if (!g_u_ok) TG_LOG(H, TG_WARN, "UI layers: symbols missing; no UI-busy state, no background suppression");
    return g_u_ok;
}

static void *vmt_of(void *obj) { return obj ? *(void **)obj : NULL; }

static void ui_find_layers(void *root) {
    g_ul_root = root;
    g_ul_osd = g_ul_dialogs = g_ul_drawer = g_ul_bg = NULL;
    int n = U.count_views(root);
    for (int i = 0; i < n; i++) {
        void *v = U.view_at(root, i), *vmt = vmt_of(v);
        if (vmt == U.vmt_osd) g_ul_osd = v;
        else if (vmt == U.vmt_dialogs) g_ul_dialogs = v;
        else if (vmt == U.vmt_drawer) g_ul_drawer = v;
        else if (vmt == U.vmt_bg) g_ul_bg = v;
    }
    TG_LOG(H, TG_INFO, "UI layers: osd %s, dialogs %s, drawer %s, background %s", g_ul_osd ? "found" : "missing",
           g_ul_dialogs ? "found" : "missing", g_ul_drawer ? "found" : "missing", g_ul_bg ? "found" : "missing");
}

/* A drawer is open when its container holds a Du* view besides the grippers (the Mx* gesture
 * recognizers and Views* decorations are always there). Decisions are cached per class. */
static int drawer_open(void *drawer) {
    static struct { void *vmt; int content; } seen[16];
    static int nseen;
    int n = U.count_views(drawer);
    for (int i = 0; i < n; i++) {
        void *vmt = vmt_of(U.view_at(drawer, i));
        if (vmt == U.vmt_gripper) continue;
        int k = 0;
        while (k < nseen && seen[k].vmt != vmt) k++;
        if (k == nseen) {
            Dl_info di;
            int content = dladdr(vmt, &di) && di.dli_sname && strncmp(di.dli_sname, "__vmt_Du", 8) == 0;
            if (nseen < 16) { seen[nseen].vmt = vmt; seen[nseen].content = content; nseen++; }
            if (content) return 1;
            continue;
        }
        if (seen[k].content) return 1;
    }
    return 0;
}

/* The background is suppressed through its opacity, never its visibility. DJI's UI reads the
 * layer's visibility back as state: hiding it moved the UI's key focus to the background layer
 * (observed: "FocusChanged ... DuBackground::BackgroundLayer" at every suppress and restore), and
 * after one session the UI drew an empty GUI and ignored BACK and OK until it was restarted.
 * Opacity only changes how the layer is drawn (bgsupp.h keeps the UI's own value). */
static bg_supp g_bgs;
static int bg_get_opacity(void *ctx) { return U.get_opacity(ctx); }
static void bg_set_opacity(void *ctx, int v) { U.set_opacity(ctx, v); }

/* every round of the UI's loop: the busy state, and the background's suppression */
static void ui_tick(void) {
    static unsigned round;
    if (++round % 3) return;
    void *root = __atomic_load_n(&g_root, __ATOMIC_RELAXED);
    if (!root || ui_load() <= 0) return;
    if (root != g_ul_root) ui_find_layers(root);
    int busy = (g_ul_osd && !U.get_visible(g_ul_osd)) || (g_ul_dialogs && U.get_visible(g_ul_dialogs)) ||
               (g_ul_drawer && drawer_open(g_ul_drawer));
    __atomic_store_n(&g_ui_busy, busy, __ATOMIC_RELAXED);
    if (!g_ul_bg || !U.get_opacity || !U.set_opacity) return;
    int was = g_bgs.suppressed;
    bgsupp_tick(&g_bgs, __atomic_load_n(&g_bg_want, __ATOMIC_RELAXED), g_ul_bg, bg_get_opacity, bg_set_opacity);
    if (was != g_bgs.suppressed)
        TG_LOG(H, TG_INFO, "background %s (opacity %d)", g_bgs.suppressed ? "suppressed" : "restored", g_bgs.saved);
}

/* ---- screenshot ----------------------------------------------------------- */

/* 1 if [p, p+len) lies inside one readable mapping of this process. */
static int readable(const void *p, unsigned long len) {
    unsigned long a = (unsigned long)p;
    if (a < 4096) return 0;
    FILE *f = fopen("/proc/self/maps", "re");
    if (!f) return 0;
    char line[512];
    int ok = 0;
    while (!ok && fgets(line, sizeof line, f)) {
        unsigned long start, end;
        char perms[8];
        if (sscanf(line, "%lx-%lx %7s", &start, &end, perms) == 3 && perms[0] == 'r' && a >= start && a + len <= end) ok = 1;
    }
    fclose(f);
    return ok;
}

/* Index of the framebuffer whose address appears in the first `words`
 * pointer-sized fields at p, or -1. */
static int match_fb(const void *p, int words, void *fbs[], int n, int *at) {
    if (!p || !readable(p, (unsigned long)words * sizeof(void *))) return -1;
    const unsigned long *w = p;
    for (int k = 0; k < words; k++)
        for (int i = 0; i < n; i++) {
            unsigned long s = (unsigned long)fbs[i];
            if (w[k] >= s && w[k] < s + (unsigned long)FRAME_SIZE) { *at = k * (int)sizeof(void *); return i; }
        }
    return -1;
}

static int g_logged_pick;

/* The framebuffer the GUI pushed last: its descriptor (or the memory object at
 * +0x20, as in the decoder's descriptors) holds the mapped address. Falls back
 * to the first non-empty buffer, which may be one frame old. */
static int pick_buffer(void *fbs[], int n) {
    const void *desc = __atomic_load_n(&g_gui_last, __ATOMIC_RELAXED);
    int at = -1, idx = match_fb(desc, 0x330 / (int)sizeof(void *), fbs, n, &at);
    const char *how = "descriptor";
    if (idx < 0 && desc && readable((const char *)desc + 0x20, sizeof(void *))) {
        idx = match_fb(*(void *const *)((const char *)desc + 0x20), 32, fbs, n, &at);
        how = "memory object";
    }
    if (idx >= 0) {
        if (!g_logged_pick++) TG_LOG(H, TG_INFO, "screencap: last pushed buffer found via the %s (+0x%x)", how, at);
        return idx;
    }
    if (!g_logged_pick++) {
        const unsigned long *d = desc && readable(desc, 64) ? desc : NULL;
        TG_LOG(H, TG_WARN, "screencap: pushed buffer unknown (desc %p: %lx %lx %lx %lx %lx %lx %lx %lx; fbs %p %p)",
               desc, d ? d[0] : 0, d ? d[1] : 0, d ? d[2] : 0, d ? d[3] : 0, d ? d[4] : 0, d ? d[5] : 0,
               d ? d[6] : 0, d ? d[7] : 0, fbs[0], n > 1 ? fbs[1] : NULL);
    }
    for (int i = 0; i < n; i++) {          /* fallback: the first non-empty buffer */
        const unsigned long *p = fbs[i];
        int blank = 1;
        for (int k = 0; k < 64 && blank; k++) blank = !p[k];
        if (!blank) return i;
    }
    return 0;
}

static int find_framebuffers(void *fbs[MAX_FRAMEBUFFERS]) {
    FILE *f = fopen("/proc/self/maps", "re");
    if (!f) return 0;
    char line[512];
    int n = 0;
    while (n < MAX_FRAMEBUFFERS && fgets(line, sizeof line, f)) {
        if (!strstr(line, "dmabuf")) continue;
        unsigned long start, end;
        if (sscanf(line, "%lx-%lx", &start, &end) == 2 && (long)(end - start) == FRAME_SIZE) fbs[n++] = (void *)start;
    }
    fclose(f);
    return n;
}

/* Scale from the request file: 1, 2 or 4 (anything else: 1). */
static int read_scale(void) {
    char buf[16] = "";
    int fd = open(g_req, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) { ssize_t r = read(fd, buf, sizeof buf - 1); if (r > 0) buf[r] = 0; close(fd); }
    int s = atoi(buf);
    static const int ok[] = TG_LIMIT_SCREENCAP_SCALES;
    for (int i = 0; i < TG_LIMIT_SCREENCAP_SCALES_COUNT; i++) if (s == ok[i]) return s;
    return 1;
}

static int write_all(int fd, const void *p, long len) {
    long done = 0;
    while (done < len) {
        ssize_t w = write(fd, (const char *)p + done, (size_t)(len - done));
        if (w <= 0) return -1;
        done += w;
    }
    return 0;
}

/* Box-filter `scale` source rows into one output row. The scanout buffer may
 * be uncached: copy the rows with memcpy (burst reads) before averaging. */
static void downscale_row(const unsigned char *src, unsigned char *rows, unsigned char *out, int scale) {
    const int W = TG_SCREEN_W, ow = W / scale, n = scale * scale;
    memcpy(rows, src, (size_t)W * 4 * (size_t)scale);
    for (int x = 0; x < ow; x++)
        for (int c = 0; c < 4; c++) {
            unsigned sum = 0;
            for (int dy = 0; dy < scale; dy++)
                for (int dx = 0; dx < scale; dx++) sum += rows[((size_t)dy * W + (size_t)(x * scale + dx)) * 4 + (size_t)c];
            out[(size_t)x * 4 + (size_t)c] = (unsigned char)(sum / (unsigned)n);
        }
}

/* A capture that can't be honest gets a reason in screencap.bgra.err instead. */
static void screencap_refuse(const char *why) {
    char err[310];
    snprintf(err, sizeof err, "%s.err", g_cap);
    int fd = open(err, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd >= 0) { (void)!write(fd, why, strlen(why)); close(fd); }
    TG_LOG(H, TG_WARN, "screencap: %s", why);
}

static void screencap(int scale) {
    /* no GUI frame since this UI started: any buffer would be a stale picture (an
     * old screen while the display is dark) */
    if (!__atomic_load_n(&g_gui_last, __ATOMIC_RELAXED)) {
        screencap_refuse("the UI has not drawn a frame since it started (screens off, or another app holds the display)");
        return;
    }
    void *fbs[MAX_FRAMEBUFFERS];
    int n = find_framebuffers(fbs);
    if (!n) { screencap_refuse("no framebuffer"); return; }
    int idx = pick_buffer(fbs, n);
    char tmp[300];
    snprintf(tmp, sizeof tmp, "%s.tmp", g_cap);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) { TG_LOG(H, TG_WARN, "screencap: %s", strerror(errno)); return; }
    int rc = 0;
    if (scale == 1) {
        rc = write_all(fd, fbs[idx], FRAME_SIZE);
    } else {
        const int ow = TG_SCREEN_W / scale, oh = TG_SCREEN_H / scale;
        unsigned char *rows = malloc((size_t)TG_SCREEN_W * 4 * (size_t)scale);
        unsigned char *out = malloc((size_t)ow * 4);
        if (!rows || !out) rc = -1;
        for (int y = 0; !rc && y < oh; y++) {
            downscale_row((const unsigned char *)fbs[idx] + (size_t)y * scale * TG_SCREEN_W * 4, rows, out, scale);
            rc = write_all(fd, out, (long)ow * 4);
        }
        free(rows);
        free(out);
    }
    close(fd);
    /* no log line on success: the web remote asks about once a second */
    if (rc != 0 || rename(tmp, g_cap) != 0) {
        TG_LOG(H, TG_WARN, "screencap failed");
        unlink(tmp);
    }
}

/* ---- worker thread: lease + requests, every 20 ms ------------------------- */

static void *worker(void *arg) {
    (void)arg;
    struct timespec ts = { 0, 20 * 1000 * 1000 };
    blending_set_fn bset = NULL;
    int busy_published = 0;
    unsigned badge_ticks = 0;
    unlink(g_hidden);
    unlink(g_busy_path);
    for (;;) {
        nanosleep(&ts, NULL);
        popup_poll();
        if (++badge_ticks * 20 >= TG_STATUS_BADGE_POLL_MS) {
            badge_ticks = 0;
            badge_sample();
        }
        badge_sync();
        /* while an app hides the GUI it answers screenshots itself (tg_ui) */
        if (!(g_hidden_now && !g_alpha_now) && access(g_req, F_OK) == 0) { int sc = read_scale(); unlink(g_req); screencap(sc); }

        int alpha = lease_read();               /* -1: no lease */
        int held = alpha >= 0;
        /* ui_busy, for the lease's app: does a key it claims belong to the UI's menu now? */
        int busy = held && __atomic_load_n(&g_ui_busy, __ATOMIC_RELAXED);
        if (busy != busy_published) {
            if (busy) { int fd = open(g_busy_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644); if (fd >= 0) close(fd); }
            else unlink(g_busy_path);
            busy_published = busy;
        }
        if (held == g_hidden_now && (!held || alpha == g_alpha_now)) continue;
        int plane = g_gui_plane;
        void *h = g_gui_handle;
        if (plane < 0 || !h) continue;          /* GUI has not pushed a frame yet */
        if (!bset) bset = (blending_set_fn)dlsym(RTLD_DEFAULT, "duss_hal_display_plane_blending_set");
        if (!bset) { TG_LOG(H, TG_ERROR, "gui_hide: no blending_set"); ts.tv_sec = 1; continue; }
        /* stock GUI blending: per-pixel alpha, gfx0 order 2, gfx1 order 1; a lease adds a global
         * alpha on top */
        gui_blend_t b = { 1, (unsigned char)(held ? 1 : 0), 0, 0, held ? (unsigned)alpha : 255u, 0,
                          (unsigned char)(plane == 6 ? 1 : 2), { 0, 0 }, 0, 0, 0 };
        int r = bset(h, (signed char)plane, &b);
        if (r != 0) { TG_LOG(H, TG_WARN, "gui_hide: blending_set failed (%d)", r); continue; }
        __atomic_store_n(&g_alpha_now, held ? alpha : 0, __ATOMIC_RELAXED);
        __atomic_store_n(&g_hidden_now, held, __ATOMIC_RELAXED);
        __atomic_store_n(&g_bg_want, held && alpha > 0, __ATOMIC_RELAXED);
        if (held) {
            char ack[32], tmp[300];
            int n = snprintf(ack, sizeof ack, "alpha=%d\n", alpha);
            snprintf(tmp, sizeof tmp, "%s.tmp", g_hidden);
            int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
            if (fd >= 0) { (void)!write(fd, ack, (size_t)n); close(fd); rename(tmp, g_hidden); }
            if (alpha) TG_LOG(H, TG_INFO, "GUI plane at alpha %d (%d claimed keys)", alpha, g_nclaim);
            else TG_LOG(H, TG_INFO, "GUI plane hidden");
        } else {
            unlink(g_hidden);
            unsigned long kept = __atomic_exchange_n(&g_kf_dropped, 0, __ATOMIC_RELAXED);
            TG_LOG(H, TG_INFO, "GUI plane restored (%lu button events kept from the UI)", kept);
        }
    }
    return NULL;
}

/* ---- service -------------------------------------------------------------- */

static unsigned long api_frames(void) { return __atomic_load_n(&g_frames, __ATOMIC_RELAXED); }
static int api_gui_plane(void) { return g_gui_plane; }
static int api_gui_hidden(void) { return g_hidden_now && !g_alpha_now; }
/* ---- ui_post: functions to run on the UI thread --------------------------- */

#define UI_QUEUE 16
static struct { void (*fn)(void *); void *arg; } g_uiq[UI_QUEUE];
static int g_uiq_n;
static pthread_mutex_t g_uiq_mu = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_uiq_pending;

static int api_ui_post(void (*fn)(void *), void *arg) {
    if (!fn) return -1;
    pthread_mutex_lock(&g_uiq_mu);
    int ok = g_uiq_n < UI_QUEUE;
    if (ok) { g_uiq[g_uiq_n].fn = fn; g_uiq[g_uiq_n].arg = arg; g_uiq_n++; }
    pthread_mutex_unlock(&g_uiq_mu);
    if (ok) __atomic_store_n(&g_uiq_pending, 1, __ATOMIC_RELEASE);
    return ok ? 0 : -1;
}

/* the UI's main loop calls this every round; dji_glasses only (the symbol is
 * looked up in the next library, the EW runtime) */
typedef int (*process_signals_fn)(void);
__attribute__((visibility("default"))) int EwProcessSignals(void) {
    static process_signals_fn real;
    if (!real) real = (process_signals_fn)dlsym(RTLD_NEXT, "EwProcessSignals");
    int r = real ? real() : 0;
    if (__atomic_load_n(&g_uiq_pending, __ATOMIC_ACQUIRE)) {
        pthread_mutex_lock(&g_uiq_mu);
        int n = g_uiq_n;
        __typeof__(g_uiq) q;
        memcpy(q, g_uiq, sizeof q);
        g_uiq_n = 0;
        __atomic_store_n(&g_uiq_pending, 0, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&g_uiq_mu);
        for (int i = 0; i < n; i++) q[i].fn(q[i].arg);
        if (n) r = 1;   /* something may have changed: let the loop update */
    }
    ui_tick();
    return r;
}

static const tg_display_api g_api = { api_frames, api_gui_plane, api_gui_hidden, api_ui_post };

__attribute__((visibility("default")))
int tg_mod_init(const tg_host *host) {
    H = host;
    char run[256];
    if (H->path(TG_PATH_KIND_RUN, NULL, run, sizeof run) < 0) return -1;
    /* contract file names are relative to run/ and start with "display/" */
    snprintf(g_hide, sizeof g_hide, "%s/%s", run, strchr(TG_FILE_GUI_HIDE, '/') + 1);
    snprintf(g_hidden, sizeof g_hidden, "%s/%s", run, strchr(TG_FILE_GUI_HIDDEN, '/') + 1);
    snprintf(g_busy_path, sizeof g_busy_path, "%s/%s", run, strchr(TG_FILE_UI_BUSY, '/') + 1);
    snprintf(g_req, sizeof g_req, "%s/%s", run, strchr(TG_FILE_SCREENCAP_REQ, '/') + 1);
    snprintf(g_cap, sizeof g_cap, "%s/%s", run, strchr(TG_FILE_SCREENCAP, '/') + 1);
    snprintf(g_pop, sizeof g_pop, "%s/%s", run, strchr(TG_FILE_POPUP, '/') + 1);
    snprintf(g_pop_lock, sizeof g_pop_lock, "%s/%s", run, strchr(TG_FILE_POPUP_LOCK, '/') + 1);
    badge_load();

    push_frame_fn real = (push_frame_fn)dlsym(RTLD_NEXT, "duss_hal_display_push_frame");
    if (!real) {
        TG_LOG(H, TG_WARN, "push_frame not found; frame count and GUI hide unavailable");
    } else {
        push_frame_fn tramp = install_detour((void *)real, (void *)duss_hal_display_push_frame);
        g_real_push_frame = tramp ? tramp : real;
        TG_LOG(H, TG_INFO, "push_frame %s", tramp ? "detoured" : "interposed via preload only");
    }
    H->service_register(TG_SERVICE_DISPLAY, TG_DISPLAY_VERSION, &g_api);
    __atomic_store_n(&g_active, 1, __ATOMIC_RELEASE);   /* key filter: this is dji_glasses */

    pthread_t t;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    int r = pthread_create(&t, &a, worker, NULL);
    pthread_attr_destroy(&a);
    if (r != 0) { TG_LOG(H, TG_ERROR, "no worker thread"); return -1; }
    return 0;
}
