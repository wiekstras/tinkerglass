/*
 * sparrow_load.h — On-device Sparrow2 coprocessor hook loader for DJI Goggles 3
 * (fw 01.00.1600, build 38460). Prepares /dev/recked-analog/l1c.cfg, band4, and
 * loads ../assets/rk_s2_hook_g3_1600_fm_quad.bin into Sparrow2 RAM without
 * requiring a PC or ADB bringup.
 *
 * Bootloader sequence adapted from Tinkerglass mods/analog/view/load.c
 * (AGPL-3.0-or-later) and OpenDJI sdr/s2_ap_bringup.py (MIT).
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef RK_SPARROW_LOAD_H
#define RK_SPARROW_LOAD_H

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define SP_AGENT      "dji.sdrs_agent_service"
#define SP_AGENT_SVC  "init.svc.dji_sdrs_agent"
#define SP_POWER_1    "/sys/class/gpio/gpio96/value"
#define SP_POWER_2    "/sys/class/gpio/gpio99/value"
#define SP_RESET      "/sys/class/gpio/gpio0/value"
#define SP_CONSOLE    "/dev/ttyS1"
#define SP_FW         "/vendor/modem_firmware/sparrow2/"
#define SP_CALI       "/cali/sdr/nvram/"
#define SP_USB_SYSFS  "/sys/bus/usb/devices"
#define SP_USB_NODES  "/dev/bus/usb"

#define SP_HOOK_AT    0x51000u
#define SP_HOOK_MAX   0x6000u
#define SP_HOOK_MIN   1024u
#define SP_START_SLOT 0x898u
#define SP_START_WORD 0x0000a625u
#define SP_DOWNLOAD   0x61128000u
#define SP_LK_AP      0x6110bcc9u

/* 60-byte g3_1600 CMD_SET_CFG blob (matches s2/profiles/g3_1600.json) */
static const uint8_t SP_G3_1600_CFG[60] = {
    0x52,0x4b,0x43,0x46,0x02,0x00,0x00,0x00,0x80,0x27,0x20,0x71,0x34,0x36,0x20,0x71,
    0x7c,0x8f,0x24,0x71,0xb0,0x6a,0x28,0x71,0xb8,0x6a,0x28,0x71,0xbc,0x6a,0x28,0x71,
    0xc4,0x6a,0x28,0x71,0xc8,0x6a,0x28,0x71,0x00,0x0a,0x04,0x00,0x01,0x00,0x56,0x08,
    0x05,0x00,0x00,0x00,0x00,0x0a,0x04,0x00,0x56,0x08,0x05,0x00
};

static const struct { const char *part, *file; } SP_STAGE[] = {
    { "modem-pub_key",         SP_FW   "bootarea.img" },
    { "modem-sparrow-scp",     SP_FW   "scp.img" },
    { "modem-sparrow-info",    SP_CALI "share_info.bin" },
    { "modem-sparrow-amt",     SP_CALI "amt.bin" },
    { "modem-sparrow-pwr",     SP_FW   "pwr.bin" },
    { "modem-sparrow-cpnvram", SP_CALI "cp_nvram.bin" },
    { "modem-sparrow-rfnvram", SP_CALI "rf_nvram.bin" },
    { "modem-sparrow-ipc",     SP_FW   "ipc.bin" },
    { "modem-sparrow-dsp",     SP_FW   "dsp.img" },
    { "modem-sparrow-l1c",     SP_FW   "l1c.img" },
    { "modem-sparrow-cp",      SP_FW   "cp.img" },
    { "modem-sparrow-ap",      SP_FW   "ap.img" },
};

static const uint32_t SP_LK_DATA[] = {
    0x6110bcca, 0x6110bccb, 0x6110bccc, 0x6110bccd, 0x6110bcce, 0x6110bcd0, 0x6110bcd1
};

