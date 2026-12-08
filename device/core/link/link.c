// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * core.link — serves the two control interfaces of the tinkerglass USB mode ("control 0" and
 * "control 1", docs/architecture.md, "Control link"): the control protocol of
 * contract/tinkerglass-control.proto, the same on both interfaces.
 *
 *   tinkerglass_link <version dir>     started by tgd with every session (like the hub)
 *
 * Why its own process: tgd stays small (it is the safety-critical part), tg-usbd only holds
 * the interfaces' ep0 and outlives sessions (restarting it unbinds USB, and it keeps the binary
 * of the boot until the next boot), and the requests need a session anyway (Launch goes through
 * core.menu in the UI). A crash here closes the two control interfaces and nothing else; tgd
 * restarts it.
 *
 * Requests: launch, status (with tgd's), settings (through the writer every client shares,
 * tgc_cfg_*), files (read anything readable here; write anywhere but /system and /vendor, whole
 * files only: next to it, then renamed), disk usage, UI reload, reboot or power-off. Events: a
 * subscriber hears when the session's state or a mod's settings changed (an event thread per
 * interface looks twice a second).
 *
 * One thread per interface: open the two endpoint files (ep1 host to goggles, ep2 goggles to
 * host; tg-usbd holds ep0), read one framed message per transfer, answer, repeat; reopen after
 * an error. A request is answered before the next one is read, so a client sees its answers in
 * order. Launch writes core.menu's launch request (run/menu/launch.req, the path of a menu tap)
 * and waits for the app to report ready (`ready` with its pid in its run dir).
 *
 * Host test builds (-DTG_HOST) put every device path under $TG_ROOT (tgc_path).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

#include "pb_decode.h"
#include "pb_encode.h"
#include "tgc.h"
#include "tinkerglass-control.pb.h"

#ifndef TG_BUILD_VERSION
#define TG_BUILD_VERSION "dev"
#endif

#define NIF 2
#define FRAME_MAGIC 'T'
#define FRAME_VERSION 1
#define FRAME_HDR 8
#define PAYLOAD_MAX TG_LIMIT_LINK_PAYLOAD_MAX
#define PACKET 512                       /* high-speed bulk packets; a multiple of it gets a ZLP */
#define BUF_CAP (((FRAME_HDR + PAYLOAD_MAX + PACKET - 1) / PACKET + 1) * PACKET)
#define MAX_ENTRIES 32
#define MAX_ARGS_TOTAL 12

typedef tinkerglass_control_v1_ClientMessage client_msg;
typedef tinkerglass_control_v1_ServerMessage server_msg;
typedef tinkerglass_control_v1_Response response;

static const char *const g_func[NIF] = { TG_USB_FUNCTIONS_CONTROL0, TG_USB_FUNCTIONS_CONTROL1 };
static char g_version_dir[TGC_PATH_MAX];
static volatile sig_atomic_t g_term;
static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_launch_mu = PTHREAD_MUTEX_INITIALIZER;

typedef struct iface {
    int n;
    int out, in;                         /* ep1 (we read), ep2 (we write; under wmu) */
    int fifo;                            /* host tests: the endpoints are fifos */
    pthread_mutex_t wmu;                 /* one writer at a time: answers and events */
    atomic_uint topics;                  /* the subscription: 1 << Topic */
    pthread_t thread, ev_thread;
    atomic_int done, ev_done;
} iface;
static iface g_if[NIF];

