// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * usbvideo.c — a bridge's byte stream over tinkerglass' video interface (tg_usbvideo.h).
 *
 * The interface itself (FunctionFS function `tgv`: descriptors, ep0, the USB mode) belongs to
 * init and tg-usbd (docs/architecture.md, "USB mode"). The bridge only opens its two endpoint
 * files, ep1 (host to goggles) and ep2 (goggles to host), and pumps the byte stream between
 * them and a socketpair, so the protocol code sees the same kind of descriptor as for a TCP
 * client. Because tg-usbd holds ep0, there is no enable event: a session starts when the host
 * sends its first bytes and ends when the stream breaks or falls silent (the protocol reader's
 * timeout).
 *
 * FunctionFS lets several programs open the endpoint files, and two readers would split the
 * host's bytes between them: the lock makes the interface one program's.
 *
 * Based on the bulk transport of natartos PR #3 (Steffen Vogel); that one also created the
 * function and bound the gadget itself.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <linux/sockios.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "tg_usbvideo.h"
#include "tg_contract.h"

#ifndef TG_USB_FFS_DIR
#define TG_USB_FFS_DIR "/dev/usb-ffs/" TG_USB_FUNCTIONS_VIDEO
#endif
#define EP_OUT TG_USB_FFS_DIR "/ep1"      /* host to goggles (descriptor order in tg-usbd) */
#define EP_IN  TG_USB_FFS_DIR "/ep2"      /* goggles to host */
#define PUMP_BUF 65536
#ifndef TG_USBVIDEO_LOCK
#define TG_USBVIDEO_LOCK TG_PATH_RUN "/" TG_FILE_VIDEO_LOCK
#endif

static int g_server_fd = -1;              /* the protocol code's end */
static int g_pump_fd = -1;                /* the pumps' end */
static int g_ep_in = -1, g_ep_out = -1;
static pthread_t g_rx, g_tx;
static int g_started;
static atomic_int g_stop, g_rx_done, g_tx_done, g_tx_busy;
static atomic_ullong g_rx_reads, g_rx_bytes, g_rx_relayed;
static struct sigaction g_old_wake;
static int g_wake_installed;
static int g_lock = -1;                   /* run/video.lock, held while open */

static void wake_handler(int sig) { (void)sig; }

int bulk_ready(void) { return access(EP_OUT, F_OK) == 0 && access(EP_IN, F_OK) == 0; }

/* /proc/<pid>/stat field 22: the start time in clock ticks since boot; 0 when unknown or when the
 * process has exited (a zombie not yet reaped keeps its start time but holds nothing) */
static unsigned long long proc_start(int pid) {
    char p[40], st[512];
    snprintf(p, sizeof p, "/proc/%d/stat", pid);
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = read(fd, st, sizeof st - 1);
    close(fd);
    st[n > 0 ? n : 0] = 0;
    const char *f = strrchr(st, ')');      /* comm may hold spaces and parentheses */
    unsigned long long v = 0;
    char state = 0;
    if (!f || sscanf(f + 1, " %c %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %llu", &state, &v) != 2) return 0;
    return state == 'Z' || state == 'X' || state == 'x' ? 0 : v;
}

/* the file name of the program a process runs; -1 when unknown (gone, a zombie) */
static int exe_name(int pid, char *out, size_t n) {
    char p[40], path[256];
    snprintf(p, sizeof p, "/proc/%d/exe", pid);
    ssize_t r = readlink(p, path, sizeof path - 1);
    if (r <= 0) return -1;
    path[r] = 0;
    char *del = strstr(path, " (deleted)");  /* an install replaced the binary meanwhile */
    if (del) *del = 0;
    const char *base = strrchr(path, '/');
    snprintf(out, n, "%s", base ? base + 1 : path);
    return 0;
}