static const struct { uint32_t addr, stock, ours; } SP_BAND4[] = {
    { 0x71047078, 0x09ea08ec, 0x00000000 },
    { 0x71047084, 0x0a8009eb, 0x0adf08ec },
    { 0x71047088, 0x00575d3c, 0x00537924 },
    { 0x71047090, 0x0ab30a81, 0x00000000 },
    { 0x710493f4, 0x08ec0888, 0x00000888 },
    { 0x710493f8, 0x0a8109eb, 0x000008ec },
    { 0x71049408, 0x009600ff, 0x01f40000 },
    { 0x7104940c, 0x02270032, 0x02270000 },
};
#define SP_BAND4_N (sizeof SP_BAND4 / sizeof *SP_BAND4)

static char sp_error[128];

static uint64_t sp_now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

static int sp_log(FILE *logf, const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    vsnprintf(sp_error, sizeof sp_error, fmt, a);
    va_end(a);
    if (logf) {
        fprintf(logf, "sparrow: %s\n", sp_error);
        fflush(logf);
    }
    return -1;
}

static int sp_usb_find(int vendor, int product, char path[64])
{
    DIR *d = opendir(SP_USB_SYSFS);
    path[0] = 0;
    for (struct dirent *e; d && !path[0] && (e = readdir(d)); ) {
        long v[4];
        static const char *const F[4] = { "idVendor", "idProduct", "busnum", "devnum" };
        if (e->d_name[0] == '.' || strchr(e->d_name, ':')) continue;
        for (int i = 0; i < 4; i++) {
            char p[300], b[16] = "";
            snprintf(p, sizeof p, SP_USB_SYSFS "/%s/%s", e->d_name, F[i]);
            int fd = open(p, O_RDONLY | O_CLOEXEC);
            ssize_t n = fd >= 0 ? read(fd, b, sizeof b - 1) : -1;
            if (fd >= 0) close(fd);
            v[i] = n > 0 ? strtol(b, NULL, i < 2 ? 16 : 10) : -1;
        }
        if (v[0] == vendor && v[1] == product)
            snprintf(path, 64, SP_USB_NODES "/%03ld/%03ld", v[2], v[3]);
    }
    if (d) closedir(d);
    return path[0] != 0;
}

static int sp_usb_wait(int vendor, int product, int ms)
{
    const uint64_t end = sp_now_us() + (uint64_t)ms * 1000u;
    do {
        char path[64];
        if (sp_usb_find(vendor, product, path)) {
            int fd = open(path, O_RDWR | O_CLOEXEC);
            unsigned iface = 0;
            if (fd >= 0 && (product == 0x1020 || ioctl(fd, USBDEVFS_CLAIMINTERFACE, &iface) == 0))
                return fd;
            if (fd >= 0) close(fd);
        }
        usleep(50000);
    } while (sp_now_us() < end);
    return -1;
}

static int sp_bulk(int fd, int ep, const void *data, unsigned len, unsigned ms)
{
    struct usbdevfs_bulktransfer b = { .ep = (unsigned)ep, .len = len, .timeout = ms, .data = (void *)data };
    return ioctl(fd, USBDEVFS_BULK, &b);
}

static uint8_t *sp_slurp(FILE *logf, const char *path, size_t max, size_t *len)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    uint8_t *b = fd >= 0 ? (uint8_t *)calloc(1, max + 4) : NULL;
    ssize_t n = 0;
    *len = 0;
    while (b && *len <= max && (n = read(fd, b + *len, max + 1 - *len)) > 0) *len += (size_t)n;
    if (fd >= 0) close(fd);
    if (b && n >= 0 && *len && *len <= max) return b;
    sp_log(logf, "cannot read %s (%s)", path, strerror(errno));
    free(b);
    return NULL;
}

