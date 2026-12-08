# Network

The goggles on a network, for other mods: [Screen Cast](../screencast/README.md) streams over it.
Mods ask this one for a link instead of running radio code themselves.

- **ap**: the goggles host a WPA2 hotspot `ap_ssid` (default `tinkerglass`, password `ap_psk`, default
  `tinkerglass`) on 2.4 GHz channel `channel` (1 to 13, default 6, Wi-Fi 4), or on 5 GHz channel
  `channel_5g` when that is not `off`; address `192.168.4.1/24`, DHCP 192.168.4.50 to .150 from
  dnsmasq. No gateway or DNS is handed out, so a PC keeps its own internet route.
- **join**: the goggles join the Wi-Fi network `ssid` (2.4 or 5 GHz, kept to `band`) with `psk`
  (empty: open) and take an address by DHCP (busybox udhcpc, no default route is added).
- **DJI's Wi-Fi comes first**: `dji_network` owns the radio while the goggles' own Wi-Fi is on.
  While a hostapd or wpa_supplicant not ours runs, `up` refuses with its pid and touches nothing.
  It stops only the processes it started (pidfiles in its run directory) and leaves the driver
  loaded. The check runs once, before the radio is touched: DJI's Wi-Fi turned on while a bring-up
  is under way, or while the link is up, is not refused (there is no lock both sides take); its
  daemons are never signalled, and `down` leaves the interface alone while they run.
- **Security**: the default hotspot password is public; change `ap_psk` (8 to 63 ASCII characters).
  Names and passwords with quotes, backslashes or control characters are refused rather than
  escaped.

## Settings (`tg network`, the app's Network panel, the goggles' settings)

| Key | Default | |
|---|---|---|
| `mode` | `off` | what More → Network and a consumer's plain `network up` bring up: `off`, `ap`, `join` |
| `ssid` | empty | `join` only: the network to join, 1 to 32 bytes, no quotes, backslashes or control characters |
| `psk` | empty | `join` only, a secret setting: empty (open) or 8 to 63 printable ASCII characters, same exclusions |
| `ap_ssid` | `tinkerglass` | `ap` only: the hotspot's name, same rules as `ssid` |
| `ap_psk` | `tinkerglass` | `ap` only, a secret setting: the hotspot's password, same rules as `psk` |
| `channel` | `6` | `ap` only: the 2.4 GHz channel, 1 to 13; used while `channel_5g` is `off` |
| `channel_5g` | `off` | `ap` only: `off`, or `36`, `40`, `44`, `48` to host on 5 GHz instead (needs `country`) |
| `band` | `auto` | where the radio may scan, join and host: `auto`, `5low`, `5`, `24` (below) |
| `country` | empty | `ap` on 5 GHz only: two capitals (`US`, `DE`, `JP` …), the regulatory domain hostapd uses |

They apply at once: while a link is up, its holder sees a change of the mode or of the settings that
mode uses, takes the link down and runs `up` again (mode `off`: it stays down); a link that is down
uses them when it next comes up. `tg network` and the panel check each value as the program
does ([web/settings.ts](web/settings.ts)) and refuse a bad one; a combination the program refuses (a
5 GHz hotspot channel without `country`) is saved with a warning, and a link that is up then goes
down and stays down until it is fixed. `tg config network` hides
the password unless `--show-secrets`; that masks it only: `config/network.conf` holds both passwords in plain
text, readable by any process on the goggles. The goggles' settings app has the mode, the channels and the
band, not the name, password or country. 5 GHz is a separate enum because the settings app shows at
most 12 options in one.

```sh
tg network                                        # show (the password only with --show-psk)
tg network --mode=ap --ap_psk='a long passphrase' --channel=11
tg network --mode=ap --channel_5g=36 --country=DE --band=5low
tg network --mode=join --ssid=home --psk='example-passphrase'   # --psk= for an open network
tg network --mode=off
```

### Band