static void lg(char level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void lg(char level, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    pthread_mutex_lock(&g_log_mu);
    tgc_vlog(level, "link", fmt, ap);
    pthread_mutex_unlock(&g_log_mu);
    va_end(ap);
}

static void on_term(int sig) { (void)sig; g_term = 1; }
static void on_wake(int sig) { (void)sig; }

static void set_msg(response *r, int code, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void set_msg(response *r, int code, const char *fmt, ...) {
    r->code = (tinkerglass_control_v1_Code)code;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(r->message, sizeof r->message, fmt, ap);
    va_end(ap);
}

/* ---- apps: the menu file, processes, ready markers -------------------------------------- */

typedef struct entry {
    char id[64], mod[64], label[48];
    char run[TGC_PATH_MAX];              /* the program's real path */
} entry;

/* App entries of the running version's menu file (the format core.menu reads:
 * <id>\t<priority>\t<label>\t<subtitle>\t<icon>\t<run>\t<args>). */
static int load_entries(entry *e, int max) {
    char path[TGC_PATH_MAX];
    snprintf(path, sizeof path, "%s/%s", g_version_dir, TG_FILE_MENU);
    FILE *f = fopen(path, "re");
    if (!f) return 0;
    char line[1024];
    int n = 0;
    while (n < max && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *field[7], *p = line;
        int nf = 0;
        while (nf < 7 && (field[nf] = strsep(&p, "\t"))) nf++;
        if (nf < 7 || !field[0][0] || !field[5][0] || strstr(field[5], "..")) continue;
        entry *x = &e[n++];
        snprintf(x->id, sizeof x->id, "%s", field[0]);
        snprintf(x->mod, sizeof x->mod, "%s", field[0]);
        char *dot = strrchr(x->mod, '.');          /* mod id: the entry id before its last '.' */
        if (dot) *dot = 0;
        snprintf(x->label, sizeof x->label, "%s", field[2]);
        snprintf(x->run, sizeof x->run, "%s/%s", g_version_dir, field[5]);
    }
    fclose(f);
    return n;
}

static const entry *find_entry(const entry *e, int n, const char *name) {
    for (int i = 0; i < n; i++) if (!strcmp(e[i].id, name)) return &e[i];
    for (int i = 0; i < n; i++) if (!strcmp(e[i].mod, name)) return &e[i];
    return NULL;
}

/* Is pid running the program `run`? (/proc/<pid>/exe, as tgd's stop_apps; a zombie has none) */
static int runs(pid_t pid, const char *run) {
    if (pid <= 0) return 0;
    char p[64], exe[TGC_PATH_MAX];
    snprintf(p, sizeof p, "/proc/%d/exe", (int)pid);
    ssize_t k = readlink(p, exe, sizeof exe - 1);
    if (k <= 0) return 0;
    exe[k] = 0;
    return !strcmp(exe, run);
}

/* The parent of pid (field 4 of /proc/<pid>/stat, after the command that may hold spaces and parentheses); 0 if unknown. */
static pid_t parent_of(pid_t pid) {
    char p[64], b[512];
    snprintf(p, sizeof p, "/proc/%d/stat", (int)pid);
    FILE *f = fopen(p, "re");
    size_t n = f ? fread(b, 1, sizeof b - 1, f) : 0;
    if (f) fclose(f);
    b[n] = 0;
    const char *rp = strrchr(b, ')');
    int ppid = 0;
    return rp && sscanf(rp + 1, " %*c %d", &ppid) == 1 ? (pid_t)ppid : 0;
}

/* A process running `run`, other than `skip`; 0 if none. A process whose parent runs the same program is one of its
 * workers (Screen Cast's network sessions), not the app a launch started or replaced. */
static pid_t find_pid(const char *run, pid_t skip) {
    DIR *d = opendir("/proc");
    if (!d) return 0;
    pid_t found = 0;
    struct dirent *de;
    while (!found && (de = readdir(d))) {
        if (de->d_name[0] < '1' || de->d_name[0] > '9') continue;
        pid_t pid = (pid_t)atoi(de->d_name);
        if (pid != skip && runs(pid, run) && !runs(parent_of(pid), run)) found = pid;
    }
    closedir(d);
    return found;
}

/* The pid in run/<mod>/ready (an app writes it once it serves its clients), 0 if none. */
static pid_t ready_pid(const char *mod) {
    char dir[TGC_PATH_MAX], p[TGC_PATH_MAX], b[32];
    tgc_join(dir, sizeof dir, TG_PATH_RUN, mod);
    snprintf(p, sizeof p, "%s/%s", dir, TG_FILE_APP_READY);
    if (tgc_read(p, b, sizeof b) <= 0) return 0;
    return (pid_t)atoi(b);
}

/* ---- requests ------------------------------------------------------------------------------ */

static int valid_arg(const char *a) {
    if (!*a) return 0;
    for (const unsigned char *c = (const unsigned char *)a; *c; c++)
        if (*c <= ' ' || *c == 0x7f) return 0;
    return 1;
}

static void do_launch(const tinkerglass_control_v1_Launch *l, response *r) {
    if (!tgc_valid_token(l->entry, sizeof l->entry - 1)) {
        set_msg(r, tinkerglass_control_v1_Code_CODE_INVALID, "Launch needs an entry id");
        return;
    }
    if (l->args_count > MAX_ARGS_TOTAL) {
        set_msg(r, tinkerglass_control_v1_Code_CODE_INVALID, "at most %d arguments", MAX_ARGS_TOTAL);
        return;
    }
    char args[900];
    int alen = 0;
    args[0] = 0;
    for (pb_size_t i = 0; i < l->args_count; i++) {
        if (!valid_arg(l->args[i])) {
            set_msg(r, tinkerglass_control_v1_Code_CODE_INVALID, "argument %u is empty or has whitespace", (unsigned)i + 1);
            return;
        }
        alen += snprintf(args + alen, sizeof args - (size_t)alen, " %s", l->args[i]);
    }

    pthread_mutex_lock(&g_launch_mu);
    static entry e[MAX_ENTRIES];         /* only under g_launch_mu */
    int n = load_entries(e, MAX_ENTRIES);
    const entry *x = find_entry(e, n, l->entry);
    if (!x) {
        set_msg(r, tinkerglass_control_v1_Code_CODE_NOT_INSTALLED,
                "no app \"%s\" in the installed tinkerglass version (is its mod installed?)", l->entry);
        goto out;
    }
    char line[1000];
    int len = snprintf(line, sizeof line, "%s%s\n", x->id, args);
    if (len >= 511) {                    /* core.menu reads one line of up to 511 bytes */
        set_msg(r, tinkerglass_control_v1_Code_CODE_INVALID, "the arguments are too long");
        goto out;
    }
    pid_t old = find_pid(x->run, 0);
    if (old && !l->replace) {
        set_msg(r, tinkerglass_control_v1_Code_CODE_ALREADY_RUNNING, "%s is already running (pid %d)", x->id, (int)old);
        r->which_body = tinkerglass_control_v1_Response_launch_tag;
        r->body.launch.pid = (uint32_t)old;
        r->body.launch.ready = ready_pid(x->mod) == old;
        goto out;
    }

    char req[TGC_PATH_MAX];
    tgc_join(req, sizeof req, TG_PATH_RUN, TG_FILE_LAUNCH_REQ);
    if (tgc_write_atomic(req, line, (size_t)len, 0644) < 0) {       /* tmp + rename: whole or not at all */
        set_msg(r, tinkerglass_control_v1_Code_CODE_NO_UI, "cannot write the launch request (%s): is the modded UI running?",
                strerror(errno));
        goto out;
    }
    lg('I', "launch %s%s (%u argument%s)%s", x->id, old ? " over a running one" : "", (unsigned)l->args_count,
       l->args_count == 1 ? "" : "s", l->ready_timeout_ms ? ", waiting for ready" : "");
    int64_t t0 = tgc_mono_ms();
    while (tgc_exists(req) && tgc_mono_ms() - t0 < TG_LIMIT_LINK_LAUNCH_TAKE_MS && !g_term) tgc_sleep_ms(25);
    if (tgc_exists(req)) {
        unlink(req);
        set_msg(r, tinkerglass_control_v1_Code_CODE_NO_UI,
                "the goggles' menu did not take the request: is the modded UI running (start the mods)?");
        goto out;
    }

    uint32_t wait = l->ready_timeout_ms > TG_LIMIT_LINK_READY_MAX_MS ? TG_LIMIT_LINK_READY_MAX_MS : l->ready_timeout_ms;
    int64_t deadline = tgc_mono_ms() + (wait ? wait : 3000);
    pid_t seen = 0;
    for (;;) {
        pid_t skip = runs(old, x->run) ? old : 0;   /* the old one, while it is still taking its leave */
        pid_t p = find_pid(x->run, skip);
        if (p) seen = p;
        pid_t rp = ready_pid(x->mod);
        if (rp > 0 && rp != old && runs(rp, x->run)) {
            r->which_body = tinkerglass_control_v1_Response_launch_tag;
            r->body.launch.pid = (uint32_t)rp;
            r->body.launch.ready = true;
            lg('I', "%s ready (pid %d) after %lld ms", x->id, (int)rp, (long long)(tgc_mono_ms() - t0));
            goto out;
        }
        if (!wait && p) {
            r->which_body = tinkerglass_control_v1_Response_launch_tag;
            r->body.launch.pid = (uint32_t)p;
            goto out;
        }
        if (seen && !p && !runs(seen, x->run)) {
            set_msg(r, tinkerglass_control_v1_Code_CODE_FAILED, "%s exited during its start (its log is in run/%s/)",
                    x->id, x->mod);
            lg('W', "%s", r->message);
            goto out;
        }
        if (tgc_mono_ms() >= deadline || g_term) break;
        tgc_sleep_ms(25);
    }
    if (seen) {
        set_msg(r, tinkerglass_control_v1_Code_CODE_TIMEOUT, "%s started (pid %d) but was not ready after %u ms",
                x->id, (int)seen, (unsigned)wait);
        r->which_body = tinkerglass_control_v1_Response_launch_tag;
        r->body.launch.pid = (uint32_t)seen;
    } else {
        set_msg(r, tinkerglass_control_v1_Code_CODE_FAILED, "%s did not start", x->id);
    }
    lg('W', "%s", r->message);
out:
    pthread_mutex_unlock(&g_launch_mu);
}

static long session_field(const char *s, const char *key, char *word, size_t n) {
    char k[32];
    snprintf(k, sizeof k, "%s=", key);
    const char *f = strstr(s, k);
    if (!f) return -1;
    f += strlen(k);
    if (word) {
        size_t l = strcspn(f, " \n");
        if (l >= n) l = n - 1;
        memcpy(word, f, l);
        word[l] = 0;
    }
    return strtol(f, NULL, 10);
}

static void tgd_status(char *out, size_t n);

static void do_status(response *r) {
    r->which_body = tinkerglass_control_v1_Response_status_tag;
    tinkerglass_control_v1_Status *s = &r->body.status;
    snprintf(s->version, sizeof s->version, "%s", TG_BUILD_VERSION);
    char p[TGC_PATH_MAX], info[256];
    tgc_join(p, sizeof p, TG_PATH_RUN, TG_FILE_SESSION);
    if (tgc_read(p, info, sizeof info) > 0) {
        session_field(info, "mode", s->session, sizeof s->session);
        s->healthy = session_field(info, "healthy", NULL, 0) == 1;
    }
    tgd_status(s->tgd, sizeof s->tgd);
    pthread_mutex_lock(&g_launch_mu);
    static entry e[MAX_ENTRIES];         /* only under g_launch_mu */
    int n = load_entries(e, MAX_ENTRIES);
    for (int i = 0; i < n && s->apps_count < sizeof s->apps / sizeof s->apps[0]; i++) {
        tinkerglass_control_v1_App *a = &s->apps[s->apps_count++];
        snprintf(a->entry, sizeof a->entry, "%s", e[i].id);
        snprintf(a->label, sizeof a->label, "%s", e[i].label);
        pid_t pid = find_pid(e[i].run, 0);
        a->pid = (uint32_t)pid;
        a->ready = pid && ready_pid(e[i].mod) == pid;
    }
    pthread_mutex_unlock(&g_launch_mu);
}

/* ---- status: tgd's own ------------------------------------------------------------------- */

/* Runs argv (no shell) and keeps its stdout in out; the exit status, -1 if it did not run. */
static int run_capture(char *const argv[], char *out, size_t n) {
    int fd[2];
    if (n) out[0] = 0;
    if (pipe2(fd, O_CLOEXEC) < 0) return -1;
    pid_t pid = fork();
    if (pid < 0) { close(fd[0]); close(fd[1]); return -1; }
    if (pid == 0) {
        dup2(fd[1], 1);
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, 0); dup2(dn, 2); }
        execv(argv[0], argv);
        _exit(127);
    }
    close(fd[1]);
    size_t len = 0;
    for (;;) {
        ssize_t r = read(fd[0], out + len, len + 1 < n ? n - 1 - len : 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        len += (size_t)r;
        if (len + 1 >= n) {             /* too long: drain the rest */
            char sink[512];
            while (read(fd[0], sink, sizeof sink) > 0) {}
            break;
        }
    }
    if (n) out[len < n ? len : n - 1] = 0;
    close(fd[0]);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* `tgd status`: its one JSON line (the last line that starts with '{'). */
static void tgd_status(char *out, size_t n) {
    char tgd[TGC_PATH_MAX];
    const char *own = getenv("TG_LINK_TGD");          /* host tests: the host build of tgd */
    if (own && *own) snprintf(tgd, sizeof tgd, "%s", own);
    else snprintf(tgd, sizeof tgd, "%s/%s", g_version_dir, TG_FILE_TGD);
    static __thread char buf[16384];
    char *argv[] = { tgd, "status", NULL };
    out[0] = 0;
    if (run_capture(argv, buf, sizeof buf) < 0) return;
    char *line = NULL;
    for (char *p = buf; p && *p;) {
        if (*p == '{') line = p;
        p = strchr(p, '\n');
        if (p) p++;
    }
    if (!line) return;
    size_t l = strcspn(line, "\n");
    if (l >= n) return;                              /* never a cut JSON */
    memcpy(out, line, l);
    out[l] = 0;
}

/* ---- settings ------------------------------------------------------------------------------ */

static int fill_mod(tinkerglass_control_v1_ModConfig *mc, const char *mod) {
    static __thread tgc_cfg_field f[32];
    int n = tgc_cfg_fields(mod, f, 32);
    if (n <= 0) return n;
    snprintf(mc->mod, sizeof mc->mod, "%s", mod);
    for (int i = 0; i < n && mc->values_count < sizeof mc->values / sizeof mc->values[0]; i++) {
        tinkerglass_control_v1_Setting *s = &mc->values[mc->values_count++];
        snprintf(s->key, sizeof s->key, "%s", f[i].key);
        if (tgc_cfg_get(mod, f[i].key, s->value, sizeof s->value) < 0) s->value[0] = 0;
    }
    return n;
}

static void do_get_config(const tinkerglass_control_v1_GetConfig *q, response *r) {
    r->which_body = tinkerglass_control_v1_Response_config_tag;
    tinkerglass_control_v1_Config *c = &r->body.config;
    if (q->mod[0]) {
        if (fill_mod(&c->mods[0], q->mod) <= 0) {
            r->which_body = 0;
            set_msg(r, tinkerglass_control_v1_Code_CODE_NOT_FOUND, "%s has no settings in the installed version", q->mod);
            return;
        }
        c->mods_count = 1;
        return;
    }
    char mods[2048];
    tgc_cfg_mods(mods, sizeof mods);
    char *save = NULL;
    for (char *m = strtok_r(mods, "\n", &save); m; m = strtok_r(NULL, "\n", &save)) {
        if (c->mods_count >= sizeof c->mods / sizeof c->mods[0]) break;
        if (fill_mod(&c->mods[c->mods_count], m) > 0) c->mods_count++;
    }
}

/* option i of "a|b|c" (or a field of "min|max|step|unit") into out; 0 if there is none */
static int nth(const char *s, int i, char *out, size_t n) {
    for (int k = 0; k < i; k++) {
        s = strchr(s, '|');
        if (!s) return 0;
        s++;
    }
    size_t l = strcspn(s, "|");
    if (l >= n) l = n - 1;
    memcpy(out, s, l);
    out[l] = 0;
    return 1;
}

static void do_get_schema(const tinkerglass_control_v1_GetSchema *q, response *r) {
    static __thread tgc_cfg_field f[16];
    int n = tgc_valid_token(q->mod, sizeof q->mod - 1) ? tgc_cfg_fields(q->mod, f, 16) : -1;
    if (n <= 0) {
        set_msg(r, tinkerglass_control_v1_Code_CODE_NOT_FOUND, "%s has no settings in the installed version", q->mod);
        return;
    }
    r->which_body = tinkerglass_control_v1_Response_schema_tag;
    tinkerglass_control_v1_ModSchema *m = &r->body.schema;
    snprintf(m->mod, sizeof m->mod, "%s", q->mod);
    if (!tgc_cfg_mod_name(q->mod, m->name, sizeof m->name)) snprintf(m->name, sizeof m->name, "%s", q->mod);
    for (int i = 0; i < n && m->fields_count < sizeof m->fields / sizeof m->fields[0]; i++) {
        tinkerglass_control_v1_Field *x = &m->fields[m->fields_count++];
        snprintf(x->key, sizeof x->key, "%s", f[i].key);
        snprintf(x->type, sizeof x->type, "%s", f[i].type);
        snprintf(x->label, sizeof x->label, "%s", f[i].label);
        snprintf(x->default_value, sizeof x->default_value, "%s", f[i].def);
        x->live = f[i].live;
        char v[64];
        if (!strcmp(f[i].type, "enum")) {
            for (int k = 0; x->options_count < sizeof x->options / sizeof x->options[0] && nth(f[i].opts, k, v, sizeof v); k++)
                snprintf(x->options[x->options_count++], sizeof x->options[0], "%s", v);
        } else if (!strcmp(f[i].type, "int")) {
            if (nth(f[i].opts, 0, v, sizeof v)) x->min = atoi(v);
            if (nth(f[i].opts, 1, v, sizeof v)) x->max = atoi(v);
            if (nth(f[i].opts, 2, v, sizeof v)) x->step = atoi(v);
            if (nth(f[i].opts, 3, v, sizeof v)) snprintf(x->unit, sizeof x->unit, "%s", v);
        }
    }
}

static int request_reload(void) {
    char p[TGC_PATH_MAX];
    tgc_join(p, sizeof p, TG_PATH_RUN, TG_FILE_RELOAD_REQ);
    return tgc_write_str(p, "link\n");
}

static void do_set_config(const tinkerglass_control_v1_SetConfig *q, response *r) {
    if (!tgc_valid_token(q->mod, sizeof q->mod - 1) || !q->values_count) {
        set_msg(r, tinkerglass_control_v1_Code_CODE_INVALID, "SetConfig needs a mod and at least one setting");
        return;
    }
    const char *keys[32], *vals[32];
    pb_size_t n = q->values_count > 32 ? 32 : q->values_count;
    for (pb_size_t i = 0; i < n; i++) { keys[i] = q->values[i].key; vals[i] = q->values[i].value; }
    int reload = 0;
    char bad[TGC_CFG_KEY];
    if (tgc_cfg_set(q->mod, (int)n, keys, vals, &reload, bad, sizeof bad) < 0) {
        if (bad[0]) set_msg(r, tinkerglass_control_v1_Code_CODE_NOT_FOUND, "%s has no setting \"%s\"", q->mod, bad);
        else set_msg(r, tinkerglass_control_v1_Code_CODE_IO, "cannot save the settings of %s: %s", q->mod, strerror(errno));
        return;
    }
    r->which_body = tinkerglass_control_v1_Response_config_set_tag;
    tinkerglass_control_v1_ConfigSet *cs = &r->body.config_set;
    for (pb_size_t i = 0; i < n; i++) {
        tinkerglass_control_v1_Setting *s = &cs->values[cs->values_count++];
        snprintf(s->key, sizeof s->key, "%s", keys[i]);
        if (tgc_cfg_get(q->mod, keys[i], s->value, sizeof s->value) < 0) s->value[0] = 0;
    }
    cs->reload_needed = reload;
    if (reload && q->apply) cs->reloading = request_reload() == 0;
    lg('I', "settings of %s changed (%u key%s)%s", q->mod, (unsigned)n, n == 1 ? "" : "s",
       cs->reloading ? ", reloading the UI" : reload ? ", a UI reload is needed" : "");
}

static void do_reload(response *r) {
    if (request_reload() < 0) {
        set_msg(r, tinkerglass_control_v1_Code_CODE_IO, "cannot request the reload: %s", strerror(errno));
        return;
    }
    lg('I', "UI reload requested");
}

/* The session does it (tgc_power_request), as for `tgd power`: it stops this link on the way, after
 * this answer is out. */
static void do_power(const tinkerglass_control_v1_Power *q, response *r) {
    int off = q->action == tinkerglass_control_v1_PowerAction_POWER_ACTION_OFF;
    if (!off && q->action != tinkerglass_control_v1_PowerAction_POWER_ACTION_REBOOT) {
        set_msg(r, tinkerglass_control_v1_Code_CODE_INVALID, "Power needs an action: reboot or off");
        return;
    }
    if (tgc_power_request(off) < 0) {
        if (errno == ESRCH)
            set_msg(r, tinkerglass_control_v1_Code_CODE_NO_UI,
                    "no session runs: the session %s the goggles, so the mods have to be running",
                    off ? "switches off" : "reboots");
        else
            set_msg(r, tinkerglass_control_v1_Code_CODE_IO, "cannot ask the session: %s", strerror(errno));
        return;
    }
    lg('I', "%s requested", off ? "power-off" : "reboot");
}

/* ---- files --------------------------------------------------------------------------------- */

#define FILE_CHUNK 12288

static int below(const char *path, const char *dir) {
    size_t l = strlen(dir);
    return !strncmp(path, dir, l) && (path[l] == '/' || !path[l]);
}

/* an absolute path without empty, "." or ".." parts: "//system/x" is /system/x to the kernel,
 * but not to below() */
static int clean_path(const char *p) {
    if (p[0] != '/') return 0;
    if (!p[1]) return 1;
    for (const char *s = p + 1;;) {
        size_t l = strcspn(s, "/");
        if (!l || (l == 1 && s[0] == '.') || (l == 2 && s[0] == '.' && s[1] == '.')) return 0;
        if (!s[l]) return 1;
        s += l + 1;
    }
}

static void do_read_file(const tinkerglass_control_v1_ReadFile *q, response *r) {
    if (!clean_path(q->path)) {
        set_msg(r, tinkerglass_control_v1_Code_CODE_INVALID, "ReadFile needs an absolute path without empty, . or .. parts");
        return;
    }
    char real[TGC_PATH_MAX];
    if (below(q->path, "/proc")) snprintf(real, sizeof real, "%s", q->path);   /* host tests: the real one */
    else tgc_path(real, sizeof real, q->path);
    r->which_body = tinkerglass_control_v1_Response_file_tag;
    tinkerglass_control_v1_FileData *d = &r->body.file;
    int fd = open(real, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) return;             /* exists = false */
        r->which_body = 0;
        set_msg(r, tinkerglass_control_v1_Code_CODE_IO, "cannot read %s: %s", q->path, strerror(errno));
        return;
    }
    struct stat st;
    fstat(fd, &st);
    d->exists = true;
    /* /proc and /sys files report size 0: read them from the start, as far as one piece goes */
    long long size = S_ISREG(st.st_mode) ? (long long)st.st_size : 0;
    long long off = q->offset < 0 ? size + q->offset : q->offset;
    if (off < 0) off = 0;
    uint32_t want = q->length && q->length < FILE_CHUNK ? q->length : FILE_CHUNK;
    ssize_t got = pread(fd, d->data.bytes, want, (off_t)off);
    close(fd);
    if (got < 0) {
        r->which_body = 0;
        set_msg(r, tinkerglass_control_v1_Code_CODE_IO, "cannot read %s: %s", q->path, strerror(errno));
        return;
    }
    d->data.size = (pb_size_t)got;
    d->offset = (uint64_t)off;
    d->size = (uint64_t)(size ? size : off + got);
}

static void do_write_file(const tinkerglass_control_v1_WriteFile *q, response *r) {
    if (!clean_path(q->path) || q->path[1] == 0) {
        set_msg(r, tinkerglass_control_v1_Code_CODE_INVALID, "WriteFile needs an absolute path without empty, . or .. parts");
        return;
    }
    if (below(q->path, "/system") || below(q->path, "/vendor")) {
        set_msg(r, tinkerglass_control_v1_Code_CODE_DENIED,
                "%s is below /system or /vendor: those change only through an install", q->path);
        return;
    }
    char real[TGC_PATH_MAX], part[TGC_PATH_MAX + 8], dir[TGC_PATH_MAX];
    tgc_path(real, sizeof real, q->path);
    if (q->remove) {
        if (unlink(real) < 0 && errno != ENOENT) {
            set_msg(r, tinkerglass_control_v1_Code_CODE_IO, "cannot delete %s: %s", q->path, strerror(errno));
            return;
        }
        r->which_body = tinkerglass_control_v1_Response_written_tag;
        lg('I', "deleted %s", q->path);
        return;
    }
    snprintf(part, sizeof part, "%s.part", real);
    snprintf(dir, sizeof dir, "%s", real);
    char *slash = strrchr(dir, '/');
    if (slash && slash != dir) { slash[1] = 0; tgc_mkdirs(dir, 0755); }
    int fd = open(part, O_WRONLY | O_CREAT | O_CLOEXEC | (q->offset == 0 ? O_TRUNC : 0), 0644);
    if (fd < 0) {
        set_msg(r, tinkerglass_control_v1_Code_CODE_IO, "cannot write %s: %s", q->path, strerror(errno));
        return;
    }
    struct stat st;
    fstat(fd, &st);
    if ((uint64_t)st.st_size != q->offset) {
        close(fd);
        set_msg(r, tinkerglass_control_v1_Code_CODE_INVALID, "%s: the next piece starts at %lld, not %llu (start again at 0)",
                q->path, (long long)st.st_size, (unsigned long long)q->offset);
        return;
    }
    if (q->data.size && pwrite(fd, q->data.bytes, q->data.size, (off_t)q->offset) != (ssize_t)q->data.size) {
        set_msg(r, tinkerglass_control_v1_Code_CODE_IO, "cannot write %s: %s", q->path, strerror(errno));
        close(fd);
        return;
    }
    fchmod(fd, 0644);
    int rc = q->last ? fsync(fd) : 0;
    close(fd);
    uint64_t size = q->offset + q->data.size;
    if (q->last && (rc < 0 || rename(part, real) < 0)) {
        set_msg(r, tinkerglass_control_v1_Code_CODE_IO, "cannot complete %s: %s", q->path, strerror(errno));
        unlink(part);
        return;
    }
    if (q->last) lg('I', "wrote %s (%llu bytes)", q->path, (unsigned long long)size);
    r->which_body = tinkerglass_control_v1_Response_written_tag;
    r->body.written.size = size;
}

/* `df -k` as toybox prints it, for the mounted block devices (statvfs of each mount point) */
static void do_disk_usage(response *r) {
    r->which_body = tinkerglass_control_v1_Response_disk_usage_tag;
    char *out = r->body.disk_usage.df;
    size_t cap = sizeof r->body.disk_usage.df, len = 0;
    len += (size_t)snprintf(out, cap, "Filesystem 1K-blocks Used Available Use%% Mounted on\n");
    FILE *f = fopen("/proc/mounts", "re");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f) && len + 160 < cap) {
        char dev[256], mnt[256];
        if (sscanf(line, "%255s %255s", dev, mnt) != 2 || strncmp(dev, "/dev/", 5)) continue;
        struct statvfs v;
        if (statvfs(mnt, &v) < 0 || !v.f_blocks) continue;
        unsigned long long fr = v.f_frsize ? v.f_frsize : v.f_bsize;
        unsigned long long total = v.f_blocks * fr / 1024, avail = v.f_bavail * fr / 1024,
                           used = (v.f_blocks - v.f_bfree) * fr / 1024;
        unsigned pct = total ? (unsigned)((used * 100 + total - 1) / total) : 0;
        len += (size_t)snprintf(out + len, cap - len, "%s %llu %llu %llu %u%% %s\n", dev, total, used, avail, pct, mnt);
    }
    fclose(f);
}

