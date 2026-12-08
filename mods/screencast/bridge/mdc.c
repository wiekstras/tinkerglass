// SPDX-License-Identifier: AGPL-3.0-or-later
#include <dlfcn.h>
#include <stdio.h>

#include "mdc.h"
#include "tg_contract.h"

struct mdc_api mdc;

static void *sym(const char *name, char *why, size_t n) {
    void *p = dlsym(RTLD_DEFAULT, name);
    if (!p) snprintf(why, n, "%s is missing from the DJI libraries (a different firmware?)", name);
    return p;
}

int mdc_load(char *why, size_t n) {
    static const char *const libs[] = TG_LIVEVIEW_LIBS;
    for (int i = 0; i < TG_LIVEVIEW_LIBS_COUNT; i++) {
        char path[200];
        snprintf(path, sizeof path, "%s/%s", TG_PATH_DJI_LIB_DIR, libs[i]);
        if (!dlopen(path, RTLD_NOW | RTLD_GLOBAL)) { snprintf(why, n, "cannot load %s: %s", path, dlerror()); return -1; }
    }
    return (mdc.connect = sym("mdc_connect", why, n)) && (mdc.disconnect = sym("mdc_service_disconnect", why, n)) &&
           (mdc.get_channel = sym("mdc_service_get_channel", why, n)) &&
           (mdc.create_receiver = sym("mdc_service_create_receiver", why, n)) &&
           (mdc.receiver_release = sym("mdc_receiver_release", why, n)) &&
           (mdc.buffer_get_sb = sym("mdc_buffer_get_dusssb", why, n)) &&
           (mdc.buffer_get_fb = sym("mdc_buffer_get_dussfb", why, n)) &&
           (mdc.mem_map = sym("duss_hal_mem_map", why, n)) && (mdc.mem_unmap = sym("duss_hal_mem_unmap", why, n))
               ? 0 : -1;
}
