/* SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * VIDEO0 VSync observer, active camera-locked OLED panel timing & bimodal VSync
 * phase alignment, and non-latching per-field beam-racing stripe updater.
 *
 * Informed by Tinkerglass PR #84 (mods/analog/view/pace.h, screen.c, view.c).
 */
#ifndef RK_VIDEO0_BEAM_H
#define RK_VIDEO0_BEAM_H

#include <signal.h>
#include <sys/prctl.h>
#include <sys/system_properties.h>
#include <sys/wait.h>

#define V0_BEAM_TOP 80u

/* Measured Goggles 3 01.00.1600 output_ctrl(1) -> first VSync bimodal latencies (us) */
#define V0_SCREEN_START_US      7870
#define V0_SCREEN_START_NEW_US  8670
#define V0_SCREEN_START_FAST_US 100

enum {
    V0_BEAM_CMD_NONE  = 0,
    V0_BEAM_CMD_RATE  = 1,
    V0_BEAM_CMD_PHASE = 2,
};

struct v0_beam_cmd {
    uint32_t op, gen;
    uint32_t h, v;
    uint64_t target_at_us;
};

struct v0_beam_clock_msg {
    struct rk_beam_clock clock;
    uint32_t ack_gen;
    uint32_t cur_h, cur_v;
};

static int v0_child_set_timing(int (*timing_set)(void *, void *), void *display, uint32_t h, uint32_t v)
{
    if (!timing_set || h <= V0_PANEL_W + 164u || h > 65535u ||
        v < RK_BEAM_V_MIN || v > RK_BEAM_V_MAX)
        return -1;
    static const uint32_t base[V0_T_WORDS] = {
        237600u, 1920u, 2040u, 2084u, 3465u, 0u, 1080u, 1128u, 1130u, 1144u, 0u, 0u, 0u
    };
    uint32_t w[64] = {0};
    memcpy(w, base, sizeof(base));
    w[V0_T_H] = h;
    w[V0_T_V] = v;
    w[V0_T_VSYNC] = v - RK_BEAM_BLANK_ROWS;
    w[V0_T_VSYNC_END] = v - (RK_BEAM_BLANK_ROWS - 2u);
    return timing_set(display, w);
}

static int v0_child_panel_start(int (*output_ctrl)(void *, uint8_t), void *display)
{
    int r = -1;
    for (int i = 0; i < 5 && (r = output_ctrl(display, 1)) != 0; i++)
        usleep(2000);
    return r;
}

static int v0_child_same_mod(int64_t a, int64_t b, int64_t T)
{
    if (T <= 0) return 0;
    int64_t e = (a - b) % T;
    if (e < 0) e += T;
    return e < 300 || (T - e) < 300;
}