static void handle_request(const tinkerglass_control_v1_Request *q, response *r) {
    r->id = q->id;
    switch (q->which_body) {
    case tinkerglass_control_v1_Request_launch_tag: do_launch(&q->body.launch, r); break;
    case tinkerglass_control_v1_Request_status_tag: do_status(r); break;
    case tinkerglass_control_v1_Request_get_config_tag: do_get_config(&q->body.get_config, r); break;
    case tinkerglass_control_v1_Request_set_config_tag: do_set_config(&q->body.set_config, r); break;
    case tinkerglass_control_v1_Request_read_file_tag: do_read_file(&q->body.read_file, r); break;
    case tinkerglass_control_v1_Request_write_file_tag: do_write_file(&q->body.write_file, r); break;
    case tinkerglass_control_v1_Request_disk_usage_tag: do_disk_usage(r); break;
    case tinkerglass_control_v1_Request_reload_tag: do_reload(r); break;
    case tinkerglass_control_v1_Request_get_schema_tag: do_get_schema(&q->body.get_schema, r); break;
    case tinkerglass_control_v1_Request_power_tag: do_power(&q->body.power, r); break;
    default:
        set_msg(r, tinkerglass_control_v1_Code_CODE_UNKNOWN_REQUEST,
                "this tinkerglass version does not know that request (update the mods)");
    }
}