static int sp_send_bootloader(FILE *logf, int fd)
{
    size_t n;
    uint8_t *b = sp_slurp(logf, SP_FW "bootarea.img", 0x38000, &n), r[512];
    if (!b) return -1;
    uint32_t sum = 0, hello = 0x7c2a5260u, h[4] = { 0x7c2a5242u, (uint32_t)n, 0, 0 };
    for (size_t i = 0; i + 3 < n; i += 4) { uint32_t w; memcpy(&w, b + i, 4); sum += w; }
    h[2] = sum;
    h[3] = h[0] + h[1] + sum;
    const int ok = sp_bulk(fd, 0x01, &hello, 4, 2000) == 4 && sp_bulk(fd, 0x81, r, sizeof r, 3000) > 0 && r[0] == 'D' &&
                   sp_bulk(fd, 0x01, h, 16, 3000) == 16 && sp_bulk(fd, 0x81, r, sizeof r, 3000) > 0 && r[0] == 'J' &&
                   sp_bulk(fd, 0x01, b, (unsigned)n, 8000) == (int)n && sp_bulk(fd, 0x81, r, sizeof r, 5000) > 0 && r[0] == 'I';
    free(b);
    return ok ? 0 : sp_log(logf, "bootloader handshake failed");
}

static int sp_fastboot(FILE *logf, int fd, const char *want, unsigned ms)
{
    char r[513];
    for (int i = 0; i < 64; i++) {
        int n = sp_bulk(fd, 0x81, r, sizeof r - 1, ms);
        if (n < 4) return n < 0 ? sp_log(logf, "fastboot %.4s read (errno %d)", want, errno)
                                : sp_log(logf, "fastboot %.4s reply too short", want);
        r[n] = 0;
        if (!strncmp(r, want, 4)) return 0;
        if (strncmp(r, "INFO", 4)) return sp_log(logf, "fastboot: %.60s", r);
    }
    return sp_log(logf, "fastboot %.4s reply missing", want);
}

static int sp_fb_send(FILE *logf, int fd, const char *part, const uint8_t *b, size_t n)
{
    char c[80];
    snprintf(c, sizeof c, "download:%08x", (unsigned)n);
    if (sp_bulk(fd, 0x01, c, (unsigned)strlen(c), 3000) < 0 || sp_fastboot(logf, fd, "DATA", 5000) < 0) return -1;
    for (size_t o = 0; o < n; ) {
        int k = sp_bulk(fd, 0x01, b + o, n - o > 16384 ? 16384 : (unsigned)(n - o), 10000);
        if (k <= 0) return -1;
        o += (size_t)k;
    }
    if (sp_fastboot(logf, fd, "OKAY", 10000) < 0) return -1;
    if (!part) return 0;
    snprintf(c, sizeof c, "flash:%s", part);
    return sp_bulk(fd, 0x01, c, (unsigned)strlen(c), 3000) < 0 ? -1 : sp_fastboot(logf, fd, "OKAY", 15000);
}

static int sp_fb_file(FILE *logf, int fd, const char *part, const char *file)
{
    size_t n;
    uint8_t *b = sp_slurp(logf, file, 0xfffff, &n);
    const int r = b ? sp_fb_send(logf, fd, part, b, n) : -1;
    free(b);
    return r < 0 ? sp_log(logf, "stage %s failed", part) : 0;
}

static int sp_console_open(FILE *logf)
{
    int fd = open(SP_CONSOLE, O_RDWR | O_NOCTTY | O_CLOEXEC | O_NONBLOCK);
    struct termios t;
    if (fd < 0 || tcgetattr(fd, &t) < 0) {
        if (fd >= 0) close(fd);
        return sp_log(logf, "%s: %s", SP_CONSOLE, strerror(errno));
    }
    cfmakeraw(&t);
    cfsetspeed(&t, B921600);
    t.c_cflag |= CLOCAL | CREAD;
    tcsetattr(fd, TCSANOW, &t);
    return fd;
}

