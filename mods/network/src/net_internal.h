// SPDX-License-Identifier: AGPL-3.0-or-later
/* Paths, tools and limits: contract "network" and "wifi". */
#ifndef TG_NETWORK_INTERNAL_H
#define TG_NETWORK_INTERNAL_H

#include <arpa/inet.h>
#include <net/if.h>
#include <signal.h>
#include <stddef.h>
#include <stdlib.h>
#include <sys/types.h>

typedef enum { NET_OFF, NET_AP, NET_JOIN } net_mode_t;

/* where the Wi-Fi radio may scan, join and host (wifi_band.c); auto: anywhere the driver allows */
typedef enum { BAND_AUTO, BAND_5LOW, BAND_5, BAND_24 } wifi_band_t;

typedef struct {
    net_mode_t mode;
    char ssid[64];
    char psk[96];
    int channel;                /* ap only: channel_5g when set, else channel */
    wifi_band_t band;
    char country[3];            /* a 5 GHz hotspot's regulatory country (hostapd country_code); "" when unset */
} net_cfg_t;

typedef struct {
    char ifname[IFNAMSIZ];
    char ip[INET_ADDRSTRLEN];
} net_addr_t;

/* One kind of link. Each mode names the link that brings it up: ap and join are Wi-Fi; a USB
 * Ethernet link (CDC NCM) would add a mode and an entry here (net_link.c, README "Links"). */
typedef struct {
    const char *name;
    /* 0 with the interface and its address, or -1 with the reason in err and everything undone */
    int (*up)(const net_cfg_t *c, const volatile sig_atomic_t *stop, net_addr_t *a, char *err, size_t n);
    void (*down)(void);
    /* 1 while the link holds for c; 0 with the reason why it no longer does */
    int (*alive)(const net_cfg_t *c, char *why, size_t n);
    /* the interface a holder that died without its teardown had configured (the state file's record): the
     * next down resets it like its own, with the same check for another owner (DJI's Wi-Fi) */
    void (*adopt)(const char *ifname);
} net_link_t;

const net_link_t *link_of(net_mode_t mode);
/* the link of that name (the state file's link=), or NULL */
const net_link_t *link_named(const char *name);
/* every link down, also what an earlier run left; idempotent */
void links_down(void);
const char *mode_name(net_mode_t mode);
net_mode_t mode_parse(const char *s);

#define NET_PATH_MAX 320
#define NET_CONF_MAX 1024

/* The host test (TG_WIFI_HOST_TEST) with $TG_WIFI_DRY_RUN set: commands and signals are appended to that
 * file instead of run; device paths are under $TG_WIFI_ROOT. */
#ifdef TG_WIFI_HOST_TEST
static inline int wifi_dry_run(void) {
    const char *p = getenv("TG_WIFI_DRY_RUN");
    return p && *p;
}
#else
static inline int wifi_dry_run(void) { return 0; }
#endif

/* net_cli.c */
int net_cli(int argc, char **argv);

/* net_config.c: $TG_CONFIG_FILE (config/network.conf); a missing or malformed value keeps the default */
void net_config_mode(net_cfg_t *c, net_mode_t mode);
void net_config(net_cfg_t *c);
int net_cfg_check(const net_cfg_t *c, char *err, size_t n);
int net_cfg_same(const net_cfg_t *a, const net_cfg_t *b);
/* key's value in key=value text (the first line of it); 1 when there */
int cfg_value(const char *text, const char *key, char *out, size_t n);