/* ---- framing ------------------------------------------------------------------------------- */

static uint32_t le32(const uint8_t *b) { return b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24; }

enum { FRAME_OK = 0, FRAME_BAD = 1, FRAME_IO = -1 };

/* One message: reads until the header's length is complete (a transfer may arrive in pieces).
 * FRAME_BAD: not ours (dropped; the next transfer starts fresh). */
static int read_frame(const iface *f, uint8_t *buf, size_t *len) {
    int fd = f->out;
    size_t have = 0;
    for (;;) {
        if (have >= 1 && buf[0] != FRAME_MAGIC) return FRAME_BAD;
        if (have >= FRAME_HDR) {
            uint32_t n = le32(buf + 4);
            if (buf[1] != FRAME_VERSION || (buf[2] | buf[3]) || n > PAYLOAD_MAX) return FRAME_BAD;
            if (have >= FRAME_HDR + n) { *len = n; return FRAME_OK; }
        }
        ssize_t r = read(fd, buf + have, BUF_CAP - have);
        if (r < 0 && errno == EINTR && !g_term) continue;
        if (r < 0) return FRAME_IO;
        if (r == 0) {
            /* a zero-length packet ends a transfer of whole packets; on a host test's fifo it is
             * the end of the client */
            if (f->fifo) return FRAME_IO;
            continue;
        }
        have += (size_t)r;
    }
}