static int sp_console_read(int fd, char *out, size_t max, int ms)
{
    const uint64_t end = sp_now_us() + (uint64_t)ms * 1000u;
    size_t n = 0;
    while (sp_now_us() < end) {
        struct pollfd p = { .fd = fd, .events = POLLIN };
        if (poll(&p, 1, 20) <= 0) {
            if (n >= 2 && !memcmp(out + n - 2, "] ", 2)) return 1;
            continue;
        }
        ssize_t k = read(fd, out + n, max - 1 - n);
        if (k > 0) n += (size_t)k;
        if (n > max - 256) { memmove(out, out + n - 256, 256); n = 256; }
        out[n] = 0;
    }
    return 0;
}

static int sp_console(FILE *logf, int fd, char *out, size_t max, const char *fmt, ...)
{
    char c[80];
    va_list a;
    va_start(a, fmt);
    int n = vsnprintf(c, sizeof c - 1, fmt, a);
    va_end(a);
    if (n < 0 || (size_t)n >= sizeof c - 1) return sp_log(logf, "invalid LK console command length");
    c[n++] = '\r';
    tcflush(fd, TCIFLUSH);
    out[0] = 0;
    ssize_t written = write(fd, c, (size_t)n);
    if (written != n)
        return sp_log(logf, "LK console write (errno %d)", written < 0 ? errno : EIO);
    return sp_console_read(fd, out, max, 600) ? 0 : sp_log(logf, "LK console timeout (%.*s)", n - 1, c);
}

static int sp_word_is(FILE *logf, int fd, uint32_t addr, uint32_t want)
{
    char o[1024], at[16], *p;
    if (sp_console(logf, fd, o, sizeof o, "dw 0x%x 4", addr) < 0) return 0;
    snprintf(at, sizeof at, "0x%08x:", addr);
    for (char *q = o; *q; q++) if (*q >= 'A' && *q <= 'F') *q += 32;
    return (p = strstr(o, at)) && strtoul(p + strlen(at), NULL, 16) == want;
}

static int sp_set_word(FILE *logf, int fd, uint32_t addr, uint32_t v)
{
    char o[512];
    return sp_console(logf, fd, o, sizeof o, "mw 0x%x 0x%08x", addr, v);
}

static int sp_agent(FILE *logf, int on, int ms)
{
    char v[PROP_VALUE_MAX];
    if (__system_property_set(SP_AGENT, on ? "1" : "0") != 0)
        return sp_log(logf, "cannot set %s=%d", SP_AGENT, on);
    for (int t = 0; ; t += 50) {
        if (__system_property_get(SP_AGENT_SVC, v) > 0 && !strcmp(v, on ? "running" : "stopped"))
            return 0;
        if (t >= ms) return sp_log(logf, "dji_sdrs_agent did not become %s", on ? "ready" : "stopped");
        usleep(50000);
    }
}

static void sp_power_on(const char *pin)
{
    char v = '1';
    int fd = open(pin, O_RDWR | O_CLOEXEC);
    if (fd < 0) return;
    if (pread(fd, &v, 1, 0) == 1 && v == '0') (void)pwrite(fd, "1", 1, 0);
    close(fd);
}

