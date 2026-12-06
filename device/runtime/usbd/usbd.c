/*
 * tg-usbd: holds ep0 of tinkerglass' own USB functions. EXPERIMENTAL.
 *
 * Three FunctionFS functions, one interface each (Windows' composite driver
 * fails with code 10 on a function with several interfaces): control 0,
 * control 1 and video. The two control interfaces are identical and speak the
 * same protocol; by convention control 0 is the web app's (or tg's) and
 * control 1 the PC app's, so both can be connected at once. Video is the
 * only interface with a different purpose. init creates and mounts them and starts
 * this service (boot.rc, property dji.tinkerglass.usb); tgd switches the USB
 * mode once the endpoints exist. This process only writes the descriptors and
 * drains ep0 events; the data endpoints (ep1 OUT, ep2 IN) belong to whoever
 * serves that role. It outlives sessions (tgd's stop leaves it alone). If it
 * exits, the functions pause (mounted no_disconnect) and init starts it again;
 * the restart's reopen of ep0 makes the kernel unbind the gadget, so a
 * restarted tg-usbd binds the mode again (about 2 s without USB, ADB too).
 *
 * It holds the version lock of the version it runs from and names that version
 * in run/usbd.lock (tgd prunes a version only when nothing holds its lock). When
 * an install makes another version current, it executes that version's tg-usbd
 * with the open ep0 files (`--adopt`): no restart, USB stays up, and nothing
 * runs from the old version any more.
 *
 * Descriptor notes for this kernel (5.4 Android): the MS OS descriptor flag is
 * bit 4 (bit 3 is SuperSpeedPlus); one interface per function; endpoint
 * numbers differ per direction, as in DJI's own bulk functions.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include "tgc.h"
#include "tg_contract.h"

#define FFS_DESCS_MAGIC_V2 3
#define FFS_STRINGS_MAGIC 2
#define FFS_HAS_FS 1
#define FFS_HAS_HS 2
#define FFS_HAS_SS 4
#define FFS_HAS_MS_OS 16          /* bit 3 is SuperSpeedPlus on this kernel */
#define FFS_EVENT_SIZE 12         /* struct usb_functionfs_event */
#define FFS_EVENT_SETUP 4


struct role { const char *name, *label; uint8_t protocol; };
static const struct role ROLES[] = {
    { TG_USB_FUNCTIONS_CONTROL0, "tinkerglass control 0", TG_USB_PROTOCOLS_CONTROL0 },   /* usually the web app */
    { TG_USB_FUNCTIONS_CONTROL1, "tinkerglass control 1", TG_USB_PROTOCOLS_CONTROL1 },   /* usually the PC app */
    { TG_USB_FUNCTIONS_VIDEO, "tinkerglass video", TG_USB_PROTOCOLS_VIDEO },
};
#define NROLES (int)(sizeof ROLES / sizeof ROLES[0])

struct buf { uint8_t b[512]; size_t n; };
static void put(struct buf *o, const void *p, size_t n) { memcpy(o->b + o->n, p, n); o->n += n; }
static void u8(struct buf *o, uint8_t v) { put(o, &v, 1); }
static void le16(struct buf *o, uint16_t v) { u8(o, v & 0xff); u8(o, v >> 8); }
static void le32(struct buf *o, uint32_t v) { le16(o, v & 0xffff); le16(o, v >> 16); }

/* interface ff/54/<protocol>, ep 0x01 OUT + 0x82 IN, bulk; SS adds companions */
static void speed(struct buf *o, uint8_t protocol, uint16_t mps, int ss) {
    const uint8_t intf[9] = { 9, 4, 0, 0, 2, 0xff, 0x54, protocol, 1 };
    put(o, intf, sizeof intf);
    const uint8_t addrs[2] = { 0x01, 0x82 };
    for (int i = 0; i < 2; i++) {
        u8(o, 7); u8(o, 5); u8(o, addrs[i]); u8(o, 2); le16(o, mps); u8(o, 0);
        if (ss) { u8(o, 6); u8(o, 0x30); u8(o, 0); u8(o, 0); le16(o, 0); }
    }
}