/* Execute V0_BEAM_CMD_RATE or V0_BEAM_CMD_PHASE inside the isolated display child process. */
static void v0_child_exec_cmd(const struct v0_beam_cmd *cmd, void *display,
                              int (*wait_sync)(void *), int (*output_ctrl)(void *, uint8_t),
                              int (*timing_get)(void *, void *), int (*timing_set)(void *, void *),
                              uint64_t *io_previous, unsigned *io_stable)
{
    if (!output_ctrl || !timing_set || !cmd->h || !cmd->v) return;
    uint32_t w0[64] = {0};
    uint32_t h0 = RK_BEAM_NTSC_H_NOM, v0 = RK_BEAM_NTSC_V_NOM;
    if (timing_get(display, w0) == 0 && w0[V0_T_H] && w0[V0_T_V]) {
        h0 = w0[V0_T_H];
        v0 = w0[V0_T_V];
    }

    if (cmd->op == V0_BEAM_CMD_RATE || !cmd->target_at_us) {
        (void)wait_sync(display);
        if (output_ctrl(display, 0) == 0)
            (void)v0_child_set_timing(timing_set, display, cmd->h, cmd->v);
        (void)v0_child_panel_start(output_ctrl, display);
        *io_previous = 0;
        *io_stable = 0;
        return;
    }

    /* V0_BEAM_CMD_PHASE: align VSync phase to cmd->target_at_us (mod T_new) */
    int64_t T_new = (int64_t)((uint64_t)cmd->h * cmd->v * 1000u / RK_BEAM_PIXEL_KHZ);
    if (T_new <= 0) return;
    int fast = 0;
    for (int tries = 0; tries < 4; tries++) {
        int64_t T_old = (int64_t)((uint64_t)h0 * v0 * 1000u / RK_BEAM_PIXEL_KHZ);
        int64_t after = fast ? V0_SCREEN_START_FAST_US
                             : ((cmd->h == h0 && cmd->v == v0) ? V0_SCREEN_START_US : V0_SCREEN_START_NEW_US);
        int64_t takes = T_old + after;

        (void)wait_sync(display);
        int ok = (output_ctrl(display, 0) == 0) &&
                 (v0_child_set_timing(timing_set, display, cmd->h, cmd->v) == 0);
        h0 = cmd->h;
        v0 = cmd->v;

        int64_t now = (int64_t)v0_now_us();
        int64_t soon = now + 300 + takes;
        int64_t at = (int64_t)cmd->target_at_us;
        int64_t start_at = at;
        if (soon > at) {
            int64_t k = (soon - at + T_new - 1) / T_new;
            start_at = at + k * T_new;
        }
        int64_t call_us = start_at - takes;
        for (;;) {
            int64_t rem = call_us - (int64_t)v0_now_us();
            if (rem <= 0) break;
            if (rem > 200) usleep((useconds_t)(rem - 100));
        }
        ok = (v0_child_panel_start(output_ctrl, display) == 0) && ok;
        if (!ok) break;

        (void)wait_sync(display); /* discard first post-enable sync pulse */
        int64_t errs[5];
        int n = 0;
        for (int i = 0; i < 10 && n < 5; i++) {
            if (wait_sync(display) == 0) {
                uint64_t ts = v0_now_us();
                *io_previous = ts;
                int64_t e = ((int64_t)ts - at) % T_new;
                if (e > T_new / 2) e -= T_new;
                else if (e < -T_new / 2) e += T_new;
                int k = n++;
                while (k > 0 && errs[k - 1] > e) {
                    errs[k] = errs[k - 1];
                    k--;
                }
                errs[k] = e;
            }
        }
        if (n < 5) break;
        *io_stable = 4u;
        int64_t missed = errs[n / 2];
        fast = v0_child_same_mod(after + missed, V0_SCREEN_START_FAST_US, T_new);
        int retry = (missed < -400) || (missed > 1000 && tries == 0) || (missed > 2500 && tries < 3);
        if (!retry) break;
    }
}

/* Run in a separate process with its own display session. A stuck HAL wait must
 * never hold the analog viewer or its VIDEO0 lease open. */
