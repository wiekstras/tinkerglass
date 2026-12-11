/* tg_ui internals shared by ui.c and draw.c. SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef TG_UI_INTERNAL_H
#define TG_UI_INTERNAL_H

#include "tg_popup.h"
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#include "tg_ui.h"

typedef struct {
    uint8_t *blob;
    size_t size;
    int px, line_h, ascent, count;
    const uint8_t *table, *data;
} ui_font;

#define UI_FRAMES 3

/* popup mode: the card the UI shows over itself (core.display), most of the screen */
#define POP_X 340
#define POP_Y 70
#define POP_W 1240
#define POP_H 940

struct tg_ui {
    char app[32];
    uint32_t *px;                    /* canvas */
    ui_font font[TG_FONT_COUNT];
    /* buttons */
    int key_fd[2];
    int64_t opened_ms, back_down_ms;
    /* GUI-hide lease */
    int lease_fd;
    /* popup mode: shared frame file and its lock (core.display shows it) */
    int popup, popup_fd, popup_lock;
    tg_popup_hdr *popup_map;
    size_t popup_len;
    /* display */
    void *ion, *dev, *disp;
    int8_t plane;
    void *desc[UI_FRAMES];
    uint8_t *va[UI_FRAMES];
    int busy[UI_FRAMES];
    uint8_t *nv12;                   /* staging (cached) before the copy to the frame */
    pthread_mutex_t mu;
    uint32_t pushed;
    int dump_n;                      /* host builds */
    const char *note;                /* tg_ui_note, for the next screen */
    int note_failed;                 /* red, not the accent */
    /* video: the OSD as NV12 + alpha (tg_ui_osd_commit), the cached horizontal scale */
    uint8_t *osd_y, *osd_a, *osd_uv, *osd_uva;
    uint8_t osd_row[TG_UI_H];        /* rows with any OSD pixel */
    int32_t *vx;                     /* per output column: source column << 8 | weight */
    int vx_w, vx_dw;
};

void ui_log(tg_ui *ui, char level, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
int ui_fonts_load(tg_ui *ui, const char *dir);
void ui_fonts_free(tg_ui *ui);

#endif