static int write_all(int fd, const uint8_t *b, size_t n) {
    while (n) {
        ssize_t w = write(fd, b, n);
        if (w < 0 && errno == EINTR && !g_term) continue;
        if (w <= 0) return -1;
        b += w;
        n -= (size_t)w;
    }
    return 0;
}

static int send_msg(iface *f, const server_msg *m) {
    static __thread uint8_t out[FRAME_HDR + PAYLOAD_MAX];
    pb_ostream_t os = pb_ostream_from_buffer(out + FRAME_HDR, PAYLOAD_MAX);
    if (!pb_encode(&os, tinkerglass_control_v1_ServerMessage_fields, m)) {
        lg('E', "control %d: cannot encode a reply: %s", f->n, PB_GET_ERROR(&os));
        return 0;
    }
    uint32_t n = (uint32_t)os.bytes_written;
    out[0] = FRAME_MAGIC; out[1] = FRAME_VERSION; out[2] = out[3] = 0;
    out[4] = n & 0xff; out[5] = n >> 8 & 0xff; out[6] = n >> 16 & 0xff; out[7] = n >> 24;
    pthread_mutex_lock(&f->wmu);
    int rc = f->in < 0 ? -1 : write_all(f->in, out, FRAME_HDR + n);
    if (rc == 0 && (FRAME_HDR + n) % PACKET == 0) {
        ssize_t z = write(f->in, out, 0);            /* a zero-length packet ends the transfer */
        (void)z;
    }
    pthread_mutex_unlock(&f->wmu);
    return rc;
}