static int sp_reset(FILE *logf, int ms)
{
    int fd = open(SP_RESET, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return sp_log(logf, "%s: %s", SP_RESET, strerror(errno));
    int ok = write(fd, "0", 1) == 1;
    sp_power_on(SP_POWER_1);
    sp_power_on(SP_POWER_2);
    usleep(20000);
    ok &= write(fd, "1", 1) == 1;
    close(fd);
    char path[64];
    for (int i = 0; i < ms / 20 && sp_usb_find(0x2ca3, 0x1020, path); i++) usleep(20000);
    return ok ? 0 : -1;
}

static int sp_write_ipc_file(const char *path, const void *buf, size_t len)
{
    char tmp[300];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    ssize_t w = write(fd, buf, len);
    int rc = (w == (ssize_t)len && close(fd) == 0 && rename(tmp, path) == 0) ? 0 : -1;
    if (rc < 0) unlink(tmp);
    return rc;
}

/* Prepare /dev/recked-analog and load rk_s2_hook_g3_1600_fm_quad.bin into Sparrow2 RAM.
 * Returns 0 on success, -1 on failure (reason logged to /dev/recked-analog/rk_analogd.log). */
static int sparrow_prepare_on_device(const char *ipc_dir, const char *cfg_path, const char *log_path)
{
    sp_error[0] = 0;
    if (mkdir(ipc_dir, 0700) < 0 && errno != EEXIST)
        return sp_log(NULL, "create receiver folder (errno %d)", errno);
    struct stat ipc;
    if (lstat(ipc_dir, &ipc) < 0)
        return sp_log(NULL, "read receiver folder (errno %d)", errno);
    if (!S_ISDIR(ipc.st_mode) || ipc.st_uid != geteuid())
        return sp_log(NULL, "invalid receiver folder or owner");
    if ((ipc.st_mode & 0777) != 0700 && chmod(ipc_dir, 0700) < 0)
        return sp_log(NULL, "set receiver folder permissions (errno %d)", errno);

    FILE *logf = fopen(log_path, "a");
    if (!logf) return sp_log(NULL, "open receiver log (errno %d)", errno);
    char hook_path[512];
    ssize_t n = readlink("/proc/self/exe", hook_path, sizeof hook_path - 1);
    if (n <= 0 || (size_t)n >= sizeof hook_path) {
        if (logf) { sp_log(logf, "readlink /proc/self/exe failed"); fclose(logf); }
        return -1;
    }
    hook_path[n] = 0;
    /* .../mods/twotoz_analog/bin/analog_view -> .../assets/rk_s2_hook_g3_1600_fm_quad.bin (an asset under tinkerglass) */
    char *bin_slash = strrchr(hook_path, '/');
    if (bin_slash) *bin_slash = 0;
    char *mod_slash = strrchr(hook_path, '/');
    if (!mod_slash || (size_t)(mod_slash - hook_path) + 64 >= sizeof hook_path) {
        if (logf) { sp_log(logf, "unexpected executable path"); fclose(logf); }
        return -1;
    }
    snprintf(mod_slash, sizeof hook_path - (size_t)(mod_slash - hook_path),
             "/assets/rk_s2_hook_g3_1600_fm_quad.bin");

    size_t hook_n = 0;
    uint8_t *hook = sp_slurp(logf, hook_path, SP_HOOK_MAX, &hook_n);
    if (!hook || hook_n < SP_HOOK_MIN) {
        free(hook);
        if (logf) { sp_log(logf, "invalid hook image %s (%zu B)", hook_path, hook_n); fclose(logf); }
        return -1;
    }
    hook_n = (hook_n + 3u) & ~(size_t)3u;
    sp_log(logf, "loading %s (%zu B)", hook_path, hook_n);

    if (sp_agent(logf, 0, 3000) < 0) {
        free(hook);
        (void)__system_property_set(SP_AGENT, "1");
        if (logf) fclose(logf);
        return -1;
    }

    int rc = -1;
    int fd = -1, tty = -1;
    char o[1024];

    if (sp_reset(logf, 2000) < 0) goto out;
    if ((fd = sp_usb_wait(0x2ca3, 0x0040, 8000)) < 0) { sp_log(logf, "no 2ca3:0040 after reset"); goto out; }
    if (sp_send_bootloader(logf, fd) < 0) { close(fd); fd = -1; goto out; }
    close(fd); fd = -1;

    if ((fd = sp_usb_wait(0x18d1, 0xd00d, 8000)) < 0) { sp_log(logf, "no LK fastboot 18d1:d00d"); goto out; }
    if ((tty = sp_console_open(logf)) < 0) goto out;
    for (int i = 0; i < 8; i++) {
        if (write(tty, "\r", 1) != 1) break;
        if (sp_console_read(tty, o, sizeof o, 300)) { rc = 0; break; }
    }
    if (rc < 0) { sp_log(logf, "no LK console prompt"); goto out; }
    rc = -1;

    if (sp_console(logf, tty, o, sizeof o, "mb 0x%x 0x57", SP_LK_AP) < 0) goto out;
    for (size_t i = 0; i < sizeof SP_STAGE / sizeof *SP_STAGE; i++) {
        if (sp_fb_file(logf, fd, SP_STAGE[i].part, SP_STAGE[i].file) < 0) goto out;
    }

    int known = sp_word_is(logf, tty, SP_START_SLOT, SP_START_WORD);
    for (size_t i = 0; known && i < SP_BAND4_N; i++)
        known = sp_word_is(logf, tty, SP_BAND4[i].addr, SP_BAND4[i].stock);
    if (!known) { sp_log(logf, "fingerprint mismatch; aborting hook load"); goto out; }

    if (sp_fb_send(logf, fd, NULL, hook, hook_n) < 0) goto out;
    if (sp_console(logf, tty, o, sizeof o, "mc 0x%x 0x%x 0x%x",
                   SP_DOWNLOAD, SP_HOOK_AT, (unsigned)(hook_n + 0xfffu) & ~0xfffu) < 0) goto out;
    for (size_t i = 0; i + 4 <= hook_n; i += (hook_n / 8u) & ~3u) {
        uint32_t w;
        memcpy(&w, hook + i, 4);
        if (!sp_word_is(logf, tty, SP_HOOK_AT + (uint32_t)i, w)) {
            sp_log(logf, "hook readback verify failed at +0x%zx", i);
            goto out;
        }
    }

    for (size_t i = 0; i < SP_BAND4_N; i++) {
        if (sp_set_word(logf, tty, SP_BAND4[i].addr, SP_BAND4[i].ours) < 0) goto out;
    }
    if (sp_set_word(logf, tty, SP_START_SLOT, SP_HOOK_AT | 1u) < 0 ||
        !sp_word_is(logf, tty, SP_START_SLOT, SP_HOOK_AT | 1u)) {
        sp_log(logf, "omc_slot patch failed");
        goto out;
    }
    for (size_t i = 0; i < sizeof SP_LK_DATA / sizeof *SP_LK_DATA; i++) {
        if (sp_console(logf, tty, o, sizeof o, "mb 0x%x 0x06", SP_LK_DATA[i]) < 0) goto out;
    }
    if (sp_fb_file(logf, fd, "modem-sparrow-dsp", SP_FW "dsp.img") < 0) goto out;

    close(tty); tty = -1;
    close(fd); fd = -1;

    if ((fd = sp_usb_wait(0x2ca3, 0x1020, 10000)) < 0) {
        sp_log(logf, "2ca3:1020 did not enumerate after hook boot");
        goto out;
    }
    close(fd); fd = -1;

    (void)sp_agent(logf, 1, 3000);

    {
        char band4_path[256];
        snprintf(band4_path, sizeof band4_path, "%s/band4", ipc_dir);
        if (sp_write_ipc_file(cfg_path, SP_G3_1600_CFG, sizeof SP_G3_1600_CFG) < 0 ||
            sp_write_ipc_file(band4_path, "expanded\n", 9) < 0) {
            sp_log(logf, "cannot write %s or band4", cfg_path);
            goto out;
        }
    }
    sp_log(logf, "Sparrow2 hooked & l1c.cfg ready");
    rc = 0;

out:
    if (tty >= 0) close(tty);
    if (fd >= 0) close(fd);
    free(hook);
    if (rc < 0) {
        /* Leave stock agent running so goggles do not stay without digital radio */
        char prior[sizeof sp_error];
        memcpy(prior, sp_error, sizeof prior);
        (void)sp_agent(logf, 1, 2000);
        memcpy(sp_error, prior, sizeof sp_error);
    }
    if (logf) fclose(logf);
    return rc;
}

#endif
