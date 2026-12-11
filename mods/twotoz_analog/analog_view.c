// SPDX-License-Identifier: AGPL-3.0-or-later
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "analog_conf.h"
#include "rk_canvas.h"
#include "tg_ui.h"
#include "sparrow_load.h"
#include "stock_recovery.h"
#include "video0_plane.h"
#include "video0_beam.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __aarch64__
#include <arm_neon.h>
#endif

/* Newer UI runtimes can wait for keys and a frame together. Older Recked Mod
 * Loader SDKs still provide bounded key polling. */
extern int tg_ui_key_or_fd(tg_ui *ui, int timeout_ms, int fd) __attribute__((weak));

#ifndef RK_ANALOG_IPC
#define RK_ANALOG_IPC "/dev/recked-analog"
#endif

#define ANALOG_CANVAS RK_ANALOG_IPC "/sdr-canvas.bin"
#define ANALOG_STATUS RK_ANALOG_IPC "/analog.status"
#define ANALOG_CONFIG RK_ANALOG_IPC "/l1c.cfg"
#define ANALOG_LOG RK_ANALOG_IPC "/rk_analogd.log"

enum {
    WIDTH = RK_CANVAS_WIDTH,
    HEIGHT = RK_CANVAS_HEIGHT,
    PIXELS = WIDTH * HEIGHT,
    MODE_ANALOG = 1,
    MODE_SCANNING = 2,
    STALE_NS = 1500000000,
    ACCESS_DENIED = -2,
};

static struct rk_canvas_frame file_frame;
static const struct rk_nv12_frame *native_frame;
static struct rk_canvas_shared *shared_canvas;
static int canvas_event = -1;
static uint32_t shared_sequence;
_Static_assert(sizeof(file_frame) == (16 + PIXELS) * sizeof(uint32_t), "OSDR layout");

static uint8_t nv12[PIXELS * 3 / 2];

/* The receiver OSD, drawn by us from the daemon's rk_osd_state (the daemon never draws into a
 * published field). Rebuilt only when the values change. */
static struct rk_osd_state osd_state;
static struct rk_osd_raster osd_raster;
static int osd_ready;

static void update_osd(void)
{
    if (!shared_canvas) {
        osd_ready = 0;
        v0_osd = NULL;
        return;
    }
    struct rk_osd_state next;
    if (rk_osd_read(&shared_canvas->osd, &next) && (next.flags & RK_OSD_VALID)) {
        size_t skip = offsetof(struct rk_osd_state, flags);
        if (!osd_ready || memcmp((const char *)&next + skip, (const char *)&osd_state + skip,
                                 sizeof(next) - skip) != 0) {
            osd_state = next;
            rk_osd_rasterize(&osd_state, &osd_raster);
            osd_ready = 1;
        }
    }
    v0_osd = osd_ready ? &osd_raster : NULL;
}

/* The OSD on a native-height NV12 copy in cached memory (the rk_ui fallback path). */
static void compose_osd_native(uint8_t *luma, uint8_t *chroma, unsigned height)
{
    if (!v0_osd || !height) return;
    for (unsigned y = 0; y < height; y++)
        rk_osd_compose_y(v0_osd, (2u * y + 1u) * RK_OSD_H / (2u * height), luma + y * WIDTH);
    for (unsigned y = 0; y < height / 2u; y++)
        rk_osd_compose_uv(v0_osd, (2u * y + 1u) * RK_OSD_H / height, chroma + y * WIDTH);
}

static int fresh(const struct stat *st, int64_t limit_ns)
{
    struct timespec now;
    if (clock_gettime(CLOCK_REALTIME, &now) < 0)
        return 0;
    int64_t age = ((int64_t)now.tv_sec - st->st_mtim.tv_sec) * 1000000000LL
        + now.tv_nsec - st->st_mtim.tv_nsec;
    return age <= limit_ns && age >= -limit_ns;
}

static int file_error(void)
{
    return errno == EACCES || errno == EPERM ? ACCESS_DENIED : -1;
}

static void close_shared_canvas(void)
{
    if (shared_canvas) {
        munmap(shared_canvas, sizeof(*shared_canvas));
        shared_canvas = NULL;
    }
    if (canvas_event >= 0) close(canvas_event);
    canvas_event = -1;
    shared_sequence = 0;
    native_frame = NULL;
    osd_ready = 0;
    v0_osd = NULL;
}

static int open_shared_canvas(void)
{
    char tmp[] = RK_ANALOG_IPC "/.canvas-XXXXXX";
    int fd = mkstemp(tmp);
    if (fd < 0) return -1;
    if (unlink(tmp) < 0 || ftruncate(fd, sizeof(*shared_canvas)) < 0) {
        close(fd);
        return -1;
    }
    void *map = mmap(NULL, sizeof(*shared_canvas), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        close(fd);
        return -1;
    }
    shared_canvas = map;
    canvas_event = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (canvas_event < 0) {
        close_shared_canvas();
        close(fd);
        return -1;
    }
    return fd;
}

