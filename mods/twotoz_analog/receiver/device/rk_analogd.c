/*
 * rk_analogd.c — Recked Analog receiver daemon for the Goggles 3 E3T (aarch64 Linux).
 *
 * Copyright (C) 2026 Recked contributors. AGPL-3.0-or-later.
 * The Sparrow2 usbfs transport and wire protocol follow OpenDJI's s2_sdr_daemon.c
 * (MIT, Copyright (c) 2026 LAP87); the FM-CVBS demodulator is OpenDJI's fm_cvbs_demod.c,
 * linked unmodified from ../third_party/opendji/sdr/.
 *
 * Freestanding: no libc, raw syscalls, static binary. Single thread.
 *
 *   Sparrow2 die (rk_s2_hook, usb0bulk10 = 2ca3:1020 iface 10, ep 0x0b / 0x8b)
 *        |  CMD_SET_CFG / TUNE / SCAN_CH / IQ_CAPTURE / RESTORE_DIGITAL
 *        v
 *   rk_analogd
 *     - live loop: capture 16 ms of 15.36 MSPS I/Q -> FM-CVBS demod -> 640x360 OSD canvas
 *     - <ipc>/analog.cmd  (on-goggle UI commands: set-mode, set-demod, search, live, etc.)
 *     - <ipc>/analog.status, <ipc>/scan-results.txt, <ipc>/sdr-canvas.bin ("OSDR")
 *
 * Receive-only. Every write to the die goes through the hook's guarded commands.
 */

typedef unsigned char      u8;
typedef signed char        s8;
typedef unsigned short     u16;
typedef short              s16;
typedef unsigned int       u32;
typedef int                s32;
typedef unsigned long long u64;
typedef long long          s64;
typedef unsigned long      size_t;
#define NULL ((void *)0)

#include "fm_cvbs_demod.h"
#include "rk_cvbs_stream.h"
#include "../s2/rk_demod_mode.h"
#include "../s2/rk_bench.h"
#include "../s2/rk_stream_math.h"
#include "../s2/rk_canvas.h"

#define RK_VERSION "1.0.0"

/* ------------------------------------------------------------------ syscalls */
#define SYS_ioctl         29
#define SYS_mkdirat       34
#define SYS_unlinkat      35
#define SYS_renameat      38
#define SYS_openat        56
#define SYS_close         57
#define SYS_pipe2         59
#define SYS_getdents64    61
#define SYS_lseek         62
#define SYS_read          63
#define SYS_write         64
#define SYS_ppoll         73
#define SYS_futex         98
#define SYS_nanosleep     101
#define SYS_clock_gettime 113
#define SYS_mmap          222
#define SYS_munmap        215

#define AT_FDCWD    (-100)
#define O_RDONLY    0
#define O_WRONLY    1
#define O_RDWR      2
#define O_CREAT     0100
#define O_TRUNC     01000
#define O_DIRECTORY 040000
#define O_NOFOLLOW  0100000
#define O_CLOEXEC   02000000
#define O_NONBLOCK  04000

#define USBDEVFS_BULK             0xc0185502UL
#define USBDEVFS_CLAIMINTERFACE   0x8004550fUL
#define USBDEVFS_RELEASEINTERFACE 0x80045510UL
#define USBDEVFS_SUBMITURB        0x8038550aUL
#define USBDEVFS_DISCARDURB       0x0000550bUL
#define USBDEVFS_REAPURBNDELAY    0x4008550dUL
#define USBDEVFS_URB_TYPE_BULK    3
#define EAGAIN_ 11

struct usbdevfs_bulktransfer { u32 ep; u32 len; u32 timeout; u32 pad; void *data; };
struct usbdevfs_urb {
    u8 type; u8 endpoint; u8 pad0[2]; s32 status; u32 flags; u32 pad1;
    void *buffer; s32 buffer_length; s32 actual_length; s32 start_frame;
    s32 number_of_packets; s32 error_count; u32 signr; void *usercontext;
};
struct timespec { s64 tv_sec; s64 tv_nsec; };
struct linux_dirent64 { u64 d_ino; s64 d_off; u16 d_reclen; u8 d_type; char d_name[]; };
struct pollfd { s32 fd; s16 events; s16 revents; };

static inline s64 sc6(u64 nr, u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5)
{
    register u64 x8 __asm__("x8") = nr;
    register u64 x0 __asm__("x0") = a0;
    register u64 x1 __asm__("x1") = a1;
    register u64 x2 __asm__("x2") = a2;
    register u64 x3 __asm__("x3") = a3;
    register u64 x4 __asm__("x4") = a4;
    register u64 x5 __asm__("x5") = a5;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
    return (s64)x0;
}

static s64 sys_open(const char *p, int f, int m) { return sc6(SYS_openat, (u64)AT_FDCWD, (u64)p, (u64)f, (u64)m, 0, 0); }
static s64 sys_close(int fd) { return sc6(SYS_close, (u64)fd, 0, 0, 0, 0, 0); }
static s64 sys_read(int fd, void *b, size_t n) { return sc6(SYS_read, (u64)fd, (u64)b, n, 0, 0, 0); }
static s64 sys_write(int fd, const void *b, size_t n) { return sc6(SYS_write, (u64)fd, (u64)b, n, 0, 0, 0); }
static s64 sys_ioctl(int fd, u64 req, void *a) { return sc6(SYS_ioctl, (u64)fd, req, (u64)a, 0, 0, 0); }
static s64 sys_getdents64(int fd, void *b, size_t n) { return sc6(SYS_getdents64, (u64)fd, (u64)b, n, 0, 0, 0); }
static s64 sys_rename(const char *o, const char *n) { return sc6(SYS_renameat, (u64)AT_FDCWD, (u64)o, (u64)AT_FDCWD, (u64)n, 0, 0); }
static s64 sys_unlink(const char *p) { return sc6(SYS_unlinkat, (u64)AT_FDCWD, (u64)p, 0, 0, 0, 0); }
static s64 sys_mkdir(const char *p, int m) { return sc6(SYS_mkdirat, (u64)AT_FDCWD, (u64)p, (u64)m, 0, 0, 0); }

static u64 now_us(void)
{
    struct timespec ts;
    sc6(SYS_clock_gettime, 1 /* MONOTONIC */, (u64)&ts, 0, 0, 0, 0);
    return (u64)ts.tv_sec * 1000000ull + (u64)ts.tv_nsec / 1000ull;
}

static u64 now_ms(void)
{
    struct timespec ts;
    sc6(SYS_clock_gettime, 1 /* MONOTONIC */, (u64)&ts, 0, 0, 0, 0);
    return (u64)ts.tv_sec * 1000ull + (u64)ts.tv_nsec / 1000000ull;
}

/* The compiler may emit these for struct copies even in freestanding mode.
 * Copy 32 bytes per iteration via unaligned-safe 64-bit loads/stores (ldp/stp on AArch64). */
typedef u64 rk_u64_ua __attribute__((aligned(1)));
__attribute__((used)) void *memset(void *d, int c, size_t n)
{
    u8 *p = (u8 *)d;
    u64 v = (u64)(u8)c * 0x0101010101010101ull;
    while (n >= 32u) {
        ((rk_u64_ua *)p)[0] = v; ((rk_u64_ua *)p)[1] = v;
        ((rk_u64_ua *)p)[2] = v; ((rk_u64_ua *)p)[3] = v;
        p += 32u; n -= 32u;
    }
    while (n >= 8u) { *(rk_u64_ua *)p = v; p += 8u; n -= 8u; }
    while (n--) *p++ = (u8)c;
    return d;
}
__attribute__((used)) void *memcpy(void *d, const void *s, size_t n)
{
    u8 *a = (u8 *)d;
    const u8 *b = (const u8 *)s;
    while (n >= 32u) {
        u64 w0 = ((const rk_u64_ua *)b)[0], w1 = ((const rk_u64_ua *)b)[1];
        u64 w2 = ((const rk_u64_ua *)b)[2], w3 = ((const rk_u64_ua *)b)[3];
        ((rk_u64_ua *)a)[0] = w0; ((rk_u64_ua *)a)[1] = w1;
        ((rk_u64_ua *)a)[2] = w2; ((rk_u64_ua *)a)[3] = w3;
        a += 32u; b += 32u; n -= 32u;
    }
    while (n >= 8u) { *(rk_u64_ua *)a = *(const rk_u64_ua *)b; a += 8u; b += 8u; n -= 8u; }
    while (n--) *a++ = *b++;
    return d;
}
__attribute__((used)) void *memmove(void *d, const void *s, size_t n)
{
    u8 *a = (u8 *)d; const u8 *b = (const u8 *)s;
    if (a < b) { while (n--) *a++ = *b++; }
    else { a += n; b += n; while (n--) *--a = *--b; }
    return d;
}

/* ------------------------------------------------------------------ strings */
static size_t slen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
static int streq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
static int starts_with(const char *s, const char *p) { while (*p) { if (*s++ != *p++) return 0; } return 1; }
static void scpy(char *d, const char *s) { while ((*d++ = *s++) != 0) {} }
static void scat(char *d, const char *s) { while (*d) d++; scpy(d, s); }
static int has_char(const char *s, char c) { while (*s) { if (*s++ == c) return 1; } return 0; }

static char *p_str(char *p, const char *s) { while (*s) *p++ = *s++; *p = 0; return p; }
static char *p_u64(char *p, u64 v)
{
    char t[24]; int n = 0;
    do { t[n++] = (char)('0' + v % 10u); v /= 10u; } while (v);
    while (n) *p++ = t[--n];
    *p = 0;
    return p;
}
static char *p_s64(char *p, s64 v) { if (v < 0) { *p++ = '-'; v = -v; } return p_u64(p, (u64)v); }
static char *p_fixed2_x100(char *p, u32 x100)
{
    p = p_u64(p, x100 / 100u);
    *p++ = '.';
    *p++ = (char)('0' + (x100 / 10u) % 10u);
    *p++ = (char)('0' + x100 % 10u);
    *p = 0;
    return p;
}
static char *p_hex4(char *p, u32 v)
{
    static const char hx[] = "0123456789abcdef";
    for (int i = 3; i >= 0; i--) *p++ = hx[(v >> (i * 4)) & 0xfu];
    *p = 0;
    return p;
}

static u32 parse_u32(const char *s, const char **end)
{
    u32 v = 0;
    while (*s == ' ') s++;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
        for (;; s++) {
            char c = *s;
            if (c >= '0' && c <= '9') v = v * 16u + (u32)(c - '0');
            else if (c >= 'a' && c <= 'f') v = v * 16u + (u32)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v = v * 16u + (u32)(c - 'A' + 10);
            else break;
        }
    } else {
        while (*s >= '0' && *s <= '9') v = v * 10u + (u32)(*s++ - '0');
    }
    if (end) *end = s;
    return v;
}

static u32 parse_hex_plain(const char *s)
{
    u32 v = 0;
    for (;; s++) {
        char c = *s;
        if (c >= '0' && c <= '9') v = v * 16u + (u32)(c - '0');
        else if (c >= 'a' && c <= 'f') v = v * 16u + (u32)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v = v * 16u + (u32)(c - 'A' + 10);
        else break;
    }
    return v;
}

static void out_str(const char *s) { sys_write(2, s, slen(s)); }