static int lock_take(const char *who, char *holder, size_t holder_n) {
    if (holder && holder_n) holder[0] = 0;
    int fd = open(TG_USBVIDEO_LOCK, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    if (flock(fd, LOCK_EX | LOCK_NB) < 0) {
        int e = errno == EWOULDBLOCK ? EBUSY : errno;
        if (holder && holder_n) {
            ssize_t n = pread(fd, holder, holder_n - 1, 0);
            holder[n > 0 ? n : 0] = 0;
            holder[strcspn(holder, "\n")] = 0;
            /* a holder that died without lock_release leaves its text until the next one writes its own */
            int pid = 0;
            unsigned long long start = 0;
            if (sscanf(holder, "%*s (pid %d, start %llu)", &pid, &start) != 2 || !start || proc_start(pid) != start)
                holder[0] = 0;
        }
        close(fd);
        errno = e;
        return -1;
    }
    char b[96];
    int n = snprintf(b, sizeof b, "%s (pid %d, start %llu)\n", who, (int)getpid(), proc_start((int)getpid()));
    /* without its text the holder could not be named or asked to exit by the next program */
    errno = 0;
    if (ftruncate(fd, 0) < 0 || pwrite(fd, b, (size_t)n, 0) != n) {
        int e = errno ? errno : EIO;
        close(fd);
        errno = e;
        return -1;
    }
    g_lock = fd;
    return 0;
}

static void lock_release(void) {
    if (g_lock < 0) return;
    (void)!ftruncate(g_lock, 0);
    close(g_lock);                        /* the flock goes with the last descriptor */
    g_lock = -1;
}

int bulk_signal_holder(const char *who, const char *holder, int sig) {
    char text[128], name[40], mine[256], its[256];
    int fd = open(TG_USBVIDEO_LOCK, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = pread(fd, text, sizeof text - 1, 0);
    close(fd);
    text[n > 0 ? n : 0] = 0;
    text[strcspn(text, "\n")] = 0;
    int pid = 0;
    unsigned long long start = 0;
    if ((holder && strcmp(text, holder)) ||
        sscanf(text, "%39s (pid %d, start %llu)", name, &pid, &start) != 3 || strcmp(name, who) ||
        pid <= 1 || pid == (int)getpid() || !start)
        return 0;
    /* A pidfd pins the process: checked after it is open, the identity cannot change before the
     * signal. Without pidfds (kernels before 5.3) nothing is sent: kill() after the checks could
     * still reach a reused pid, so that holder has to be closed by hand. */
    int pfd = (int)syscall(SYS_pidfd_open, pid, 0);
    if (pfd < 0) {
        if (errno == ENOSYS) vlog("no pidfd on this kernel: %s is not signalled", text);
        else vlog("pidfd_open for %s: %s; not signalled", text, strerror(errno));
        return 0;
    }
    int ok = proc_start(pid) == start && exe_name(pid, its, sizeof its) == 0 &&
             exe_name((int)getpid(), mine, sizeof mine) == 0 && !strcmp(its, mine);
    int sent = ok && syscall(SYS_pidfd_send_signal, pfd, sig, NULL, 0) == 0;
    if (ok && !sent) vlog("pidfd_send_signal to %s: %s", text, strerror(errno));
    close(pfd);
    return sent;
}

void bulk_log_diagnostics(void) {
    vlog("bulk: OUT totals: reads=%llu usb_bytes=%llu relayed_bytes=%llu",
         (unsigned long long)atomic_load(&g_rx_reads), (unsigned long long)atomic_load(&g_rx_bytes),
         (unsigned long long)atomic_load(&g_rx_relayed));
}

static void stop_pumps(void) {
    atomic_store(&g_stop, 1);
    if (g_pump_fd >= 0) shutdown(g_pump_fd, SHUT_RDWR);   /* the protocol side sees EOF */
}

static int poll_ready(int fd, short events) {
    struct pollfd p = { .fd = fd, .events = events };
    int r;
    do { r = poll(&p, 1, 100); } while (r < 0 && errno == EINTR && !atomic_load(&g_stop));
    if (r <= 0) return r;
    if (p.revents & events) return 1;
    if (p.revents & (POLLERR | POLLHUP | POLLNVAL)) { errno = EIO; return -1; }
    return 0;
}

static int write_socket_all(int fd, const unsigned char *buf, size_t size) {
    size_t off = 0;
    while (off < size && !atomic_load(&g_stop)) {
        int ready = poll_ready(fd, POLLOUT);
        if (ready < 0) return -1;
        if (!ready) continue;
        ssize_t n = send(fd, buf + off, size - off, MSG_NOSIGNAL);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n <= 0) return -1;
        off += (size_t)n;
    }
    return off == size ? 0 : -1;
}

static int write_endpoint_all(int fd, const unsigned char *buf, size_t size) {
    size_t off = 0;
    while (off < size && !atomic_load(&g_stop)) {
        ssize_t n = write(fd, buf + off, size - off);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n <= 0) return -1;
        off += (size_t)n;
    }
    return off == size ? 0 : -1;
}

/* host to goggles: the blocking read waits until the host has configured the interface */
static void *rx_pump(void *unused) {
    (void)unused;
    static unsigned char buf[PUMP_BUF];
    while (!atomic_load(&g_stop)) {
        ssize_t n = read(g_ep_out, buf, sizeof buf);
        if (n < 0 && errno == EINTR && !atomic_load(&g_stop)) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n < 0) {
            if (!atomic_load(&g_stop)) vlog("bulk: OUT endpoint read failed (%s)", strerror(errno));
            break;
        }
        if (n == 0) continue;                    /* a zero-length packet is not an end of stream */
        atomic_fetch_add(&g_rx_reads, 1);
        atomic_fetch_add(&g_rx_bytes, (unsigned long long)n);
        if (write_socket_all(g_pump_fd, buf, (size_t)n) < 0) break;
        atomic_fetch_add(&g_rx_relayed, (unsigned long long)n);
    }
    stop_pumps();
    atomic_store(&g_rx_done, 1);
    return NULL;
}

