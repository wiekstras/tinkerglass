/*
 * tg_ui — a small toolkit for full-screen apps on the goggles. A mod uses it by
 * adding "use": ["ui"] to a program in mod.json.
 *
 * While open, the app owns the screen and the buttons:
 *   - pixels: the app draws into a 1920x1080 BGRA canvas; tg_ui_present()
 *     converts it to NV12 and pushes it to the video plane, with the stock GUI
 *     hidden through core.display's lease (the GUI comes back when the app
 *     closes or dies);
 *   - buttons: the app reads the goggles' keys; the hidden GUI doesn't get
 *     them (grabbed where allowed, else filtered by core.display);
 *     tg_ui_key() returns them by name (the joystick's mirrored codes are
 *     handled through the contract's key map);
 *   - screenshots: `tg dev snap` gets the canvas while the app is in front.
 *
 * It runs outside dji_glasses: a crash ends the app, not the stock UI. Colors
 * are 0xAARRGGBB. Host builds (-DTG_HOST) render into files instead (tests).
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef TG_UI_H_INCLUDED
#define TG_UI_H_INCLUDED

#include <stdint.h>

#define TG_UI_W 1920
#define TG_UI_H 1080

enum tg_ui_key {
    TG_UI_NONE = 0,
    TG_UI_UP, TG_UI_DOWN, TG_UI_LEFT, TG_UI_RIGHT,
    TG_UI_OK,         /* joystick press */
    TG_UI_BACK,       /* back button click */
    TG_UI_EXIT,       /* back held 1.5 s, or a stop signal: leave the app */
};

enum tg_ui_font { TG_FONT_BODY, TG_FONT_STRONG, TG_FONT_SMALL, TG_FONT_TITLE, TG_FONT_COUNT };

typedef struct tg_ui tg_ui;

/* Take the screen and the buttons. `app` names the log component. NULL (and a
 * log line) if the display, the lease or the fonts are unavailable. */
tg_ui *tg_ui_open(const char *app);
/* A popup instead: an opaque card with rounded corners over most of the screen, shown by the UI
 * itself (core.display), which stays visible and live around it;
 * the buttons are the app's as with tg_ui_open. Draw with the same calls (the
 * canvas starts transparent; tg_ui_list/message draw the card). Falls back to
 * tg_ui_open's full screen when core.display can't show popups. */
tg_ui *tg_ui_open_popup(const char *app);
/* Give everything back; the stock GUI shows again. */
void tg_ui_close(tg_ui *ui);

uint32_t *tg_ui_pixels(tg_ui *ui);                /* canvas, TG_UI_W x TG_UI_H */
int tg_ui_present(tg_ui *ui);                     /* 0 ok */
/* Next key, waiting up to timeout_ms (-1 = forever). TG_UI_NONE on timeout. */
int tg_ui_key(tg_ui *ui, int timeout_ms);

/* ---- drawing ---------------------------------------------------------- */
void tg_ui_gradient(tg_ui *ui, uint32_t top, uint32_t bottom);
void tg_ui_rect(tg_ui *ui, int x, int y, int w, int h, int radius, uint32_t argb);
void tg_ui_outline(tg_ui *ui, int x, int y, int w, int h, int radius, int width, uint32_t argb);
/* Text (UTF-8; unknown characters draw as '?'); y is the top of the line.
 * Returns the advance width. */
int tg_ui_text(tg_ui *ui, int font, int x, int y, const char *s, uint32_t argb);
int tg_ui_text_width(tg_ui *ui, int font, const char *s);
int tg_ui_line_height(tg_ui *ui, int font);

/* ---- the standard list screen ----------------------------------------- */
enum tg_ui_item_kind {
    TG_ITEM_SUBMENU,
    TG_ITEM_TOGGLE,
    TG_ITEM_CHOICE,
    TG_ITEM_TEXT,
    TG_ITEM_SLIDER,
    TG_ITEM_ACTION,
    TG_ITEM_HEADER,
    TG_ITEM_PICKER,
    TG_ITEM_OPTION,
};
typedef struct {
    const char *label;
    const char *detail;   /* second line or NULL */
    const char *value;
    int kind;
    int pos, min, max;    /* slider only: the bar shows pos within min..max */
    uint32_t dot;
    int danger;
} tg_ui_item;

#define TG_UI_DOT_GREY  0xff6b7b7eu
#define TG_UI_DOT_GREEN 0xff3ec46du
#define TG_UI_DOT_AMBER 0xffffb020u
#define TG_UI_DOT_RED   0xffe5484du
#define TG_UI_DOT_BLUE  0xff3b8cf6u

void tg_ui_list(tg_ui *ui, const char *title, const char *subtitle, const tg_ui_item *items, int n,
                int selected, const char *hint);
int tg_ui_selectable(const tg_ui_item *it);
int tg_ui_move(const tg_ui_item *items, int n, int sel, int dir);
int tg_ui_pick(tg_ui *ui, const char *title, const char *const *options, int n, int current);
int tg_ui_confirm(tg_ui *ui, const char *title, const char *text, const char *ok, int danger);
/* A centred message on the standard background (e.g. "Applying…"). */
void tg_ui_message(tg_ui *ui, const char *title, const char *text);
/* A short note in an accent pill at the right end of the next screen's title line (e.g. "Saved"):
 * call it before tg_ui_list or tg_ui_message, which cut the title short of it. `text` must stay
 * valid until then; the note shows on that screen only. */
void tg_ui_note(tg_ui *ui, const char *text);

#endif