/* ---- events -------------------------------------------------------------------------------- */

/* what identifies a file's or directory's state: a rename, a write or a removal changes it */
static long long stamp_of(const char *path) {
    struct stat st;
    if (stat(path, &st) < 0) return 0;
    return (long long)st.st_ino * 1000003LL + (long long)st.st_size * 7919LL +
           (long long)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
}

/* the session's state as tgd keeps it: its run files and the state folder (armed, kill switch,
 * last crash) */
static long long status_stamp(void) {
    static const char *const run[] = { TG_FILE_SESSION, TG_FILE_HEALTH, TG_FILE_CRASH };
    char p[TGC_PATH_MAX];
    long long s = 0;
    for (size_t i = 0; i < sizeof run / sizeof run[0]; i++) {
        tgc_join(p, sizeof p, TG_PATH_RUN, run[i]);
        s = s * 31 + stamp_of(p);
    }
    tgc_path(p, sizeof p, TG_PATH_STATE);
    return s * 31 + stamp_of(p);
}

#define MAX_CONFS 40
typedef struct { char mod[64]; long long stamp; } conf_stamp;

/* every config/<mod>.conf with its stamp; returns how many */
static int conf_stamps(conf_stamp *out) {
    char dir[TGC_PATH_MAX], p[TGC_PATH_MAX];
    tgc_path(dir, sizeof dir, TG_PATH_CONFIG);
    DIR *d = opendir(dir);
    if (!d) return 0;
    int n = 0;
    struct dirent *e;
    while (n < MAX_CONFS && (e = readdir(d))) {
        size_t l = strlen(e->d_name);
        if (l <= 5 || l - 5 >= sizeof out[0].mod || strcmp(e->d_name + l - 5, ".conf")) continue;
        memcpy(out[n].mod, e->d_name, l - 5);
        out[n].mod[l - 5] = 0;
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        out[n].stamp = stamp_of(p);
        n++;
    }
    closedir(d);
    return n;
}

