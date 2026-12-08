// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * DJI's media data center (MDC) client library, loaded at run time from TG_PATH_DJI_LIB_DIR
 * (nothing of theirs is built in or shipped). The entry points are C functions without a public
 * header; the call shapes and struct layouts used here are our own description of them.
 */
#ifndef TG_SCREENCAST_MDC_H
#define TG_SCREENCAST_MDC_H

#include <stddef.h>
#include <stdint.h>

/* mdc_channel_attr_t (0x48 bytes) */
typedef struct {
    int32_t type, pad;
    const char *name, *device;
    int32_t channel_id, pri, periodic, buffer_type;
    uint64_t buffer_size, buffer_size2, max_buffer_count;
    uint8_t async_receive, flags[7];
} chan_attr_t;
_Static_assert(sizeof(chan_attr_t) == 0x48, "mdc_channel_attr_t");

/* mdc_receiver_attr_t (0x38 bytes) */
typedef struct {
    const char *name;
    void *channel;
    void (*on_buffer)(void *attr, void *buf, int flag, void *ctx);
    void *unused[2];
    void (*on_channel_changed)(void *attr, void *chan, void *ctx);
    void *ctx;
} recv_attr_t;
_Static_assert(sizeof(recv_attr_t) == 0x38, "mdc_receiver_attr_t");

struct mdc_api {
    int (*connect)(int, void (*)(int, void *), void *, void **);
    int (*disconnect)(void *);
    int (*get_channel)(void *, chan_attr_t *, void **);
    int (*create_receiver)(void *, recv_attr_t *, void **);
    int (*receiver_release)(void *);
    int (*buffer_get_sb)(void *, void **);     /* duss_stream_buffer (encoded) */
    int (*buffer_get_fb)(void *, void **);     /* duss_frame_buffer (decoded) */
    int (*mem_map)(uint64_t, void **);
    int (*mem_unmap)(uint64_t);
};
extern struct mdc_api mdc;

/* Load the libraries and resolve the entry points: 0, or -1 with the reason in why. */
int mdc_load(char *why, size_t n);

#endif