A DJI O3 air unit sends its video to the goggles on 5725 to 5850 MHz and listens for them on 2.4
and 5.8 GHz (DJI's O3 specifications); the goggles' Wi-Fi radio sits in the same housing as their
receiver. `band` limits which channels the Wi-Fi uses:

| `band` | Channels | |
|---|---|---|
| `auto` | any | the driver's choice |
| `5low` | 36 to 48 (5180 to 5240 MHz) | the setting for flying a DJI O3 |
| `5` | 36 to 64, 100 to 140 | every 5 GHz channel whose 20 MHz stays below 5725 MHz |
| `24` | 1 to 13 | 2.4 GHz only |

- **join**: wpa_supplicant scans and joins only on the band's channels (`freq_list`, `scan_freq`)
  and never scans in the background (`bgscan=""`). When the network is not found in time, one
  passive scan of every channel (it listens, it does not transmit) tells whether it is there outside
  the band, and the error names those channels. Associated outside the band (the driver chose) is a
  failure, and so is a wider channel that reaches 5725 MHz around an allowed primary (80 MHz on
  channel 140 spans 5650 to 5730 MHz). The check uses `wpa_cli signal_poll`'s `WIDTH` and both
  centre frequencies. Without a width, an off-primary centre implies at least 80 MHz; a second
  centre implies 80+80 MHz. Without either hint only the primary's 20 MHz can be checked. When
  the firmware roams outside the band the holder takes the link down.
- **ap**: the hotspot's channel must lie in the band. A contradiction (`channel` 6 with `band=5low`,
  or `channel_5g=36` with `band=24`) is refused before anything runs, and the message names the
  setting to change (`channel_5g`, or `band`). The panel and `tg network` show the same refusal on
  the setting in use.
- **5 GHz hotspot**: hostapd gets `hw_mode=a`, `country_code` and `ieee80211d=1`. The driver starts
  in the world regulatory domain, where hostapd refuses 5 GHz channels, so a 5 GHz hotspot without
  `country` is refused before anything runs.
- `status --json` and `signal` report `band_setting`, `allowed_mhz` (`null` for `auto`), where the
  radio is (`band` `2.4|5|6`, `channel`, `freq_mhz`) and `band_warning` when the channel it
  occupies (its width, for a join) reaches an O3 band (2.4 GHz, or 5725 to 5850 MHz). The hotspot
  uses 20 MHz (`ieee80211n` without HT40).

## The program: `mods/network/bin/network`

```
network up [ap|join]              bring the link up (the configured mode, or the one named) and wait for the address
network down                      take it down, whoever brought it up
network down --holder=PID:START   take it down only if that holder (as `up` printed it) still holds it
network status [--json]
network signal [--json] [--peer IP]   the link's signal strength, as JSON
network toggle                    the menu entry: down when up, else up
```

Run it with the environment of a mod's program (`TG_RUN_DIR` = `$TG_RUN_ROOT/network`,
`TG_CONFIG_FILE` = the absolute `TG_PATH_CONFIG "/network.conf"`, as the menu passes it); a program of
another mod sets these two for the child.