/* wifi_sys.c */
int net_fail(char *err, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
void sys_path(char *out, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
void sys_run_path(char *out, size_t n, const char *name);
int sys_read(const char *path, char *buf, size_t n);
int sys_write(const char *path, mode_t mode, const char *text, size_t len);
void sys_mkdirs(const char *path, mode_t mode);
int sys_write_conf(const char *path, const char *text, int len, int for_daemon, char *err, size_t n);
void sys_sockets_dir(char *out, size_t n);
long long sys_ms(void);
void sys_stop_on(const volatile sig_atomic_t *flag);
int sys_nap(int ms);

enum { RUN_FAILED = -1, RUN_TIMEOUT = -2, RUN_SIGNALED = -3, RUN_STOPPED = -4 };
int sys_run(const char *const argv[], int ms, char *out, size_t n);
int sys_run_stoppable(const char *const argv[], int ms, char *out, size_t n);
int sys_failed(const char *what, int rc, int ms, const char *out, char *err, size_t n);
int sys_step(const char *what, const char *const argv[], int ms, char *err, size_t n);

pid_t proc_find(const char *comm);
/* start time of pid (clock ticks since boot) in the /proc directory proc; 0 when it is gone */
unsigned long long proc_start(const char *proc, pid_t pid);
int daemon_alive(const char *comm);
int daemon_start(const char *comm, const char *const argv[], char *err, size_t n);
void daemon_pidfile(char *out, size_t n, const char *comm);
/* stops our daemons (by pidfile, proved by name, start time and config); how many were ours */
int daemons_stop(int ms);

/* wifi_iface.c */
int iface_find(char *out, size_t n);
int iface_bring(char *out, size_t n, char *err, size_t en);
int iface_addr(const char *ifname, char *out, size_t n);
int iface_flush(const char *ifname, char *err, size_t n);
int iface_add(const char *ifname, const char *cidr, char *err, size_t n);
int iface_up(const char *ifname, char *err, size_t n);
void iface_reset(const char *ifname);

/* wifi.c: refuses, touching nothing, while a hostapd or wpa_supplicant runs. alive: the daemon runs and a join
 * is still inside its band (the firmware roams without asking wpa_supplicant). */
int wifi_up(const net_cfg_t *c, const volatile sig_atomic_t *stop, net_addr_t *a, char *err, size_t n);
void wifi_down(void);
int wifi_alive(const net_cfg_t *c, char *why, size_t n);
void wifi_adopt(const char *ifname);

/* wifi_ap.c, wifi_join.c: a->ifname is set; they set a->ip */
int ap_up(const net_cfg_t *c, net_addr_t *a, char *err, size_t n);
int join_up(const net_cfg_t *c, net_addr_t *a, char *err, size_t n);
int join_keep(void);
/* the frequency (MHz) wpa_supplicant reports the join on, 0 when it reports none; lo and hi: the channel it
 * occupies (its width around its centre, signal_poll), else 20 MHz around it */
int join_freq(const char *ifname, int *lo, int *hi);

/* wifi_band.c: the band setting as frequencies */
#define WIFI_FREQS_MAX 32
const char *band_name(wifi_band_t b);
int band_parse(const char *s, wifi_band_t *out);
/* the frequencies (MHz) band b allows; 0 for auto (no restriction) */
int band_freqs(wifi_band_t b, int out[WIFI_FREQS_MAX]);
int band_allows(wifi_band_t b, int mhz);
int band_allows_span(wifi_band_t b, int mhz, int hi);
/* "5 GHz channels 36 to 48 (5180 to 5240 MHz)" */
const char *band_text(wifi_band_t b);
/* the allowed frequencies separated by sep; 0 chars for auto */
int band_list(wifi_band_t b, char sep, char *out, size_t n);
int chan_freq(int channel);
int freq_chan(int mhz);
/* why a channel from lo to hi MHz is a bad place near an O3 air unit (2.4 GHz uplink, 5.725 to 5.850 GHz video),
 * or NULL */
const char *band_warning(int lo, int hi, char *out, size_t n);
/* -1 with the reason when `wpa_cli scan_results` shows c->ssid only on channels its band does not allow; else 0 */
int band_seen(const net_cfg_t *c, const char *scan_results, char *err, size_t n);

/* wifi_signal.c: where the radio is and how strong the link is (`network signal`) */
typedef struct {
    char band[4];
    int channel;
    int freq_mhz;
    int lo_mhz, hi_mhz;         /* the occupied channel; 0 when unknown (20 MHz around freq_mhz) */
    int rssi;
    int have_rssi;
    int link_mbps;
    char error[64];
} wifi_signal_t;
/* mode ap: the station at peer (an IPv4 address, through the ARP table), else the weakest; join: the access point */
void wifi_signal(const char *mode, const char *ifname, const char *peer, wifi_signal_t *s);
/* the interface's level in /proc/net/wireless, without asking a daemon: 1 with it in dbm */
int wifi_rssi(const char *ifname, int *dbm);
/* signal_poll's FREQUENCY, WIDTH ("80 MHz", "20 MHz (no HT)") and CENTER_FRQ1/2: 0 without a frequency */
int poll_span(const char *text, int *mhz, int *lo, int *hi);

/* what the goggles' Network page and `status --json` show: the link now, the settings and what is wrong */
#define NET_CLIENTS_MAX 8
#define NET_FAILURE_FILE "failure"   /* in the run dir: why the last `up` failed or its link went away */
#define NET_PAGE_LOCK_FILE "page.lock"
typedef struct {
    const char *state;          /* down, starting, up, stopping */
    char link[16], mode[8], ifname[IFNAMSIZ], address[INET_ADDRSTRLEN], ssid[64];
    long since;
    net_cfg_t cfg;
    wifi_band_t band;           /* the link's band setting, else the configured one */
    wifi_signal_t sig;          /* filled while a Wi-Fi link is up */
    char problem[256];          /* why the saved settings cannot come up, or a likely mistake; "" when none */
    char last_error[256];       /* the last failure in network.log while the link is not up; "" when none */
    int nclients;               /* hotspot: devices holding a lease */
    char clients[NET_CLIENTS_MAX][64];   /* "192.168.4.104 pixel-6-pro" */
    int screencast;             /* Screen Cast's bridge runs */
} net_summary_t;
void net_summary(net_summary_t *out);
/* why config c cannot work or is likely wrong, else "" (net_cfg_check, plus join with the hotspot's default name) */
void net_cfg_problem(const net_cfg_t *c, char *out, size_t n);

/* wifi_dhcp.c: udhcpc runs this program as its script: the exit status for the event in argv[1], or -1
 * when it is none. The lease it got, in the run dir: "<interface> <address> <seconds> <sys_ms() then>". */
#define DHCP_LEASE_FILE "dhcp.lease"
int wifi_dhcp_event(int argc, char **argv);

#endif