static void send_event(iface *f, const tinkerglass_control_v1_Event *ev) {
    static __thread server_msg m;
    memset(&m, 0, sizeof m);
    m.which_body = tinkerglass_control_v1_ServerMessage_event_tag;
    m.body.event = *ev;
    send_msg(f, &m);
}

#define TOPIC(t) (1u << tinkerglass_control_v1_Topic_##t)

/* One per interface: looks at the session state and the config files twice a second and tells
 * the interface's subscriber what changed. A write blocks while no client reads the interface;
 * that holds up this interface's events only. */
static void *event_thread(void *arg) {
    iface *f = arg;
    sigset_t s;
    sigemptyset(&s);
    sigaddset(&s, SIGTERM);
    sigaddset(&s, SIGINT);
    pthread_sigmask(SIG_BLOCK, &s, NULL);
    static __thread conf_stamp was[MAX_CONFS], now[MAX_CONFS];
    long long status = status_stamp();
    int nwas = conf_stamps(was);
    while (!g_term) {
        tgc_sleep_ms(500);
        unsigned topics = atomic_load(&f->topics);
        long long st = status_stamp();
        int nnow = conf_stamps(now);
        tinkerglass_control_v1_Event ev;
        if ((topics & TOPIC(TOPIC_STATUS)) && st != status) {
            memset(&ev, 0, sizeof ev);
            ev.which_body = tinkerglass_control_v1_Event_status_tag;
            send_event(f, &ev);
        }
        if (topics & TOPIC(TOPIC_CONFIG)) {
            for (int i = 0; i < nnow; i++) {
                int j = 0;
                while (j < nwas && strcmp(was[j].mod, now[i].mod)) j++;
                if (j < nwas && was[j].stamp == now[i].stamp) continue;
                memset(&ev, 0, sizeof ev);
                ev.which_body = tinkerglass_control_v1_Event_config_tag;
                snprintf(ev.body.config.mod, sizeof ev.body.config.mod, "%s", now[i].mod);
                send_event(f, &ev);
            }
        }
        status = st;
        memcpy(was, now, sizeof now[0] * (size_t)nnow);
        nwas = nnow;
    }
    atomic_store(&f->ev_done, 1);
    return NULL;
}

/* ---- one interface ------------------------------------------------------------------------- */

static void serve(iface *f) {
    static __thread uint8_t buf[BUF_CAP];
    static __thread client_msg in;
    static __thread server_msg out;
    int bad = 0;
    while (!g_term) {
        size_t len = 0;
        int r = read_frame(f, buf, &len);
        if (r == FRAME_IO) {
            if (!g_term) lg('I', "control %d: endpoint closed (%s)", f->n, strerror(errno));
            return;
        }
        if (r == FRAME_BAD) {
            if (bad++ < 3) lg('W', "control %d: dropped a transfer that is not a control frame", f->n);
            continue;
        }
        memset(&in, 0, sizeof in);
        pb_istream_t is = pb_istream_from_buffer(buf + FRAME_HDR, len);
        if (!pb_decode(&is, tinkerglass_control_v1_ClientMessage_fields, &in)) {
            if (bad++ < 3) lg('W', "control %d: undecodable message: %s", f->n, PB_GET_ERROR(&is));
            continue;
        }
        memset(&out, 0, sizeof out);
        switch (in.which_body) {
        case tinkerglass_control_v1_ClientMessage_hello_tag: {
            const tinkerglass_control_v1_Hello *h = &in.body.hello;
            lg('I', "control %d: hello from \"%s\" (role %d, protocol %u)", f->n, h->client, (int)h->role,
               (unsigned)h->protocol);
            atomic_store(&f->topics, 0);
            out.which_body = tinkerglass_control_v1_ServerMessage_welcome_tag;
            tinkerglass_control_v1_Welcome *w = &out.body.welcome;
            w->protocol = tinkerglass_control_v1_Protocol_PROTOCOL_V1;
            snprintf(w->version, sizeof w->version, "%s", TG_BUILD_VERSION);
            w->interface = (uint32_t)f->n;
            w->capabilities[w->capabilities_count++] = tinkerglass_control_v1_Capability_CAPABILITY_LAUNCH;
            w->capabilities[w->capabilities_count++] = tinkerglass_control_v1_Capability_CAPABILITY_STATUS;
            w->capabilities[w->capabilities_count++] = tinkerglass_control_v1_Capability_CAPABILITY_CONFIG;
            w->capabilities[w->capabilities_count++] = tinkerglass_control_v1_Capability_CAPABILITY_FILES;
            w->capabilities[w->capabilities_count++] = tinkerglass_control_v1_Capability_CAPABILITY_EVENTS;
            w->capabilities[w->capabilities_count++] = tinkerglass_control_v1_Capability_CAPABILITY_RELOAD;
            w->capabilities[w->capabilities_count++] = tinkerglass_control_v1_Capability_CAPABILITY_SCHEMA;
            break;
        }
        case tinkerglass_control_v1_ClientMessage_subscribe_tag: {
            unsigned t = 0;
            for (pb_size_t i = 0; i < in.body.subscribe.topics_count; i++)
                if (in.body.subscribe.topics[i] > 0 && in.body.subscribe.topics[i] < 32) t |= 1u << in.body.subscribe.topics[i];
            atomic_store(&f->topics, t);
            continue;                    /* no answer */
        }
        case tinkerglass_control_v1_ClientMessage_request_tag:
            out.which_body = tinkerglass_control_v1_ServerMessage_response_tag;
            handle_request(&in.body.request, &out.body.response);
            break;
        default:
            continue;                    /* a newer client's message this server does not know */
        }
        if (send_msg(f, &out) < 0) {
            if (!g_term) lg('I', "control %d: write failed (%s)", f->n, strerror(errno));
            return;
        }
    }
}