/* Watch the directory because each canvas is published with an atomic rename. */
static int watch_canvas(void)
{
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0)
        return -1;
    if (inotify_add_watch(fd, RK_ANALOG_IPC, IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void drain_canvas_watch(int *fd)
{
    _Alignas(struct inotify_event) char events[4096];
    ssize_t n = read(*fd, events, sizeof(events));
    if (n < 0 && (errno == EAGAIN || errno == EINTR))
        return;
    if (n > 0) {
        for (size_t i = 0; i + sizeof(struct inotify_event) <= (size_t)n;) {
            const struct inotify_event *event = (const struct inotify_event *)(events + i);
            if (event->mask & (IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF)) {
                close(*fd);
                *fd = -1;
                return;
            }
            i += sizeof(*event) + event->len;
        }
        return;
    }
    close(*fd);
    *fd = -1;
}

static int read_canvas(struct stat *shown)
{
    native_frame = NULL;
    if (shared_canvas) {
        uint64_t wake;
        (void)read(canvas_event, &wake, sizeof(wake));
        rk_canvas_unpin(shared_canvas);
        struct rk_nv12_frame *latest = rk_canvas_pin(shared_canvas);
        if (latest) {
            struct timespec now = {0};
            clock_gettime(CLOCK_MONOTONIC, &now);
            uint64_t age = (uint64_t)now.tv_sec * 1000u + now.tv_nsec / 1000000u - latest->hdr.published_ms;
            int result = -1;
            if (age <= STALE_NS / 1000000u && latest->hdr.magic == RK_NV12_MAGIC &&
                latest->hdr.w == WIDTH && rk_canvas_valid_height(latest->hdr.h) &&
                (latest->hdr.mode == MODE_ANALOG || latest->hdr.mode == MODE_SCANNING)) {
                if (latest->hdr.seq != shared_sequence) {
                    shared_sequence = latest->hdr.seq;
                    native_frame = latest;
                    return 1;
                }
                result = 0;
            }
            rk_canvas_unpin(shared_canvas);
            return result;
        }
    }
    // The writer renames each completed frame. Check and read the same open inode.
    int fd = open(ANALOG_CANVAS, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return file_error();

    struct stat st;
    int result = -1;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size != sizeof(file_frame) ||
        !fresh(&st, STALE_NS))
        goto done;

    if (shown->st_ino == st.st_ino &&
        shown->st_mtim.tv_sec == st.st_mtim.tv_sec &&
        shown->st_mtim.tv_nsec == st.st_mtim.tv_nsec) {
        result = 0;
        goto done;
    }

    if (pread(fd, &file_frame, sizeof(file_frame), 0) != sizeof(file_frame) ||
        file_frame.hdr.magic != RK_CANVAS_MAGIC || file_frame.hdr.w != WIDTH || file_frame.hdr.h != HEIGHT ||
        (file_frame.hdr.mode != MODE_ANALOG && file_frame.hdr.mode != MODE_SCANNING))
        goto done;

    *shown = st;
    result = 1;

done:
    close(fd);
    return result;
}

enum demod_choice { DEMOD_MISSING, DEMOD_DEFAULT, DEMOD_CLASSIC, DEMOD_CLASSIC_FALLBACK, DEMOD_QUADVERSITY, DEMOD_UNAVAILABLE };

static int receiver_mode(enum demod_choice *choice, int *tune_error)
{
    int fd = open(ANALOG_STATUS, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return file_error();

    struct stat st;
    char line[256];
    ssize_t n = -1;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && fresh(&st, 4000000000LL))
        n = read(fd, line, sizeof(line) - 1);
    close(fd);
    if (n <= 0)
        return -1;

    line[n] = '\0';
    if (tune_error) *tune_error = rk_kv_int(line, "tune_error", 0);
    if (strstr(line, "\ndemod=classic\n"))
        *choice = DEMOD_CLASSIC;
    else if (strstr(line, "\ndemod=classic-fallback\n"))
        *choice = DEMOD_CLASSIC_FALLBACK;
    else if (strstr(line, "\ndemod=quadversity\n"))
        *choice = DEMOD_QUADVERSITY;
    else if (strstr(line, "\ndemod=default\n"))
        *choice = DEMOD_DEFAULT;
    else if (strstr(line, "\ndemod=unavailable\n"))
        *choice = DEMOD_UNAVAILABLE;
    if (strncmp(line, "mode=analog\n", sizeof("mode=analog\n") - 1) == 0)
        return MODE_ANALOG;
    if (strncmp(line, "mode=scanning\n", sizeof("mode=scanning\n") - 1) == 0)
        return MODE_SCANNING;
    return strncmp(line, "mode=digital\n", sizeof("mode=digital\n") - 1) == 0 ? 0 : -1;
}

static char receiver_error[192];

static int request_receiver(const char *command)
{
    const char *step;
    int rc = rk_queue_receiver_command(RK_ANALOG_IPC, command, &step);
    if (rc < 0) {
        rk_command_error(receiver_error, sizeof receiver_error, "Receiver command", step, rc);
        fprintf(stderr, "%s\n", receiver_error);
    }
    return rc;
}

struct menu_start {
    pid_t pid;
    time_t started;
    int tune_sent;
    time_t tune_sent_at;
    time_t frame_wait_since;
    time_t demod_sent_at;
    int demod_ready;
    int exited;
    int owns_receiver;
    int scan_only;
    int failure;
};

static volatile sig_atomic_t g_stop_sig;
static void write_view_status(const char *state, const char *msg);
static int stop_requested(void);
static int stop_peek(void)
{
    char p[256];
    rk_run_dir_path(p, sizeof p, "stop.req");
    return g_stop_sig != 0 || access(p, F_OK) == 0;
}

static pid_t start_installed_receiver(struct menu_start *start)
{
    struct stat ipc, daemon, config;
    char daemon_path[512];
    ssize_t n = readlink("/proc/self/exe", daemon_path, sizeof(daemon_path) - 1);
    if (n <= 0 || (size_t)n == sizeof(daemon_path) - 1) {
        snprintf(receiver_error, sizeof receiver_error, "Receiver path unavailable (errno %d).", n < 0 ? errno : ENAMETOOLONG);
        return -1;
    }
    daemon_path[n] = '\0';
    char *name = strrchr(daemon_path, '/');
    if (!name || (size_t)(name - daemon_path) + sizeof("/rk_analogd") > sizeof(daemon_path)) {
        snprintf(receiver_error, sizeof receiver_error, "Invalid receiver executable path.");
        return -1;
    }
    memcpy(name, "/rk_analogd", sizeof("/rk_analogd"));
    uid_t owner = geteuid();
    if (lstat(daemon_path, &daemon) < 0) {
        snprintf(receiver_error, sizeof receiver_error, "rk_analogd unavailable (errno %d).", errno);
        return -1;
    }
    if (!S_ISREG(daemon.st_mode) || (daemon.st_uid != 0 && daemon.st_uid != owner) ||
        (daemon.st_mode & 0022) || !(daemon.st_mode & S_IXUSR)) {
        snprintf(receiver_error, sizeof receiver_error, "Invalid rk_analogd ownership or permissions.");
        return -1;
    }
    if (lstat(RK_ANALOG_IPC, &ipc) < 0 || !S_ISDIR(ipc.st_mode) ||
        lstat(ANALOG_CONFIG, &config) < 0 || !S_ISREG(config.st_mode) ||
        config.st_size != sizeof SP_G3_1600_CFG) {
        write_view_status("starting", "Loading Sparrow2 analog firmware...");
        if (sparrow_prepare_on_device(RK_ANALOG_IPC, ANALOG_CONFIG, ANALOG_LOG) < 0) {
            snprintf(receiver_error, sizeof receiver_error, "Sparrow2 load failed. %s",
                     *sp_error ? sp_error : "See rk_analogd.log.");
            return -1;
        }
        start->owns_receiver = 1;
    }
    if (lstat(RK_ANALOG_IPC, &ipc) < 0 || !S_ISDIR(ipc.st_mode) ||
        ipc.st_uid != owner || (ipc.st_mode & 0777) != 0700) {
        snprintf(receiver_error, sizeof receiver_error, "Receiver folder unavailable or permissions invalid.");
        return -1;
    }
    if (lstat(ANALOG_CONFIG, &config) < 0 || !S_ISREG(config.st_mode) ||
        config.st_uid != owner || config.st_size != sizeof SP_G3_1600_CFG) {
        snprintf(receiver_error, sizeof receiver_error, "Missing or invalid Sparrow2 configuration.");
        return -1;
    }

    int log = open(ANALOG_LOG, O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (log < 0) {
        snprintf(receiver_error, sizeof receiver_error, "Receiver log unavailable (errno %d).", errno);
        return -1;
    }
    int canvas_fd = open_shared_canvas();
    char canvas_arg[16], event_arg[16];
    if (canvas_fd >= 0) {
        snprintf(canvas_arg, sizeof(canvas_arg), "%d", canvas_fd);
        snprintf(event_arg, sizeof(event_arg), "%d", canvas_event);
    }
    pid_t pid = fork();
    if (pid == 0) {
        if (dup2(log, STDOUT_FILENO) < 0 || dup2(log, STDERR_FILENO) < 0)
            _exit(126);
        if (log > STDERR_FILENO)
            close(log);
        if (canvas_fd >= 0 && fcntl(canvas_fd, F_SETFD, 0) == 0 && fcntl(canvas_event, F_SETFD, 0) == 0)
            execl(daemon_path, "rk_analogd", "--ipc", RK_ANALOG_IPC, "--live",
                  "--canvas-fd", canvas_arg, "--canvas-event", event_arg, (char *)NULL);
        execl(daemon_path, "rk_analogd", "--ipc", RK_ANALOG_IPC, "--live", (char *)NULL);
        dprintf(STDERR_FILENO, "exec rk_analogd failed (errno %d)\n", errno);
        _exit(127);
    }
    if (canvas_fd >= 0) close(canvas_fd);
    if (pid < 0) close_shared_canvas();
    if (pid < 0) snprintf(receiver_error, sizeof receiver_error, "Cannot start rk_analogd (fork errno %d).", errno);
    close(log);
    return pid;
}

/* Poll only our child. A reaped PID must never be signalled. */
static int receiver_running(struct menu_start *start)
{
    if (start->pid <= 0)
        return 0;
    pid_t pid;
    int status;
    do {
        pid = waitpid(start->pid, &status, WNOHANG);
    } while (pid < 0 && errno == EINTR);
    if (pid == 0)
        return 1;
    if (pid > 0 && WIFEXITED(status))
        snprintf(receiver_error, sizeof receiver_error, "rk_analogd exited (%d). See rk_analogd.log.", WEXITSTATUS(status));
    else if (pid > 0 && WIFSIGNALED(status))
        snprintf(receiver_error, sizeof receiver_error, "rk_analogd stopped (signal %d). See rk_analogd.log.", WTERMSIG(status));
    else
        snprintf(receiver_error, sizeof receiver_error, "Cannot track rk_analogd (waitpid errno %d).", errno);
    start->pid = 0;
    start->exited = 1;
    return 0;
}

static void shutdown_pause(void)
{
    nanosleep(&(const struct timespec){.tv_nsec = 100000000}, NULL);
}

static int recover_stock_receiver(void)
{
    int log = open(ANALOG_LOG, O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (log < 0)
        return -1;

    pid_t pid = fork();
    if (pid == 0) {
        if (dup2(log, STDOUT_FILENO) < 0 || dup2(log, STDERR_FILENO) < 0)
            _exit(126);
        if (log > STDERR_FILENO)
            close(log);
        execl("/system/bin/sh", "sh", "-c", stock_recovery, "stock-recovery",
              RK_ANALOG_IPC, (char *)NULL);
        _exit(127);
    }
    close(log);
    if (pid < 0)
        return -1;

    int status;
    pid_t waited;
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    return waited == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
}

static int stop_menu_receiver(struct menu_start *start)
{
    if (!receiver_running(start))
        return start->owns_receiver ? recover_stock_receiver() : 0;
    /* Stop USB capture before giving the receiver back to the DJI agent. */
    if (kill(start->pid, SIGTERM) < 0)
        return -1;
    for (int attempt = 0; attempt < 50; ++attempt) {
        if (!receiver_running(start))
            return recover_stock_receiver();
        shutdown_pause();
    }
    return -1;
}

static const char *receiver_failed(struct menu_start *start, int code, const char *message)
{
    start->failure = code;
    return message;
}

static const char *waiting_message(int canvas, struct menu_start *start, time_t now)
{
    if (canvas == ACCESS_DENIED)
        return receiver_failed(start, 101, "Cannot read the receiver video file.");

    enum demod_choice choice = DEMOD_MISSING;
    int tune_error = 0;
    int mode = receiver_mode(&choice, &tune_error);
    if (mode >= 0 && start->pid > 0)
        start->owns_receiver = 1;
    if (mode == ACCESS_DENIED)
        return receiver_failed(start, 102, "Cannot access the receiver status file.");
    if (start->exited)
        return receiver_failed(start, 103, receiver_error);
    if (mode < 0) {
        if (start->pid == 0 && !start->exited) {
            start->pid = start_installed_receiver(start);
            struct timespec after = {0};
            clock_gettime(CLOCK_MONOTONIC, &after);
            start->started = after.tv_sec;
            now = after.tv_sec;
        }
        if (start->pid < 0)
            return receiver_failed(start, 104, receiver_error);
        if (!start->demod_ready && now - start->started >= 8)
            return receiver_failed(start, 105, "Receiver posted no startup status.");
        if (start->tune_sent && now - start->tune_sent_at >= 8)
            return receiver_failed(start, 110, "Receiver status stopped after tuning.");
        start->frame_wait_since = 0;
        return "Starting the analog receiver...";
    }
    if (choice == DEMOD_MISSING)
        return receiver_failed(start, 106, "Receiver is running without a compatible mode status.");
    int fallback = choice == DEMOD_CLASSIC_FALLBACK;
    rk_conf_t want_conf;
    (void)rk_conf_load(&want_conf);
    /* the saved mode; Quadversity may come back as classic-fallback, which is a valid start */
    enum demod_choice want = want_conf.quad ? DEMOD_QUADVERSITY : DEMOD_CLASSIC;
    int confirmed = choice == want || (want == DEMOD_QUADVERSITY && fallback) ||
                    (want == DEMOD_CLASSIC && fallback);
    if (!start->demod_ready && !confirmed) {
        if (start->demod_sent_at) {
            if (choice == DEMOD_UNAVAILABLE)
                return receiver_failed(start, 107, "Sparrow did not confirm the requested demodulator.");
            if (now - start->demod_sent_at >= 6)
                return receiver_failed(start, 108, "Receiver mode request timed out.");
            return "Waiting for the receiver mode...";
        }
        int queued = request_receiver(want == DEMOD_QUADVERSITY ? "set-demod quadversity\n"
                                                                 : "set-demod classic\n");
        if (queued < 0)
            return receiver_failed(start, 109, receiver_error);
        start->demod_sent_at = now;
        return "Selecting the receiver mode...";
    }
    start->demod_ready = 1;
    if (mode == 0) {
        if ((start->tune_sent || start->scan_only) && tune_error) {
            snprintf(receiver_error, sizeof receiver_error, "Sparrow tune failed (%d).", tune_error);
            return receiver_failed(start, 110, receiver_error);
        }
        if (start->scan_only)
            return "Ready to scan. Choose a channel to start video.";
        if (!start->tune_sent) {
            rk_conf_t cfg;
            (void)rk_conf_load(&cfg);
            int freq = cfg.freq >= 4900 && cfg.freq <= 6100 ? cfg.freq : 5806;
            char tune_cmd[160];
            snprintf(tune_cmd, sizeof tune_cmd,
                     "set-search-hold %d\nset-dc-cal %d\nset-std %s\nset-mode analog band %c ch %d freq %d\n",
                     cfg.rf_assist ? 1 : 0, cfg.rf_assist ? 1 : 0,
                     cfg.std == 2 ? "pal" : (cfg.std == 1 ? "ntsc" : "auto"),
                     RK_BAND_LETTERS[cfg.band], cfg.channel + 1, freq);
            int queued = request_receiver(tune_cmd);
            if (queued < 0)
                return receiver_failed(start, 109, receiver_error);
            start->tune_sent = 1;
            start->tune_sent_at = now;
            static char tuning_msg[48];
            snprintf(tuning_msg, sizeof tuning_msg, "Tuning to %c%d (%d MHz)...",
                     RK_BAND_LETTERS[cfg.band], cfg.channel + 1, freq);
            return tuning_msg;
        }
        if (now - start->tune_sent_at >= 8)
            return receiver_failed(start, 110, "Sparrow did not confirm the tune.");
        return "Waiting for the tuner...";
    }
    if (mode == MODE_ANALOG) {
        if (!start->frame_wait_since) start->frame_wait_since = now;
        if (now - start->frame_wait_since >= 8)
            return receiver_failed(start, 112, "Analog tuned, but the receiver published no video frames.");
    } else {
        start->frame_wait_since = 0;
    }
    return fallback ? "Using Classic fallback. Waiting for live frames." :
                      "Receiver is running. Waiting for live frames.";
}

static void show_view_failure(const char *message)
{
    fprintf(stderr, "%s\n", message);
    tg_ui *ui = tg_ui_open_popup("twotoz_analog");
    if (!ui) return;
    tg_ui_message(ui, "Analog startup failed", message);
    if (tg_ui_present(ui) == 0) tg_ui_key(ui, 8000);
    tg_ui_close(ui);
}

static void convert_frame(void)
{
    // BT.709 limited range, with one averaged chroma pair per 2x2 block.
#ifdef __aarch64__
    const uint8x8_t k_y_b = vdup_n_u8(16);
    const uint8x8_t k_y_g = vdup_n_u8(157);
    const uint8x8_t k_y_r = vdup_n_u8(47);
    const uint16x8_t k_16 = vdupq_n_u16(16);
    const uint16x8_t k_128 = vdupq_n_u16(128);
    for (int y = 0; y < HEIGHT; y += 2) {
        const uint8_t *row0 = (const uint8_t *)(file_frame.argb + y * WIDTH);
        const uint8_t *row1 = (const uint8_t *)(file_frame.argb + (y + 1) * WIDTH);
        uint8_t *y0 = nv12 + y * WIDTH;
        uint8_t *y1 = nv12 + (y + 1) * WIDTH;
        uint8_t *uv = nv12 + PIXELS + (y / 2) * WIDTH;
        for (int x = 0; x < WIDTH; x += 8) {
            uint8x8x4_t p0 = vld4_u8(row0 + x * 4);
            uint8x8x4_t p1 = vld4_u8(row1 + x * 4);

            uint16x8_t l0 = vmlal_u8(vmlal_u8(vmlal_u8(k_128, p0.val[0], k_y_b), p0.val[1], k_y_g), p0.val[2], k_y_r);
            uint16x8_t l1 = vmlal_u8(vmlal_u8(vmlal_u8(k_128, p1.val[0], k_y_b), p1.val[1], k_y_g), p1.val[2], k_y_r);
            vst1_u8(y0 + x, vqmovn_u16(vaddq_u16(k_16, vshrq_n_u16(l0, 8))));
            vst1_u8(y1 + x, vqmovn_u16(vaddq_u16(k_16, vshrq_n_u16(l1, 8))));

            uint16x8_t sb = vaddl_u8(p0.val[0], p1.val[0]);
            uint16x8_t sg = vaddl_u8(p0.val[1], p1.val[1]);
            uint16x8_t sr = vaddl_u8(p0.val[2], p1.val[2]);
            uint16x4_t b4 = vpadd_u16(vget_low_u16(sb), vget_high_u16(sb));
            uint16x4_t g4 = vpadd_u16(vget_low_u16(sg), vget_high_u16(sg));
            uint16x4_t r4 = vpadd_u16(vget_low_u16(sr), vget_high_u16(sr));

            int32x4_t base = vdupq_n_s32(131584);
            int32x4_t rs = vreinterpretq_s32_u32(vmovl_u16(r4));
            int32x4_t gs = vreinterpretq_s32_u32(vmovl_u16(g4));
            int32x4_t bs = vreinterpretq_s32_u32(vmovl_u16(b4));
            int32x4_t u32 = vshrq_n_s32(vmlaq_n_s32(vmlsq_n_s32(vmlsq_n_s32(base, rs, 26), gs, 86), bs, 112), 10);
            int32x4_t v32 = vshrq_n_s32(vmlsq_n_s32(vmlsq_n_s32(vmlaq_n_s32(base, rs, 112), gs, 102), bs, 10), 10);

            uint8x8_t u8v = vqmovun_s16(vcombine_s16(vqmovn_s32(u32), vqmovn_s32(v32)));
            uint8x8x2_t zip = vzip_u8(u8v, vext_u8(u8v, u8v, 4));
            vst1_u8(uv + x, zip.val[0]);
        }
    }
#else
    for (int y = 0; y < HEIGHT; y += 2) {
        for (int x = 0; x < WIDTH; x += 2) {
            int red = 0, green = 0, blue = 0;
            for (int dy = 0; dy < 2; ++dy) {
                for (int dx = 0; dx < 2; ++dx) {
                    int i = (y + dy) * WIDTH + x + dx;
                    uint32_t pixel = file_frame.argb[i];
                    int r = (pixel >> 16) & 255;
                    int g = (pixel >> 8) & 255;
                    int b = pixel & 255;
                    nv12[i] = 16 + ((47 * r + 157 * g + 16 * b + 128) >> 8);
                    red += r;
                    green += g;
                    blue += b;
                }
            }
            int uv = PIXELS + y / 2 * WIDTH + x;
            nv12[uv] = (131584 - 26 * red - 86 * green + 112 * blue) >> 10;
            nv12[uv + 1] = (131584 + 112 * red - 102 * green - 10 * blue) >> 10;
        }
    }
#endif
}

struct fps_counter {
    uint64_t since_ms;
    uint32_t sequence;
    unsigned feed, output, feed_fps, output_fps;
};

static void fps_frame(struct fps_counter *fps, uint32_t sequence, uint64_t now_ms)
{
    if (!sequence) sequence = fps->sequence;
    uint32_t delta = sequence - fps->sequence;
    if (!fps->since_ms || delta > 1000) {
        *fps = (struct fps_counter){.since_ms = now_ms, .sequence = sequence};
        return;
    }
    fps->sequence = sequence;
    fps->feed += delta;
    uint64_t elapsed = now_ms - fps->since_ms;
    if (elapsed < 1000)
        return;

    fps->feed_fps = (fps->feed * 1000ULL + elapsed / 2) / elapsed;
    fps->output_fps = (fps->output * 1000ULL + elapsed / 2) / elapsed;
    fps->since_ms = now_ms;
    fps->feed = 0;
    fps->output = 0;
}

/* The canvas is read-only to the viewer. Draw after copying or into an owned
 * VIDEO0 buffer before cache synchronization and submission. */
static void draw_fps(const void *context, uint8_t *luma, uint8_t *chroma,
                     uint32_t stride, unsigned scale, unsigned height)
{
    const struct fps_counter *fps = context;
    static const char glyphs[] = "0123456789FPS/-";
    static const uint8_t rows[][5] = {
        {7,5,5,5,7}, {2,6,2,2,7}, {7,1,7,4,7}, {7,1,7,1,7}, {5,5,7,1,1},
        {7,4,7,1,7}, {7,4,7,5,7}, {7,1,2,2,2}, {7,5,7,5,7}, {7,5,7,1,7},
        {7,4,6,4,4}, {7,5,7,4,4}, {7,4,7,1,7}, {1,1,2,4,4}, {0,0,7,0,0},
    };
    char label[10] = "FPS --/--";
    if (fps->feed_fps || fps->output_fps) {
        unsigned feed = fps->feed_fps < 100 ? fps->feed_fps : 99;
        unsigned output = fps->output_fps < 100 ? fps->output_fps : 99;
        snprintf(label, sizeof(label), "FPS %02u/%02u", feed, output);
    }

    // Use the gap between the daemon's source label and lock status in the top toolbar.
    for (int i = 0; label[i]; ++i) {
        const char *glyph = strchr(glyphs, label[i]);
        if (!glyph)
            continue;
        for (int y = 0; y < 5; ++y) {
            for (int x = 0; x < 3; ++x) {
                if (!(rows[glyph - glyphs][y] & (4u >> x))) continue;
                unsigned col = 352 + 8 * i + 2 * x, row = 8 + 2 * y;
                unsigned x0 = col * scale, x1 = x0 + 2u * scale;
                unsigned y0 = rk_scale_row_start(row, HEIGHT, height);
                unsigned y1 = rk_scale_row_start(row + 2u, HEIGHT, height);
                for (unsigned j = y0; j < y1; j++)
                    memset(luma + j * stride + x0, 222, x1 - x0);
                for (unsigned j = y0 / 2u; j < (y1 + 1u) / 2u; j++)
                    memset(chroma + j * stride + x0, 128, x1 - x0);
            }
        }
    }
}

static void make_colour_bars(void)
{
    native_frame = NULL;
    if (shared_canvas) rk_canvas_unpin(shared_canvas);
    static const uint32_t bars[] = {
        0xffffff, 0xffff00, 0x00ffff, 0x00ff00, 0xff00ff, 0xff0000, 0x0000ff, 0x000000,
    };
    for (int y = 0; y < HEIGHT; ++y)
        for (int x = 0; x < WIDTH; ++x)
            file_frame.argb[y * WIDTH + x] = bars[x / (WIDTH / 8)];
}

static int present_video(tg_ui *ui, const struct fps_counter *fps)
{
    unsigned height = native_frame ? native_frame->hdr.h : HEIGHT;
    size_t luma_size = WIDTH * height;
    if (native_frame) {
        memcpy(nv12, native_frame->pixels.y, luma_size);
        memcpy(nv12 + luma_size, native_frame->pixels.uv, luma_size / 2u);
        update_osd();
        compose_osd_native(nv12, nv12 + luma_size, height);
    } else {
        convert_frame();
    }
    if (fps) draw_fps(fps, nv12, nv12 + luma_size, WIDTH, 1u, height);
    return tg_ui_present_video(ui, nv12, WIDTH, height, WIDTH, 16, 9);
}

static uint32_t canvas_sequence(void)
{
    const struct rk_canvas_header *header = native_frame ? &native_frame->hdr : &file_frame.hdr;
    return header->reserved[RK_CANVAS_FIELD_META] == RK_CANVAS_FIELD_TAG
        ? header->reserved[RK_CANVAS_FIELD_SEQ] : header->seq;
}

static void on_stop_sig(int s) { (void)s; g_stop_sig = 1; }

static void run_dir_path(char *out, size_t n, const char *name)
{
    const char *dir = getenv("TG_RUN_DIR");
    if (!dir || !*dir) dir = TG_PATH_RUN "/twotoz_analog";
    snprintf(out, n, "%s/%s", dir, name);
}

static void write_view_status(const char *state, const char *msg)
{
    char p[256], tmp[272];
    run_dir_path(p, sizeof p, "view.status");
    snprintf(tmp, sizeof tmp, "%s.tmp", p);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return;
    dprintf(fd, "state=%s\n%s%s\n", state, msg && *msg ? "msg=" : "", msg ? msg : "");
    close(fd);
    rename(tmp, p);
}

static int read_view_state(char *state, size_t n)
{
    char p[256], buf[128];
    state[0] = 0;
    run_dir_path(p, sizeof p, "view.status");
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t r = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (r <= 0) return -1;
    buf[r] = 0;
    if (strncmp(buf, "state=", 6) != 0) return -1;
    const char *s = buf + 6;
    size_t len = strcspn(s, "\r\n");
    if (len >= n) len = n - 1;
    memcpy(state, s, len);
    state[len] = 0;
    return 0;
}

static int try_acquire_view_lock(void)
{
    char p[256];
    run_dir_path(p, sizeof p, "view.lock");
    int fd = open(p, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) { close(fd); return -1; }
    return fd;
}

static int list_paused(void)
{
    char p[256];
    run_dir_path(p, sizeof p, "list.lock");
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    int busy = flock(fd, LOCK_SH | LOCK_NB) != 0;
    close(fd);
    return busy;
}

static int stop_requested(void)
{
    char p[256];
    run_dir_path(p, sizeof p, "stop.req");
    if (access(p, F_OK) == 0) {
        unlink(p);
        return 1;
    }
    return g_stop_sig != 0;
}

/* Per-second viewer counters in <run>/view.stats: where VIDEO0 frames go (diagnostics). */
struct view_stats {
    uint64_t since_us;
    unsigned feed, presented, busy, ret_waits, loops;
    uint64_t present_us, present_max_us, ret_wait_us;
    struct rk_video0_timing last[RK_VIDEO0_BENCH_STAGES];
};

static void view_stats_tick(struct view_stats *vs)
{
    uint64_t now = v0_now_us();
    if (!vs->since_us) { vs->since_us = now; return; }
    uint64_t el = now - vs->since_us;
    if (el < 1000000u) return;
    char p[256], tmp[272];
    run_dir_path(p, sizeof p, "view.stats");
    snprintf(tmp, sizeof tmp, "%s.tmp", p);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd >= 0) {
        dprintf(fd, "el_ms=%llu\nfeed=%u\npresented=%u\nbusy=%u\nloops=%u\n"
                    "present_avg_us=%llu\npresent_max_us=%llu\nret_waits=%u\nret_wait_us=%llu\n",
                (unsigned long long)(el / 1000u), vs->feed, vs->presented, vs->busy, vs->loops,
                (unsigned long long)(vs->presented ? vs->present_us / vs->presented : 0u),
                (unsigned long long)vs->present_max_us, vs->ret_waits, (unsigned long long)vs->ret_wait_us);
        unsigned n = vs->presented ? vs->presented : 1u;
        dprintf(fd, "scale_avg_us=%llu\noverlay_avg_us=%llu\nsync_avg_us=%llu\nsubmit_avg_us=%llu\n",
                (unsigned long long)(v0_t_scale / n), (unsigned long long)(v0_t_overlay / n),
                (unsigned long long)(v0_t_sync / n), (unsigned long long)(v0_t_push / n));
        v0_t_scale = v0_t_overlay = v0_t_sync = v0_t_push = 0;
        static const char *names[] = {"prepare", "push", "return"};
        for (int i = 0; shared_canvas && i < RK_VIDEO0_BENCH_STAGES; i++) {
            struct rk_video0_timing t = shared_canvas->video0_timing[i];
            uint64_t n = t.count - vs->last[i].count, us = t.sum_us - vs->last[i].sum_us;
            dprintf(fd, "%s_n=%llu\n%s_avg_us=%llu\n", names[i], (unsigned long long)n, names[i],
                    (unsigned long long)(n ? us / n : 0u));
            vs->last[i] = t;
        }
        close(fd);
        rename(tmp, p);
    }
    struct rk_video0_timing keep[RK_VIDEO0_BENCH_STAGES];
    memcpy(keep, vs->last, sizeof keep);
    *vs = (struct view_stats){.since_us = now};
    memcpy(vs->last, keep, sizeof keep);
}

static int run_video0_loop(struct menu_start *start, int lock_fd)
{
    struct view_stats vstats = {0};
    struct stat shown = {0};
    struct fps_counter fps = {0};
    int frame_watch = -1;
    int watch_attempted = 0;
    char message[192] = "";
    char failure[224] = "";
    int viewing_reported = 0;
    time_t last_check = 0;
    time_t last_push = 0;
    uint32_t last_field = 0;

    struct v0_beam_state beam = {.clock_fd = -1, .cmd_fd = -1};
    unsigned beam_height = 0u;
    uint32_t beam_shown = 0u;
    int beam_fd = open(RK_ANALOG_IPC "/beam_racing", O_RDONLY | O_CLOEXEC);
    char beam_setting = '0';
    int use_beam = beam_fd >= 0 && read(beam_fd, &beam_setting, 1) == 1 && beam_setting == '1';
    if (beam_fd >= 0) close(beam_fd);
    int psync_fd = open(RK_ANALOG_IPC "/panel_sync", O_RDONLY | O_CLOEXEC);
    char psync_setting = '1';
    int allow_panel_sync = use_beam &&
        !(psync_fd >= 0 && read(psync_fd, &psync_setting, 1) == 1 && psync_setting == '0');
    if (psync_fd >= 0) close(psync_fd);

    if (v0_load_hal() < 0) {
        write_view_status("error", v0_error);
        close(lock_fd);
        show_view_failure(v0_error);
        return 1;
    }
    write_view_status("starting", "Starting Twotoz-Analog...");

    int return_fd = -1;
    if (access(RK_ANALOG_IPC "/video0_wake", F_OK) == 0)
        return_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    v0_observe_returns(return_fd, NULL);
    while (!stop_requested()) {
        receiver_running(start);
        vstats.loops++;
        view_stats_tick(&vstats);
        if (start->demod_ready && list_paused()) {
            if (V0.active) {
                v0_beam_stop(&beam, shared_canvas ? &shared_canvas->beam : NULL);
                beam_height = 0u;
                v0_close_plane();
                write_view_status("paused", "");
                viewing_reported = 0;
            }
            usleep(50000);
            continue;
        }
        if (start->demod_ready && !watch_attempted) {
            frame_watch = watch_canvas();
            watch_attempted = 1;
        }
        if (frame_watch >= 0) drain_canvas_watch(&frame_watch);
        uint32_t previous_sequence = shared_sequence;
        int status = start->demod_ready ? read_canvas(&shown) : -1;
        update_osd();
        if (use_beam && V0.active && shared_canvas && start->demod_ready) {
            /* read_canvas drains the eventfd. Consume stripes afterwards so
             * a final stripe cannot have its only notification lost. */
            unsigned cur_h = (native_frame && native_frame->hdr.mode == MODE_ANALOG && canvas_sequence())
                ? native_frame->hdr.h : beam_height;
            v0_beam_update(&beam, &shared_canvas->beam, cur_h);
            uint32_t shown_count = __atomic_load_n(&shared_canvas->beam.shown, __ATOMIC_RELAXED);
            fps.output += shown_count - beam_shown;
            beam_shown = shown_count;
        }
        if (status > 0) {
            if (start->pid > 0) start->owns_receiver = 1;
            if (!V0.active) {
                write_view_status("starting", "Opening the analog video plane...");
                if (v0_open_plane(stop_peek) < 0) {
                    if (!stop_peek()) snprintf(failure, sizeof failure, "%s", v0_error);
                    break;
                }
                if (use_beam && shared_canvas) v0_beam_start(&beam, allow_panel_sync);
            }
            struct timespec now = {0};
            clock_gettime(CLOCK_MONOTONIC, &now);
            uint32_t field = canvas_sequence();
            fps_frame(&fps, field, (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000);
            unsigned height = native_frame && field && native_frame->hdr.mode == MODE_ANALOG
                ? native_frame->hdr.h : 0u;
            if (beam.front && (!height || height != beam_height))
                v0_beam_disarm(&beam, &shared_canvas->beam, 1, 0);
            beam_height = height;
            if (use_beam && V0.active && shared_canvas && height && !beam.tracing && !beam.failed)
                v0_beam_update(&beam, &shared_canvas->beam, height);
            if (beam.front) {
                /* The stripes are now updating this dedicated VIDEO0 buffer. */
                last_push = now.tv_sec;
                continue;
            }
            v0_buf_t **beam_target = beam.seed && rk_beam_clock_matches(&beam.clock, height)
                ? &beam.front : NULL;
            uint64_t rx_us = native_frame ? rk_canvas_rx_us(&native_frame->hdr) : 0u;
            if (rx_us && V0.bench != shared_canvas) v0_observe_returns(return_fd, shared_canvas);
            if (field && field != last_field) vstats.feed++;
            uint64_t present_t0 = v0_now_us();
            int present = v0_present_frame(file_frame.argb,
                                           native_frame ? &native_frame->pixels : NULL,
                                           native_frame ? native_frame->hdr.h : HEIGHT, draw_fps, &fps,
                                           rx_us && field != last_field, beam_target);
            if (present < 0) {
                snprintf(failure, sizeof failure, "%s", v0_error);
                break;
            }
            if (present == 0) {
                uint64_t took = v0_now_us() - present_t0;
                vstats.presented++;
                vstats.present_us += took;
                if (took > vstats.present_max_us) vstats.present_max_us = took;
            }
            if (present > 0) {
                vstats.busy++;
                if (now.tv_sec - last_push >= 3) {
                    snprintf(failure, sizeof failure, "VIDEO0 buffers did not return (%d).", ETIMEDOUT);
                    break;
                }
                if (return_fd >= 0 && native_frame) {
                    shared_sequence = previous_sequence;
                    native_frame = NULL;
                    rk_canvas_unpin(shared_canvas);
                    struct pollfd wake = { .fd = return_fd, .events = POLLIN };
                    uint64_t wait_t0 = v0_now_us();
                    vstats.ret_waits++;
                    int woke = poll(&wake, 1, 50);
                    vstats.ret_wait_us += v0_now_us() - wait_t0;
                    if (woke > 0) {
                        uint64_t returned;
                        (void)read(return_fd, &returned, sizeof(returned));
                    }
                } else {
                    usleep(8000);
                }
                continue;
            }
            if (beam.front) {
                beam.last_progress = v0_now_us();
                beam.ready_after = beam.last_progress + 2u * beam.clock.period_us;
                beam.period = beam.clock.period_us;
                beam.height = height;
                beam.seed = 0;
            }
            last_push = now.tv_sec;
            if (field && field != last_field) {
                last_field = field;
                ++fps.output;
                if (native_frame) {
                    if (rx_us) {
                        struct timespec accepted;
                        if (clock_gettime(CLOCK_MONOTONIC, &accepted) == 0) {
                            uint64_t accepted_us = (uint64_t)accepted.tv_sec * 1000000u +
                                                   (uint64_t)accepted.tv_nsec / 1000u;
                            rk_canvas_video0_bench(shared_canvas, rx_us, accepted_us);
                        }
                    }
                    __atomic_add_fetch(&shared_canvas->submitted, 1u, __ATOMIC_RELAXED);
                }
            }
            if (V0.lease < 0 && v0_lease_take() < 0) {
                snprintf(failure, sizeof failure, "%s", v0_error);
                break;
            }
            if (!viewing_reported) {
                write_view_status("viewing", "");
                viewing_reported = 1;
            }
            start->tune_sent = 0;
            start->frame_wait_since = 0;
            message[0] = 0;
            last_check = 0;
        } else if (status < 0) {
            if (beam.front) v0_beam_disarm(&beam, &shared_canvas->beam, 1, 0);
            fps = (struct fps_counter){0};
            viewing_reported = 0;
            struct timespec now = {0};
            clock_gettime(CLOCK_MONOTONIC, &now);
            if (!*message || now.tv_sec - last_check >= 2) {
                const char *next = waiting_message(status, start, now.tv_sec);
                if (start->failure) {
                    snprintf(failure, sizeof failure, "RX%d  %s", start->failure, next);
                    break;
                }
                last_check = now.tv_sec;
                if (strcmp(message, next) != 0) {
                    shown = (struct stat){0};
                    snprintf(message, sizeof message, "%s", next);
                    write_view_status("starting", next);
                }
            }
        }
        int frame_fd = shared_sequence ? canvas_event : frame_watch;
        if (frame_fd >= 0) {
            struct pollfd pfd[] = {{.fd = frame_fd, .events = POLLIN},
                                  {.fd = beam.failed ? -1 : beam.clock_fd, .events = POLLIN}};
            poll(pfd, 2, 50);
        } else {
            usleep(*message ? 100000 : 8000);
        }
    }

    v0_beam_stop(&beam, shared_canvas ? &shared_canvas->beam : NULL);
    v0_observe_returns(-1, NULL);
    if (return_fd >= 0) close(return_fd);
    if (frame_watch >= 0) close(frame_watch);
    write_view_status("stopping", "Restoring stock digital receiver...");
    v0_close_plane();
    if ((start->owns_receiver || receiver_running(start)) && stop_menu_receiver(start) < 0) {
        fprintf(stderr, "Stock radio recovery failed. See rk_analogd.log.\n");
        if (!*failure) snprintf(failure, sizeof failure, "RX111  Stock radio recovery failed.");
    }
    (void)stop_requested(); /* consume any trailing stop.req before freeing view.lock */
    close_shared_canvas();
    write_view_status(*failure ? "error" : "stopped", failure);
    close(lock_fd);
    if (*failure) show_view_failure(failure);
    return *failure != '\0';
}

int main(int argc, char **argv)
{
    if ((argc == 3 || argc == 4) && !strcmp(argv[1], "--beam-clock-fd")) {
        char *end = NULL;
        long out_fd = strtol(argv[2], &end, 10);
        if (*end || out_fd < 3 || out_fd > 65535) return 1;
        long cmd_fd = -1;
        if (argc == 4) {
            cmd_fd = strtol(argv[3], &end, 10);
            if (*end || cmd_fd < 3 || cmd_fd > 65535) return 1;
        }
        return v0_beam_clock_child((int)out_fd, (int)cmd_fd);
    }
    int prefer_video0 = 1;
    int do_stop = 0;
    int scan_only = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--video0") == 0) prefer_video0 = 1;
        else if (strcmp(argv[i], "--fullscreen") == 0) prefer_video0 = 0;
        else if (strcmp(argv[i], "stop") == 0) do_stop = 1;
        else if (strcmp(argv[i], "--scan-only") == 0) scan_only = 1;
    }

    if (do_stop) {
        int probe = try_acquire_view_lock();
        if (probe >= 0) {
            /* Viewer already stopped: clear any stale marker and ensure daemon isn't stranded in analog. */
            char sp[256];
            run_dir_path(sp, sizeof sp, "stop.req");
            unlink(sp);
            enum demod_choice dummy = DEMOD_MISSING;
            int rc = receiver_mode(&dummy, NULL) > 0 ? request_receiver("set-mode digital\n") : 0;
            char state[32];
            if (read_view_state(state, sizeof state) < 0 || strcmp(state, "error"))
                write_view_status("stopped", "");
            close(probe);
            return rc < 0;
        }
        char p[256];
        run_dir_path(p, sizeof p, "stop.req");
        int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd >= 0) close(fd);
        return 0;
    }

    signal(SIGTERM, on_stop_sig);
    signal(SIGINT, on_stop_sig);

    int lock_fd = try_acquire_view_lock();
    if (lock_fd < 0) {
        if (scan_only) return 1;
        /* If the previous viewer is mid-teardown, wait briefly instead of dropping the start request. */
        for (int wait = 0; wait < 80; wait++) {
            char st[32];
            if (read_view_state(st, sizeof st) != 0 ||
                (strcmp(st, "stopping") != 0 && strcmp(st, "stopped") != 0))
                break;
            usleep(100000);
            lock_fd = try_acquire_view_lock();
            if (lock_fd >= 0) break;
        }
    }
    if (lock_fd < 0) {
        enum demod_choice mode = DEMOD_MISSING;
        receiver_mode(&mode, NULL);
        return mode == DEMOD_QUADVERSITY && request_receiver("set-demod classic\n") < 0;
    }

    (void)stop_requested(); /* clear any stale stop.req from an earlier stopped session */

    struct menu_start start = { .scan_only = scan_only };
    if (prefer_video0)
        return run_video0_loop(&start, lock_fd);

    tg_ui *ui = tg_ui_open("twotoz_analog");
    if (!ui) {
        close(lock_fd);
        return 1;
    }

    struct stat shown = {0};
    struct fps_counter fps = {0};
    uint32_t last_field = 0;
    int showing_bars = 0;
    int frame_watch = -1;
    int watch_attempted = 0;
    char message[192] = "";
    time_t last_check = 0;
    int rc = 0;

    while (!stop_requested()) {
        receiver_running(&start);
        if (!showing_bars) {
            if (start.demod_ready && !watch_attempted) {
                frame_watch = watch_canvas();
                watch_attempted = 1;
            }
            if (frame_watch >= 0)
                drain_canvas_watch(&frame_watch);
            int status = start.demod_ready ? read_canvas(&shown) : -1;
            if (status > 0) {
                if (start.pid > 0)
                    start.owns_receiver = 1;
                struct timespec now = {0};
                clock_gettime(CLOCK_MONOTONIC, &now);
                uint32_t field = canvas_sequence();
                fps_frame(&fps, field, (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000);
                rc = present_video(ui, &fps);
                if (rc == 0 && field && field != last_field) {
                    last_field = field;
                    ++fps.output;
                }
                message[0] = 0;
                last_check = 0;
            } else if (status < 0) {
                fps = (struct fps_counter){0};
                struct timespec now = {0};
                clock_gettime(CLOCK_MONOTONIC, &now);
                if (!*message || now.tv_sec - last_check >= 2) {
                    const char *next = waiting_message(status, &start, now.tv_sec);
                    last_check = now.tv_sec;
                    if (strcmp(message, next) != 0) {
                        shown = (struct stat){0};
                        tg_ui_message(ui, "Classic", next);
                        rc = tg_ui_present(ui);
                        snprintf(message, sizeof message, "%s", next);
                        write_view_status("starting", next);
                    }
                }
            }
        }

        if (rc < 0)
            break;

        int key;
        int frame_fd = shared_sequence ? canvas_event : frame_watch;
        if (showing_bars)
            key = tg_ui_key(ui, 100);
        else if (frame_fd >= 0)
            key = tg_ui_key_or_fd(ui, 50, frame_fd);
        else
            key = tg_ui_key(ui, *message ? 100 : 4);
        if (key == TG_UI_BACK || key == TG_UI_EXIT)
            break;
        if (key == TG_UI_OK) {
            showing_bars = !showing_bars;
            fps = (struct fps_counter){0};
            shown = (struct stat){0};
            shared_sequence = 0;
            message[0] = 0;
            if (showing_bars) {
                make_colour_bars();
                rc = present_video(ui, NULL);
                if (rc < 0)
                    break;
            }
        }
    }

    if (frame_watch >= 0)
        close(frame_watch);
    if (start.owns_receiver || receiver_running(&start)) {
        tg_ui_message(ui, "Closing Twotoz-Analog", "Restarting the stock receiver...");
        tg_ui_present(ui);
        if (stop_menu_receiver(&start) < 0) {
            fputs("Twotoz-Analog: stock receiver recovery failed. Check rk_analogd.log.\n", stderr);
            tg_ui_message(ui, "Stock restart failed", "Power-cycle the goggles to restore digital.");
            tg_ui_present(ui);
            tg_ui_key(ui, 2500);
            rc = -1;
        }
    }
    tg_ui_close(ui);
    close_shared_canvas();
    close(lock_fd);
    return rc < 0 ? 1 : 0;
}