static void descriptors(struct buf *o, uint8_t protocol) {
    struct buf body = { .n = 0 };
    le32(&body, 3); le32(&body, 3); le32(&body, 5); le32(&body, 2);   /* fs, hs, ss, os counts */
    speed(&body, protocol, 64, 0);
    speed(&body, protocol, 512, 0);
    speed(&body, protocol, 1024, 1);
    /* MS OS 1.0 extended compat id: interface 0 -> WINUSB */
    u8(&body, 0); le32(&body, 11 + 24); le16(&body, 1); le16(&body, 4); le16(&body, 1);
    u8(&body, 0); u8(&body, 1); put(&body, "WINUSB\0\0", 8);
    for (int i = 0; i < 14; i++) u8(&body, 0);
    /* extended property DeviceInterfaceGUID (ASCII; the kernel sends UTF-16) */
    const char name[] = "DeviceInterfaceGUID", guid[] = TG_USB_MODE_GUID;   /* one GUID, registered per interface */
    uint32_t prop = 14 + sizeof name + sizeof guid;
    u8(&body, 0); le32(&body, 11 + prop); le16(&body, 1); le16(&body, 5); le16(&body, 1);
    le32(&body, prop); le32(&body, 1); le16(&body, sizeof name); put(&body, name, sizeof name);
    le32(&body, sizeof guid); put(&body, guid, sizeof guid);
    o->n = 0;
    le32(o, FFS_DESCS_MAGIC_V2); le32(o, 12 + body.n);
    le32(o, FFS_HAS_FS | FFS_HAS_HS | FFS_HAS_SS | FFS_HAS_MS_OS);
    put(o, body.b, body.n);
}

static void strings(struct buf *o, const char *label) {
    o->n = 0;
    size_t sl = strlen(label) + 1;
    le32(o, FFS_STRINGS_MAGIC); le32(o, 16 + 2 + sl); le32(o, 1); le32(o, 1);
    le16(o, 0x0409); put(o, label, sl);
}

/* After a restart in our mode: reopening ep0 resets the function, and the kernel then unregisters
 * the whole gadget (UDC empty) a moment later. Bring the mode back the way DJI switches modes.
 * At the first start of a boot sys.usb.config is still DJI's mode; tgd switches then. */
static void rebind_after_restart(void) {
    char cfg[PROP_VALUE_MAX] = "";
    __system_property_get("sys.usb.config", cfg);
    if (strcmp(cfg, TG_USB_CONFIG_MODE)) return;
    for (int t = 0; t < 30; t++) {
        usleep(100 * 1000);
        char udc[64] = "";
        if (tgc_read("/sys/kernel/config/usb_gadget/g1/UDC", udc, sizeof udc) < 0) return;
        if (udc[0] && udc[0] != '\n') continue;
        tgc_log('W', "usbd", "restarted in the USB mode and the gadget came unbound: binding it again");
        __system_property_set("sys.usb.config", "none");
        usleep(1000 * 1000);
        __system_property_set("sys.usb.config", TG_USB_CONFIG_MODE);
        return;
    }
}

static char g_version[128];   /* the version dir this tg-usbd runs from, "" if unknown */

/* The version lock, and run/usbd.lock naming the version (held for the life of the process,
 * closed by exec). Without them tgd keeps every pruned version until a restart. The lock wait
 * is blocking: tgd holds the file for a moment while it reads it, and only one tg-usbd exists. */
