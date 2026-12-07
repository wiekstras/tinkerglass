/* Host driver for core.menu's launch requests: one turn of the launch worker at a time, and a
 * writer that puts its own request in place while the worker reads one.
 * argv: <request path> <app>; the app is entry demo.0. stdin, one command per line:
 *   race <line>   while the next take reads, a writer puts <line> in place of the request
 *   take          one turn of the worker; answers "taken"
 * SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static ssize_t racing_read(int fd, void *buf, size_t n);
#define read racing_read
#include "../menu.c"
#undef read

static char g_race[300];

static ssize_t racing_read(int fd, void *buf, size_t n) {
    ssize_t r = read(fd, buf, n);
    if (*g_race) {
        char tmp[sizeof g_launch_req + 8];
        snprintf(tmp, sizeof tmp, "%s.tmp", g_launch_req);
        FILE *f = fopen(tmp, "w");
        if (f) {
            fprintf(f, "%s\n", g_race);
            fclose(f);
            rename(tmp, g_launch_req);
        }
        g_race[0] = 0;
    }
    return r;
}

static void fake_log(char level, const char *comp, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "%c %s ", level, comp);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

static int fake_path(int kind, const char *mod, char *out, int n) {
    (void)kind; (void)mod;
    return snprintf(out, (size_t)n, "/tmp");
}

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    static const tg_host host = { .sdk = TG_SDK, .mod_id = "core.menu", .log = fake_log, .path = fake_path };
    H = &host;
    snprintf(g_launch_req, sizeof g_launch_req, "%s", argv[1]);
    build_app_env();
    slot_t *s = slot_for("demo.0");
    snprintf(s->label, sizeof s->label, "Demo");
    snprintf(s->mod, sizeof s->mod, "demo");
    snprintf(s->run, sizeof s->run, "%s", argv[2]);
    char line[300];
    while (fgets(line, sizeof line, stdin)) {
        line[strcspn(line, "\n")] = 0;
        if (!strncmp(line, "race ", 5)) snprintf(g_race, sizeof g_race, "%s", line + 5);
        if (!strcmp(line, "take")) {
            take_request();
            printf("taken\n");
            fflush(stdout);
        }
    }
    return 0;
}