`up` is idempotent: when the link is already up it changes nothing and prints the state with
`changed=0` (a different requested mode fails: `network down` first). A caller behind another
`up` shares its result: if that attempt fails, the caller fails rather than starting a second
cold join. Behind a `down` it waits, then makes one attempt. Budget `network.up_ms` (90 s in
`contract/device.json`) for that wait and one cold join (driver load, interface, association
and DHCP). On success the interface has an address and one process named `network` stays behind,
the **holder**, whose pid and start time are in the state file. The holder takes the link down on
SIGTERM (`network down`, or `tgd` stopping the session, which stops every program of the install
area), when hostapd (and dnsmasq for `ap`) or wpa_supplicant is gone, when a joined network
moves outside `band`, or when the settings it came up with change (it reads them every
`network.hold_poll_ms`; a mode named on `up`'s command line is not a change). Before it does, it marks
the state `stopping`, and an `up` meanwhile waits for the teardown and brings the link up again.
After a settings change (unless the new mode is `off`) the holder reserves `starting` for its
child under the state lock. The child runs `network up [mode] --restart` (internal), only while
that reservation still names it. A concurrent `down` cancels the restart; an old `down --holder`
cannot take down the new holder. SIGTERM during bring-up undoes whatever the starter acquired.

`down --holder=PID:START` checks the holder under the same lock `up` and `down` take: when the
link is held by exactly that process (pid and start time), it is taken down and stdout is
`changed=1`; otherwise nothing changes, stdout is `changed=0` and stderr says why (exit 0 both).
A `down` cancelled while waiting for the state lock returns 1 without changing the link.

Exit status: `0` done; `1` failed (the reason on stderr, lines starting `network: `); `2` usage; `3`
`up` without a mode while `mode` is `off` (nothing was touched). The same lines go to
`$TG_RUN_DIR/network.log` (the earlier run in `network.log.1`).

Stdout of `up` and `status` is the state without internal starter identity, plus one line: `changed=0|1` for `up`,
`configured=off|ap|join` for `status`. `status --json` prints one object with the same fields but
`start` (`pid` and `since` as numbers, `null` when down) and the band fields above. The password is
never printed or stored in the state.

`signal` always prints one JSON object (`--json` is accepted and changes nothing): `link`, `mode`,
the band fields, `rssi_dbm`, `link_mbps` and `signal_error`. A joined link reads `wpa_cli
signal_poll` (`AVG_RSSI` first). A hotspot reads `hostapd_cli all_sta`: with `--peer IP` the
station that has that address in the ARP table (the viewer), else the weakest station, never an
average. Without a reading there it falls back to `/proc/net/wireless`. On fw 01.00.1600 the
driver gives hostapd no `signal=` per station and `/proc/net/wireless` has no row in AP mode, so a
hotspot answers `rssi_dbm: null` with `signal_error: "no signal reading"`. The link down is an
answer (`signal_error: "the link is down"`, exit 0), not a failure. A hotspot whose `hostapd_cli
status` gives no `freq` reports the channel of the `hostapd.conf` it was started with, not the
settings (the holder brings it up again with those within a second).

### State file `$TG_RUN_ROOT/network/network.state`

`key=value` lines, mode 0644, replaced atomically:

```
state=up                 starting | up | stopping (the file is absent or stale when down)
link=wifi                the kind of link (below)
mode=join                ap | join
pid=1234                 the holder; live when /proc/<pid>/comm is "network" and its start time is start
start=8812345            the holder's start time (field 22 of /proc/<pid>/stat); a reused pid has another
interface=wlan0
address=192.168.68.70    empty while starting
ssid=home
since=1764937000         unix seconds
band=5low                the band setting the link came up with
starter_pid=1233         the process that reserved this attempt, retained when the holder takes over
starter_start=8812300    its /proc start time, paired with starter_pid
```

A reader checks `state=up`, that `pid` is alive (not a zombie) with comm `network` and the recorded
`start`, and uses `address`. The holder republishes address changes; `network status` and an
already-up `network up` read the interface's current address. A file whose process is gone or whose
pid was reused is stale: the next `up` replaces it, and `down` resets the interface it names
(unless DJI's Wi-Fi runs). `up` and `down` take an exclusive lock on `network.state.lock` while they decide what the
file means, the holder publishes itself and marks its teardown under it, and the file is published
complete.

### Asking for a link from another mod

Add `"requires": ["network"]` and run `TG_PATH_CURRENT "/" TG_NETWORK_BIN` (the SDK's macros from
`tg_contract.h`; no shell, so nothing is expanded) with fork/exec and the two variables above,
argv `network up`, and allow it `TG_NETWORK_UP_MS` (SIGTERM on your own stop undoes the bring-up).
Read stdout. With `changed=1` the link is yours: keep `pid` and `start` and release it with argv
`network down --holder=<pid>:<start>`, which leaves a link that someone else has brought up since
(after a `network down` by the user) alone. With `changed=0` you did not bring it up: do not take
it down. One consumer owns a link: a second one that got `changed=0` loses it when the owner
releases it or the user takes it down, and sees that in `network status`.
Screen Cast does this (`mods/screencast/bridge/net_ask.c`).

## Links

Each mode names a link kind (`src/net_link.c`): `ap` and `join` are **wifi**. The CLI, the state
file and the holder do not depend on the kind; a link is three functions: `up` (configure the
interface and its address, and serve DHCP where the goggles host the network; or the reason, with
everything undone), `down` (idempotent, also what an earlier run left) and `alive` (the holder polls
it). `ssid` in the state file is empty for a link that is not Wi-Fi.

**usb-ethernet** (the goggles as a USB Ethernet device, CDC NCM) is a possible second kind and not
implemented: a mode (`usb`), its settings and a link. The NCM function would come from core's USB
mode, which builds the gadget within the controller's endpoint budget (`device/runtime/boot/boot.rc`),
not from the link; how is still to be agreed with the maintainer. The link would configure the
interface that mode provides and serve DHCP on it; consumers would not change, they read the same
state. One link is up at a time: before a second one can be up beside Wi-Fi, each link needs its own
daemons, because `wifi_down()` stops every daemon recorded in the run directory and resets the
`wlan` interface.

## Wi-Fi bring-up

`src/wifi*.c`; paths, tools and timeouts under `wifi` in `contract/device.json`.

- When no `wlan*` interface exists it makes sure `/data/misc/wifi/wifi_board_config.ini` exists
  (the driver reads it at load; copied once from `/vendor/firmware/wifi_board_ww.ini`, as DJI's
  `dji_network` does; DJI's file is never replaced: the one stock path docs/safety.md I1 allows),
  loads `cfg80211.ko` and `sprdwl_ng.ko` and waits up to 10 s for the interface.
- hostapd and wpa_supplicant run as the `wifi` user with control sockets in `sockets/` in the run
  directory (DJI's `/data/misc/wifi/sockets` is left alone): the program hands them their config
  and records their pids itself (they cannot write a pidfile in its run directory), also when
  their start failed or was stopped, finding the process by name and its config path on the
  command line. A daemon whose record cannot be written is stopped and `up` fails: `down` finds
  only what is recorded.
- The holder's polls (association, frequency) ask wpa_supplicant's control socket directly, from an
  abstract-namespace address: nothing is created in the run directory, which is on flash, each poll
  (`wpa_cli` would bind and remove a client socket there every time).
- Every bring-up command is killed by a stop (`tgd` kills the program 3 s after its SIGTERM); the
  rollback's commands are not.
- wpa_supplicant does not scan by itself on this driver: the program asks for a scan every 6 s
  until `wpa_state=COMPLETED`, at most 20 s ("wrong password or out of range" after that).
- The DHCP "script" of udhcpc is this program itself (`udhcpc -s`): no shell script to ship, and
  the leased address is set by the same code as the hotspot's. udhcpc runs once (`-q`); the script
  must record the lease (`dhcp.lease` in the run directory) for bring-up to succeed. The holder
  renews it at half its lifetime (`udhcpc -r <address>`, preserving a matching address and prefix).
  A renewal counts only when the script refreshes the record, not on udhcpc's exit status alone.
  Retries every `wifi.dhcp_retry_ms` cannot extend the old lease; a missing, malformed or expired
  record takes the link down.

## Tests

`test/network.test.ts` (Linux and a C compiler): the program built for the host with
`-DTG_WIFI_HOST_TEST`, a fake root (`TG_WIFI_ROOT`) and a command log (`TG_WIFI_DRY_RUN`): configs,
command order, refusals, board ini, stale daemons, down, the command runner (exit status, timeout,
stop), udhcpc's script and the lease renewal, band (scan lists, the out-of-band verdict, the
hotspot channel against `band`, roaming out), `signal`, and the CLI contract (state file, holder,
`changed`, exit codes, toggle, `status --json`). `test/settings.test.ts`: the checks the app and
`tg network` share. Screen Cast's `test/net_ask.test.ts` runs its side against this program.