static int v0_beam_clock_child(int pipe_fd, int cmd_fd)
{
    if (pipe_fd <= STDERR_FILENO || prctl(PR_SET_PDEATHSIG, SIGKILL) < 0 || getppid() == 1) return 1;
    char build[PROP_VALUE_MAX] = {0};
    if (!__system_property_get("ro.build.version.incremental", build) || strcmp(build, "38460")) return 1;
    signal(SIGPIPE, SIG_DFL);
    void *lib = dlopen("libduml_hal.so", RTLD_NOW | RTLD_GLOBAL);
    if (!lib) return 1;
    int (*init)(v0_hal_dev_t *), (*open_dev)(const char *, void *, void **);
    int (*open_display)(void *, void **, uint8_t), (*wait_sync)(void *), (*get_timing)(void *, void *);
    int (*set_timing)(void *, void *) = NULL;
    int (*output_ctrl)(void *, uint8_t) = NULL;
#define FIND(fn, name) if (!(*(void **)&fn = dlsym(lib, name))) return 1
    FIND(init, "duss_hal_initialize");
    FIND(open_dev, "duss_hal_device_open");
    FIND(open_display, "duss_hal_display_open");
    FIND(wait_sync, "duss_hal_display_wait_sync_signal");
    FIND(get_timing, "duss_hal_display_timing_detail_get");
#undef FIND
    *(void **)&set_timing  = dlsym(lib, "duss_hal_display_timing_detail_set");
    *(void **)&output_ctrl = dlsym(lib, "duss_hal_display_output_ctrl");

    static v0_hal_dev_t devices[2];
    devices[0] = (v0_hal_dev_t){"/dev/dji_display", dlsym(lib, "duss_hal_attach_disp"),
                               dlsym(lib, "duss_hal_detach_disp"), NULL};
    if (!devices[0].attach || !devices[0].detach || init(devices)) return 1;
    uint32_t zero = 0;
    void *device = NULL, *display = NULL;
    if (open_dev("/dev/dji_display", &zero, &device) || open_display(device, &display, 0)) return 1;

    uint64_t previous = 0;
    unsigned stable = 0;
    uint32_t ack_gen = 0;
    unsigned bad_syncs = 0;
    for (;;) {
        if (getppid() == 1) return 0;
        if (cmd_fd >= 0) {
            struct v0_beam_cmd pending = {0}, latest = {0};
            ssize_t r;
            while ((r = read(cmd_fd, &pending, sizeof(pending))) == sizeof(pending))
                latest = pending;
            if (r == 0) return 0;
            if (latest.op != V0_BEAM_CMD_NONE) {
                v0_child_exec_cmd(&latest, display, wait_sync, output_ctrl,
                                  get_timing, set_timing, &previous, &stable);
                ack_gen = latest.gen;
            }
        }

        uint32_t w[64] = {0};
        /* Stay alive across stock 100 Hz startup and timing transitions instead of exiting. */
        if (get_timing(display, w) || w[0] != RK_BEAM_PIXEL_KHZ || w[1] != V0_PANEL_W ||
            w[4] <= V0_PANEL_W || w[4] > 65535u || w[6] != V0_PANEL_H ||
            w[9] < V0_PANEL_H + 8u || w[9] > 2000u) {
            stable = 0;
            if (++bad_syncs > 200u) return 1;
            usleep(5000);
            continue;
        }
        uint32_t blank = (w[9] > w[7] && w[9] - w[7] <= 128u) ? (w[9] - w[7]) : RK_BEAM_BLANK_ROWS;
        uint32_t period = (uint32_t)((uint64_t)w[4] * w[9] * 1000u / w[0]);
        if (wait_sync(display)) {
            stable = 0;
            if (++bad_syncs > 200u) return 1;
            usleep(5000);
            continue;
        }
        bad_syncs = 0;
        uint64_t now = v0_now_us();
        uint64_t delta = now - previous;
        stable = previous && delta + 250u >= period && delta <= period + 250u ? stable + 1u : 0u;
        previous = now;
        struct v0_beam_clock_msg msg = {
            .clock = { stable >= 4u ? now : 0u, period, w[9], blank },
            .ack_gen = ack_gen,
            .cur_h = w[4],
            .cur_v = w[9],
        };
        if (write(pipe_fd, &msg, sizeof(msg)) < 0 && errno != EAGAIN && errno != EINTR) return 1;
    }
}

struct v0_beam_state {
    int clock_fd;
    int cmd_fd;
    pid_t clock_pid;
    struct rk_beam_clock clock;
    struct rk_beam_pacer pacer;
    v0_buf_t *front;
    uint64_t ready_after, last_progress, target, last_cmd_us;
    uint32_t field, aborted_field, reset, period;
    uint32_t cmd_gen, ack_gen, set_h, set_v;
    unsigned next_row, height;
    int seed, failed, tracing, panel_sync_allowed;
};

