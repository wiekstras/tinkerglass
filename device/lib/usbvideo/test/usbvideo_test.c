// SPDX-License-Identifier: AGPL-3.0-or-later
/* The USB pump with FIFOs standing in for the FunctionFS endpoint files: bytes cross in both
 * directions, a session ends when the stream breaks, and the interface can be opened again.
 * The interface lock: one program at a time, a second one learns who has it, and a holder
 * that dies gives it back. Replacing a holder signals only a live program of that name running
 * this binary, never a pid the lock merely mentions. A dead holder's text never names the
 * next one, and a holder that cannot write its text lets go. */
#include <assert.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>

#ifndef TG_USB_FFS_DIR                    /* usbvideo.test.ts gives each run its own */
#define TG_USB_FFS_DIR "/tmp/tg-usbvideo-test"
#endif
#define TG_USBVIDEO_LOCK TG_USB_FFS_DIR "/video.lock"
#include "../usbvideo.c"

void vlog(const char *fmt, ...) { (void)fmt; }

static void read_exact(int fd, void *buf, size_t n) {
    uint8_t *p = buf;
    struct pollfd pf = { .fd = fd, .events = POLLIN };
    while (n) {
        assert(poll(&pf, 1, 3000) == 1);
        ssize_t r = read(fd, p, n);
        assert(r > 0);
        p += r;
        n -= (size_t)r;
    }
}