/* ------------------------------------------------------------------ files */
static int read_file(const char *path, void *buf, size_t max)
{
    s64 fd = sys_open(path, O_RDONLY | O_CLOEXEC, 0);
    if (fd < 0) return -1;
    size_t got = 0;
    while (got < max) {
        s64 n = sys_read((int)fd, (u8 *)buf + got, max - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    sys_close((int)fd);
    return (int)got;
}

static int write_file_atomic(const char *final_path, const void *buf, size_t len)
{
    char tmp[256];
    scpy(tmp, final_path); scat(tmp, ".tmp");
    s64 fd = sys_open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    size_t off = 0;
    while (off < len) {
        s64 n = sys_write((int)fd, (const u8 *)buf + off, len - off);
        if (n <= 0) { sys_close((int)fd); return -1; }
        off += (size_t)n;
    }
    sys_close((int)fd);
    return (int)sys_rename(tmp, final_path);
}

/* ------------------------------------------------------------------ math (no libm) */

/* log10 via IEEE-754 exponent + mantissa polynomial (|err| < 0.01 dB-scale) */
static float k_log10f(float x)
{
    if (x <= 1e-20f) return -20.0f;
    union { float f; u32 u; } v = { x };
    s32 e = (s32)((v.u >> 23) & 0xffu) - 127;
    v.u = (v.u & 0x007fffffu) | 0x3f800000u;     /* m in [1, 2) */
    float m = v.f;
    float t = (m - 1.0f) / (m + 1.0f), t2 = t * t;
    float ln_m = 2.0f * t * (1.0f + t2 * (1.0f / 3.0f + t2 * (1.0f / 5.0f + t2 * (1.0f / 7.0f))));
    return ((float)e * 0.69314718f + ln_m) * 0.43429448f;
}

/* ------------------------------------------------------------------ Sparrow2 link */
#define VID_DJI       0x2ca3u
#define PID_SPARROW2  0x1020u
#define IFACE_BULK10  10u
#define EP_OUT        0x0bu
#define EP_IN         0x8bu

#define ODJI_MAGIC          0x494a444fu
#define CMD_R32             2u   /* a0 address, a1 words */
#define CMD_W32_BATCH       8u   /* a0 pairs; payload: (address, value) pairs; status: pairs written */
#define CMD_IQ_CAPTURE      5u   /* one-shot dump: a0 format word, a1 bytes, a2 antenna mask */
#define CMD_TUNE_5G         9u
#define CMD_SET_BW          10u
#define CMD_SCAN_CH         11u
#define CMD_RESTORE_DIGITAL 14u
#define CMD_SET_CFG         15u
#define CMD_INFO            16u
#define CMD_IQ_STREAM_BLK   18u  /* Recked hook: 32 KB blocks with headers, a0 ant, a1 fmt, a2 bytes, a3 decim */
#define CMD_SET_AGC         19u  /* Recked hook: a0 DTCM address of the AGC gain state, a1 shift, a2 mask */
#define CMD_GATEB           20u  /* Recked hook: gate B. a0 = 1 arm / 0 disarm (re-park analog tune) */
#define CMD_SEARCH_HOLD     22u  /* Recked hook: G3 search-hold (a0 = 1 hold, 0 release) */
#define CMD_DC_CAL          23u  /* Recked hook: G3 DC cal (a0 = 1 slow-track, 0 stock) */
#define CMD_USB_TX_POOL     26u  /* Recked hook (RK_USB_TX_POOL): a0 = usb0bulk10 TX buffer bytes, 0 = stock */

struct __attribute__((packed)) odji_req { u32 magic, cmd, a0, a1, a2, a3; };
struct __attribute__((packed)) odji_rsp { u32 magic, cmd, status, len; };

#define RK_CFG_BYTES 60u  /* struct rk_cfg in rk_s2_hook.c: 15 x u32 */

static int g_usb = -1;
static int g_cfg_sent;

static struct { u32 addr, shift, mask; int have, sent; } g_agc_src;
/* Larger S2 TX buffers: 32 KiB by default (<ipc>/usb_tx_pool in KiB overrides: 8, 16, 32;
 * 0 = stock 2 KiB). Sent once while the stream is parked; the hook reports what it applied, and
 * a hook built without RK_USB_TX_POOL answers ST_UNKNOWN (stock buffers, logged once). */
static struct { u32 want, bytes, status; int have, sent; } g_usb_pool = { 32768u, 0u, 0u, 1, 0 };
static s32 g_agc_cdb[128];               /* gain of state code (state + 1), centi-dB */
static u8  g_agc_cdb_ok[128];
static void load_agc_files(void);
static u32 g_lvl;                        /* demod thread -> main: level | code << 8 | seq << 16 */
static u8  g_cfg_blob[RK_CFG_BYTES];
static int g_cfg_have;

static int read_sys_str(const char *path, char *buf, size_t max)
{
    int n = read_file(path, buf, max - 1);
    if (n <= 0) return -1;
    buf[n] = 0;
    return 0;
}

static void fmt3(char *d, u32 v) { d[0] = (char)('0' + (v / 100u) % 10u); d[1] = (char)('0' + (v / 10u) % 10u); d[2] = (char)('0' + v % 10u); d[3] = 0; }

static int usb_open(void)
{
    s64 dfd = sys_open("/sys/bus/usb/devices", O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
    if (dfd < 0) return -1;
    static u8 dbuf[8192];
    char devpath[64]; devpath[0] = 0;
    for (;;) {
        s64 n = sys_getdents64((int)dfd, dbuf, sizeof(dbuf));
        if (n <= 0) break;
        for (s64 pos = 0; pos < n;) {
            struct linux_dirent64 *de = (struct linux_dirent64 *)(dbuf + pos);
            pos += de->d_reclen;
            const char *name = de->d_name;
            if (name[0] == '.' || has_char(name, ':')) continue;
            char p[160], t[32];
            scpy(p, "/sys/bus/usb/devices/"); scat(p, name); scat(p, "/idVendor");
            if (read_sys_str(p, t, sizeof(t)) || parse_hex_plain(t) != VID_DJI) continue;
            scpy(p, "/sys/bus/usb/devices/"); scat(p, name); scat(p, "/idProduct");
            if (read_sys_str(p, t, sizeof(t)) || parse_hex_plain(t) != PID_SPARROW2) continue;
            scpy(p, "/sys/bus/usb/devices/"); scat(p, name); scat(p, "/busnum");
            if (read_sys_str(p, t, sizeof(t))) continue;
            u32 bus = parse_u32(t, NULL);
            scpy(p, "/sys/bus/usb/devices/"); scat(p, name); scat(p, "/devnum");
            if (read_sys_str(p, t, sizeof(t))) continue;
            u32 dev = parse_u32(t, NULL);
            char b3[4], d3[4]; fmt3(b3, bus); fmt3(d3, dev);
            scpy(devpath, "/dev/bus/usb/"); scat(devpath, b3); scat(devpath, "/"); scat(devpath, d3);
            break;
        }
        if (devpath[0]) break;
    }
    sys_close((int)dfd);
    if (!devpath[0]) return -1;
    s64 fd = sys_open(devpath, O_RDWR | O_CLOEXEC, 0);
    if (fd < 0) return -1;
    u32 iface = IFACE_BULK10;
    if (sys_ioctl((int)fd, USBDEVFS_CLAIMINTERFACE, &iface) < 0) { sys_close((int)fd); return -1; }
    /* A daemon that died with a capture on the wire leaves the hook blocked mid-send: read out
     * whatever it still has queued (up to ~3 s) so the next request starts clean. */
    static u8 flush_buf[65536];
    u64 end = now_ms() + 3000u;
    while (now_ms() < end) {
        struct usbdevfs_bulktransfer bt = { EP_IN, sizeof(flush_buf), 100, 0, flush_buf };
        if (sys_ioctl((int)fd, USBDEVFS_BULK, &bt) < 0) break;   /* timeout: nothing queued */
    }
    return (int)fd;
}

static void usb_close(void)
{
    if (g_usb < 0) return;
    u32 iface = IFACE_BULK10;
    sys_ioctl(g_usb, USBDEVFS_RELEASEINTERFACE, &iface);
    sys_close(g_usb);
    g_usb = -1;
    g_cfg_sent = 0;
}

static s64 bulk(u32 ep, void *buf, u32 len, u32 tmo)
{
    struct usbdevfs_bulktransfer bt = { ep, len, tmo, 0, buf };
    return sys_ioctl(g_usb, USBDEVFS_BULK, &bt);
}

static int bulk_read_exact(u8 *dst, u32 total, u32 tmo)
{
    u32 got = 0;
    while (got < total) {
        u32 rem = total - got;
        s64 n = bulk(EP_IN, dst + got, rem > 65536u ? 65536u : rem, tmo);
        if (n < 0) return -1;
        got += (u32)n;
    }
    return 0;
}

static volatile int g_quit;   /* SIGTERM/SIGINT (on_term) */
static int stream_pause(void);
/* Send a request (optionally with an inline payload) and read the response + payload. */
static int s2_cmd(u32 cmd, u32 a0, u32 a1, u32 a2, u32 a3, const void *extra, u32 extra_len,
                  struct odji_rsp *rsp, void *payload, u32 max_len, u32 tmo)
{
    if (stream_pause() != 0) return -1;  /* the reader still owns USB */
    if (g_usb < 0) return -1;
    static u8 req_buf[sizeof(struct odji_req) + 256];
    struct odji_req req = { ODJI_MAGIC, cmd, a0, a1, a2, a3 };
    memcpy(req_buf, &req, sizeof(req));
    if (extra_len > 256u) return -1;
    if (extra_len) memcpy(req_buf + sizeof(req), extra, extra_len);
    u32 out_len = (u32)sizeof(req) + extra_len;
    if (bulk(EP_OUT, req_buf, out_len, 2000) != (s64)out_len) return -1;
    if (bulk_read_exact((u8 *)rsp, sizeof(*rsp), tmo)) return -1;
    if (rsp->magic != ODJI_MAGIC || rsp->cmd != cmd) return -1;
    if (rsp->len) {
        if (!payload || rsp->len > max_len) return -1;
        if (bulk_read_exact((u8 *)payload, rsp->len, tmo)) return -1;
    }
    return 0;
}

static int s2_ensure(void)
{
    if (g_usb < 0) {
        g_usb = usb_open();
        if (g_usb < 0) return -1;
    }
    if (!g_cfg_sent && g_cfg_have) {
        struct odji_rsp rsp; u32 ok = 0;
        if (s2_cmd(CMD_SET_CFG, 0, 0, 0, 0, g_cfg_blob, RK_CFG_BYTES, &rsp, &ok, 4, 3000) == 0 &&
            rsp.status == 0) {
            g_cfg_sent = 1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ RF state */
#define MODE_DIGITAL  0u
#define MODE_ANALOG   1u
#define MODE_SCANNING 2u

#define RK_VOLATILE_IPC "/dev/recked-analog"
static char g_ipc_dir[160] = RK_VOLATILE_IPC;
static int  g_band4_expanded;              /* from <ipc>/band4 written by bringup */

static struct {
    u32 mode;
    u32 freq_mhz;
    u32 nf;
    u32 ant;            /* Fixed chain or the fallback for automatic selection:
                         * 0/1 = RXDFE2/3, 5/6 = RXDFE0/1. */
    u32 color;
    s32 dbm;
    u32 agc, level;     /* hook block: AGC state code (state + 1, 0 = none), level 8 log2 <|x|^2> */
    u32 hsync;          /* 0..100 sync confidence */
    u32 frames;
    u32 locked;
    u32 std;            /* 0 none, 1 NTSC, 2 PAL (what the demod is decoding) */
    u32 std_mode;       /* 0 auto (the demodulator decides), 1 force NTSC, 2 force PAL */
    u32 lock_ms;
    u32 live;           /* render the on-goggle canvas continuously */
    u64 t_start;
    u32 last_err;
    /* render timing, summed since the last status write (us) */
    u64 t_render;
    u32 n_frames;
} S;

#define MAX_SCAN 96
static struct { u16 mhz; s16 dbm; u32 rms; } g_scan[MAX_SCAN];
static u32 g_scan_n;
static u64 g_scan_shown_until;   /* canvas shows the scanner panel until this time */
static s32 g_tune_error;

/* 5.8 GHz band table (same as OpenDJI analog-menu / standard VTX tables) */
static const char BAND_NAMES[] = "ABEFRLH";
static const u16 BAND_FREQ[7][8] = {
    {5865,5845,5825,5805,5785,5765,5745,5725}, /* A */
    {5733,5752,5771,5790,5809,5828,5847,5866}, /* B */
    {5705,5685,5665,5645,5885,5905,5925,5945}, /* E */
    {5740,5760,5780,5800,5820,5840,5860,5880}, /* F */
    {5658,5695,5732,5769,5806,5843,5880,5917}, /* R */
    {5362,5399,5436,5473,5510,5547,5584,5621}, /* L */
    {5653,5703,5753,5803,5853,5903,5953,6003}, /* H */
};

static void freq_label(u32 mhz, char *out)
{
    for (u32 b = 0; b < 7u; b++)
        for (u32 c = 0; c < 8u; c++)
            if (BAND_FREQ[b][c] == mhz) { out[0] = BAND_NAMES[b]; out[1] = (char)('1' + c); out[2] = 0; return; }
    out[0] = '-'; out[1] = '-'; out[2] = 0;
}

/* NF raster: f = 5470.5 + (nf - 0x8ec) MHz (expanded band 4), stock band 4 is 0x9eb..0xa80 */
static u32 mhz_to_nf(u32 mhz)
{
    u32 nf = 0;
    if (mhz >= 5470u && mhz <= 5969u) nf = 0x08ecu + (mhz - 5470u);
    else if (mhz >= 5130u && mhz <= 5249u) nf = 0x0810u + (mhz - 5130u);
    if (!nf) return 0;
    if (!g_band4_expanded && nf >= 0x08ecu && (nf < 0x09ebu || nf > 0x0a80u)) return 0; /* would assert L1C */
    return nf;
}

static s32 rms_to_dbm(float rms)
{
    /* Same rough calibration as OpenDJI (rms 3 -> ~-102 dBm, rms 1000 -> ~-52 dBm). Estimate only. */
    s32 d = (s32)(-122.0f + 20.0f * k_log10f(rms * 10.0f + 1.0f));
    if (d < -115) d = -115;
    if (d > -20) d = -20;
    return d;
}

/* ------------------------------------------------------------------ capture + DSP */
#define SAMPLE_RATE 15360000u

static fm_cvbs_demod_t g_demod;
static int g_demod_init;
static int g_beam_enabled;
/* Phase A (docs/PIPELINE-SIMPLIFICATION-PLAN.md): one display path. The decoder writes native
 * height NV12 rows straight into a slot of the shared canvas; the <ipc>/direct_field and
 * <ipc>/native_height switches are gone. Without a viewer the canvas is private memory and
 * only a low-rate ARGB copy goes to <ipc>/sdr-canvas.bin. */
static int g_canvas_viewer;   /* the shared canvas came from analog_view (--canvas-fd) */
static u32 g_gateb_cfg;        /* <ipc>/gateb: 1 = arm gate B after a tune (stop the RX steal) */

#define CAP_CHUNK  4096u
#define CAP_URBS   64u
#define SB_BYTES   32768u
#define SB_HDR     32u
#define SB_MAGIC   0x31424b52u   /* RKB1 */
static struct usbdevfs_urb g_urb[CAP_URBS];
static u8  g_bounce[CAP_URBS][CAP_CHUNK];
static u64 g_usb_copy_bytes;
static u32 g_cap_inflight;   /* URBs on the wire (shared by cap_submit / cap_reap_one) */
static struct usbdevfs_urb g_cap_out;
static struct odji_req g_cap_request;
static int g_cap_out_busy;
static u32 g_usb_windows, g_usb_prefetches; /* written only by the reader thread */

static void cap_log(const char *what, s64 v)
{
    static u32 n;
    if (n >= 40u) return;   /* don't flood the log */
    n++;
    char b[96], *p = b;
    p = p_str(p, "cap: "); p = p_str(p, what); p = p_str(p, " "); p = p_s64(p, v); p = p_str(p, "\n");
    *p = 0;
    out_str(b);
}

static int cap_submit(u32 i)
{
    struct usbdevfs_urb *u = &g_urb[i];
    memset(u, 0, sizeof(*u));
    u->type = USBDEVFS_URB_TYPE_BULK;
    u->endpoint = (u8)EP_IN;
    u->buffer = g_bounce[i];
    u->buffer_length = (s32)CAP_CHUNK;
    s64 r = sys_ioctl(g_usb, USBDEVFS_SUBMITURB, u);
    if (r < 0) { cap_log("submit errno", r); return -1; }
    g_cap_inflight++;
    return 0;
}

/* Wait for one URB. 1 = got one (*out), 0 = timeout, -1 = error. */
static int cap_reap_one(u64 end, struct usbdevfs_urb **out)
{
    for (;;) {
        struct usbdevfs_urb *u = 0;
        s64 r = sys_ioctl(g_usb, USBDEVFS_REAPURBNDELAY, &u);
        if (r == 0 && u) {
            if (u == &g_cap_out) g_cap_out_busy = 0;
            else g_cap_inflight--;
            *out = u;
            return 1;
        }
        if (r != -EAGAIN_) { cap_log("reap errno", r); return -1; }
        u64 now = now_ms();
        if (now >= end) return 0;
        struct pollfd pf = { g_usb, 4 /* POLLOUT: URB done */, 0 };
        struct timespec to = { 0, (s64)(end - now > 20u ? 20u : end - now) * 1000000 };
        sc6(SYS_ppoll, (u64)&pf, 1, (u64)&to, 0, 8, 0);
    }
}

/* Cancel what is still queued and collect it back (no data is expected in it). */
static void cap_cancel_all(void)
{
    for (u32 i = 0; i < CAP_URBS; i++) sys_ioctl(g_usb, USBDEVFS_DISCARDURB, &g_urb[i]);
    if (g_cap_out_busy) sys_ioctl(g_usb, USBDEVFS_DISCARDURB, &g_cap_out);
    u64 end = now_ms() + 500u;
    struct usbdevfs_urb *u;
    while ((g_cap_inflight || g_cap_out_busy) && cap_reap_one(end, &u) == 1) { }
    if (g_cap_inflight || g_cap_out_busy) usb_close();
    g_cap_inflight = 0;
    g_cap_out_busy = 0;
}

#define SB_N          48u                    /* ~100 ms of signal */
#define SB_DEFAULT_BLOCKS 64u                 /* ~137 ms, with one request queued ahead */
static u32 g_usb_window_blocks = SB_DEFAULT_BLOCKS;
static u64 g_usb_last_block_us;
static struct {
    u64 intervals, sum_us, max_us;
} g_usb_spacing[2]; /* same response, next response */
#define RENDER_MIN_US 4000u                  /* never drop 50 / 60 Hz fields on wakeup jitter */
#define SB_SKIP       24u                    /* demod this far behind (~51 ms FM-S8): skip to newest */
#define SB_KEEP       8u                     /* ... keeping ~1 field (~17 ms) for clean sync */
#define SB_SHED       16u                    /* shed whole fields only past ~34 ms (~2 fields) backlog */

static u8  g_sring[SB_N][SB_BYTES] __attribute__((aligned(8)));
static u32 g_sreq[SB_N];
static u64 g_sring_rx_us[SB_N];
static u8  g_sscratch[SB_BYTES] __attribute__((aligned(8)));
static u32 g_sw, g_sr;
static int g_stream_want;
static int g_reader_busy;
static int g_stream_ok = 1;
/* Quadversity Fusion (Phase D): coherent fusion of four chains on the die from native IQ8X4
 * records. Asked for with `set-demod quadversity`; runs only when the hook reports
 * RK_FM_CAP_IQ8X4 (a G3 hook built with RK_QUAD_IQ8X4). The hook aligns the four antennas'
 * path modes and checks the ring's rate and byte layout before it streams. Any doubt ends in
 * Classic, reported as demod=classic-fallback with quad_fallback=<reason>. */
enum { QUAD_FB_NONE, QUAD_FB_LAYOUT, QUAD_FB_STREAM, QUAD_FB_UNSUPPORTED };
static const char *const k_quad_fallback[] = { "none", "layout", "stream", "unsupported" };
static int g_quad_want;           /* main thread */
static int g_quad_fallback;       /* QUAD_FB_*, written by the reader and the main thread */
static int g_quad_active;         /* the running stream request is Quadversity */
static u32 g_quad_overruns;       /* hook overrun flags seen while Quadversity streams */
static u32 g_stream_reject;       /* status of the last request the hook refused */
static u32 g_s2_bench_modes, g_stream_modes;
static int g_persistent_fm, g_persistent_failed;
static u32 g_stream_ant, g_stream_ant_flags;
/* dc_slow on by default: the radio's fast DC estimate takes an FM signal's short-term mean for
 * an offset and removes 14 % of it on average, up to 55 % (upstream tinkerglass, fw 1600;
 * reported by another implementation). Slow tracking only. `set-dc-cal 0` restores stock.
 * search_hold stays opt-in: holding the O4 search also freezes the gain its window opened with,
 * and this daemon has no gain control of its own (Gate B step 3). */
static int g_search_hold_cfg, g_dc_slow_cfg = 1;
static int g_ant_auto = 1;
static int g_menu_demod_rejected;
/* Each count is advanced by one worker and sampled by the main task. */
static u32 st_blocks, st_drops, st_fields, st_resync, st_req_err, st_skipped;
static u32 st_gap_overrun, st_gap_away, st_gap_other;
static u32 g_rx_blocks, g_rx_empty, g_prep_blocks;
static unsigned g_bench;
static u64 g_bench_usb_samples, g_bench_demod_cpu_us;
static struct rk_bench_meter {
    u32 sampled, valid, clipped, selected, power_sum;
} g_meter[RK_BENCH_AGC_CODES][4];
/* RX-away fence: the stock modem periodically pulls the shared receiver off our channel to hunt
 * for a digital link; those blocks are noise. The hook reports a per-block level (FM-S8), so we
 * detect the drop and turn the away window into a known gap: the demod free-wheels the V-sync
 * timebase and holds the last field instead of chewing noise and re-locking when it returns.
 * Catches every cause (search, IQ cal, GFSK keying, hop), unlike a controller-announced retune. */
static u32 st_rx_away;                 /* blocks fenced as receiver-away */
static u32 st_shed;                    /* whole fields skipped (decode could not keep real time) */
static u32 g_fence_drop = 0u;          /* #18: off by default. A level drop is not proof that the
                                        * receiver left the channel (fading looks the same), and the
                                        * fence turned received samples into a fake gap. <ipc>/rx_fence
                                        * = N (0.376 dB codes, 40 = the old default) for A/B only. */
static u32 g_sig_ref_q9;               /* slow carrier level estimate with nine fractional bits */
static u32 g_sig_seen;                 /* good blocks seen (arm the fence only once established) */
static u64 st_demod_us;
static int g_stream_synced;
/* <ipc>/low_latency_jobs = 1: the reader wakes the demod thread with a futex instead of the demod
 * thread polling every 250 us (the name is from the job queue that C4 removed) */
static int g_low_latency_jobs;

static inline u32 ld_acq(const u32 *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static inline void st_rel(u32 *p, u32 v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }
static inline int ldi(const int *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static inline void sti(int *p, int v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }

/* Each counter has a single writer. Status readers take deltas without resetting it. */
static void count_work(u32 *counter, u32 n)
{
    u32 value = __atomic_load_n(counter, __ATOMIC_RELAXED);
    __atomic_store_n(counter, value + n, __ATOMIC_RELAXED);
}

static u32 work_delta(const u32 *counter, u32 *last)
{
    u32 now = __atomic_load_n(counter, __ATOMIC_RELAXED);
    u32 delta = now - *last;
    *last = now;
    return delta;
}

static void bench_update_cpu(u64 *counter)
{
    struct timespec ts;
    if (sc6(SYS_clock_gettime, 3 /* THREAD_CPUTIME_ID */, (u64)&ts, 0, 0, 0, 0) == 0) {
        u64 us = (u64)ts.tv_sec * 1000000u + (u64)ts.tv_nsec / 1000u;
        __atomic_store_n(counter, us, __ATOMIC_RELAXED);
    }
}

static void bench_count_meter(u32 seq, u32 info)
{
    if (!(seq & RK_BENCH_METER_TAG)) return;
    unsigned chain = (seq >> 25) & 3u;
    struct rk_bench_meter *m = &g_meter[info >> 25][chain];
    count_work(&m->sampled, 1u);
    if ((seq >> 29) & 1u) {
        count_work(&m->valid, 1u);
        count_work(&m->power_sum, (seq >> 17) & 255u);
    }
    if ((seq >> 30) & 1u) count_work(&m->clipped, 1u);
    if (((seq >> 27) & 3u) == chain) count_work(&m->selected, 1u);
}

/* Phase B: the decoder writes each scanline as native-height NV12 straight into a reserved
 * slot of the shared canvas (rk_canvas_shared.frames): nv12_line_target hands it the slot's luma
 * and chroma rows, the decoder fills them (rk_cvbs_set_nv12_target), no packed framebuffer and no
 * copy between them. A completed field is handed to the main thread (g_canvas_ready), which
 * publishes it unchanged: no OSD drawing into published rows (the viewer draws the OSD from
 * rk_osd_state).
 *
 * Missing rows (a lost block, no slot for a line): finish_direct_field copies them from the
 * previous finished field, which the decoder keeps held (RK_CANVAS_HOLD) until the next one is
 * finished; after a restart or a standard change (no previous field of that height) they are
 * black. A chroma row with one of its two luma rows missing carries that row's own chroma. */
static struct rk_canvas_shared *g_shared_canvas;
static u32 g_disp_seq;
static u32 g_disp_slot_seq[RK_CANVAS_SLOTS], g_disp_slot_height[RK_CANVAS_SLOTS];
static u64 g_disp_rx_us[RK_CANVAS_SLOTS];

static int g_field_work = -1;
static int g_field_height;
static int g_field_prev = -1;          /* the previous finished field (held), or -1 */
static u32 g_canvas_reserved[RK_CANVAS_SLOTS], g_canvas_ready, g_canvas_no_slot;
static u8 g_field_written[288];
static u64 g_canvas_frame_copy_bytes;
static u32 g_rows_from_prev, g_rows_black;

static int begin_direct_field(void)
{
    if (g_field_work < 0) {
        unsigned shared = rk_canvas_reserve(g_shared_canvas, g_canvas_reserved);
        if (!shared) return -1;
        g_field_work = (int)shared - 1;
        memset(g_field_written, 0, sizeof(g_field_written));
    }
    return g_field_work;
}

static struct rk_nv12_pixels *direct_field_pixels(unsigned slot)
{
    return &g_shared_canvas->frames[slot].pixels;
}

static void discard_work_field(void)
{
    if (g_field_work >= 0)
        rk_canvas_release_slot(g_canvas_reserved, (unsigned)g_field_work + 1u);
    g_field_work = -1;
}

static void drop_prev_field(void)
{
    if (g_field_prev >= 0) rk_canvas_drop_hold(g_canvas_reserved, (unsigned)g_field_prev + 1u);
    g_field_prev = -1;
}

/* A standard change (240 <-> 288 rows) starts a new field with no previous one. */
static void reset_scaled_field(int out_h)
{
    discard_work_field();
    drop_prev_field();
    g_field_height = out_h;
}

/* The NV12 target: runs where the line is decoded (the decode thread with
 * rk_cvbs_decode_async 2). It reads only the line's own view l, never g_demod. */
static int nv12_line_target(const struct rk_cvbs_line *l, u8 **y, u8 **uv)
{
    unsigned row = l->row;
    if ((int)l->out_h != g_field_height) reset_scaled_field((int)l->out_h);
    if (row >= l->out_h || row >= sizeof(g_field_written)) return 0;
    int slot = begin_direct_field();
    if (slot < 0) return 0;
    struct rk_nv12_pixels *pixels = direct_field_pixels((unsigned)slot);
    *y = pixels->y + row * RK_CANVAS_WIDTH;
    *uv = pixels->uv + (row / 2u) * RK_CANVAS_WIDTH;
    g_field_written[row] = 1u;
    return 1;
}

static int g_canvas_event = -1;
static u32 g_beam_field;
static unsigned g_beam_row;
static u32 g_beam_source_frame;
static int g_beam_growing;
static struct rk_beam_skew g_beam_skew;
static struct rk_beam_rate g_beam_rate;

static void beam_break_field(void)
{
    if (g_beam_growing) {
        st_rel(&g_shared_canvas->beam.invalid_field, g_beam_field);
        g_beam_growing = 0;
    }
}

static void beam_update_camera_rate(const struct rk_cvbs_line *l, unsigned row, unsigned height)
{
    if (row != 24u || !l->hsync_locked || l->missed_hsync || !g_shared_canvas) return;
    if (!l->edge_valid) return;
    uint64_t edge_samp = l->edge_samp;
    int is_pal = (height == 288u);
    double nom_line = (double)l->sample_rate_hz / (is_pal ? 15625.0 : 15734.2657);
    double origin = (double)edge_samp - (double)(l->cur_line + 1) * nom_line;
    u32 field_ns = 0, warm_x100 = 0;
    if (rk_beam_rate_add_field(&g_beam_rate, origin, is_pal, l->sample_rate_hz,
                               &field_ns, &warm_x100)) {
        __atomic_store_n(&g_shared_canvas->beam.field_ns, field_ns, __ATOMIC_RELAXED);
        __atomic_store_n(&g_shared_canvas->beam.warm_ppm_x100, warm_x100, __ATOMIC_RELAXED);
    }
}

/* The chroma row is complete after its second luma row. Publish native-height
 * stripes from the decode slot while that slot belongs exclusively to us. */
static void beam_offer_row(const struct rk_cvbs_line *l, const struct rk_nv12_pixels *pixels,
                           unsigned row, unsigned height, u32 field)
{
    if (g_beam_enabled && (height == 240u || height == 288u))
        beam_update_camera_rate(l, row, height);
    if (!g_beam_enabled || !ld_acq(&g_shared_canvas->beam.enabled)) {
        g_beam_growing = 0;
        return;
    }
    if (!row) {
        beam_break_field();
        if (++g_beam_field == 0u) g_beam_field++;
        g_beam_row = 0u;
        g_beam_source_frame = field;
        g_beam_growing = 1;
    }
    if (!g_beam_growing) return;
    if (row != g_beam_row || field != g_beam_source_frame || (height != 240u && height != 288u)) {
        beam_break_field();
        return;
    }
    g_beam_row++;
    if (g_beam_row % RK_BEAM_ROWS) return;
    struct rk_beam_stripe *stripe = rk_beam_reserve(&g_shared_canvas->beam);
    if (!stripe) {
        beam_break_field();
        return;
    }
    unsigned first = g_beam_row - RK_BEAM_ROWS;
    stripe->field = g_beam_field;
    stripe->row = (u16)first;
    stripe->height = (u16)height;
    stripe->ready_us = now_us();
    memcpy(stripe->y, pixels->y + first * RK_CANVAS_WIDTH, sizeof(stripe->y));
    memcpy(stripe->uv, pixels->uv + first / 2u * RK_CANVAS_WIDTH, sizeof(stripe->uv));
    rk_beam_submit(&g_shared_canvas->beam);
    if (g_beam_row == height) g_beam_growing = 0;
    u64 wake = 1u;
    (void)sys_write(g_canvas_event, &wake, sizeof(wake));
}

/* The line sink, after the decoder wrote the row (same thread as nv12_line_target). */
static void scale_decoded_line(const struct rk_cvbs_line *l)
{
    unsigned row = l->row;
    if (g_field_work < 0 || row >= l->out_h || row >= sizeof(g_field_written) || !g_field_written[row])
        return;
    beam_offer_row(l, direct_field_pixels((unsigned)g_field_work), row, l->out_h, l->frames_completed);
}

/* Fill the rows this field missed (see above), hold the field as the next one's source. */
static int finish_direct_field(const fm_cvbs_demod_t *d)
{
    int slot = begin_direct_field();
    if (slot < 0) return -1;
    struct rk_nv12_pixels *pixels = direct_field_pixels((unsigned)slot);
    const struct rk_nv12_pixels *prev = g_field_prev >= 0 ? direct_field_pixels((unsigned)g_field_prev) : 0;
    unsigned height = (unsigned)d->out_h;
    if (height > sizeof(g_field_written)) height = sizeof(g_field_written);
    for (unsigned row = 0; row < height; row++) {
        if (g_field_written[row]) continue;
        u8 *y = pixels->y + row * RK_CANVAS_WIDTH;
        if (prev) memcpy(y, prev->y + row * RK_CANVAS_WIDTH, RK_CANVAS_WIDTH);
        else memset(y, 16, RK_CANVAS_WIDTH);
        if (prev) g_rows_from_prev++;
        else g_rows_black++;
        /* the chroma row once, when neither of its luma rows was decoded */
        if ((row & 1u) && !g_field_written[row - 1u]) {
            u8 *uv = pixels->uv + (row / 2u) * RK_CANVAS_WIDTH;
            if (prev) memcpy(uv, prev->uv + (row / 2u) * RK_CANVAS_WIDTH, RK_CANVAS_WIDTH);
            else memset(uv, 128, RK_CANVAS_WIDTH);
        }
    }
    drop_prev_field();
    rk_canvas_hold_slot(g_canvas_reserved, (unsigned)slot + 1u);
    g_field_prev = slot;
    g_field_work = -1;
    return slot;
}

static void bench_count_copy(u64 *counter, u64 bytes)
{
    u64 total = __atomic_load_n(counter, __ATOMIC_RELAXED);
    __atomic_store_n(counter, total + bytes, __ATOMIC_RELAXED);
}

/* ---- threads without libc: clone(2) on a static stack; the child calls fn() and exits */
#define CLONE_THREAD_FLAGS 0x50f00ul   /* VM | FS | FILES | SIGHAND | THREAD | SYSVSEM */
static s64 thread_spawn(void (*fn)(void), void *stack_top)
{
    register u64 x0 __asm__("x0") = CLONE_THREAD_FLAGS;
    register u64 x1 __asm__("x1") = (u64)stack_top;
    register u64 x2 __asm__("x2") = 0, x3 __asm__("x3") = 0, x4 __asm__("x4") = 0;
    register u64 x8 __asm__("x8") = 220;   /* clone */
    register u64 x9 __asm__("x9") = (u64)fn;
    __asm__ volatile("svc #0\n\t"
                     "cbnz x0, 1f\n\t"
                     "blr x9\n\t"
                     "mov x0, #0\n\t"
                     "mov x8, #93\n\t"       /* exit (this thread only) */
                     "svc #0\n"
                     "1:"
                     : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x8), "r"(x9)
                     : "x30", "memory", "cc");
    return (s64)x0;
}
static u8 g_reader_stack[256 * 1024] __attribute__((aligned(16)));
static u8 g_demod_stack[512 * 1024] __attribute__((aligned(16)));
static u8 g_decode_stack[256 * 1024] __attribute__((aligned(16)));
/* #6/#11: scanline decode + scaling on their own thread (rk_cvbs_decode_async). <ipc>/decode_thread
 * = 0 keeps them in the demod thread (the old path, for A/B). */
static int g_decode_thread = 1;

static void nap_us(u32 us)
{
    struct timespec ts = { 0, (s64)us * 1000 };
    sc6(SYS_nanosleep, (u64)&ts, 0, 0, 0, 0, 0);
}

/* The word is also the publication counter. FUTEX_WAIT compares it in the
 * kernel, so a publication between checking the queue and sleeping cannot be lost. */
static void notify_worker(u32 *published)
{
    if (g_low_latency_jobs) sc6(SYS_futex, (u64)published, 129 /* WAKE_PRIVATE */, 1, 0, 0, 0);
}

static void wait_worker(u32 *published, u32 seen)
{
    if (!g_low_latency_jobs) { nap_us(250); return; }
    struct timespec timeout = {0, 50000000}; /* periodically check shutdown */
    s64 result = sc6(SYS_futex, (u64)published, 128 /* WAIT_PRIVATE */, seen, (u64)&timeout, 0, 0);
    if (result == -38 || result == -1) nap_us(250); /* ENOSYS or EPERM */
}

/* main thread: stop the reader (it finishes the request on the wire: a cut-off transfer wedges
 * the hook) and wait until it has let go of the USB */
static int stream_pause(void)
{
    sti(&g_stream_want, 0);
    u64 end = now_ms() + 3500u;
    while (ldi(&g_reader_busy) && now_ms() < end) nap_us(1000);
    return ldi(&g_reader_busy) ? -1 : 0;
}

/* ---- receive gain (G3 01.00.1600) ----
 * The O4 search listens with three gains in turn, taken from its gain tables when it opens a
 * receive window; a held search keeps its window and with it the gain it had. So all three
 * entries become the gain we want, and the held search is sent to its state 1, which opens a new
 * window with that gain on the same channel (gapless). Addresses, stock values and the gapless
 * state write as upstream tinkerglass mods/analog/view/radio.c (AGPL-3.0-or-later, Zuim and
 * contributors; NOTICE); the same tables as doc 13's sweep table (2026-12-07). RAM only:
 * go_digital and stop put the stock gains back.
 *
 * The loop runs on the hook's per-block level (FM-S8 info bits 16-23: 8 log2 of the mean |x|^2,
 * 0.376 dB a code, so ~20 log10 of the carrier's amplitude). After upstream's gain.h: it keeps
 * the levels of the last second as dB at a gain of 0, turns down at once by GAIN_FAST_DB when a
 * look clips, and otherwise changes only when the strongest levels kept sit far from GAIN_ROOM
 * under the clip: a change tears a field, and a quad moving close by swings 40 dB. */
#define GAIN_NONE      0x7fff
#define GAIN_MIN       (-40)
#define GAIN_MAX       20
#define GAIN_TABLES    5u
#define GAIN_STATE     0x71248f40u    /* the held search's state: 2; 1 opens a new window */
#define GAIN_LOOK      (SAMPLE_RATE / 40u)   /* 25 ms between decisions */
#define GAIN_SETTLE    (SAMPLE_RATE / 8u)    /* the change on its way: not counted */
#define GAIN_FAST_SETTLE (SAMPLE_RATE / 64u)
#define GAIN_HOLD      (SAMPLE_RATE / 4u)    /* no turning up this long after a clip */
#define GAIN_FAST      (SAMPLE_RATE / 1000u) /* clipped samples in a look: turn down now */
#define GAIN_FAST_DB   9
#define GAIN_CLIP_CODE 169u           /* ~63.5 dB: the level of a clipped carrier (171 seen) */
#define GAIN_HIGH_DB   64             /* clipping starts above */
#define GAIN_ROOM_DB   8              /* aim: the strongest levels this far under it */
#define GAIN_FINE_DB   36             /* a level above this gains nothing from more gain */
#define GAIN_BINS      160
#define GAIN_BIN0      (-60)          /* bins: dB at a gain of 0 */
static const u32 k_gain_addr[GAIN_TABLES] = { 0x71277468u, 0x712775a4u, 0x712776e0u, 0x7127781cu, 0x71277958u };
static const u32 k_gain_a = 0x0aec1900u;            /* .. .. g0 g1 (stock -20, 10) */
static const u32 k_gain_b[GAIN_TABLES] = { 0x06121e2du, 0x06121e2du, 0x06121e2du, 0x06121e28u, 0x06121e2du };
static int g_gain_ok;                 /* the tables are this firmware's */
static int g_gain_mode = 1;           /* 1 auto, 0 stock, 2 fixed (g_gain_fixed) */
static int g_gain_fixed;
static int g_gain_want = GAIN_NONE;   /* demod / main thread -> reader */
static int g_gain_now = GAIN_NONE;    /* what the tables hold */
static u32 g_gain_changes, g_gain_fast;
static struct {
    u32 ms[GAIN_BINS];                /* samples / 16 at each level, decayed 1/40 a look */
    u32 seen, clipped, settle, hold, lost, out;
} G;
static u32 g_gain_level_cdb;          /* last block level, 0.1 dB */

struct gain_msg { struct odji_req q; u32 kv[2u * GAIN_TABLES + 1u][2]; };
static struct gain_msg g_gain_msg;

/* The writes for gain db (GAIN_NONE: stock); open: also open a new window (search held). */
static u32 gain_msg_fill(struct gain_msg *m, int db, int open)
{
    u32 n = 0, g = (u32)(u8)(s8)db;
    for (u32 i = 0; i < GAIN_TABLES; i++) {
        int stock = db == GAIN_NONE;
        m->kv[n][0] = k_gain_addr[i];
        m->kv[n++][1] = stock ? k_gain_a : (k_gain_a & 0xffffu) | g << 16 | g << 24;
        m->kv[n][0] = k_gain_addr[i] + 4u;
        m->kv[n++][1] = stock ? k_gain_b[i] : (k_gain_b[i] & ~0xffu) | g;
    }
    if (open) { m->kv[n][0] = GAIN_STATE; m->kv[n++][1] = 1u; }
    m->q = (struct odji_req){ ODJI_MAGIC, CMD_W32_BATCH, n, 0, 0, 0 };
    return n;
}

static int gain_clamp(int db) { return db < GAIN_MIN ? GAIN_MIN : db > GAIN_MAX ? GAIN_MAX : db; }

/* One block's level (code) for ns samples received at gain `now`: the gain to want next. */
static int gain_frame(u32 code, u32 ns, int now)
{
    if (now == GAIN_NONE || !ns) return now;
    if (G.hold) G.hold = G.hold > ns ? G.hold - ns : 0u;
    if (G.settle) { G.settle = G.settle > ns ? G.settle - ns : 0u; return now; }
    int db = (int)((code * 376u + 500u) / 1000u);            /* the carrier's level, dB */
    int b = db - now - GAIN_BIN0 + (code >= GAIN_CLIP_CODE ? 12 : 0);  /* clipped: over by an unknown amount */
    b = b < 0 ? 0 : b >= GAIN_BINS ? GAIN_BINS - 1 : b;
    G.ms[b] += ns >> 4;
    if (code >= GAIN_CLIP_CODE || code < 8u) G.out += ns;
    if (code >= GAIN_CLIP_CODE && (G.clipped += ns) >= GAIN_FAST && now > GAIN_MIN) {
        for (u32 i = 0; i < GAIN_BINS; i++) G.ms[i] >>= 1;
        G.seen = G.out = G.clipped = 0;
        G.settle = GAIN_FAST_SETTLE;
        G.hold = GAIN_HOLD;
        g_gain_fast++;
        return gain_clamp(now - GAIN_FAST_DB);
    }
    if ((G.seen += ns) < GAIN_LOOK) return now;
    G.clipped = 0;
    /* nothing usable for 0.2 s: a quad switched on, or gone; what was before says nothing */
    G.lost = G.out * 10u > G.seen * 9u ? G.lost + 1u : 0u;
    if (G.lost == 8u) for (u32 i = 0; i < GAIN_BINS; i++) G.ms[i] = 0;
    G.seen = G.out = 0;
    int to = now, top = GAIN_BINS - 1;
    u32 acc = 0, total = 0;
    for (u32 i = 0; i < GAIN_BINS; i++) total += G.ms[i];
    for (; top > 0; top--) if ((acc += G.ms[top]) >= 4800u) break;   /* ~5 ms of samples */
    if (total) {
        int top_db = top + GAIN_BIN0;                         /* at a gain of 0 */
        int aim = gain_clamp(GAIN_HIGH_DB - GAIN_ROOM_DB - top_db);
        if (aim <= now - 4) to = aim;                          /* too close to the clip */
        else if (aim >= now + 6 && !G.hold && top_db + now < GAIN_FINE_DB) to = aim;  /* weak */
    }
    for (u32 i = 0; i < GAIN_BINS; i++) G.ms[i] -= G.ms[i] / 40u;   /* 1 s memory */
    if (to != now) G.settle = GAIN_SETTLE;
    return to;
}

static void gain_reset_loop(void) { __builtin_memset(&G, 0, sizeof(G)); }

/* Main thread, idle (no stream): are these the tables we know? */
static int gain_check(void)
{
    struct odji_rsp rsp;
    for (u32 i = 0; i < GAIN_TABLES; i++) {
        u32 w[2] = { 0, 0 };
        if (s2_cmd(CMD_R32, k_gain_addr[i], 2, 0, 0, NULL, 0, &rsp, w, sizeof(w), 1000) != 0 || rsp.status)
            return 0;
        if ((w[0] & 0xffffu) != (k_gain_a & 0xffffu) || (w[1] & ~0xffu) != (k_gain_b[i] & ~0xffu)) return 0;
    }
    return 1;
}

/* Main thread, idle: write gain db now (GAIN_NONE: stock). */
static int gain_write_idle(int db)
{
    if (!g_gain_ok) return -1;
    struct gain_msg m;
    u32 n = gain_msg_fill(&m, db, 0);
    struct odji_rsp rsp;
    if (s2_cmd(CMD_W32_BATCH, n, 0, 0, 0, m.kv, n * 8u, &rsp, NULL, 0, 1000) != 0 || rsp.status != n) return -1;
    sti(&g_gain_now, db);
    return 0;
}

/* The gain to start a stream with. */
static int gain_initial(void)
{
    if (!g_gain_ok || g_gain_mode == 0) return GAIN_NONE;
    return g_gain_mode == 2 ? gain_clamp(g_gain_fixed) : 0;
}

static int cap_send_stream_request(void)
{
    struct odji_req req = { ODJI_MAGIC, CMD_IQ_STREAM_BLK, g_stream_ant, RK_FMT_FM_S8, g_usb_window_blocks * SB_BYTES,
                            1u | g_stream_ant_flags | g_stream_modes };
    g_cap_request = req;
    g_cap_out = (struct usbdevfs_urb){ .type = USBDEVFS_URB_TYPE_BULK, .endpoint = EP_OUT,
                                      .buffer = &g_cap_request, .buffer_length = sizeof(req) };
    s64 r = sys_ioctl(g_usb, USBDEVFS_SUBMITURB, &g_cap_out);
    if (r < 0) { cap_log("submit stream request", r); return -1; }
    g_cap_out_busy = 1;
    return 0;
}

/* A completion can end mid-header or contain bytes from the next response. Retain its
 * cursor until all bytes have been consumed, then immediately return its buffer to USB. */
struct cap_reader { struct usbdevfs_urb *in; u32 offset; };

static int cap_read_exact(struct cap_reader *reader, void *buffer, u32 left, u64 deadline)
{
    u8 *dst = buffer;
    while (left) {
        if (!reader->in) {
            struct usbdevfs_urb *u;
            if (cap_reap_one(deadline, &u) != 1) return -1;
            if (u == &g_cap_out) {
                if (u->status || u->actual_length != u->buffer_length) return -1;
                continue;
            }
            if (u->status || u->actual_length < 0 || u->actual_length > u->buffer_length) {
                cap_log("stream: IN completion", u->status);
                return -1;
            }
            reader->in = u;
            reader->offset = 0;
        }
        struct usbdevfs_urb *u = reader->in;
        u32 available = (u32)u->actual_length - reader->offset;
        u32 take = available < left ? available : left;
        memcpy(dst, (const u8 *)u->buffer + reader->offset, take);
        dst += take;
        left -= take;
        reader->offset += take;
        if (reader->offset == (u32)u->actual_length) {
            reader->in = 0;
            if (cap_submit((u32)(u - g_urb)) != 0) return -1;
        }
        if (!take && now_ms() >= deadline) return -1;
    }
    return 0;
}

/* Reader results: 0 complete, -1 transport error, 1 unsupported, 2 persistent rejected. */
static int stream_request(struct cap_reader *reader, u32 req_no, int *next)
{
    struct odji_rsp hdr;
    /* At most 256 blocks (~546 ms nominal). Even with one prefetched response,
     * both reads have a one-second deadline before the park handshake. */
    u64 deadline = now_ms() + 1000u;
    *next = 0;
    if (cap_read_exact(reader, &hdr, sizeof(hdr), deadline) < 0) return -1;
    if (hdr.magic != ODJI_MAGIC || hdr.cmd != CMD_IQ_STREAM_BLK) {
        cap_log("stream: bad header cmd", hdr.cmd);
        return -1;
    }
    if (hdr.status || hdr.len != g_usb_window_blocks * SB_BYTES) {
        if (hdr.len) return -1;
        st_rel(&g_stream_reject, hdr.status);
        return (g_stream_modes & RK_FM_PERSISTENT_FLAG) ? 2 : 1;
    }

    int wrong_format = 0;
    for (u32 at = 0; at < hdr.len; at += SB_BYTES) {
        /* Keep the same prefetch lead as the baseline even in a longer window.
         * Stop requests arriving before that point only drain the current response. */
        if (hdr.len - at <= SB_DEFAULT_BLOCKS * SB_BYTES && ldi(&g_gain_want) == ldi(&g_gain_now) &&
            !*next && !g_cap_out_busy && !wrong_format && !g_quit && ldi(&g_stream_want)) {
            if (cap_send_stream_request() < 0) return -1;
            *next = 1;
            st_rel(&g_usb_prefetches, ld_acq(&g_usb_prefetches) + 1u);
        }
        u32 w = g_sw;
        int save = !wrong_format && w - ld_acq(&g_sr) < SB_N;
        u8 *slot = save ? g_sring[w % SB_N] : g_sscratch;
        if (cap_read_exact(reader, slot, SB_BYTES, deadline) < 0) {
            cap_log("stream: incomplete payload at", at);
            return -1;
        }
        if (g_bench) bench_count_copy(&g_usb_copy_bytes, SB_BYTES);
        const u32 *h = (const u32 *)(const void *)slot;
        int valid_magic = h[0] == SB_MAGIC;
        u32 ns = h[6], info = h[7];
        if (!valid_magic) return -1;
        count_work(&g_rx_blocks, 1u);
        if (!ns) count_work(&g_rx_empty, 1u);
        if ((info & 0xffu) != RK_FMT_FM_S8) wrong_format = 1;
        if (wrong_format) continue;
        if (g_bench && ns && ns <= SB_BYTES - SB_HDR && ((info >> 8) & 0xffu) == 1u) {
            u64 samples = __atomic_load_n(&g_bench_usb_samples, __ATOMIC_RELAXED);
            __atomic_store_n(&g_bench_usb_samples, samples + ns, __ATOMIC_RELAXED);
            bench_count_meter(h[1], info);
        }
        u64 received = save || g_bench ? now_us() : 0u;
        if (g_bench) {
            unsigned boundary = at == 0u;
            if (g_usb_last_block_us) {
                u64 spacing = received - g_usb_last_block_us;
                bench_count_copy(&g_usb_spacing[boundary].intervals, 1u);
                bench_count_copy(&g_usb_spacing[boundary].sum_us, spacing);
                if (spacing > __atomic_load_n(&g_usb_spacing[boundary].max_us, __ATOMIC_RELAXED))
                    __atomic_store_n(&g_usb_spacing[boundary].max_us, spacing, __ATOMIC_RELAXED);
            }
            g_usb_last_block_us = received;
        }
        if (save) {
            g_sreq[w % SB_N] = req_no;
            g_sring_rx_us[w % SB_N] = received;
            st_rel(&g_sw, w + 1u);
            notify_worker(&g_sw);
        } else {
            count_work(&st_drops, 1u);
        }
    }
    st_rel(&g_usb_windows, ld_acq(&g_usb_windows) + 1u);
    return wrong_format ? 1 : 0;
}

/* Call after draining both committed windows and cancelling capture URBs.
 * The reader retains ownership until the firmware has parked its FM task. */
static int cap_park_fm(void)
{
    struct odji_req req = { ODJI_MAGIC, RK_FM_CMD_PARK_STREAM, 0, 0, 0, 0 };
    struct odji_rsp rsp;
    if (bulk(EP_OUT, &req, sizeof(req), 200) != (s64)sizeof(req)) return -1;
    u64 deadline = now_ms() + 350u;
    u32 received = 0u;
    while (received < sizeof(rsp)) {
        u64 now = now_ms();
        if (now >= deadline) return -1;
        s64 n = bulk(EP_IN, (u8 *)&rsp + received, sizeof(rsp) - received, (u32)(deadline - now));
        if (n <= 0) return -1;
        received += (u32)n;
    }
    return rsp.magic == ODJI_MAGIC && rsp.cmd == RK_FM_CMD_PARK_STREAM &&
           !rsp.status && !rsp.len ? 0 : -1;
}

static void reader_main(void)
{
    u32 req_no = 0;
    while (!g_quit) {
        if (!ldi(&g_stream_want) || g_usb < 0) { sti(&g_reader_busy, 0); nap_us(2000); continue; }
        sti(&g_reader_busy, 1);
        if (!ldi(&g_stream_want)) { sti(&g_reader_busy, 0); continue; }
        int r = 0, next = 0;
        for (u32 i = 0; i < CAP_URBS; i++) {
            if (cap_submit(i) == 0) continue;
            r = -1;
            break;
        }
        if (!r && !g_quit && ldi(&g_stream_want)) {
            r = cap_send_stream_request();
            next = r == 0;
        }
        struct cap_reader reader = {0};
        g_usb_last_block_us = 0u;
        while (next && r >= 0) {
            r = stream_request(&reader, ++req_no, &next);
            if (r == 2) {
                sti(&g_persistent_failed, 1);
                sti(&g_stream_want, 0);
                out_str("stream: persistent FM rejected; falling back to finite production\n");
            } else if (r == 1 && ldi(&g_quad_active)) {
                /* not armed or layout refused: Classic takes over at the next start */
                sti(&g_quad_fallback, ld_acq(&g_stream_reject) == RK_FM_STATUS_LAYOUT
                                      ? QUAD_FB_LAYOUT : QUAD_FB_UNSUPPORTED);
                sti(&g_stream_want, 0);
                out_str("quadversity: hook refused the IQ8X4 stream; Classic\n");
            } else if (r == 1) {
                sti(&g_stream_ok, 0);
                sti(&g_stream_want, 0);
                out_str("stream: hook rejected FM-S8\n");
            }
            /* A stop can race the prefetch. Read the one queued response before releasing USB. */
            if (r == 0 && !next && !g_quit && ldi(&g_stream_want) && !g_cap_out_busy &&
                ldi(&g_gain_want) != ldi(&g_gain_now)) {
                /* between two windows: the gain, then the next window (no prefetch was sent) */
                int want = ldi(&g_gain_want);
                u32 n = gain_msg_fill(&g_gain_msg, want, g_search_hold_cfg != 0);
                g_cap_out = (struct usbdevfs_urb){ .type = USBDEVFS_URB_TYPE_BULK, .endpoint = EP_OUT,
                                                  .buffer = &g_gain_msg,
                                                  .buffer_length = (int)(sizeof(g_gain_msg.q) + n * 8u) };
                struct odji_rsp grsp;
                if (sys_ioctl(g_usb, USBDEVFS_SUBMITURB, &g_cap_out) < 0) { r = -1; break; }
                g_cap_out_busy = 1;
                if (cap_read_exact(&reader, &grsp, sizeof(grsp), now_ms() + 1000u) < 0 ||
                    grsp.magic != ODJI_MAGIC || grsp.cmd != CMD_W32_BATCH || grsp.status != n || grsp.len) {
                    cap_log("gain: write failed", grsp.status);
                    r = -1;
                    break;
                }
                sti(&g_gain_now, want);
                g_gain_changes++;
                if (cap_send_stream_request() < 0) { r = -1; break; }
                next = 1;
            }
        }
        cap_cancel_all();
        if (r >= 0 && (g_stream_modes & RK_FM_PERSISTENT_FLAG) && g_usb >= 0 &&
            cap_park_fm() < 0) r = -1;
        if (r < 0) {
            if (g_stream_modes & RK_FM_PERSISTENT_FLAG) sti(&g_persistent_failed, 1);
            count_work(&st_req_err, 1u);
            sti(&g_stream_want, 0);
            usb_close();   /* usb_open drains any incomplete stream before sending control commands */
        }
        sti(&g_reader_busy, 0);
    }
    sti(&g_reader_busy, 0);
}

static void agc_block(const u32 *h)
{
    static u32 seq;
    u32 info = h[7];
    u32 lv = (info >> 16) & 0xffu, gn = info >> 25;
    st_rel(&g_lvl, lv | (gn << 8) | ((++seq & 0xffffu) << 16));
    g_gain_level_cdb = (lv * 3760u + 500u) / 1000u;
    int now = ldi(&g_gain_now);
    if (g_gain_mode == 1 && now != GAIN_NONE && ldi(&g_gain_want) == now) {
        int to = gain_frame(lv, h[6], now);
        if (to != now) sti(&g_gain_want, to);
    }
}

static int g_wake_fd[2] = { -1, -1 };

static void wake_main_loop(void)
{
    if (g_wake_fd[1] >= 0) {
        u8 b = 1u;
        (void)sys_write(g_wake_fd[1], &b, 1);
    }
}

/* After a run of the sync stage: count it and hand a finished field to the display. f > 0: the
 * run drained the decode thread (otherwise the sink may be running). */
static void demod_publish(int f, u32 blocks, u64 rx_us)
{
    if (f > 0 && g_beam_growing && g_demod.frames_completed != g_beam_source_frame) beam_break_field();
    count_work(&st_blocks, blocks);
    if (f > 0 && !rk_cvbs_last_rendered()) {
        count_work(&st_shed, (u32)f);   /* field completed but was not decoded: keep the last full field */
    } else if (f > 0) {
        count_work(&st_fields, (u32)f);
        if (g_field_height != g_demod.out_h) reset_scaled_field(g_demod.out_h);
        int nx = finish_direct_field(&g_demod);
        if (nx >= 0) {
            u32 seq = ld_acq(&g_disp_seq) + 1u;
            if (!seq) seq = 1u;
            g_disp_slot_seq[nx] = seq;
            g_disp_slot_height[nx] = (u32)g_demod.out_h;
            g_disp_rx_us[nx] = rx_us;
            unsigned old = __atomic_exchange_n(&g_canvas_ready, (unsigned)nx + 1u, __ATOMIC_SEQ_CST);
            rk_canvas_release_slot(g_canvas_reserved, old);
            st_rel(&g_disp_seq, seq);
            wake_main_loop();
        } else {
            count_work(&g_canvas_no_slot, 1u);
        }
    }
    sti(&g_stream_synced, rk_cvbs_stream_synced());
}

/* demod thread (Phase C3, the only path since C4): no prep thread and no job queue. It reads
 * g_sring itself, block by block (restarts, known gaps, the RX-away fence, AGC and beam-skew
 * bookkeeping), and feeds each block to the decoder where it lies (rk_cvbs_feed). The decoder
 * reads the lines' bytes from the ring slots, so a slot goes back to the reader (g_sr) only once
 * the decoder has released it: g_sr trails this thread's cursor by the line in progress and the
 * queued lines. When the stream stops and everything is consumed, the line in progress is ended
 * (rk_cvbs_feed_flush) so every slot returns. */
#define FEED_FIFO 64u                      /* > SB_N: one entry per fed, unreleased block */
static u32 g_feed_slot[FEED_FIFO];         /* ring index of fed block k (k % FEED_FIFO) */

static void direct_release(u32 fed, u32 rd)
{
    u32 rel = rk_cvbs_feed_released();
    u32 to = rel == fed ? rd : g_feed_slot[rel % FEED_FIFO];
    u32 sr = g_sr;
    if (to != sr && to - sr <= SB_N) st_rel(&g_sr, to);
}

/* `record <MB>` (1..64): the next MB of the FM_S8 stream as the demod thread takes it, for
 * replaying it through the decoder on a PC (python -m recked_analog.fmrec). The file
 * <ipc>/rec.fmrec holds records [u64 abs sample index][u32 n][u32 info] + n FM_S8 bytes, in the
 * order the decoder was fed, also the blocks it skipped as "away". Written once, when full. */
#define REC_MAX_MB 64u
static int g_rec_want;           /* main thread: bytes asked for; demod thread: 0 when done */
static u8 *g_rec_buf;
static u32 g_rec_len, g_rec_cap;
static void rec_block(const u32 *h, const u8 *data, u32 ns)
{
    u32 want = ldi(&g_rec_want);
    if (!want) return;
    if (!g_rec_buf || g_rec_cap != want) {
        if (g_rec_buf) (void)sc6(SYS_munmap, (u64)(uintptr_t)g_rec_buf, g_rec_cap, 0, 0, 0, 0);
        s64 a = sc6(SYS_mmap, 0, want, 3, 0x22, (u64)-1, 0);
        if (a <= 0) { g_rec_buf = 0; sti(&g_rec_want, 0); return; }
        g_rec_buf = (u8 *)(uintptr_t)a;
        g_rec_cap = want;
        g_rec_len = 0;
    }
    if (g_rec_len + 16u + ns <= g_rec_cap) {
        u8 *o = g_rec_buf + g_rec_len;
        __builtin_memcpy(o, &h[2], 8);           /* abs index, little endian */
        __builtin_memcpy(o + 8, &ns, 4);
        __builtin_memcpy(o + 12, &h[7], 4);
        __builtin_memcpy(o + 16, data, ns);
        g_rec_len += 16u + ns;
        return;
    }
    char path[200]; scpy(path, g_ipc_dir); scat(path, "/rec.fmrec");
    (void)write_file_atomic(path, g_rec_buf, g_rec_len);
    out_str("record: written\n");
    (void)sc6(SYS_munmap, (u64)(uintptr_t)g_rec_buf, g_rec_cap, 0, 0, 0, 0);
    g_rec_buf = 0;
    g_rec_cap = g_rec_len = 0;
    sti(&g_rec_want, 0);
}

static void demod_main(void)
{
    u64 next_abs = 0;
    u32 cur_req = 0, rd = g_sr;
    int pend_begin = 1;
    u32 pend_gap = 0;
    u32 fed = rk_cvbs_feed_count();
    rk_beam_skew_init(&g_beam_skew, 0);
    while (!g_quit) {
        direct_release(fed, rd);
        u32 w = ld_acq(&g_sw);
        if (w == rd) {
            if (!ldi(&g_stream_want) && rk_cvbs_feed_released() != fed) {
                rk_cvbs_feed_flush(&g_demod);   /* stopped: give every slot back */
                direct_release(fed, rd);
            }
            wait_worker(&g_sw, w);
            continue;
        }
        if (w - rd > SB_SKIP) {                   /* behind: on to the newest few (a known gap) */
            count_work(&st_skipped, w - SB_KEEP - rd);
            rd = w - SB_KEEP;
        }
        u64 t0 = now_us();
        u8 *b = g_sring[rd % SB_N];
        const u32 *h = (const u32 *)(const void *)b;
        u64 ab = (u64)h[2] | ((u64)h[3] << 32);
        u32 req = g_sreq[rd % SB_N], ns = h[6];
        u32 slot = rd++;
        if (h[0] != SB_MAGIC || (h[7] & 0xffu) != RK_FMT_FM_S8 || !ns || ns > SB_BYTES - SB_HDR ||
            ((h[7] >> 8) & 0xffu) != 1u)
            continue;                             /* not ours: released with the next one */
        if (h[1] == RK_FM_PERSISTENT_RESET_SEQ) {
            if (cur_req) count_work(&st_resync, 1u);
            pend_begin = 1;
            next_abs = ab;
            cur_req = req;
            g_sig_ref_q9 = 0;
            g_sig_seen = 0;
            rk_beam_skew_gap(&g_beam_skew);
        }
        if (ab != next_abs) {                     /* a restart or a known gap */
            if (ab < next_abs || ab - next_abs > 15360000u) {
                if (cur_req) count_work(&st_resync, 1u);
                pend_begin = 1;
                g_sig_ref_q9 = 0;
                g_sig_seen = 0;
            } else {
                u32 gap = (u32)(ab - next_abs);
                if ((h[7] >> 24) & 1u) {
                    count_work(&st_gap_overrun, gap);
                    if (ldi(&g_quad_active)) count_work(&g_quad_overruns, 1u);
                }
                else count_work(&st_gap_other, gap);
                pend_gap += gap;
            }
            cur_req = req;
            rk_beam_skew_gap(&g_beam_skew);
        }
        rec_block(h, b + SB_HDR, ns);
        u32 level = (h[7] >> 16) & 0xffu;
        u32 reference_q9 = g_sig_ref_q9;
        int away = rk_stream_level_away(&reference_q9, level, g_fence_drop);
        g_sig_ref_q9 = reference_q9;
        if (ab == next_abs && g_sig_seen >= 64u && away) {
            next_abs = ab + ns;
            rk_beam_skew_gap(&g_beam_skew);
            count_work(&st_rx_away, 1u);
            count_work(&st_gap_away, ns);
            pend_gap += ns;
            continue;
        }
        if (g_sig_seen < 64u) g_sig_seen++;
        agc_block(h);
        next_abs = ab + ns;
        u64 rx_us = g_sring_rx_us[slot % SB_N];
        if (g_beam_enabled && rx_us &&
            rk_beam_skew_add(&g_beam_skew, (double)ns * (1000000.0 / (double)SAMPLE_RATE), (double)rx_us) &&
            g_shared_canvas) {
            __atomic_store_n(&g_shared_canvas->beam.skew_ppm_x100, rk_beam_skew_ppm_x100(&g_beam_skew),
                             __ATOMIC_RELAXED);
        }
        int begin = pend_begin;
        u32 gap = begin ? 0u : pend_gap;
        if (begin || gap) rk_cvbs_decode_drain();   /* the sink's beam state is ours again */
        if (begin) rk_beam_rate_reset(&g_beam_rate);
        if (begin || gap) beam_break_field();
        g_demod.enable_color = (int)S.color;
        rk_cvbs_set_load(ld_acq(&g_sw) - rd > SB_SHED);
        count_work(&g_prep_blocks, 1u);
        g_feed_slot[fed % FEED_FIFO] = slot;
        int f = rk_cvbs_feed(&g_demod, b + SB_HDR, ns, begin, gap);
        fed++;
        pend_begin = 0;
        pend_gap = 0;
        demod_publish(f, 1u, rx_us);
        st_demod_us += now_us() - t0;
        if (g_bench && (fed & 31u) == 0u) bench_update_cpu(&g_bench_demod_cpu_us);
    }
}

/* the decode thread's futex (it and the demod thread sleep on the line queue's counters) */
static void lq_wait(uint32_t *word, uint32_t seen)
{
    struct timespec timeout = {0, 50000000}; /* periodically check shutdown */
    s64 result = sc6(SYS_futex, (u64)word, 128 /* WAIT_PRIVATE */, seen, (u64)&timeout, 0, 0);
    if (result == -38 || result == -1) nap_us(100); /* ENOSYS or EPERM */
}
static void lq_wake(uint32_t *word)
{
    sc6(SYS_futex, (u64)word, 129 /* WAKE_PRIVATE */, 1, 0, 0, 0);
}
static void decode_main(void)
{
    rk_cvbs_decode_worker(&g_quit);
}

static int g_threads_up;
static void stream_threads_start(void)
{
    if (g_threads_up) return;
    g_threads_up = 1;
    thread_spawn(reader_main, g_reader_stack + sizeof(g_reader_stack));
    if (g_decode_thread && rk_cvbs_decode_async(2, lq_wait, lq_wake) == 0)
        thread_spawn(decode_main, g_decode_stack + sizeof(g_decode_stack));
    else
        g_decode_thread = 0;
    thread_spawn(demod_main, g_demod_stack + sizeof(g_demod_stack));
}

/* live mode on the stream: is it the path to use right now? */
static int stream_live(void)
{
    return S.live && S.mode == MODE_ANALOG && ldi(&g_stream_ok) && g_cfg_sent;
}

static void apply_std(u32 std) /* 0 auto (demod decides), 1 NTSC, 2 PAL */
{
    if (!g_demod_init) return;
    if (std == 0u) { g_demod.force_std = CVBS_STD_AUTO; return; }
    g_demod.force_std = std == 2u ? CVBS_STD_PAL : CVBS_STD_NTSC;
    if ((u32)g_demod.detected_std != std) {
        g_demod.detected_std = g_demod.force_std;
        g_demod.nom_line_samples = (float)SAMPLE_RATE / (std == 2u ? 15625.0f : 15734.2657f);
    }
}

#define LOCK_HOLD_MS  1000u   /* the canvas keeps the last locked picture this long */
static u64 g_last_lock_ms;
static u32 g_last_std;

static int pause_video(void)
{
    if (stream_pause() != 0) return -1;
    u64 deadline = now_ms() + 1000u;
    while (ld_acq(&g_sr) != ld_acq(&g_sw) || rk_cvbs_decode_pending()) {
        if (now_ms() >= deadline) return -1;
        nap_us(1000u);
    }
    return 0;
}

static void reset_video(void)
{
    beam_break_field();
    rk_beam_rate_reset(&g_beam_rate);
    if (g_beam_enabled)
        __atomic_add_fetch(&g_shared_canvas->beam.reset, 1u, __ATOMIC_RELEASE);
    discard_work_field();
    drop_prev_field();
    unsigned ready = __atomic_exchange_n(&g_canvas_ready, 0u, __ATOMIC_SEQ_CST);
    rk_canvas_release_slot(g_canvas_reserved, ready);
    g_demod_init = 0;
    g_field_height = 0;
    g_last_lock_ms = 0;
    S.locked = 0;
    S.hsync = 0;
    sti(&g_stream_synced, 0);
}

/* Displayed antenna n is receive chain RXDFE(n-1). */
static const u32 k_ant_of_rx[4] = { 5u, 6u, 0u, 1u };

static u32 ant_number(u32 a)
{
    return a == 5u ? 1u : a == 6u ? 2u : a == 0u ? 3u : 4u;
}

/* Demod capability byte in CMD_INFO word 2. */
static u32 hook_caps(void)
{
    struct odji_rsp rsp;
    u32 info[12];
    if (s2_ensure() != 0) return 0;
    if (s2_cmd(CMD_INFO, 0, 0, 0, 0, NULL, 0, &rsp, info, sizeof(info), 2000) != 0 || rsp.status || rsp.len < 12u) return 0;
    return info[2] >> 8;
}

static void choose_classic(void)
{
    int change = !g_ant_auto || g_quad_want;
    if (change && pause_video() != 0) {
        g_menu_demod_rejected = 1;
        return;
    }
    g_quad_want = 0;
    sti(&g_quad_fallback, QUAD_FB_NONE);
    if (change) {
        g_ant_auto = 1;
        reset_video();
    }
    g_menu_demod_rejected = 0;
}

/* The stream restarts as Quadversity; the start path checks the hook and may fall back. */
static void choose_quad(void)
{
    if (pause_video() != 0) {
        g_menu_demod_rejected = 1;
        return;
    }
    g_quad_want = 1;
    sti(&g_quad_fallback, QUAD_FB_NONE);
    g_ant_auto = 1;
    reset_video();
    g_menu_demod_rejected = 0;
}

/* Repeated hook overruns while Quadversity streams: the M7 does not keep up with the fusion
 * kernel (or the ring is not ours). Three seconds in a row with QUAD_OVERRUNS_PER_S or more
 * flagged gaps end in Classic with quad_fallback=stream. Called once a second. */
#define QUAD_OVERRUNS_PER_S  4u
#define QUAD_OVERRUN_STRIKES 3u
static void quad_watch(void)
{
    static u32 seen, strikes;
    u32 now = ld_acq(&g_quad_overruns), n = now - seen;
    seen = now;
    if (!ldi(&g_quad_active) || !ldi(&g_stream_want)) { strikes = 0; return; }
    strikes = n >= QUAD_OVERRUNS_PER_S ? strikes + 1u : 0u;
    if (strikes < QUAD_OVERRUN_STRIKES) return;
    strikes = 0;
    sti(&g_quad_fallback, QUAD_FB_STREAM);
    out_str("quadversity: repeated hook overruns; Classic\n");
    (void)pause_video();
    reset_video();
}

/* `iq8x4-probe [word]`: one 256 KiB capture of all four chains (mask 0x0f) for the host
 * classifier (python -m recked_analog.iq8x4 classify). The word defaults to the stock
 * 0x00103100, which upstream reports writes IQ8X4 for a mask of three or four antennas. No
 * path-mode alignment here (the stream does that), so pairs may sit a sample apart; the byte
 * layout is what this checks. Read-only on the die: the one-shot CMD_IQ_CAPTURE dump. */
static void iq8x4_probe(u32 word)
{
    static u8 raw[256u * 1024u];
    char path[200], info[160], *p = info;
    struct odji_rsp rsp = {0};
    int r = -1;
    if (s2_ensure() == 0 && g_cfg_sent)
        r = s2_cmd(CMD_IQ_CAPTURE, word, sizeof(raw), 0x0fu, 0, NULL, 0, &rsp, raw, sizeof(raw), 3000);
    p = p_str(p, "word="); p = p_u64(p, word);
    p = p_str(p, "\nok="); p = p_u64(p, r == 0);
    p = p_str(p, "\nend_pointer="); p = p_u64(p, rsp.status);
    p = p_str(p, "\nbytes="); p = p_u64(p, r == 0 ? rsp.len : 0u);
    p = p_str(p, "\n");
    if (r == 0) {
        scpy(path, g_ipc_dir); scat(path, "/iq8x4.raw");
        (void)write_file_atomic(path, raw, rsp.len);
    }
    scpy(path, g_ipc_dir); scat(path, "/iq8x4.probe");
    (void)write_file_atomic(path, info, (size_t)(p - info));
}

static void choose_antenna(u32 ant)
{
    if (ant == 3u || ant == 4u) {
        choose_classic();
        return;
    }
    if (ant != 0u && ant != 1u && ant != 5u && ant != 6u) return;
    if (g_ant_auto || g_quad_want || ant != S.ant) {
        if (pause_video() != 0) return;
        S.ant = ant;
        g_ant_auto = 0;
        g_quad_want = 0;
        reset_video();
    }
    g_menu_demod_rejected = 0;
}

/* Gate B: tell the hook to re-park the analog tune every block so the stock re-acquisition
 * cannot steal the shared receiver. Armed right after a tune (the hook snapshots the analog
 * slot values then); disarmed before going digital. Off unless <ipc>/gateb is set, and the
 * hook only arms when it has the board's slot config (CMD_SET_CFG). */
static void gateb_set(u32 on)
{
    if (!g_gateb_cfg) return;
    struct odji_rsp rsp; u32 rb = 0;
    (void)s2_cmd(CMD_GATEB, on ? 1u : 0u, 0, 0, 0, NULL, 0, &rsp, &rb, 4, 1000);
}

static void search_hold_set(u32 on)
{
    if (!g_search_hold_cfg && on) return;
    struct odji_rsp rsp; u8 rb = 0;
    (void)s2_cmd(CMD_SEARCH_HOLD, on ? 1u : 0u, 0, 0, 0, NULL, 0, &rsp, &rb, 1, 1000);
}

static void dc_cal_set(u32 slow)
{
    if (!g_dc_slow_cfg && slow) return;
    struct odji_rsp rsp; u8 rb = 0;
    (void)s2_cmd(CMD_DC_CAL, slow ? 1u : 0u, 0, 0, 0, NULL, 0, &rsp, &rb, 1, 1000);
}

static int tune_to(u32 mhz)
{
    u32 nf = mhz_to_nf(mhz);
    if (!nf) return -2;
    if (pause_video() != 0) return -6;
    if (s2_ensure() != 0) return -1;
    struct odji_rsp rsp;
    u32 rb = 0, res[2] = { 0, 0 };
    if (s2_cmd(CMD_SET_BW, 4u, 0, 0, 0, NULL, 0, &rsp, &rb, 4, 3000) != 0 || rsp.status) return -3;
    if (s2_cmd(CMD_TUNE_5G, nf, 0, 0, 0, NULL, 0, &rsp, res, sizeof(res), 3000) != 0) return -4;
    if (rsp.status != 0) return -5;
    S.freq_mhz = mhz;
    S.nf = nf;
    S.lock_ms = res[1];
    S.mode = MODE_ANALOG;
    gateb_set(1);             /* re-park this tune against the stock re-acquisition steal */
    dc_cal_set(1);
    search_hold_set(1);
    if (!g_gain_ok) g_gain_ok = gain_check();
    gain_reset_loop();
    {
        int g0 = gain_initial();
        if (g_gain_ok && gain_write_idle(g0) == 0) sti(&g_gain_want, g0);
    }
    reset_video();
    return 0;
}

static void render_canvas(void);
static int go_digital(void)
{
    if (s2_ensure() != 0) return -1;
    gateb_set(0);             /* release the tune before the stock values go back */
    if (g_gain_ok && gain_write_idle(GAIN_NONE) == 0) sti(&g_gain_want, GAIN_NONE);
    search_hold_set(0);
    dc_cal_set(0);
    struct odji_rsp rsp; u32 rb = 0;
    int r = s2_cmd(CMD_RESTORE_DIGITAL, 0, 0, 0, 0, NULL, 0, &rsp, &rb, 4, 3000);
    if (g_usb_pool.bytes > 2048u) {   /* back to the stock 2 KiB driver buffers */
        u32 out[4] = {0};
        if (s2_cmd(CMD_USB_TX_POOL, 0, 0, 0, 0, NULL, 0, &rsp, out, sizeof(out), 2000) == 0 &&
            rsp.status == 0u) { g_usb_pool.bytes = out[0]; g_usb_pool.sent = 0; }
    }
    S.mode = MODE_DIGITAL;
    S.live = 0;
    S.locked = 0;
    render_canvas();          /* mode digital in the canvas */
    return r;
}

static void write_scan_results(int all, u32 noise_rms, u32 error)
{
    static char out[4096];
    char *p = out;
    if (error) {
        p = p_str(p, "# error=");
        p = p_u64(p, error);
        *p++ = '\n';
    }
    p = p_str(p, "# band ch freq_mhz nf_hex rms est_dbm hit\n");
    for (u32 b = 0; b < 7u; b++) {
        if (!all && (BAND_NAMES[b] == 'L' || BAND_NAMES[b] == 'H')) continue;
        for (u32 c = 0; c < 8u; c++) {
            u16 f = BAND_FREQ[b][c];
            u32 nf = mhz_to_nf(f);
            if (!nf) continue;
            s32 idx = -1;
            for (u32 i = 0; i < g_scan_n; i++) {
                if (g_scan[i].mhz == f) { idx = (s32)i; break; }
            }
            if (idx < 0) continue;
            u32 rms = g_scan[idx].rms;
            int hit = (rms >= 250u && (u64)rms * 10u >= (u64)noise_rms * 18u) ? 1 : 0;
            if ((size_t)(p - out) > sizeof(out) - 96u) break;
            *p++ = BAND_NAMES[b]; *p++ = ' ';
            *p++ = (char)('1' + c); *p++ = ' ';
            p = p_u64(p, f); p = p_str(p, " 0x");
            p = p_hex4(p, nf); *p++ = ' ';
            p = p_fixed2_x100(p, rms); *p++ = ' ';
            p = p_s64(p, g_scan[idx].dbm); *p++ = ' ';
            *p++ = hit ? '1' : '0'; *p++ = '\n';
        }
    }
    *p = 0;
    char path[200]; scpy(path, g_ipc_dir); scat(path, "/scan-results.txt");
    write_file_atomic(path, out, (size_t)(p - out));
}

/* Hardware power scan of a list of frequencies (CMD_SCAN_CH: tune + 2 ms capture + RMS on die). */
static void scan_list(const u16 *list, u32 n, int all)
{
    u32 prev_mode = S.mode;
    S.mode = MODE_SCANNING;
    g_scan_n = 0;
    u32 error = 0, noise = 100u;
    if (s2_ensure() != 0 || !g_cfg_sent) { error = 1; goto done; }
    struct odji_rsp rsp; u32 rb = 0;
    if (s2_cmd(CMD_SET_BW, 4u, 0, 0, 0, NULL, 0, &rsp, &rb, 4, 3000) != 0 || rsp.status) {
        error = 2;
        goto done;
    }
    for (u32 i = 0; i < n && !g_quit && g_scan_n < MAX_SCAN; i++) {
        u32 nf = mhz_to_nf(list[i]);
        if (!nf) continue;
        u32 res[8];
        if (s2_cmd(CMD_SCAN_CH, nf, 0x0003c000u, 0, 0, NULL, 0, &rsp, res, sizeof(res), 4000) != 0) {
            error = 3;
            break;
        }
        if (rsp.status || rsp.len != sizeof(res) || !res[2]) continue;
        u32 rms_x100 = res[4] > res[6] ? res[4] : res[6];
        g_scan[g_scan_n].mhz = (u16)list[i];
        g_scan[g_scan_n].rms = rms_x100;
        g_scan[g_scan_n].dbm = (s16)rms_to_dbm((float)rms_x100 / 100.0f);
        g_scan_n++;
    }
    if (g_scan_n) {
        u32 sorted[MAX_SCAN];
        for (u32 i = 0; i < g_scan_n; i++) sorted[i] = g_scan[i].rms;
        for (u32 i = 1; i < g_scan_n; i++) {
            u32 v = sorted[i], j = i;
            while (j > 0 && sorted[j - 1u] > v) { sorted[j] = sorted[j - 1u]; j--; }
            sorted[j] = v;
        }
        noise = sorted[g_scan_n / 4u];
        if (noise < 100u) noise = 100u;
    } else if (!error) {
        error = 4;
    }
done:
    S.mode = prev_mode;
    if (g_quit) return;
    g_scan_shown_until = now_ms() + 6000u;
    if (S.mode == MODE_ANALOG && S.freq_mhz && tune_to(S.freq_mhz) != 0 && !error) error = 5;
    write_scan_results(all, noise, error);
}

static u32 build_band_list(u16 *out, int all)
{
    u32 n = 0;
    for (u32 b = 0; b < 7u; b++) {
        if (!all && (BAND_NAMES[b] == 'L' || BAND_NAMES[b] == 'H')) continue;
        for (u32 c = 0; c < 8u; c++) {
            u16 f = BAND_FREQ[b][c];
            int dup = 0;
            for (u32 i = 0; i < n; i++) if (out[i] == f) dup = 1;
            if (!dup && mhz_to_nf(f)) out[n++] = f;
        }
    }
    return n;
}

/* ------------------------------------------------------------------ canvas (on-goggle OSD) */
#define CW RK_CANVAS_WIDTH
#define CH RK_CANVAS_HEIGHT

static char g_canvas_path[200];
static void canvas_path_setup(void)
{
    scpy(g_canvas_path, g_ipc_dir);
    scat(g_canvas_path, "/sdr-canvas.bin");
}

static struct rk_canvas_frame g_file_canvas;   /* standalone only: <ipc>/sdr-canvas.bin */
#define FILE_CANVAS_MIN_MS 100u                 /* standalone preview: at most 10 per second */

static u32 g_canvas_seq;
static u32 g_published_field_seq;
static u64 g_rx_to_publish_us;
static u64 g_bench_latency_max_us;
static u32 g_bench_latency[RK_BENCH_LATENCY_BINS];
static u32 g_canvas_published;

/* ARGB drawing for the standalone file canvas (the viewer draws the OSD into VIDEO0 itself) */
static void file_fill(void *ctx, u32 x, u32 y, u32 w, u32 h, u32 argb)
{
    (void)ctx;
    for (u32 j = y; j < y + h && j < CH; j++)
        for (u32 i = x; i < x + w && i < CW; i++) g_file_canvas.argb[j * CW + i] = argb;
}

static void file_shade(void *ctx, u32 x, u32 y, u32 w, u32 h) /* darken to ~35 % */
{
    (void)ctx;
    for (u32 j = y; j < y + h && j < CH; j++)
        for (u32 i = x; i < x + w && i < CW; i++) {
            u32 p = g_file_canvas.argb[j * CW + i];
            u32 r = ((p >> 16) & 0xffu) * 90u / 256u, g = ((p >> 8) & 0xffu) * 90u / 256u, b = (p & 0xffu) * 90u / 256u;
            g_file_canvas.argb[j * CW + i] = 0xff000000u | (r << 16) | (g << 8) | b;
        }
}

static u8 clamp255(s32 v) { return (u8)(v < 0 ? 0 : v > 255 ? 255 : v); }

/* A published NV12 slot (BT.709 limited range) to the 640 x 360 ARGB file canvas, nearest row. */
static void slot_to_argb(const struct rk_nv12_pixels *px, u32 height)
{
    for (u32 y = 0; y < CH; y++) {
        u32 sy = y * height / CH;
        const u8 *yr = px->y + sy * CW, *uvr = px->uv + (sy / 2u) * CW;
        u32 *out = g_file_canvas.argb + y * CW;
        for (u32 x = 0; x < CW; x++) {
            s32 c = 298 * ((s32)yr[x] - 16);
            s32 u = (s32)uvr[x & ~1u] - 128, v = (s32)uvr[x | 1u] - 128;
            u8 r = clamp255((c + 459 * v + 128) >> 8);
            u8 g = clamp255((c - 55 * u - 136 * v + 128) >> 8);
            u8 b = clamp255((c + 541 * u + 128) >> 8);
            out[x] = 0xff000000u | (u32)r << 16 | (u32)g << 8 | b;
        }
    }
}

static void blank_slot(struct rk_nv12_pixels *px)   /* the NO VIDEO background */
{
    u8 y, u, v;
    rk_osd_argb_yuv(0xff0b0f12u, &y, &u, &v);
    memset(px->y, y, sizeof(px->y));
    for (u32 i = 0; i < sizeof(px->uv); i += 2) { px->uv[i] = u; px->uv[i + 1] = v; }
}

/* the receive path, not a channel: "A2" alone read like Boscam band A channel 2 */
static const char *osd_antenna(void)
{
    static const char *const k_osd_ant[5] = { "", "ANT 1", "ANT 2", "ANT 3", "ANT 4" };
    return (g_stream_ant_flags & RK_FM_CLASSIC_4ANT_FLAG) ? "POWER AUTO" : k_osd_ant[ant_number(S.ant)];
}

static void copy_str(char *dst, u32 size, const char *src)
{
    u32 i = 0;
    for (; i + 1u < size && src[i]; i++) dst[i] = src[i];
    for (; i < size; i++) dst[i] = 0;
}

static void osd_state(struct rk_osd_state *o, u32 show_lock, u32 show_std)
{
    o->flags = RK_OSD_VALID | (show_lock ? RK_OSD_LOCK : 0u);
    o->freq_mhz = S.freq_mhz;
    o->std = show_std;
    o->dbm = S.dbm;
    char lab[4];
    freq_label(S.freq_mhz, lab);
    copy_str(o->band, sizeof(o->band), lab);
    copy_str(o->ant, sizeof(o->ant), osd_antenna());
    o->scan_n = 0;
    if (g_scan_n && now_ms() < g_scan_shown_until) {
        u32 n = g_scan_n < RK_OSD_SCAN_MAX ? g_scan_n : RK_OSD_SCAN_MAX;
        s32 best = -200;
        u32 bi = 0;
        for (u32 i = 0; i < n; i++) {
            o->scan_dbm[i] = g_scan[i].dbm;
            if (g_scan[i].dbm > best) { best = g_scan[i].dbm; bi = i; }
        }
        char b[32], l2[4], *p;
        freq_label(g_scan[bi].mhz, l2);
        p = p_str(b, "BEST "); p = p_str(p, l2); p = p_str(p, " "); p = p_u64(p, g_scan[bi].mhz); p_str(p, "MHZ");
        copy_str(o->best, sizeof(o->best), b);
        o->scan_n = n;
        o->scan_best = bi;
        o->flags |= RK_OSD_SCAN;
    }
}

/* Publish the newest decoded field (or a dark NO VIDEO field) as it is, plus the OSD values.
 * The field's rows are never written after the decoder finished them. */
static void render_canvas(void)
{
    static int video_slot = -1;
    u32 hold = g_last_lock_ms && now_ms() - g_last_lock_ms < LOCK_HOLD_MS;
    u32 slot = __atomic_exchange_n(&g_canvas_ready, 0u, __ATOMIC_SEQ_CST);
    if (!S.locked) {
        rk_canvas_release_slot(g_canvas_reserved, slot);
        slot = 0;
    }
    if (slot) {
        video_slot = (int)slot - 1;
    } else {
        if (hold) return; /* Keep the already published picture during a brief gap. */
        slot = rk_canvas_reserve(g_shared_canvas, g_canvas_reserved);
        if (!slot) return;
        video_slot = -1;
        blank_slot(&g_shared_canvas->frames[slot - 1u].pixels);
    }
    struct rk_nv12_frame *frame = &g_shared_canvas->frames[slot - 1u];
    u32 show_lock = video_slot >= 0;
    u32 show_std = S.locked ? S.std : g_last_std;
    u32 height = show_lock ? g_disp_slot_height[video_slot] : RK_CANVAS_HEIGHT;

    struct rk_osd_state *osd = &g_shared_canvas->osd;
    rk_osd_write_begin(osd);
    osd_state(osd, show_lock, show_std);
    rk_osd_write_end(osd);

    struct rk_canvas_header *header = &frame->hdr;
    header->magic = RK_NV12_MAGIC;
    header->w = CW;
    header->h = height;
    header->seq = ++g_canvas_seq;
    header->mode = S.mode;
    header->freq_mhz = S.freq_mhz;
    header->signal_db = S.dbm;
    header->ant_sel = S.ant + 1u;
    header->hsync_score = S.hsync;
    header->published_ms = now_ms();
    u32 source = show_lock ? g_disp_slot_seq[video_slot] : 0u;
    header->reserved[RK_CANVAS_FIELD_SEQ] = source;
    header->reserved[RK_CANVAS_FIELD_META] = RK_CANVAS_FIELD_TAG;
    rk_canvas_set_rx_us(header, g_bench && source ? g_disp_rx_us[video_slot] : 0u);
    rk_canvas_publish(g_shared_canvas, slot);
    if (g_canvas_viewer) {
        u64 wake = 1u;
        (void)sys_write(g_canvas_event, &wake, sizeof(wake));
    } else {
        static u64 last_file_ms;
        u64 t = now_ms();
        if (!last_file_ms || t - last_file_ms >= FILE_CANVAS_MIN_MS) {
            last_file_ms = t;
            slot_to_argb(&frame->pixels, height);
            struct rk_osd_ops ops = { 0, file_fill, file_shade };
            rk_osd_draw(osd, &ops);
            g_file_canvas.hdr = *header;
            g_file_canvas.hdr.magic = RK_CANVAS_MAGIC;
            g_file_canvas.hdr.h = CH;
            if (g_bench) bench_count_copy(&g_canvas_frame_copy_bytes, sizeof(g_file_canvas.argb));
            (void)write_file_atomic(g_canvas_path, &g_file_canvas, sizeof(g_file_canvas));
        }
    }
    if (source && source != g_published_field_seq) {
        g_published_field_seq = source;
        g_canvas_published++;
        u64 received = g_disp_rx_us[video_slot];
        g_rx_to_publish_us = received ? now_us() - received : 0u;
        if (g_bench && received) {
            g_bench_latency[rk_bench_latency_bin(g_rx_to_publish_us)]++;
            if (g_rx_to_publish_us > g_bench_latency_max_us)
                g_bench_latency_max_us = g_rx_to_publish_us;
        }
    }
    rk_canvas_release_slot(g_canvas_reserved, slot);
}

static void write_bench_status(void)
{
    /* A sparse CSV row has at most seven 32-bit numbers. Keep the buffer off the stack. */
    static char buf[3072u + RK_BENCH_LATENCY_BINS * 22u + RK_BENCH_AGC_CODES * 4u * 80u];
    char *p = buf;
    p = p_str(p, "schema=1\nstarted_ms="); p = p_u64(p, S.t_start);
    p = p_str(p, "\nmonotonic_ms="); p = p_u64(p, now_ms());
    p = p_str(p, "\nmode="); p = p_str(p, S.mode == MODE_ANALOG ? "analog" : "inactive");
    p = p_str(p, "\nstream="); p = p_u64(p, (u64)(g_threads_up && ldi(&g_stream_want)));
    p = p_str(p, "\ninput_hz="); p = p_u64(p, SAMPLE_RATE);
    p = p_str(p, "\nfrequency_mhz="); p = p_u64(p, S.freq_mhz);
    /* Phase A: always the direct native-height slot path; no stage copy. Kept for the bench report. */
    p = p_str(p, "\ndirect_field=2\nnative_height=1\nstage_frame_copy_bytes=0");
    p = p_str(p, "\nnv12_rows_from_prev="); p = p_u64(p, __atomic_load_n(&g_rows_from_prev, __ATOMIC_RELAXED));
    p = p_str(p, "\nnv12_rows_black="); p = p_u64(p, __atomic_load_n(&g_rows_black, __ATOMIC_RELAXED));
    p = p_str(p, "\ncanvas_frame_copy_bytes="); p = p_u64(p, __atomic_load_n(&g_canvas_frame_copy_bytes, __ATOMIC_RELAXED));
    if (g_canvas_viewer) {
        p = p_str(p, "\nbeam_fields="); p = p_u64(p, ld_acq(&g_shared_canvas->beam.shown));
        p = p_str(p, "\nbeam_misses="); p = p_u64(p, ld_acq(&g_shared_canvas->beam.misses));
        p = p_str(p, "\nbeam_late_stripes="); p = p_u64(p, ld_acq(&g_shared_canvas->beam.late_stripes));
        p = p_str(p, "\nbeam_panel_syncs="); p = p_u64(p, ld_acq(&g_shared_canvas->beam.panel_syncs));
        p = p_str(p, "\nbeam_panel_hz_milli="); p = p_u64(p, ld_acq(&g_shared_canvas->beam.panel_hz_milli));
        p = p_str(p, "\nbeam_lead_us=");
        p = p_s64(p, __atomic_load_n(&g_shared_canvas->beam.lead_us, __ATOMIC_RELAXED));
        p = p_str(p, "\nbeam_skew_ppm_x100=");
        p = p_s64(p, __atomic_load_n(&g_shared_canvas->beam.skew_ppm_x100, __ATOMIC_RELAXED));
        p = p_str(p, "\nbeam_field_ns="); p = p_u64(p, ld_acq(&g_shared_canvas->beam.field_ns));
        p = p_str(p, "\nbeam_overflow="); p = p_u64(p, ld_acq(&g_shared_canvas->beam.overflow));
    }
    p = p_str(p, "\ncanvas_no_slot="); p = p_u64(p, ld_acq(&g_canvas_no_slot));
    p = p_str(p, "\nstandard="); p = p_u64(p, S.std);
    p = p_str(p, "\ndecoded="); p = p_u64(p, ld_acq(&st_fields));
    p = p_str(p, "\npublished="); p = p_u64(p, g_canvas_published);
    if (g_canvas_viewer) {
        p = p_str(p, "\nvideo0="); p = p_u64(p, ld_acq(&g_shared_canvas->submitted));
    }
    p = p_str(p, "\nshed="); p = p_u64(p, ld_acq(&st_shed));
    p = p_str(p, "\nusb_blocks="); p = p_u64(p, ld_acq(&g_rx_blocks));
    p = p_str(p, "\ns2_persistent_fm=");
    p = p_u64(p, (ld_acq(&g_stream_modes) & RK_FM_PERSISTENT_FLAG) != 0u);
    p = p_str(p, "\ns2_persistent_failed="); p = p_u64(p, ldi(&g_persistent_failed));
    p = p_str(p, "\nusb_window_blocks="); p = p_u64(p, g_usb_window_blocks);
    p = p_str(p, "\nusb_windows="); p = p_u64(p, ld_acq(&g_usb_windows));
    const char *spacing_prefix[] = {"usb_within", "usb_boundary"};
    for (unsigned i = 0; i < 2; i++) {
        *p++ = '\n'; p = p_str(p, spacing_prefix[i]); p = p_str(p, "_intervals=");
        p = p_u64(p, __atomic_load_n(&g_usb_spacing[i].intervals, __ATOMIC_RELAXED));
        *p++ = '\n'; p = p_str(p, spacing_prefix[i]); p = p_str(p, "_sum_us=");
        p = p_u64(p, __atomic_load_n(&g_usb_spacing[i].sum_us, __ATOMIC_RELAXED));
        *p++ = '\n'; p = p_str(p, spacing_prefix[i]); p = p_str(p, "_max_since_start_us=");
        p = p_u64(p, __atomic_load_n(&g_usb_spacing[i].max_us, __ATOMIC_RELAXED));
    }
    p = p_str(p, "\nusb_tx_pool_bytes="); p = p_u64(p, g_usb_pool.bytes);
    p = p_str(p, "\nusb_tx_pool_status="); p = p_u64(p, g_usb_pool.status);
    p = p_str(p, "\nusb_copy_bytes="); p = p_u64(p, __atomic_load_n(&g_usb_copy_bytes, __ATOMIC_RELAXED));
    p = p_str(p, "\nusb_samples="); p = p_u64(p, __atomic_load_n(&g_bench_usb_samples, __ATOMIC_RELAXED));
    p = p_str(p, "\ndemod_cpu_us="); p = p_u64(p, __atomic_load_n(&g_bench_demod_cpu_us, __ATOMIC_RELAXED));
    p = p_str(p, "\nusb_empty="); p = p_u64(p, ld_acq(&g_rx_empty));
    p = p_str(p, "\ndropped_blocks="); p = p_u64(p, ld_acq(&st_drops));
    p = p_str(p, "\nskipped_blocks="); p = p_u64(p, ld_acq(&st_skipped));
    p = p_str(p, "\nresyncs="); p = p_u64(p, ld_acq(&st_resync));
    p = p_str(p, "\nrequest_errors="); p = p_u64(p, ld_acq(&st_req_err));
    p = p_str(p, "\ngap_overrun="); p = p_u64(p, ld_acq(&st_gap_overrun));
    p = p_str(p, "\ngap_away="); p = p_u64(p, ld_acq(&st_gap_away));
    p = p_str(p, "\nlow_latency_jobs="); p = p_u64(p, (u64)g_low_latency_jobs);
    p = p_str(p, "\ngap_other="); p = p_u64(p, ld_acq(&st_gap_other));
    p = p_str(p, "\nrx_to_publish_max_since_start_us="); p = p_u64(p, g_bench_latency_max_us);
    p = p_str(p, "\nrx_to_publish_hist_ms=");
    for (unsigned i = 0; i < RK_BENCH_LATENCY_BINS; i++) {
        if (i) p = p_str(p, ",");
        p = p_u64(p, g_bench_latency[i]);
    }
    if (g_canvas_viewer) {
        const char *video0_stages[] = {"video0_prepare", "video0_push", "video0_return"};
        for (unsigned i = 0; i < RK_VIDEO0_BENCH_STAGES; i++) {
            const struct rk_video0_timing *t = &g_shared_canvas->video0_timing[i];
            *p++ = '\n'; p = p_str(p, video0_stages[i]); p = p_str(p, "_intervals=");
            p = p_u64(p, __atomic_load_n(&t->count, __ATOMIC_ACQUIRE));
            *p++ = '\n'; p = p_str(p, video0_stages[i]); p = p_str(p, "_sum_us=");
            p = p_u64(p, __atomic_load_n(&t->sum_us, __ATOMIC_RELAXED));
            *p++ = '\n'; p = p_str(p, video0_stages[i]); p = p_str(p, "_max_since_start_us=");
            p = p_u64(p, __atomic_load_n(&t->max_us, __ATOMIC_RELAXED));
        }
        p = p_str(p, "\nrx_to_video0_max_since_start_us=");
        p = p_u64(p, ld_acq(&g_shared_canvas->rx_to_video0_max_us));
        p = p_str(p, "\nrx_to_video0_hist_ms=");
        for (unsigned i = 0; i < RK_BENCH_LATENCY_BINS; i++) {
            if (i) p = p_str(p, ",");
            p = p_u64(p, ld_acq(&g_shared_canvas->rx_to_video0_hist[i]));
        }
    }
    for (unsigned agc = 0; agc < RK_BENCH_AGC_CODES; agc++) {
        for (unsigned chain = 0; chain < 4u; chain++) {
            const struct rk_bench_meter *m = &g_meter[agc][chain];
            u32 sampled = ld_acq(&m->sampled);
            if (!sampled) continue;
            const u32 columns[] = {chain, sampled, ld_acq(&m->valid), ld_acq(&m->clipped),
                                   ld_acq(&m->selected), ld_acq(&m->power_sum)};
            p = p_str(p, "\nmeter="); p = p_u64(p, agc);
            for (unsigned i = 0; i < sizeof(columns) / sizeof(columns[0]); i++) {
                p = p_str(p, ","); p = p_u64(p, columns[i]);
            }
        }
    }
    p = p_str(p, "\n");
    char path[200]; scpy(path, g_ipc_dir); scat(path, "/bench.status");
    write_file_atomic(path, buf, (size_t)(p - buf));
}

static void write_status(void)
{
    static u32 last_published, last_submitted, last_windows, last_prefetches;
    static u32 last_rx, last_empty, last_prep;
    static u32 last_blocks, last_fields, last_drops, last_resync, last_rx_away, last_gap_overrun;
    static u32 last_gap_away, last_gap_other, last_shed, last_req_err, last_skipped;
    /* Each scan entry can use five frequency digits, a signed 16-bit level and separators. */
    char buf[2048 + MAX_SCAN * sizeof("65535:-32768,")], *p = buf;
    p = p_str(p, "mode="); p = p_str(p, S.mode == MODE_ANALOG ? "analog" : (S.mode == MODE_SCANNING ? "scanning" : "digital"));
    p = p_str(p, "\ndemod=");
    int quad_fb = ldi(&g_quad_fallback);
    p = p_str(p, g_menu_demod_rejected ? "unavailable" :
                 !g_quad_want ? "classic" : quad_fb ? "classic-fallback" : "quadversity");
    if (g_quad_want && quad_fb) { p = p_str(p, "\nquad_fallback="); p = p_str(p, k_quad_fallback[quad_fb]); }
    p = p_str(p, "\nquad_active="); p = p_u64(p, (u64)ldi(&g_quad_active));
    p = p_str(p, "\nfreq_mhz="); p = p_u64(p, S.freq_mhz);
    p = p_str(p, "\ntune_error="); p = p_s64(p, g_tune_error);
    p = p_str(p, "\nlink="); p = p_u64(p, S.locked);
    p = p_str(p, "\nsignal_db="); p = p_s64(p, S.dbm);
    p = p_str(p, "\nhsync="); p = p_u64(p, S.hsync);
    p = p_str(p, "\nframes="); p = p_u64(p, S.frames);
    p = p_str(p, "\nuptime_s="); p = p_u64(p, (now_ms() - S.t_start) / 1000u);
    p = p_str(p, "\nusb="); p = p_u64(p, g_usb >= 0 ? 1u : 0u);
    p = p_str(p, "\ncfg="); p = p_u64(p, (u64)g_cfg_sent);
    /* render time since the last status (~1 s) */
    u32 nr = S.n_frames ? S.n_frames : 1u;
    p = p_str(p, "\nrender_ms="); p = p_u64(p, S.t_render / nr / 1000u);
    S.t_render = 0; S.n_frames = 0;
    /* stream since the last status: blocks demodulated, fields, dropped blocks, restarts, demod
     * thread busy (% of one core) */
    p = p_str(p, "\nstream="); p = p_u64(p, (u64)(g_threads_up && ldi(&g_stream_want)));
    p = p_str(p, "\nst_blocks="); p = p_u64(p, work_delta(&st_blocks, &last_blocks));
    p = p_str(p, "\nst_fields="); p = p_u64(p, work_delta(&st_fields, &last_fields));
    p = p_str(p, "\ncanvas="); p = p_str(p, g_canvas_viewer ? "shared-nv12" : "file-argb");
    p = p_str(p, "\nst_published="); p = p_u64(p, g_canvas_published - last_published);
    last_published = g_canvas_published;
    if (g_canvas_viewer) {
        u32 submitted = __atomic_load_n(&g_shared_canvas->submitted, __ATOMIC_RELAXED);
        p = p_str(p, "\nst_video0="); p = p_u64(p, submitted - last_submitted);
        last_submitted = submitted;
    }
    u32 windows = __atomic_load_n(&g_usb_windows, __ATOMIC_RELAXED);
    u32 prefetches = __atomic_load_n(&g_usb_prefetches, __ATOMIC_RELAXED);
    p = p_str(p, "\nst_usb_windows="); p = p_u64(p, windows - last_windows);
    p = p_str(p, "\nst_usb_prefetch="); p = p_u64(p, prefetches - last_prefetches);
    last_windows = windows;
    last_prefetches = prefetches;
    p = p_str(p, "\nst_usb_blocks="); p = p_u64(p, work_delta(&g_rx_blocks, &last_rx));
    p = p_str(p, "\nst_usb_empty="); p = p_u64(p, work_delta(&g_rx_empty, &last_empty));
    p = p_str(p, "\nst_prep_blocks="); p = p_u64(p, work_delta(&g_prep_blocks, &last_prep));   /* fed */
    p = p_str(p, "\nrx_to_publish_us="); p = p_u64(p, g_rx_to_publish_us);
    p = p_str(p, "\nst_drops="); p = p_u64(p, work_delta(&st_drops, &last_drops));
    p = p_str(p, "\nst_resync="); p = p_u64(p, work_delta(&st_resync, &last_resync));
    p = p_str(p, "\nst_rx_away="); p = p_u64(p, work_delta(&st_rx_away, &last_rx_away));
    p = p_str(p, "\nst_gap_overrun="); p = p_u64(p, work_delta(&st_gap_overrun, &last_gap_overrun));
    p = p_str(p, "\nst_gap_away="); p = p_u64(p, work_delta(&st_gap_away, &last_gap_away));
    p = p_str(p, "\nst_gap_other="); p = p_u64(p, work_delta(&st_gap_other, &last_gap_other));
    int meter_active = ldi(&g_stream_want) && (g_stream_ant_flags & RK_FM_CLASSIC_4ANT_FLAG);
    p = p_str(p, "\nclassic4="); p = p_u64(p, (u64)meter_active);
    p = p_str(p, "\nantenna_policy="); p = p_str(p, meter_active ? "power-meter" : "fixed");
    p = p_str(p, "\nsearch_hold="); p = p_u64(p, (u64)g_search_hold_cfg);
    p = p_str(p, "\ndc_slow="); p = p_u64(p, (u64)g_dc_slow_cfg);
    p = p_str(p, "\nst_shed="); p = p_u64(p, work_delta(&st_shed, &last_shed));
    p = p_str(p, "\nst_req_err="); p = p_u64(p, work_delta(&st_req_err, &last_req_err));
    p = p_str(p, "\nst_demod_pct="); p = p_u64(p, st_demod_us / 10000u);
    p = p_str(p, "\nst_synced="); p = p_u64(p, (u64)g_stream_synced);
    p = p_str(p, "\nst_skipped="); p = p_u64(p, work_delta(&st_skipped, &last_skipped));
    p = p_str(p, "\nagc_state="); p = p_u64(p, S.agc ? S.agc - 1u : 0u);
    p = p_str(p, "\nagc_level="); p = p_u64(p, S.level);
    p = p_str(p, "\ngain_mode="); p = p_str(p, !g_gain_ok ? "unavailable" : g_gain_mode == 1 ? "auto" :
                                              g_gain_mode == 2 ? "fixed" : "stock");
    {
        int gnow = ldi(&g_gain_now);
        p = p_str(p, "\ngain_db=");
        if (gnow == GAIN_NONE) p = p_str(p, "stock"); else p = p_s64(p, gnow);
    }
    p = p_str(p, "\ngain_level_cdb="); p = p_u64(p, g_gain_level_cdb);
    p = p_str(p, "\ngain_changes="); p = p_u64(p, g_gain_changes);
    p = p_str(p, "\ngain_fast="); p = p_u64(p, g_gain_fast);
    p = p_str(p, "\nst_fmt="); p = p_u64(p, RK_FMT_FM_S8);
    p = p_str(p, "\nrx_fence="); p = p_u64(p, g_fence_drop);
    p = p_str(p, "\nstandard="); p = p_u64(p, S.std);                          /* #21: 0 none, 1 NTSC, 2 PAL */
    {   /* Prep and demod stages, each expressed as a percentage of one core. */
        uint64_t pf[RK_CVBS_PROF_COUNT], hz = 0;
        rk_cvbs_prof_take(pf, &hz);
        if (hz == 0u) hz = 1u;
        p = p_str(p, "\nst_fm_pct="); p = p_u64(p, pf[RK_CVBS_PROF_FM] * 100u / hz);
        p = p_str(p, "\nst_loop_pct="); p = p_u64(p, pf[RK_CVBS_PROF_SYNC] * 100u / hz);
        p = p_str(p, "\nst_dec_pct="); p = p_u64(p, pf[RK_CVBS_PROF_DECODE] * 100u / hz);
        p = p_str(p, "\nst_scale_pct="); p = p_u64(p, pf[RK_CVBS_PROF_SCALE] * 100u / hz);
        p = p_str(p, "\nst_wait_pct="); p = p_u64(p, pf[RK_CVBS_PROF_WAIT] * 100u / hz);
        p = p_str(p, "\ndecode_thread="); p = p_u64(p, (u64)g_decode_thread);
        p = p_str(p, "\ncvbs_acc="); p = p_u64(p, (u64)rk_cvbs_acc());
    }
    st_demod_us = 0;
    p = p_str(p, "\nscan=");
    for (u32 i = 0; i < g_scan_n; i++) {
        p = p_u64(p, g_scan[i].mhz); p = p_str(p, ":"); p = p_s64(p, g_scan[i].dbm);
        if (i + 1u < g_scan_n) p = p_str(p, ",");
    }
    p = p_str(p, "\n");
    char path[200]; scpy(path, g_ipc_dir); scat(path, "/analog.status");
    write_file_atomic(path, buf, (size_t)(p - buf));
    if (g_bench) write_bench_status();
}

/* ------------------------------------------------------------------ on-goggle command file */
/* Vocabulary (OpenDJI analog-menu compatible subset):
 *   set-mode analog [band X ch N] freq F | set-mode digital | search common | search all
 *   set-antenna 0|1|2 | set-color 0|1 | live on|off */
static void handle_line_cmd(const char *line)
{
    if (streq(line, "set-demod classic")) {
        choose_classic();
    } else if (streq(line, "set-demod quadversity")) {
        choose_quad();
    } else if (starts_with(line, "set-gain ")) {
        /* set-gain auto | stock | <dB -40..20> */
        const char *a = line + 9;
        int db = GAIN_NONE;
        if (streq(a, "auto")) { g_gain_mode = 1; gain_reset_loop(); db = 0; }
        else if (streq(a, "stock")) { g_gain_mode = 0; }
        else {
            int neg = *a == '-';
            int v = (int)parse_u32(neg ? a + 1 : a, NULL);
            g_gain_mode = 2;
            g_gain_fixed = gain_clamp(neg ? -v : v);
            db = g_gain_fixed;
        }
        if (g_gain_ok && S.mode == MODE_ANALOG) {
            if (ldi(&g_stream_want)) sti(&g_gain_want, db);   /* the reader writes it between windows */
            else if (gain_write_idle(db) == 0) sti(&g_gain_want, db);
        }
    } else if (starts_with(line, "record ")) {
        u32 mb = parse_u32(line + 7, NULL);
        if (mb >= 1u && mb <= REC_MAX_MB && !ldi(&g_rec_want)) sti(&g_rec_want, (int)(mb << 20));
    } else if (streq(line, "iq8x4-probe")) {
        iq8x4_probe(0x00103100u);
    } else if (starts_with(line, "iq8x4-probe ")) {
        u32 word = parse_u32(line + 12, NULL);
        iq8x4_probe(word ? word : 0x00103100u);
    } else if (starts_with(line, "set-mode analog")) {
        const char *f = line;
        u32 mhz = 0;
        for (; *f; f++) if (starts_with(f, "freq ")) { mhz = parse_u32(f + 5, NULL); break; }
        g_tune_error = tune_to(mhz);
        if (!g_tune_error) S.live = 1;
    } else if (starts_with(line, "set-mode digital")) {
        g_tune_error = 0;
        go_digital();
    } else if (starts_with(line, "search")) {
        static u16 list[MAX_SCAN];
        int all = starts_with(line, "search all");
        int no_tune = 0;
        for (const char *q = line; *q; q++) if (starts_with(q, "no-tune")) { no_tune = 1; break; }
        u32 n = build_band_list(list, all);
        scan_list(list, n, all);
        if (!no_tune && g_scan_n && S.mode != MODE_ANALOG) {
            s32 best = -200; u32 bi = 0;
            for (u32 i = 0; i < g_scan_n; i++) if (g_scan[i].dbm > best) { best = g_scan[i].dbm; bi = i; }
            if (tune_to(g_scan[bi].mhz) == 0) S.live = 1;
        }
    } else if (starts_with(line, "set-antenna ")) {
        if (streq(line + 12, "auto")) choose_classic();
        else choose_antenna(parse_u32(line + 12, NULL));
    } else if (starts_with(line, "set-std ")) {
        S.std_mode = starts_with(line + 8, "pal") ? 2u : (starts_with(line + 8, "ntsc") ? 1u : 0u);
        apply_std(S.std_mode);
    } else if (starts_with(line, "set-search-hold ")) {
        g_search_hold_cfg = parse_u32(line + 16, NULL) ? 1 : 0;
        if (S.mode == MODE_ANALOG) search_hold_set((u32)g_search_hold_cfg);
    } else if (starts_with(line, "set-dc-cal ")) {
        g_dc_slow_cfg = parse_u32(line + 11, NULL) ? 1 : 0;
        if (S.mode == MODE_ANALOG) dc_cal_set((u32)g_dc_slow_cfg);
    } else if (starts_with(line, "set-color ")) {
        S.color = parse_u32(line + 10, NULL) ? 1u : 0u;
    } else if (starts_with(line, "live on")) {
        S.live = 1;
    } else if (starts_with(line, "live off")) {
        S.live = 0;
    }
}

static void poll_cmd_file(void)
{
    char path[200]; scpy(path, g_ipc_dir); scat(path, "/analog.cmd");
    static char buf[2048];
    int n = read_file(path, buf, sizeof(buf) - 1);
    if (n <= 0) return;
    buf[n] = 0;
    if (sys_unlink(path) != 0) return;
    char *s = buf;
    while (*s) {
        char *e = s;
        while (*e && *e != '\n') e++;
        char save = *e; *e = 0;
        if (*s) handle_line_cmd(s);
        if (!save) break;
        s = e + 1;
    }
}

/* ------------------------------------------------------------------ main */
static s32 parse_s32(const char *s, const char **end)
{
    while (*s == ' ') s++;
    int neg = (*s == '-');
    if (neg) s++;
    u32 v = parse_u32(s, end);
    return neg ? -(s32)v : (s32)v;
}

/* <ipc>/agc_src "addr shift mask", <ipc>/agc_table lines "state centi-dB" */
static void load_agc_files(void)
{
    static char t[4096];
    char path[200];
    scpy(path, g_ipc_dir); scat(path, "/agc_src");
    int n = read_file(path, t, 63);
    if (n > 0) {
        t[n] = 0;
        const char *q = t;
        u32 a = parse_u32(q, &q), sh = parse_u32(q, &q), m = parse_u32(q, NULL);
        if (a) {
            if (a != g_agc_src.addr || sh != g_agc_src.shift || m != g_agc_src.mask) g_agc_src.sent = 0;
            g_agc_src.addr = a; g_agc_src.shift = sh; g_agc_src.mask = m ? m : 0xffu; g_agc_src.have = 1;
        }
    }
    scpy(path, g_ipc_dir); scat(path, "/agc_table");
    n = read_file(path, t, sizeof(t) - 1);
    if (n > 0) {
        t[n] = 0;
        for (u32 i = 0; i < 128u; i++) { g_agc_cdb_ok[i] = 0; g_agc_cdb[i] = 0; }
        const char *q = t;
        while (*q) {
            while (*q == ' ' || *q == '\n' || *q == '\r') q++;
            if (!*q) break;
            if (*q == '#') { while (*q && *q != '\n') q++; continue; }
            u32 st = parse_u32(q, &q);
            s32 cdb = parse_s32(q, &q);
            if (st < 127u) { g_agc_cdb[st + 1u] = cdb; g_agc_cdb_ok[st + 1u] = 1; }
            while (*q && *q != '\n') q++;
        }
    }
}

static void load_config_files(void)
{
    char path[200];
    scpy(path, g_ipc_dir); scat(path, "/l1c.cfg");
    if (read_file(path, g_cfg_blob, RK_CFG_BYTES) == (int)RK_CFG_BYTES) g_cfg_have = 1;
    scpy(path, g_ipc_dir); scat(path, "/band4");
    char t[32];
    int n = read_file(path, t, sizeof(t) - 1);
    if (n > 0) { t[n] = 0; g_band4_expanded = starts_with(t, "expanded"); }
    /* The default is four-meter auto. Existing single-antenna settings remain fixed. */
    scpy(path, g_ipc_dir); scat(path, "/antennas");
    n = read_file(path, t, sizeof(t) - 1);
    if (n > 0) g_ant_auto = t[0] != '1';
    scpy(path, g_ipc_dir); scat(path, "/antenna");
    n = read_file(path, t, sizeof(t) - 1);
    if (n > 0) {
        t[n] = 0;
        if (starts_with(t, "auto")) g_ant_auto = 1;
        else if (t[0] >= '1' && t[0] <= '4') {
            S.ant = k_ant_of_rx[t[0] - '1'];
            g_ant_auto = 0;
        }
    }
    load_agc_files();
    /* gateb: 1 = arm gate B (re-park the analog tune) after each tune; 0 = off (default). */
    scpy(path, g_ipc_dir); scat(path, "/gateb");
    n = read_file(path, t, sizeof(t) - 1);
    if (n > 0) { t[n] = 0; g_gateb_cfg = parse_u32(t, NULL) ? 1u : 0u; }
    /* decim: 2 = half-rate mono demod to shed ~half the decode CPU; 1 = off (default). Takes
     * effect at the next analog start (reset_video drains the threads before re-init). */
    scpy(path, g_ipc_dir); scat(path, "/bench");
    n = read_file(path, t, sizeof(t) - 1);
    if (n > 0) {
        t[n] = 0;
        g_bench = parse_u32(t, NULL) != 0;
        if (g_bench) g_s2_bench_modes |= RK_FM_BENCH_FLAG;
    }
    scpy(path, g_ipc_dir); scat(path, "/s2_persistent_fm");
    n = read_file(path, t, sizeof(t) - 1);
    if (n > 0) { t[n] = 0; g_persistent_fm = parse_u32(t, NULL) != 0; }
    scpy(path, g_ipc_dir); scat(path, "/s2_async_usb");
    n = read_file(path, t, sizeof(t) - 1);
    if (n > 0) { t[n] = 0; if (parse_u32(t, NULL)) g_s2_bench_modes |= RK_FM_ASYNC_USB_FLAG; }
    scpy(path, g_ipc_dir); scat(path, "/s2_dma_halves");
    n = read_file(path, t, sizeof(t) - 1);
    if (n > 0) { t[n] = 0; if (parse_u32(t, NULL)) g_s2_bench_modes |= RK_FM_DMA_HALVES_FLAG; }
    scpy(path, g_ipc_dir); scat(path, "/low_latency_jobs");
    n = read_file(path, t, sizeof(t) - 1);
    if (n > 0) { t[n] = 0; g_low_latency_jobs = parse_u32(t, NULL) != 0; }
    scpy(path, g_ipc_dir); scat(path, "/usb_window_blocks");
    n = read_file(path, t, sizeof(t) - 1);
    if (n > 0) {
        t[n] = 0;
        u32 blocks = parse_u32(t, NULL);
        if (blocks == 128u || blocks == 256u) g_usb_window_blocks = blocks;
    }
    scpy(path, g_ipc_dir); scat(path, "/usb_tx_pool");
    n = read_file(path, t, sizeof(t) - 1);
    if (n > 0) {
        t[n] = 0;
        u32 kib = parse_u32(t, NULL);
        if (kib == 0u || kib == 8u || kib == 16u || kib == 32u) {
            if (!g_usb_pool.have || g_usb_pool.want != kib * 1024u) g_usb_pool.sent = 0;
            g_usb_pool.want = kib * 1024u;
            g_usb_pool.have = 1;
        }
    }
    scpy(path, g_ipc_dir); scat(path, "/beam_racing");
    n = read_file(path, t, sizeof(t) - 1);
    if (n > 0) {
        t[n] = 0;
        g_beam_enabled = parse_u32(t, NULL) == 1u && g_canvas_viewer;
    }
    scpy(path, g_ipc_dir); scat(path, "/decode_thread");
    n = read_file(path, t, sizeof(t) - 1);
    if (n > 0) { t[n] = 0; g_decode_thread = parse_u32(t, NULL) != 0; }
    /* colour: 1 (default) ACC + phase colour killer + NTSC setup, 0 the old colour path */
    scpy(path, g_ipc_dir); scat(path, "/cvbs_acc");
    n = read_file(path, t, sizeof(t) - 1);
    if (n > 0) { t[n] = 0; rk_cvbs_set_acc(parse_u32(t, NULL) != 0); }
    /* RX-away fence threshold in level codes (0.376 dB each); 0 disables. Default g_fence_drop. */
    scpy(path, g_ipc_dir); scat(path, "/rx_fence");
    n = read_file(path, t, sizeof(t) - 1);
    if (n > 0) { t[n] = 0; g_fence_drop = parse_u32(t, NULL); }

}

static void usage(void)
{
    out_str("rk_analogd " RK_VERSION " - Recked Analog receiver daemon (receive-only)\n"
            "  rk_analogd [--ipc DIR] [--freq MHZ] [--live] [--band4]\n"
            "  DIR holds l1c.cfg, band4, analog.cmd, analog.status, scan-results.txt, sdr-canvas.bin\n");
}

/* SIGTERM/SIGINT: finish the capture on the wire before exiting. */
static void on_term(int sig) { (void)sig; g_quit = 1; }
struct k_sigaction { void (*handler)(int); u64 flags; void (*restorer)(void); u64 mask; };

int c_main(int argc, char **argv)
{
    u32 start_freq = 0u;
    int canvas_fd = -1;
    for (int i = 1; i < argc; i++) {
        if (streq(argv[i], "--ipc") && i + 1 < argc) {
            if (slen(argv[i + 1]) >= sizeof(g_ipc_dir)) return 2;
            scpy(g_ipc_dir, argv[++i]);
        }
        else if (streq(argv[i], "--help")) { usage(); return 0; }
        else if (streq(argv[i], "--freq") && i + 1 < argc) { start_freq = parse_u32(argv[++i], NULL); }
        else if (streq(argv[i], "--canvas-fd") && i + 1 < argc) { canvas_fd = (int)parse_u32(argv[++i], NULL); }
        else if (streq(argv[i], "--canvas-event") && i + 1 < argc) { g_canvas_event = (int)parse_u32(argv[++i], NULL); }
        else if (streq(argv[i], "--live")) { S.live = 1; }
        else if (streq(argv[i], "--band4")) { g_band4_expanded = 1; }
        else { usage(); return 1; }
    }
    if (!streq(g_ipc_dir, RK_VOLATILE_IPC)) {
        out_str("error: hardware IPC is restricted to " RK_VOLATILE_IPC "\n");
        return 2;
    }
    sys_mkdir(g_ipc_dir, 0700);
    {
        u64 fs[32];
        s64 dir = sys_open(g_ipc_dir, O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW, 0);
        s64 rc = dir < 0 ? dir : sc6(44 /* fstatfs */, (u64)dir, (u64)fs, 0, 0, 0, 0);
        if (dir >= 0) sys_close((int)dir);
        if (rc != 0 || fs[0] != 0x01021994u) {
            out_str("error: hardware IPC directory must be on tmpfs\n");
            return 2;
        }
    }
    {
        struct k_sigaction sa = { on_term, 0, 0, 0 };
        sc6(134 /* rt_sigaction */, 15 /* SIGTERM */, (u64)&sa, 0, 8, 0, 0);
        sc6(134 /* rt_sigaction */, 2 /* SIGINT */, (u64)&sa, 0, 8, 0, 0);
    }
    S.t_start = now_ms();
    S.dbm = -115;
    S.ant = 0u;
    S.color = 1u;
    if (canvas_fd > 2 && g_canvas_event > 2 && canvas_fd != g_canvas_event) {
        s64 size = sc6(SYS_lseek, canvas_fd, 0, 2 /* SEEK_END */, 0, 0, 0);
        if (size == (s64)sizeof(*g_shared_canvas)) {
            s64 address = sc6(SYS_mmap, 0, sizeof(*g_shared_canvas), 3 /* read/write */,
                              1 /* shared */, canvas_fd, 0);
            if (address > 0) g_shared_canvas = (struct rk_canvas_shared *)(uintptr_t)address;
        }
        sys_close(canvas_fd);
    }
    if (g_shared_canvas) {
        g_canvas_viewer = 1;
    } else {
        if (g_canvas_event > 2) sys_close(g_canvas_event);
        g_canvas_event = -1;
        /* no viewer: the same slots in private memory; only a preview goes to the file canvas */
        s64 address = sc6(SYS_mmap, 0, sizeof(*g_shared_canvas), 3 /* read/write */,
                          0x22 /* private anonymous */, (u64)-1, 0);
        if (address <= 0) { out_str("rk_analogd: cannot allocate the field canvas\n"); return 1; }
        g_shared_canvas = (struct rk_canvas_shared *)(uintptr_t)address;
    }
    canvas_path_setup();
    rk_cvbs_set_line_sink(scale_decoded_line);
    rk_cvbs_set_nv12_target(nv12_line_target);
    load_config_files();
    if (!g_cfg_have) out_str("warning: no l1c.cfg yet - RF commands wait for l1c.cfg\n");

    (void)sc6(SYS_pipe2, (u64)g_wake_fd, O_NONBLOCK | O_CLOEXEC, 0, 0, 0, 0);
    out_str("rk_analogd " RK_VERSION " started\n");

    if (s2_ensure() != 0) out_str("warning: Sparrow2 bulk10 not available yet (hook not running?)\n");
    if (start_freq && tune_to(start_freq) != 0) out_str("warning: initial tune failed\n");

    u64 last_cmd_poll = 0, last_status = 0, retry_usb_at = 0;
    while (!g_quit) {
        if (g_wake_fd[0] >= 0) {
            struct pollfd pf = { g_wake_fd[0], 1, 0 };
            struct timespec to = { 0, stream_live() ? 5000000 : 50000000 };
            if (sc6(SYS_ppoll, (u64)&pf, 1, (u64)&to, 0, 8, 0) > 0 && (pf.revents & 1)) {
                u8 drain[32];
                while (sys_read(g_wake_fd[0], drain, sizeof(drain)) > 0) {}
            }
        } else {
            nap_us(stream_live() ? 5000u : 50000u);
        }
        u64 t = now_ms();
        if (t - last_cmd_poll >= 100u) { last_cmd_poll = t; poll_cmd_file(); }
        if (S.live && S.mode == MODE_ANALOG && !ldi(&g_reader_busy) && g_usb < 0 && t >= retry_usb_at) {
            retry_usb_at = t + 1000u;
            if (tune_to(S.freq_mhz) < 0) usb_close();
        }
        if (stream_live()) {
            /* continuous stream: the threads do the work, the main thread draws */
            static u32 seen_seq, rendered_seq;
            static u64 last_render, last_field_ms;
            if (!g_demod_init) {
                fm_cvbs_init(&g_demod, SAMPLE_RATE, (int)S.color); g_demod_init = 1; }
            if (S.std_mode) apply_std(S.std_mode);
            if (!ldi(&g_stream_want) && !ldi(&g_reader_busy)) {
                /* Fixed chain IDs also seed the power-meter selector on current hooks. */
                g_stream_ant = S.ant == 5u ? 4u : S.ant == 6u ? 5u : S.ant;
                int quad = g_quad_want && ldi(&g_quad_fallback) == QUAD_FB_NONE;
                u32 caps = g_ant_auto || g_persistent_fm || quad ? hook_caps() : 0u;
                if (quad && !(caps & RK_FM_CAP_IQ8X4)) {
                    sti(&g_quad_fallback, QUAD_FB_UNSUPPORTED);
                    out_str("quadversity: hook has no IQ8X4 (not a G3 IQ8X4 build); Classic\n");
                    quad = 0;
                }
                g_stream_ant_flags = rk_fm_classic_flags(g_ant_auto, caps);
                u32 modes = g_s2_bench_modes;
                if (g_persistent_fm && !ldi(&g_persistent_failed) && (caps & RK_FM_CAP_PERSISTENT))
                    modes = (modes & ~RK_FM_ASYNC_USB_FLAG) | RK_FM_PERSISTENT_FLAG;
                if (quad) {
                    /* all four chains, IQ8X4 records, the hook checks rate and layout first.
                     * The persistent session is a Classic-tested path: not combined (yet). */
                    g_stream_ant = 3u;
                    g_stream_ant_flags = RK_FM_AUTO_LAYOUT_FLAG | RK_FM_IQ8X4_FLAG;
                    modes &= ~RK_FM_PERSISTENT_FLAG;
                }
                sti(&g_quad_active, quad);
                st_rel(&g_stream_modes, modes);
                if (g_agc_src.have && !g_agc_src.sent) {
                    struct odji_rsp rsp;
                    u32 e = 0;
                    if (s2_cmd(CMD_SET_AGC, g_agc_src.addr, g_agc_src.shift, g_agc_src.mask, 0, NULL, 0,
                               &rsp, &e, sizeof(e), 2000) == 0 && rsp.status == 0u) g_agc_src.sent = 1;
                    else { g_agc_src.have = 0; out_str("agc: hook rejected the AGC source\n"); }
                }
                if (g_usb_pool.have && !g_usb_pool.sent) {
                    struct odji_rsp rsp;
                    u32 out[4] = {0};
                    g_usb_pool.sent = 1;   /* once per setting: an old hook answers ST_UNKNOWN */
                    if (s2_cmd(CMD_USB_TX_POOL, g_usb_pool.want, 0, 0, 0, NULL, 0,
                               &rsp, out, sizeof(out), 2000) == 0) {
                        g_usb_pool.status = rsp.status;
                        if (rsp.status == 0u) g_usb_pool.bytes = out[0];
                        else out_str("usb_tx_pool: hook kept the stock driver buffers\n");
                    } else {
                        g_usb_pool.status = 0xffffffffu;
                    }
                }
                stream_threads_start();
                sti(&g_stream_want, 1);
            }
            u32 sq = __atomic_load_n(&g_disp_seq, __ATOMIC_ACQUIRE);
            u64 nu = now_us();
            if (sq != seen_seq) { last_field_ms = now_ms(); seen_seq = sq; }
            S.locked = (ldi(&g_stream_synced) && last_field_ms && now_ms() - last_field_ms < 500u) ? 1u : 0u;
            {   /* signal from the hook's block level (+ the AGC table when there is one) */
                static u32 last_seq;
                static u64 lvl_ms;
                u32 lw = ld_acq(&g_lvl);
                if ((lw >> 16) != last_seq) { last_seq = lw >> 16; lvl_ms = now_ms(); }
                if (lw && now_ms() - lvl_ms < 500u) {
                    u32 lv = lw & 0xffu, gc = (lw >> 8) & 0x7fu;
                    /* level = 8 log2 <|x|^2> -> dB = lv * 3.0103 / 8; rms_to_dbm ~ -102 + 20 log10 rms */
                    s32 cdb = (s32)lv * 37629 / 1000 - 10200;          /* centi-dBm */
                    if (gc && g_agc_cdb_ok[gc]) cdb -= g_agc_cdb[gc];
                    s32 d = cdb / 100;
                    S.dbm = d < -115 ? -115 : (d > -20 ? -20 : d);
                    S.agc = gc;
                    S.level = lv;
                } else {
                    S.dbm = -115;
                }
            }
            S.hsync = S.locked ? 100u : 0u;
            S.std = S.locked ? (u32)g_demod.detected_std : 0u;
            if (S.locked) { g_last_lock_ms = now_ms(); g_last_std = S.std; }
            if (S.live && sq != rendered_seq && nu - last_render >= RENDER_MIN_US) {
                rendered_seq = sq;
                last_render = nu;
                render_canvas();
                S.t_render += now_us() - nu; S.n_frames++;
                S.frames++;
            } else if (S.live && now_ms() - last_field_ms > 300u && nu - last_render >= 200000u) {
                last_render = nu;          /* no fields: keep the canvas fresh (NO VIDEO / hold) */
                render_canvas();
            }
        } else if (ldi(&g_stream_want)) {
            stream_pause();
            S.locked = 0;
            S.hsync = 0;
        }
        if (!stream_live() && S.live && S.mode == MODE_ANALOG) {
            /* stream not up yet (or lost): still publish the analog canvas (NO VIDEO) so the viewer
             * shows our OSD instead of its own "waiting" screen */
            static u64 last_wait_us;
            u64 nw = now_us();
            if (nw - last_wait_us >= 200000u) {
                last_wait_us = nw;
                S.locked = 0;
                S.hsync = 0;
                render_canvas();
            }
        }
        if (t - last_status >= 1000u) { last_status = t; quad_watch(); write_status(); }
    }
    stream_pause();
    usb_close();
    out_str("rk_analogd: stopped\n");
    return 0;
}

__attribute__((naked)) void _start(void)
{
    __asm__ volatile(
        "ldr x0, [sp]\n"
        "add x1, sp, #8\n"
        "bl c_main\n"
        "mov x8, #94\n"
        "svc #0\n");
}