static void v0_beam_start(struct v0_beam_state *beam, int allow_panel_sync)
{
    int out_fd[2] = {-1, -1}, in_fd[2] = {-1, -1};
    if (pipe(out_fd) < 0) return;
    if (pipe(in_fd) < 0) {
        close(out_fd[0]);
        close(out_fd[1]);
        return;
    }
    if (fcntl(out_fd[0], F_SETFL, O_NONBLOCK) < 0 || fcntl(out_fd[1], F_SETFL, O_NONBLOCK) < 0 ||
        fcntl(out_fd[0], F_SETFD, FD_CLOEXEC) < 0 ||
        fcntl(in_fd[0], F_SETFL, O_NONBLOCK) < 0 || fcntl(in_fd[1], F_SETFL, O_NONBLOCK) < 0 ||
        fcntl(in_fd[1], F_SETFD, FD_CLOEXEC) < 0) {
        close(out_fd[0]); close(out_fd[1]);
        close(in_fd[0]); close(in_fd[1]);
        return;
    }
    char out_num[16], in_num[16];
    snprintf(out_num, sizeof(out_num), "%d", out_fd[1]);
    snprintf(in_num, sizeof(in_num), "%d", in_fd[0]);
    pid_t child = fork();
    if (child == 0) {
        execl("/proc/self/exe", "analog_view", "--beam-clock-fd", out_num, in_num, (char *)NULL);
        _exit(127);
    }
    close(out_fd[1]);
    close(in_fd[0]);
    if (child < 0) {
        close(out_fd[0]);
        close(in_fd[1]);
        return;
    }
    beam->clock_fd = out_fd[0];
    beam->cmd_fd = in_fd[1];
    beam->clock_pid = child;
    beam->panel_sync_allowed = allow_panel_sync;
    rk_beam_pacer_init(&beam->pacer);
}

static void v0_beam_release_front(struct v0_beam_state *beam)
{
    if (beam->front) {
        v0_retire_beam_front(beam->front);
        beam->front = NULL;
    }
    beam->seed = 0;
    beam->target = 0;
}

static void v0_beam_disarm(struct v0_beam_state *beam, struct rk_beam_ring *ring, int miss, int permanent)
{
    if (ring) {
        __atomic_store_n(&ring->enabled, 0u, __ATOMIC_RELEASE);
        while (rk_beam_peek(ring)) rk_beam_consume(ring);
        if (beam->front && miss) __atomic_add_fetch(&ring->misses, 1u, __ATOMIC_RELAXED);
    }
    v0_beam_release_front(beam);
    beam->tracing = 0;
    if (permanent) {
        beam->failed = 1;
        v0_restore_panel_mode();
    }
}

static void v0_beam_stop(struct v0_beam_state *beam, struct rk_beam_ring *ring)
{
    v0_beam_disarm(beam, ring, 0, 0);
    if (beam->cmd_fd >= 0) close(beam->cmd_fd);
    if (beam->clock_fd >= 0) close(beam->clock_fd);
    if (beam->clock_pid > 0) {
        kill(beam->clock_pid, SIGKILL);
        (void)waitpid(beam->clock_pid, NULL, WNOHANG);
    }
    v0_restore_panel_mode();
    *beam = (struct v0_beam_state){.clock_fd = -1, .cmd_fd = -1};
}

static int v0_beam_send_panel_cmd(struct v0_beam_state *beam, struct rk_beam_ring *ring,
                                  uint32_t op, unsigned height, uint64_t target_at_us)
{
    if (!beam->panel_sync_allowed || !V0.timing_ready || beam->cmd_fd < 0)
        return 0;
    uint32_t field_ns = ring ? __atomic_load_n(&ring->field_ns, __ATOMIC_RELAXED) : 0u;
    uint32_t warm_x100 = ring ? __atomic_load_n(&ring->warm_ppm_x100, __ATOMIC_RELAXED) : 0u;
    int32_t skew_x100 = ring ? __atomic_load_n(&ring->skew_ppm_x100, __ATOMIC_RELAXED) : 0;
    uint32_t h = 0, v = 0;
    if (!rk_beam_choose_timing(height, field_ns, skew_x100, warm_x100, &h, &v))
        return 0;

    struct v0_beam_cmd cmd = {
        .op = op,
        .gen = ++beam->cmd_gen,
        .h = h,
        .v = v,
        .target_at_us = target_at_us,
    };
    if (write(beam->cmd_fd, &cmd, sizeof(cmd)) != sizeof(cmd)) {
        beam->cmd_gen--;
        return 0;
    }
    V0.timing_modified = 1;
    beam->set_h = h;
    beam->set_v = v;
    beam->last_cmd_us = v0_now_us();
    if (ring)
        __atomic_add_fetch(&ring->panel_syncs, 1u, __ATOMIC_RELAXED);
    return 1;
}

