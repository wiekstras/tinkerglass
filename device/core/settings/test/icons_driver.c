/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "../../../lib/ui/draw.c"
#include "../../display/badge.h"

int main(void) {
    static const struct { const char *name; int icon; } icons[] = {
        {"Home", TG_ICON_HOME}, {"Apps", TG_ICON_APPS}, {"Settings", TG_ICON_SETTINGS}, {"Logs", TG_ICON_LOGS},
        {"System", TG_ICON_SYSTEM}, {"Signal", TG_ICON_SIGNAL}, {"Router", TG_ICON_ROUTER}, {"Wi-Fi", TG_ICON_WIFI},
        {"Cast", TG_ICON_CAST}, {"Display", TG_ICON_DISPLAY}, {"Picture", TG_ICON_PICTURE}, {"Person", TG_ICON_PERSON},
        {"Devices", TG_ICON_DEVICES}, {"Fault", TG_ICON_FAULT},
    };
    enum { COL = 250, ROW = 110, W = 4 * COL, H = 4 * ROW };
    tg_ui ui = {0};
    ui.px = calloc((size_t)TG_UI_W * H, sizeof *ui.px);
    if (!ui.px || ui_fonts_load(&ui, "device/lib/ui/font") < 0) return 1;
    tg_ui_rect(&ui, 0, 0, W, H, 0, C_CARD);
    for (size_t i = 0; i < sizeof icons / sizeof icons[0]; i++) {
        int x = (int)(i % 4) * COL + 10, y = (int)(i / 4) * ROW + 6;
        tg_ui_text(&ui, TG_FONT_SMALL, x, y, icons[i].name, C_MUTED);
        int sizes[] = {24, 30, 40};
        for (int j = 0; j < 3; j++)
            tg_icon(&ui, icons[i].icon, x + j * 52, y + 60 - sizes[j] / 2, sizes[j], 4, C_ACCENT);
        badge_state s = { .n = 1, .p = {{ .glyph = icons[i].icon, .tone = TG_TONE_GREEN, .count = -1, .level = 4 }} };
        uint32_t pill[56 * 40];
        badge_render(pill, 56, 40, BADGE_SHOW_ALL, &s);
        for (int py = 0; py < 40; py++) for (int px = 0; px < 56; px++) {
            uint32_t p = pill[py * 56 + px];
            if (p >> 24) ui.px[(size_t)(y + 40 + py) * TG_UI_W + x + 160 + px] = p;
        }
    }
    printf("P6\n%d %d\n255\n", W, H);
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
        uint32_t p = ui.px[(size_t)y * TG_UI_W + x];
        unsigned char rgb[] = {p >> 16, p >> 8, p};
        fwrite(rgb, 1, sizeof rgb, stdout);
    }
    ui_fonts_free(&ui);
    free(ui.px);
    return ferror(stdout) != 0;
}