static void lock_tests(void) {
    char holder[64], want[64];
    assert(bulk_open("screencast", holder, sizeof holder) >= 0);
    snprintf(want, sizeof want, "screencast (pid %d, start %llu)", (int)getpid(), proc_start((int)getpid()));

    /* another program (its own open file description of the lock) */
    pid_t p = fork();
    if (p == 0) {
        g_lock = -1;
        int r = lock_take("pcdisplay", holder, sizeof holder);
        _exit(r == -1 && errno == EBUSY && !strcmp(holder, want) ? 0 : 1);
    }
    int st;
    assert(waitpid(p, &st, 0) == p && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    bulk_close();

    /* free again; a holder that dies without closing gives it back */
    p = fork();
    if (p == 0) {
        g_lock = -1;
        _exit(lock_take("pcdisplay", NULL, 0) == 0 ? 0 : 1);   /* exits holding it */
    }
    assert(waitpid(p, &st, 0) == p && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    assert(lock_take("screencast", holder, sizeof holder) == 0);
    lock_release();

    /* busy: bulk_open fails before it touches the endpoints, and names the holder */
    int ready[2];
    assert(pipe(ready) == 0);
    p = fork();
    if (p == 0) {
        g_lock = -1;
        lock_take("pcdisplay", NULL, 0);
        (void)!write(ready[1], "x", 1);
        pause();
        _exit(0);
    }
    char c;
    assert(read(ready[0], &c, 1) == 1);
    errno = 0;
    assert(bulk_open("screencast", holder, sizeof holder) == -1 && errno == EBUSY);
    snprintf(want, sizeof want, "pcdisplay (pid %d, start %llu)", (int)p, proc_start((int)p));
    assert(!strcmp(holder, want));
    assert(g_ep_out < 0 && g_ep_in < 0 && g_lock < 0);
    kill(p, SIGKILL);
    assert(waitpid(p, &st, 0) == p);
    assert(bulk_open("screencast", holder, sizeof holder) >= 0);
    bulk_close();
}

/* a child holding the interface as `who` until it is signalled */
static pid_t holder_child(const char *who) {
    int ready[2];
    assert(pipe(ready) == 0);
    pid_t p = fork();
    assert(p >= 0);
    if (p == 0) {
        g_lock = -1;
        if (lock_take(who, NULL, 0) < 0) _exit(1);
        (void)!write(ready[1], "x", 1);
        for (;;) pause();
    }
    close(ready[1]);                       /* a child that fails before its byte gives EOF, not a hang */
    char c;
    assert(read(ready[0], &c, 1) == 1);
    close(ready[0]);
    return p;
}

static void lock_text(const char *fmt, int pid, unsigned long long start) {
    char b[96];
    int n = snprintf(b, sizeof b, fmt, pid, start);
    int fd = open(TG_USBVIDEO_LOCK, O_WRONLY | O_CLOEXEC);
    assert(fd >= 0 && ftruncate(fd, 0) == 0 && pwrite(fd, b, (size_t)n, 0) == n);
    close(fd);
}

static int alive(pid_t p) {
    int st;
    return waitpid(p, &st, WNOHANG) == 0;
}

static void signal_tests(void) {
    int st;
    /* the start time is /proc/<pid>/stat's field 22 */
    char cmd[96], out[32] = "";
    snprintf(cmd, sizeof cmd, "awk '{print $22}' /proc/%d/stat", (int)getpid());
    FILE *f = popen(cmd, "r");
    assert(f && fgets(out, sizeof out, f));
    pclose(f);
    assert(strtoull(out, NULL, 10) == proc_start((int)getpid()) && proc_start((int)getpid()) > 0);

    /* a live Screen Cast bridge of this binary: signalled; another program's name: not */
    pid_t a = holder_child("screencast");
    int pfd = (int)syscall(SYS_pidfd_open, (int)getpid(), 0);
    if (pfd < 0) {                         /* no pidfds here: nothing is ever sent */
        assert(errno == ENOSYS && bulk_signal_holder("screencast", NULL, SIGTERM) == 0 && alive(a));
        kill(a, SIGKILL);
        assert(waitpid(a, &st, 0) == a);
        return;
    }
    close(pfd);
    assert(bulk_signal_holder("pcdisplay", NULL, SIGTERM) == 0 && alive(a));
    assert(bulk_signal_holder("screencast", NULL, SIGTERM) == 1);
    assert(waitpid(a, &st, 0) == a && WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM);

    /* a pid the lock names that is not that bridge: never signalled */
    a = holder_child("screencast");
    unsigned long long start = proc_start((int)a);
    pid_t other = fork();                  /* another program (sleep), alive, its real start time */
    if (other == 0) { execlp("sleep", "sleep", "30", (char *)NULL); _exit(127); }
    for (int i = 0; i < 100 && exe_name((int)other, out, sizeof out) == 0 && !strcmp(out, "usbvideo"); i++) usleep(10000);
    lock_text("screencast (pid %d, start %llu)\n", (int)other, proc_start((int)other));
    assert(bulk_signal_holder("screencast", NULL, SIGTERM) == 0 && alive(other));
    lock_text("screencast (pid %d, start %llu)\n", (int)a, start + 1);   /* the pid reused by a later process */
    assert(bulk_signal_holder("screencast", NULL, SIGTERM) == 0 && alive(a));
    lock_text("screencast (pid %d)\n", (int)a, 0);                       /* no start time: nothing to check */
    assert(bulk_signal_holder("screencast", NULL, SIGTERM) == 0 && alive(a));
    lock_text("screencast (pid %d, start %llu)\n", (int)a, start);
    /* a signal meant for an earlier holder: the lock names another one now, so nothing is sent */
    char was[96], now[96];
    snprintf(was, sizeof was, "screencast (pid %d, start %llu)", (int)a, start + 1);
    snprintf(now, sizeof now, "screencast (pid %d, start %llu)", (int)a, start);
    assert(bulk_signal_holder("screencast", was, SIGKILL) == 0 && alive(a));
    assert(bulk_signal_holder("screencast", now, SIGKILL) == 1);
    assert(waitpid(a, &st, 0) == a && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);
    kill(other, SIGKILL);
    assert(waitpid(other, &st, 0) == other);

    /* the holder died and was reaped: its stale text names nobody */
    lock_text("screencast (pid %d, start %llu)\n", (int)a, start);
    assert(bulk_signal_holder("screencast", NULL, SIGTERM) == 0);
}

/* a new holder that has not written its text yet: a dead holder's text is not passed on as its name */
static void stale_tests(void) {
    int st;
    char now[96];
    pid_t a = holder_child("screencast");
    unsigned long long start = proc_start((int)a);
    kill(a, SIGKILL);
    siginfo_t si;
    assert(waitid(P_PID, (id_t)a, &si, WEXITED | WNOWAIT) == 0);   /* exited, not reaped: a zombie */
    pid_t b = holder_child("pcdisplay");
    lock_text("screencast (pid %d, start %llu)\n", (int)a, start);
    char holder[96] = "x";
    errno = 0;
    assert(lock_take("screencast", holder, sizeof holder) == -1 && errno == EBUSY && holder[0] == 0);
    assert(waitpid(a, &st, 0) == a);                                   /* and once reaped */
    strcpy(holder, "x");
    assert(lock_take("screencast", holder, sizeof holder) == -1 && errno == EBUSY && holder[0] == 0);
    lock_text("pcdisplay (pid %d, start %llu)\n", (int)b, proc_start((int)b));
    assert(lock_take("screencast", holder, sizeof holder) == -1 && errno == EBUSY);
    snprintf(now, sizeof now, "pcdisplay (pid %d, start %llu)", (int)b, proc_start((int)b));
    assert(!strcmp(holder, now));
    kill(b, SIGKILL);
    assert(waitpid(b, &st, 0) == b);
}

/* a holder that cannot write its text does not keep the interface, even while it lives on */
static void unwritten_tests(void) {
    int result[2], hold[2];
    assert(pipe(result) == 0 && pipe(hold) == 0);
    pid_t p = fork();
    assert(p >= 0);
    if (p == 0) {
        g_lock = -1;
        close(hold[1]);
        signal(SIGXFSZ, SIG_IGN);
        struct rlimit rl = { 8, 8 };           /* shorter than any holder text: the write comes up short */
        char r = setrlimit(RLIMIT_FSIZE, &rl) < 0 ? '2' : lock_take("screencast", NULL, 0) == -1 && g_lock < 0 ? '0' : '1';
        (void)!write(result[1], &r, 1);
        char c;
        (void)!read(hold[0], &c, 1);           /* alive until the parent has taken the lock */
        _exit(0);
    }
    close(result[1]);
    close(hold[0]);
    char r = 0;
    assert(read(result[0], &r, 1) == 1 && r == '0');
    assert(lock_take("pcdisplay", NULL, 0) == 0);
    lock_release();
    close(hold[1]);
    close(result[0]);
    int st;
    assert(waitpid(p, &st, 0) == p && WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

/* What this test creates in the fixture, removed without a shell (the path may hold spaces); the
 * directory itself only when empty, so a wrong path is never emptied. */
static void fixture_clean(void) {
    unlink(EP_OUT);
    unlink(EP_IN);
    unlink(TG_USBVIDEO_LOCK);
    rmdir(TG_USB_FFS_DIR);
}

int main(void) {
    fixture_clean();
    assert(mkdir(TG_USB_FFS_DIR, 0700) == 0);
    assert(!bulk_ready());
    assert(mkfifo(EP_OUT, 0600) == 0 && mkfifo(EP_IN, 0600) == 0);
    assert(bulk_ready());

    /* the "host" ends, opened first so that the bridge's opens don't block */
    int host_out = open(EP_OUT, O_RDWR | O_NONBLOCK);     /* host to goggles: we write */
    int host_in = open(EP_IN, O_RDWR | O_NONBLOCK);       /* goggles to host: we read */
    assert(host_out >= 0 && host_in >= 0);

    for (int round = 0; round < 3; round++) {             /* a session, then the interface again */
        int fd = bulk_open("pcdisplay", NULL, 0);
        assert(fd >= 0);
        assert(bulk_open("pcdisplay", NULL, 0) == fd);    /* idempotent while open */

        uint8_t rec[300];
        for (size_t i = 0; i < sizeof rec; i++) rec[i] = (uint8_t)(i + round);
        assert(write(host_out, rec, sizeof rec) == (ssize_t)sizeof rec);
        uint8_t got[sizeof rec];
        read_exact(fd, got, sizeof got);
        assert(!memcmp(rec, got, sizeof rec));

        for (size_t i = 0; i < sizeof rec; i++) rec[i] = (uint8_t)(255 - i - round);
        assert(write(fd, rec, sizeof rec) == (ssize_t)sizeof rec);
        read_exact(host_in, got, sizeof got);
        assert(!memcmp(rec, got, sizeof rec));

        if (round == 1) {                                 /* the endpoint breaks: the session ends */
            shutdown(g_pump_fd, SHUT_RDWR);
            struct pollfd pf = { .fd = fd, .events = POLLIN };
            assert(poll(&pf, 1, 3000) == 1);
            char c;
            assert(recv(fd, &c, 1, 0) == 0);              /* EOF, not a hang */
        }
        bulk_close();                                     /* joins the pumps blocked in the endpoints */
    }
    bulk_close();                                         /* closing twice is fine */
    lock_tests();
    signal_tests();
    stale_tests();
    unwritten_tests();
    fixture_clean();
    puts("usb video interface ok");
    return 0;
}