static void *iface_thread(void *arg) {
    iface *f = arg;
    sigset_t s;
    sigemptyset(&s);
    sigaddset(&s, SIGTERM);
    sigaddset(&s, SIGINT);
    pthread_sigmask(SIG_BLOCK, &s, NULL);       /* the main thread handles those */
    char dir[TGC_PATH_MAX], ep_out[TGC_PATH_MAX + 8], ep_in[TGC_PATH_MAX + 8];
    char abs[64];
    snprintf(abs, sizeof abs, "/dev/usb-ffs/%s", g_func[f->n]);
    tgc_path(dir, sizeof dir, abs);
    snprintf(ep_out, sizeof ep_out, "%s/ep1", dir);
    snprintf(ep_in, sizeof ep_in, "%s/ep2", dir);
    int said_missing = 0, said_open = 0;
    while (!g_term) {
        if (access(ep_out, F_OK) || access(ep_in, F_OK)) {
            if (!said_missing++) lg('I', "control %d: no endpoints at %s (the USB mode is off); waiting", f->n, dir);
            tgc_sleep_ms(1000);
            continue;
        }
        said_missing = 0;
        f->out = open(ep_out, O_RDONLY | O_CLOEXEC);
        int in = f->out < 0 ? -1 : open(ep_in, O_WRONLY | O_CLOEXEC);
        pthread_mutex_lock(&f->wmu);
        f->in = in;
        pthread_mutex_unlock(&f->wmu);
        if (f->out < 0 || f->in < 0) {
            if (!g_term) lg('W', "control %d: cannot open its endpoints: %s", f->n, strerror(errno));
        } else {
            struct stat st;
            f->fifo = fstat(f->out, &st) == 0 && S_ISFIFO(st.st_mode);
            if (!said_open++) lg('I', "control %d: serving %s", f->n, dir);
            serve(f);
        }
        pthread_mutex_lock(&f->wmu);
        if (f->in >= 0) close(f->in);
        f->in = -1;
        pthread_mutex_unlock(&f->wmu);
        if (f->out >= 0) close(f->out);
        f->out = -1;
        atomic_store(&f->topics, 0);
        if (!g_term) tgc_sleep_ms(500);         /* not a busy loop while the function is down */
    }
    atomic_store(&f->done, 1);
    return NULL;
}

/* ---- main ---------------------------------------------------------------------------------- */

int main(int argc, char **argv) {
    if (argc != 2 || argv[1][0] != '/') {
        fprintf(stderr, "usage: tinkerglass_link <version dir>   (tgd starts it with the session)\n");
        return 2;
    }
    snprintf(g_version_dir, sizeof g_version_dir, "%s", argv[1]);
    prctl(PR_SET_PDEATHSIG, SIGTERM);            /* never outlive tgd */

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;                     /* no SA_RESTART: blocking calls return */
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = on_wake;
    sigaction(SIGUSR1, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    char lock[TGC_PATH_MAX];
    tgc_join(lock, sizeof lock, TG_PATH_RUN, TG_FILE_LINK_LOCK);
    int lfd = open(lock, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (lfd >= 0 && flock(lfd, LOCK_EX | LOCK_NB) < 0) {
        lg('E', "another link holds %s; exiting", lock);
        _exit(1);
    }
    lg('I', "started (protocol %d, build %s)", tinkerglass_control_v1_Protocol_PROTOCOL_V1, TG_BUILD_VERSION);

    int started = 0;
    for (int i = 0; i < NIF; i++) {
        g_if[i] = (iface){ .n = i, .out = -1, .in = -1 };
        pthread_mutex_init(&g_if[i].wmu, NULL);
        if (pthread_create(&g_if[i].thread, NULL, iface_thread, &g_if[i]) != 0) {
            lg('E', "control %d: no thread", i);
            atomic_store(&g_if[i].done, 1);
        } else started |= 1 << i;
        if (pthread_create(&g_if[i].ev_thread, NULL, event_thread, &g_if[i]) != 0) {
            lg('E', "control %d: no event thread", i);
            atomic_store(&g_if[i].ev_done, 1);
        } else started |= 1 << (i + NIF);
    }
    while (!g_term) tgc_sleep_ms(200);

    /* wake the threads out of their blocking endpoint calls; bounded */
    for (int t = 0; t < 40; t++) {
        int left = 0;
        for (int i = 0; i < NIF; i++) {
            if ((started >> i & 1) && !atomic_load(&g_if[i].done)) { left++; pthread_kill(g_if[i].thread, SIGUSR1); }
            if ((started >> (i + NIF) & 1) && !atomic_load(&g_if[i].ev_done)) { left++; pthread_kill(g_if[i].ev_thread, SIGUSR1); }
        }
        if (!left) break;
        tgc_sleep_ms(50);
    }
    lg('I', "stopped");
    _exit(0);
}
