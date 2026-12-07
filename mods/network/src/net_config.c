// SPDX-License-Identifier: AGPL-3.0-or-later
/* The mod's config file (key=value lines; the first of a key wins), and what hostapd and wpa_supplicant
 * accept unescaped. */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>

#include "net_internal.h"
#include "tg_contract.h"

#define DEFAULT_SSID "tinkerglass"
#define DEFAULT_PSK "tinkerglass"
#define DEFAULT_CHANNEL 6
/* channel_5g's options besides off (mod.json): UNII-1 */
static const int CHANNELS_5G[] = { 36, 40, 44, 48 };
#define CONFIG_MAX 8192

int cfg_value(const char *text, const char *key, char *out, size_t n) {
    size_t kl = strlen(key);
    for (const char *l = text; *l;) {
        if (!strncmp(l, key, kl) && l[kl] == '=') {
            size_t len = strcspn(l + kl + 1, "\r\n");
            if (len >= n) len = n - 1;
            memcpy(out, l + kl + 1, len);
            out[len] = 0;
            return 1;
        }
        const char *nl = strchr(l, '\n');
        if (!nl) break;
        l = nl + 1;
    }
    return 0;
}

/* a decimal number, else -1 */
static long number(const char *s) {
    char *end;
    long v = strtol(s, &end, 10);
    return *s && !*end && v >= 0 ? v : -1;
}

static int channel_or(const char *s, int def) {
    long v = number(s);
    if (v < 0) return def;
    return v < TG_WIFI_CHANNEL_MIN ? TG_WIFI_CHANNEL_MIN : v > TG_WIFI_CHANNEL_MAX ? TG_WIFI_CHANNEL_MAX : (int)v;
}

static int is_5g(int ch) {
    for (size_t i = 0; i < sizeof CHANNELS_5G / sizeof *CHANNELS_5G; i++)
        if (CHANNELS_5G[i] == ch) return 1;
    return 0;
}

static int country_ok(const char *s) { return strlen(s) == 2 && s[0] >= 'A' && s[0] <= 'Z' && s[1] >= 'A' && s[1] <= 'Z'; }

const char *mode_name(net_mode_t m) { return m == NET_AP ? "ap" : m == NET_JOIN ? "join" : "off"; }

net_mode_t mode_parse(const char *s) { return !strcmp(s, "ap") ? NET_AP : !strcmp(s, "join") ? NET_JOIN : NET_OFF; }

void net_config_mode(net_cfg_t *c, net_mode_t mode) {
    char path[NET_PATH_MAX], text[CONFIG_MAX];
    const char *env = getenv("TG_CONFIG_FILE");
    if (env && *env) snprintf(path, sizeof path, "%s", env);
    else sys_path(path, sizeof path, "%s/" TG_NETWORK_MOD ".conf", TG_PATH_CONFIG);
    text[0] = 0;
    sys_read(path, text, sizeof text);
    c->mode = mode;
    int ap = mode == NET_AP;
    snprintf(c->ssid, sizeof c->ssid, "%s", ap ? DEFAULT_SSID : "");
    snprintf(c->psk, sizeof c->psk, "%s", ap ? DEFAULT_PSK : "");
    cfg_value(text, ap ? "ap_ssid" : "ssid", c->ssid, sizeof c->ssid);
    cfg_value(text, ap ? "ap_psk" : "psk", c->psk, sizeof c->psk);
}

void net_config(net_cfg_t *c) {
    memset(c, 0, sizeof *c);
    c->mode = NET_OFF;
    c->channel = DEFAULT_CHANNEL;

    char path[NET_PATH_MAX], text[CONFIG_MAX], v[128];
    const char *env = getenv("TG_CONFIG_FILE");
    if (env && *env) snprintf(path, sizeof path, "%s", env);
    else sys_path(path, sizeof path, "%s/" TG_NETWORK_MOD ".conf", TG_PATH_CONFIG);
    text[0] = 0;
    sys_read(path, text, sizeof text);
    if (cfg_value(text, "mode", v, sizeof v)) c->mode = mode_parse(v);
    net_config_mode(c, c->mode);
    if (cfg_value(text, "channel", v, sizeof v)) c->channel = channel_or(v, c->channel);
    /* 5 GHz replaces the 2.4 GHz channel; "off" or anything else keeps it */
    if (cfg_value(text, "channel_5g", v, sizeof v) && is_5g((int)number(v))) c->channel = (int)number(v);
    if (cfg_value(text, "band", v, sizeof v)) band_parse(v, &c->band);
    if (cfg_value(text, "country", v, sizeof v) && country_ok(v)) memcpy(c->country, v, sizeof c->country);
}

static int bad_text(const char *s, int ascii) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if (*p < 0x20 || *p == 0x7f || *p == '"' || *p == '\\' || (ascii && *p > 0x7e)) return 1;
    return 0;
}

int net_cfg_check(const net_cfg_t *c, char *err, size_t n) {
    size_t sl = strlen(c->ssid), pl = strlen(c->psk);
    if (sl < 1 || sl > TG_WIFI_SSID_MAX) return net_fail(err, n, "ssid must be 1 to %d bytes", TG_WIFI_SSID_MAX);
    if (bad_text(c->ssid, 0)) return net_fail(err, n, "ssid cannot contain quotes, backslashes or control characters");
    if (pl && (pl < TG_WIFI_PSK_MIN || pl > TG_WIFI_PSK_MAX))
        return net_fail(err, n, "psk must be empty (open network) or %d to %d characters", TG_WIFI_PSK_MIN, TG_WIFI_PSK_MAX);
    if (bad_text(c->psk, 1)) return net_fail(err, n, "psk cannot contain quotes, backslashes, control or non-ASCII characters");
    if (c->mode != NET_AP) return 0;
    if (!is_5g(c->channel) && (c->channel < TG_WIFI_CHANNEL_MIN || c->channel > TG_WIFI_CHANNEL_MAX))
        return net_fail(err, n, "channel must be %d to %d (2.4 GHz) or 36, 40, 44 or 48 (5 GHz)", TG_WIFI_CHANNEL_MIN, TG_WIFI_CHANNEL_MAX);
    if (!band_allows(c->band, chan_freq(c->channel)))
        return net_fail(err, n, "the hotspot's channel %d (%d MHz) is outside band=%s (%s): set %s", c->channel,
                        chan_freq(c->channel), band_name(c->band), band_text(c->band),
                        is_5g(c->channel) ? "channel_5g to off, or band to auto, 5low or 5" : "channel_5g to 36, 40, 44 or 48, or band to auto or 24");
    if (c->channel > 14 && !country_ok(c->country))
        return net_fail(err, n, "a 5 GHz hotspot (channel %d) needs country, the two-letter code of where you are (US, DE, JP …): the driver starts none without it",
                        c->channel);
    return 0;
}

int net_cfg_same(const net_cfg_t *a, const net_cfg_t *b) {
    if (a->mode != b->mode || strcmp(a->ssid, b->ssid) || strcmp(a->psk, b->psk) || a->band != b->band) return 0;
    return a->mode != NET_AP || (a->channel == b->channel && !strcmp(a->country, b->country));
}

void net_cfg_problem(const net_cfg_t *c, char *out, size_t n) {
    out[0] = 0;
    if (c->mode == NET_OFF) return;
    if (c->mode == NET_JOIN && !*c->ssid) { snprintf(out, n, "set the network to join"); return; }
    net_cfg_check(c, out, n);
}