static void v0_beam_flush(const uint8_t *plane, unsigned stride, unsigned first, unsigned end)
{
#if defined(__aarch64__)
    for (unsigned row = first; row < end; row++)
        for (unsigned x = 0; x < V0_PANEL_W; x += 64u)
            __asm__ volatile("dc cvac, %0" :: "r"(plane + (size_t)row * stride + x) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
#else
    (void)plane; (void)stride; (void)first; (void)end;
#endif
}

static void v0_beam_handle_window_decision(struct v0_beam_state *beam, struct rk_beam_ring *ring,
                                           unsigned height)
{
    __atomic_store_n(&ring->lead_us, beam->pacer.last_third_lead, __ATOMIC_RELAXED);
    if (beam->pacer.fallback_whole) {
        /* Budget of 3 panel re-syncs + 3 consecutive 30-field bad windows exhausted:
         * fall back to stable whole-field presentation until signal/standard resets. */
        v0_beam_disarm(beam, ring, 1, 0);
        return;
    }
    if (beam->pacer.need_phase_sync) {
        if (beam->front)
            __atomic_add_fetch(&ring->misses, 1u, __ATOMIC_RELAXED);
        v0_beam_release_front(beam);
        uint64_t target_at = beam->clock.edge_us + beam->pacer.phase_shift_us;
        if (v0_beam_send_panel_cmd(beam, ring, V0_BEAM_CMD_PHASE, height, target_at)) {
            rk_beam_pacer_mark_synced(&beam->pacer);
        } else {
            /* Passive mode without panel_sync permission: keep measuring until phase fits */
            beam->pacer.need_phase_sync = 0u;
        }
    }
}

static void v0_beam_update(struct v0_beam_state *beam, struct rk_beam_ring *ring, unsigned height)
{
    if (beam->clock_fd < 0 || !ring || beam->failed) return;

    struct v0_beam_clock_msg sample;
    ssize_t n;
    while ((n = read(beam->clock_fd, &sample, sizeof(sample))) == sizeof(sample)) {
        beam->clock = sample.clock;
        beam->ack_gen = sample.ack_gen;
        if (sample.clock.period_us) {
            uint32_t mhz = (uint32_t)(1000000000ull / sample.clock.period_us);
            __atomic_store_n(&ring->panel_hz_milli, mhz, __ATOMIC_RELAXED);
        }
    }
    if (n == 0) {
        v0_beam_disarm(beam, ring, 1, 1);
        close(beam->clock_fd);
        beam->clock_fd = -1;
        return;
    }

    uint64_t now = v0_now_us();
    uint32_t reset = __atomic_load_n(&ring->reset, __ATOMIC_ACQUIRE);
    if (reset != beam->reset || (height && beam->height && height != beam->height)) {
        beam->reset = reset;
        v0_beam_release_front(beam);
        rk_beam_pacer_reset_signal(&beam->pacer);
        beam->height = height;
        beam->aborted_field = 0;
    }
    if (height != 240u && height != 288u) {
        if (beam->front) v0_beam_release_front(beam);
        return;
    }
    beam->height = height;

    if (beam->pacer.fallback_whole)
        return;

    /* Wait for an in-flight panel rate/phase command to settle in the clock child. */
    if (beam->cmd_gen != beam->ack_gen) {
        if (now - beam->last_cmd_us > 1500000u)
            beam->ack_gen = beam->cmd_gen;
        else
            return;
    }

    /* Switch panel from stock 100 Hz (or wrong standard) to matched 59.94 / 50.00 Hz rate! */
    if (!rk_beam_clock_matches(&beam->clock, height)) {
        v0_beam_release_front(beam);
        if (now - beam->last_cmd_us >= 250000u)
            (void)v0_beam_send_panel_cmd(beam, ring, V0_BEAM_CMD_RATE, height, 0u);
        return;
    }

    if (!beam->tracing) {
        beam->tracing = 1;
        __atomic_store_n(&ring->enabled, 1u, __ATOMIC_RELEASE);
    }

    if (beam->clock.edge_us == 0u || now < beam->clock.edge_us ||
        now - beam->clock.edge_us > 3u * beam->clock.period_us) {
        /* Transient VSync wait gap: skip active writes for the current field only */
        beam->target = 0;
        return;
    }

    if (beam->front && now - beam->last_progress > 8u * beam->clock.period_us) {
        /* Signal stalled for >8 fields: release front buffer cleanly back to whole-field path */
        v0_beam_release_front(beam);
        return;
    }

    /* Consume available stripes. Single late stripes abort ONLY the current field! */
    for (unsigned work = 0; work < RK_BEAM_SLOTS; work++) {
        const struct rk_beam_stripe *s = rk_beam_peek(ring);
        if (!s) break;
        unsigned row = s->row, end = row + RK_BEAM_ROWS;
        uint32_t field = s->field;
        uint64_t obs_us = s->ready_us ? s->ready_us : v0_now_us();

        if (!field || s->height != height || row % RK_BEAM_ROWS || end > height ||
            field == __atomic_load_n(&ring->invalid_field, __ATOMIC_ACQUIRE)) {
            rk_beam_consume(ring);
            if (beam->target && field == beam->field) {
                beam->aborted_field = field;
                beam->target = 0;
            }
            continue;
        }

        if (field == beam->aborted_field) {
            rk_beam_consume(ring);
            continue;
        }

        unsigned top = rk_scale_row_start(row, height, V0_PANEL_H);
        unsigned uv_top = 2u * rk_scale_row_start(row / 2u, height / 2u, V0_PANEL_H / 2u);
        unsigned bottom = 2u * rk_scale_row_start(end / 2u, height / 2u, V0_PANEL_H / 2u);

        /* Phase-measurement mode prior to locking VSync phase & seeding `beam->front` */
        if (!beam->pacer.phase_aligned) {
            if (!row) rk_beam_pacer_begin_field(&beam->pacer);
            rk_beam_pacer_observe_row(&beam->pacer, &beam->clock, top, obs_us);
            rk_beam_consume(ring);
            if (end == height && rk_beam_pacer_finish_field(&beam->pacer, beam->clock.period_us)) {
                v0_beam_handle_window_decision(beam, ring, height);
                if (beam->pacer.phase_aligned && !beam->front)
                    beam->seed = 1;
            }
            continue;
        }

        if (!beam->front) {
            beam->seed = 1;
            rk_beam_consume(ring);
            continue;
        }

        now = v0_now_us();
        if (!row) {
            if (beam->target) {
                /* Previous field missed its final stripe(s); finalize & start new field cleanly */
                if (rk_beam_pacer_finish_field(&beam->pacer, beam->clock.period_us))
                    v0_beam_handle_window_decision(beam, ring, height);
                beam->target = 0;
                if (!beam->front) { rk_beam_consume(ring); return; }
            }
            rk_beam_pacer_begin_field(&beam->pacer);
            if (now < beam->ready_after) {
                rk_beam_consume(ring);
                beam->aborted_field = field;
                continue;
            }
            uint64_t target = rk_beam_target_window(&beam->clock, now, top, bottom,
                                                    RK_BEAM_ACTIVE_LEAD_US, 8500u);
            int32_t lead0 = rk_beam_pacer_observe_row(&beam->pacer, &beam->clock, top, now);
            if (!target) {
                /* Single field row-0 arrived late: skip ONLY this field, keep beam->front armed! */
                rk_beam_pacer_note_late_field(&beam->pacer, lead0 < 0 ? lead0 : 0);
                __atomic_add_fetch(&ring->late_stripes, 1u, __ATOMIC_RELAXED);
                beam->aborted_field = field;
                rk_beam_consume(ring);
                if (rk_beam_pacer_finish_field(&beam->pacer, beam->clock.period_us)) {
                    v0_beam_handle_window_decision(beam, ring, height);
                    if (!beam->front) return;
                }
                continue;
            }
            beam->target = target;
            beam->field = field;
            beam->next_row = 0u;
        }

        if (!beam->target) {
            rk_beam_consume(ring);
            continue;
        }

        now = v0_now_us();
        int32_t lead = rk_beam_pacer_observe_row(&beam->pacer, &beam->clock, top, now);
        if (field != beam->field || row != beam->next_row ||
            !rk_beam_can_write_lead(&beam->clock, beam->target, now, top, bottom,
                                    RK_BEAM_ACTIVE_LEAD_US)) {
            /* Single stripe missed its scanout deadline: abort remainder of THIS field only! */
            rk_beam_consume(ring);
            __atomic_add_fetch(&ring->late_stripes, 1u, __ATOMIC_RELAXED);
            rk_beam_pacer_note_late_field(&beam->pacer, lead < 0 ? lead : 0);
            beam->aborted_field = field;
            beam->target = 0;
            if (rk_beam_pacer_finish_field(&beam->pacer, beam->clock.period_us)) {
                v0_beam_handle_window_decision(beam, ring, height);
                if (!beam->front) return;
            }
            continue;
        }

        if (bottom > V0_BEAM_TOP) {
            v0_buf_t *b = beam->front;
            v0_scale_nv12_rows(s->y, s->uv, height, row, end, V0_BEAM_TOP, b->y, b->uv, b->stride);
            unsigned luma_start = rk_scale_row_start(row, height, V0_PANEL_H);
            unsigned luma_end = rk_scale_row_start(end, height, V0_PANEL_H);
            if (luma_start < V0_BEAM_TOP) luma_start = V0_BEAM_TOP;
            if (uv_top < V0_BEAM_TOP) uv_top = V0_BEAM_TOP;
            v0_beam_flush(b->y, b->stride, luma_start, luma_end);
            v0_beam_flush(b->uv, b->stride, uv_top / 2u, bottom / 2u);
            if (v0_now_us() + RK_BEAM_POST_FLUSH_LEAD_US >=
                rk_beam_row_time(&beam->clock, beam->target, top)) {
                /* Flush completed tight against scanout: stop mutating further stripes of this field */
                rk_beam_consume(ring);
                __atomic_add_fetch(&ring->late_stripes, 1u, __ATOMIC_RELAXED);
                rk_beam_pacer_note_late_field(&beam->pacer, 0);
                beam->aborted_field = field;
                beam->target = 0;
                beam->last_progress = v0_now_us();
                if (rk_beam_pacer_finish_field(&beam->pacer, beam->clock.period_us)) {
                    v0_beam_handle_window_decision(beam, ring, height);
                    if (!beam->front) return;
                }
                continue;
            }
        }

        rk_beam_consume(ring);
        beam->next_row = end;
        beam->last_progress = v0_now_us();
        if (end == height) {
            beam->target = 0;
            __atomic_add_fetch(&ring->shown, 1u, __ATOMIC_RELAXED);
            if (rk_beam_pacer_finish_field(&beam->pacer, beam->clock.period_us)) {
                v0_beam_handle_window_decision(beam, ring, height);
                if (!beam->front) return;
            }
        }
    }
}

#endif
