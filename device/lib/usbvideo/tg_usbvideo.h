/*
 * tg_usbvideo.h — tinkerglass' USB video interface for a program that streams over it (PC
 * Display's and Screen Cast's bridges): the FunctionFS endpoints as one byte stream.
 *
 * One program at a time: bulk_open takes run/video.lock (TG_FILE_VIDEO_LOCK) before it opens
 * the endpoints and names itself in it; bulk_close (or the program's end) lets go. A second
 * program gets EBUSY and the holder's "<name> (pid <pid>, start <ticks>)", so it can say who has
 * the interface; start is the holder's start time (/proc/<pid>/stat), so the pid alone never names it.
 * The program provides vlog().
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef TG_USBVIDEO_H
#define TG_USBVIDEO_H

#include <stddef.h>

/* the endpoint files exist (the USB mode is up) */
int  bulk_ready(void);
/* Take the interface for `who` (a mod id), start the pumps; the fd to serve, or -1. errno
 * EBUSY: another program has it; `holder` (when given) gets its "<name> (pid <pid>, start <ticks>)", or "" when
 * it has not written it yet (the text there is still a dead holder's, or none). A holder whose text cannot be
 * written does not keep the interface (-1, that errno). Idempotent while open. */
int  bulk_open(const char *who, char *holder, size_t holder_n);
/* Send `sig` to the program holding the interface, only when it is a live `who` running a program
 * of the same file name as this one: the pid and start time it wrote are a running process's,
 * checked through a pidfd (none on kernels before 5.3: nothing is sent). With `holder`
 * (bulk_open's text), only while the lock still names that holder, so a later holder never gets
 * a signal meant for an earlier one. 1 sent, 0 not (someone else, gone, or nothing to check). */
int  bulk_signal_holder(const char *who, const char *holder, int sig);
/* Wait, for at most `ms`, until what the program wrote to the fd has gone out on the endpoint
 * (or the pumps stopped); 0 when it has, -1 when not. Call before bulk_close, which drops the rest. */
int  bulk_drain(int ms);
/* end the session: stop the pumps, close the endpoints, give the interface back */
void bulk_close(void);
void bulk_log_diagnostics(void);

void vlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#endif