/* goggles to host */
static void *tx_pump(void *unused) {
    (void)unused;
    static unsigned char buf[PUMP_BUF];
    while (!atomic_load(&g_stop)) {
        int ready = poll_ready(g_pump_fd, POLLIN);
        if (ready < 0) break;
        if (!ready) continue;
        atomic_store(&g_tx_busy, 1);             /* before the recv: bulk_drain reads the queue first */
        ssize_t n = recv(g_pump_fd, buf, sizeof buf, 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) { atomic_store(&g_tx_busy, 0); continue; }
        if (n <= 0) break;
        if (write_endpoint_all(g_ep_in, buf, (size_t)n) < 0) {
            if (!atomic_load(&g_stop)) vlog("bulk: IN endpoint write failed (%s)", strerror(errno));
            break;
        }
        atomic_store(&g_tx_busy, 0);
    }
    stop_pumps();
    atomic_store(&g_tx_done, 1);
    return NULL;
}

int bulk_open(const char *who, char *holder, size_t holder_n) {
    if (g_server_fd >= 0) return g_server_fd;
    if (lock_take(who, holder, holder_n) < 0) return -1;
    struct sigaction wake = {0};
    wake.sa_handler = wake_handler;                  /* wakes a pump blocked in the endpoint */
    sigemptyset(&wake.sa_mask);
    if (sigaction(SIGUSR1, &wake, &g_old_wake) < 0) { int e = errno; lock_release(); errno = e; return -1; }
    g_wake_installed = 1;

    int pair[2] = { -1, -1 };
    g_ep_out = open(EP_OUT, O_RDONLY | O_CLOEXEC);
    g_ep_in = g_ep_out < 0 ? -1 : open(EP_IN, O_WRONLY | O_CLOEXEC);
    if (g_ep_in < 0 || socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) < 0) goto fail;
    int flags = fcntl(pair[1], F_GETFL);
    if (flags < 0 || fcntl(pair[1], F_SETFL, flags | O_NONBLOCK) < 0) goto fail;
    g_server_fd = pair[0];
    g_pump_fd = pair[1];
    atomic_store(&g_stop, 0);
    atomic_store(&g_rx_done, 0);
    atomic_store(&g_tx_done, 0);
    atomic_store(&g_tx_busy, 0);
    g_started = 0;
    if (pthread_create(&g_rx, NULL, rx_pump, NULL) != 0) { bulk_close(); return -1; }
    g_started |= 1;
    if (pthread_create(&g_tx, NULL, tx_pump, NULL) != 0) { bulk_close(); return -1; }
    g_started |= 2;
    return g_server_fd;

fail:;
    int saved = errno;
    for (int i = 0; i < 2; i++) if (pair[i] >= 0) close(pair[i]);
    if (g_ep_out >= 0) close(g_ep_out);
    if (g_ep_in >= 0) close(g_ep_in);
    g_ep_out = g_ep_in = -1;
    sigaction(SIGUSR1, &g_old_wake, NULL);
    g_wake_installed = 0;
    lock_release();
    errno = saved;
    return -1;
}

int bulk_drain(int ms) {
    for (int waited = 0; g_pump_fd >= 0; waited += 5) {
        int queued = 0;
        if (ioctl(g_pump_fd, SIOCINQ, &queued) < 0) return -1;
        if (!queued && !atomic_load(&g_tx_busy)) return 0;
        if (atomic_load(&g_stop) || waited >= ms) break;
        usleep(5000);
    }
    return -1;
}

void bulk_close(void) {
    if (g_server_fd < 0 && g_pump_fd < 0) { lock_release(); return; }
    stop_pumps();
    while (((g_started & 1) && !atomic_load(&g_rx_done)) || ((g_started & 2) && !atomic_load(&g_tx_done))) {
        if ((g_started & 1) && !atomic_load(&g_rx_done)) pthread_kill(g_rx, SIGUSR1);
        if ((g_started & 2) && !atomic_load(&g_tx_done)) pthread_kill(g_tx, SIGUSR1);
        usleep(10000);
    }
    if (g_started & 1) pthread_join(g_rx, NULL);
    if (g_started & 2) pthread_join(g_tx, NULL);
    g_started = 0;
    if (g_server_fd >= 0) close(g_server_fd);
    if (g_pump_fd >= 0) close(g_pump_fd);
    if (g_ep_in >= 0) close(g_ep_in);
    if (g_ep_out >= 0) close(g_ep_out);
    g_server_fd = g_pump_fd = g_ep_in = g_ep_out = -1;
    if (g_wake_installed) { sigaction(SIGUSR1, &g_old_wake, NULL); g_wake_installed = 0; }
    lock_release();
}