static void hold_locks(void) {
    char p[TGC_PATH_MAX];
    if (tgc_self_version(g_version, sizeof g_version) < 0) { g_version[0] = 0; return; }
    tgc_join(p, sizeof p, TG_PATH_RUN, TG_FILE_USBD_LOCK);
    int lk = open(p, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (lk < 0 || flock(lk, LOCK_EX) < 0 || ftruncate(lk, 0) < 0 || tgc_version_hold(g_version, 0) < 0) {
        tgc_log('W', "usbd", "cannot hold the locks of %s: %s", g_version, strerror(errno));
        return;
    }
    char line[160];
    snprintf(line, sizeof line, "%s\n", g_version);
    (void)!pwrite(lk, line, strlen(line), 0);
}

/* Another version is current: run its tg-usbd with our ep0 files (only one that takes them,
 * see TGC_HANDOVER). Returns when it cannot; that version is not tried again. */
static void follow_current(struct pollfd *fds) {
    static char tried[128];
    char cur[TGC_PATH_MAX], target[128], p[TGC_PATH_MAX], mark[16];
    tgc_path(cur, sizeof cur, TG_PATH_CURRENT);
    ssize_t r = readlink(cur, target, sizeof target - 1);
    if (r <= 0 || !g_version[0]) return;
    target[r] = 0;
    if (!strcmp(target, g_version) || !strcmp(target, tried)) return;
    snprintf(tried, sizeof tried, "%s", target);
    snprintf(p, sizeof p, "%s/%s/%s", TG_PATH_VENDOR_ROOT, target, TG_FILE_HANDOVER);
    if (tgc_read(p, mark, sizeof mark) <= 0 || atoi(mark) < TGC_HANDOVER) {
        tgc_log('I', "usbd", "%s is current, but its tg-usbd cannot take over; staying on %s", target, g_version);
        return;
    }
    snprintf(p, sizeof p, "%s/%s/%s", TG_PATH_VENDOR_ROOT, target, TG_FILE_USBD);
    char a[NROLES][12], *args[NROLES + 3];
    args[0] = p;
    args[1] = "--adopt";
    for (int i = 0; i < NROLES; i++) {
        snprintf(a[i], sizeof a[i], "%d", fds[i].fd);
        args[i + 2] = a[i];
        fcntl(fds[i].fd, F_SETFD, 0);
    }
    args[NROLES + 2] = NULL;
    tgc_log('I', "usbd", "handing over to %s", target);
    execv(p, args);
    tgc_log('W', "usbd", "cannot run %s: %s; staying on %s", p, strerror(errno), g_version);
    for (int i = 0; i < NROLES; i++) fcntl(fds[i].fd, F_SETFD, FD_CLOEXEC);
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "--dump")) {      /* --dump <role 0..2>: descriptors, then strings */
        int i = argv[2][0] - '0';
        if (i < 0 || i >= NROLES) return 2;
        struct buf d, s;
        descriptors(&d, ROLES[i].protocol);
        strings(&s, ROLES[i].label);
        return write(1, d.b, d.n) == (ssize_t)d.n && write(1, s.b, s.n) == (ssize_t)s.n ? 0 : 1;
    }
    struct pollfd fds[NROLES];
    int adopt = argc >= 2 && !strcmp(argv[1], "--adopt");   /* --adopt <ep0 fd>...: from follow_current */
    if (adopt && argc != NROLES + 2) { tgc_log('E', "usbd", "--adopt: %d descriptors given, %d expected", argc - 2, NROLES); return 2; }
    for (int i = 0; i < NROLES; i++) {
        if (adopt) {
            int fd = atoi(argv[i + 2]);
            if (fd < 3 || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) { tgc_log('E', "usbd", "--adopt: bad fd %s", argv[i + 2]); return 1; }
            fds[i] = (struct pollfd){ .fd = fd, .events = POLLIN };
            continue;
        }
        char p[96];
        snprintf(p, sizeof p, "/dev/usb-ffs/%s/ep0", ROLES[i].name);
        int fd = open(p, O_RDWR | O_CLOEXEC);
        if (fd < 0) { tgc_log('E', "usbd", "%s: %s", p, strerror(errno)); return 1; }
        struct buf d, s;
        descriptors(&d, ROLES[i].protocol);
        strings(&s, ROLES[i].label);
        if (write(fd, d.b, d.n) != (ssize_t)d.n) { tgc_log('E', "usbd", "%s: descriptors: %s", ROLES[i].name, strerror(errno)); return 1; }
        if (write(fd, s.b, s.n) != (ssize_t)s.n) { tgc_log('E', "usbd", "%s: strings: %s", ROLES[i].name, strerror(errno)); return 1; }
        fds[i] = (struct pollfd){ .fd = fd, .events = POLLIN };
    }
    hold_locks();
    if (adopt) {
        tgc_log('I', "usbd", "took over the functions (%s)", g_version);
    } else {
        tgc_log('I', "usbd", "functions ready: control 0, control 1, video");
        rebind_after_restart();
    }
    int64_t checked = tgc_mono_ms();
    for (;;) {
        if (tgc_mono_ms() - checked >= TG_LIMIT_USBD_FOLLOW_MS) {
            checked = tgc_mono_ms();
            follow_current(fds);
        }
        int n = poll(fds, NROLES, TG_LIMIT_USBD_FOLLOW_MS);
        if (n == 0) continue;
        if (n < 0) { if (errno == EINTR) continue; tgc_log('E', "usbd", "poll: %s", strerror(errno)); return 1; }
        for (int i = 0; i < NROLES; i++) {
            if (!(fds[i].revents & POLLIN)) continue;
            uint8_t ev[FFS_EVENT_SIZE * 4];
            ssize_t r = read(fds[i].fd, ev, sizeof ev);
            if (r < 0) { if (errno == EINTR || errno == EAGAIN) continue; tgc_log('E', "usbd", "%s: ep0: %s", ROLES[i].name, strerror(errno)); return 1; }
            for (ssize_t k = 0; k + FFS_EVENT_SIZE <= r; k += FFS_EVENT_SIZE) {
                if (ev[k + 8] != FFS_EVENT_SETUP) continue;
                /* no class/vendor requests are defined: stall (I/O in the wrong direction) */
                uint8_t dummy;
                if (ev[k] & 0x80) (void)!read(fds[i].fd, &dummy, 0);
                else (void)!write(fds[i].fd, &dummy, 0);
            }
        }
    }
}
