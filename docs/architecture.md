# Architecture

tinkerglass turns a rooted DJI Goggles 3 into a small, safe mod platform. It has four parts that
share one contract ([`contract/`](../contract)):

| Part | Where it runs | Language | Directory |
|---|---|---|---|
| runtime: `tgd`, loader, core services | goggles | C (Android NDK, bionic, API 28) | [`device/`](../device) |
| mods | goggles (+ optional first-party web panel) | C | [`mods/`](../mods) |
| host core + `tg` dev CLI | browser and Node | TypeScript | [`host/core`](../host/core), [`host/cli`](../host/cli) |
| web app | browser (static site) | SvelteKit | [`host/web`](../host/web) |

Names: the platform is **tinkerglass**; its dev CLI is `tg`, the device binary `tgd`, the C prefix
`tg_`/`TG_` (short, one stem everywhere). What users install are **mods**. They are not typed: what a mod does follows from what it
contains (code inside the stock UI, programs, menu entries, settings, data; see mods.md), and
modules with the `core.` prefix are first-party and always installed. "Mod" is the word the
goggles scene uses and says honestly that DJI's software is modified; "plugin" would be wrong
for programs (separate processes), "extension"/"add-on" hide that.

Rule of thumb: **the device does the transaction, the host does the thinking.** Host code reads
manifests, plans an install and transfers an extracted staging tree with a line-based `index`.
`tgd` never parses JSON or zip files; it checks hashes, copies, labels, syncs and swaps.

## On-device layout

```
/vendor/tinkerglass/boot.rc                fixed content, same for every version; init parses it on
                                       ctl.loadrc, which the boot trigger plants in /cache
/vendor/tinkerglass/current -> v<ver>-<id> atomic symlink swap
/vendor/tinkerglass/v<ver>-<id>/
  index                                 what is installed (files, preload order, mods)
  menu                                  menu entries generated from mod manifests
  bin/tgd                               launcher, supervisor, installer (label dji_services_exec)
  lib/loader.so                         the only always-preloaded library (vendor_file)
  core/display.so  core/menu.so         core services in the UI (vendor_file)
  core/bin/tinkerglass_hub                 the hub; core/bin/tinkerglass_settings the settings app
                                       (dji_services_exec)
  mods/<id>/...                         mod libraries, binaries, assets
  handover                              "1": its programs hold version locks and hand over on exec
/vendor/tinkerglass/.trash-<boot>-<n>-<dir>/  a dropped version, until nothing runs from it
/data/vendor/tinkerglass/
  config/<id>.conf                      user settings (key=value), never touched by an install
  data/<id>/                            user data (images, ...), kept on uninstall unless purged
  state/                                armed, attempts, disabled, build, last_boot, last_crash
/cache/upgrade_test/                    derived state, re-planted by every boot start:
  upgrade_info                          upgrade_tag:client_saved_cmd_size + its value
  UP_INFO_BLK_UP_TEST_SAVED_CMD         the fixed command line init gets
  log/tinkerglass.log(.1)                  ring log, 2 x 256 KiB, shared by all components
  run/                                  cleared on every start: health, breadcrumb, session, leases
  run/hub/                              the hub's socket and lock; imu_on (kept until a stop
                                       of the MCU attitude stream is confirmed)
  run/versions/<dir>                    version locks (see "Previous version on /vendor")
  run/session.lock  run/usbd.lock       held by the session and tg-usbd; name the version they run
  stage/                                upload area of an install in progress
```

Every directory above has the mode and SELinux label that `contract/device.json` (`tree`) gives
its class; `tgd` creates and repairs them at every commit and session start (umask 022), so two
units end up identical whatever created a folder first (the ADB shell has umask 000, init 077).
Host code creates only `stage/`. A RAM try is a tmpfs that `tgd commit --ram` mounts over
`/vendor/tinkerglass` itself (creating the empty mount point once); a real install or an uninstall
unmounts it first.

Why `/data/vendor`, and why labeled `system_data_file`: under enforcing SELinux the stock UI
domain `dji_services` may not write `/data/local/tmp`, and on the default label of `/data/vendor`
(`vendor_data_file`) it may use files but not directories. `dji_domain`, which contains
`dji_services`, has full rights on `core_data_file_type`, the label of DJI's own `/data/dji`
(`system_data_file`), so the data tree carries that label. Libraries keep the default `/vendor`
label (`vendor_file`), which `dji_services` may map and execute. Labels are set on our own files
at install time; no policy or `file_contexts` file is edited. Nothing in the runtime uses
`/data/local/tmp`.

## Processes and SELinux domains

Nothing of ours runs inside DJI's daemons except the stock UI, `dji_glasses`, and only when `tgd`
started it. Which domain a part runs in depends on who started `tgd`:

| Part | Process | Started by | Domain at boot start | Domain in a host session |
|---|---|---|---|---|
| boot trigger (the fixed command line) | `sh -c` under DJI's `upgrade_test` | `start_dji_system.sh` → `product_config.sh` → `start_upgrade_test.sh -r` → `upgrade_test load_cmd` → `system()` | `start_dji_system` | — |
| `tgd boot` / `tgd start` (launcher, supervisor) | `tgd` | init (`tinkerglass_boot` in `boot.rc`, after the trigger's `ctl.loadrc`) / the ADB shell through `runcon` (`tg start`, install, RAM try, the app) | `dji_services` (exec label `dji_services_exec`) | `dji_services` too |
| `tgd status`, `commit`, `arm`, … | short-lived `tgd` | the ADB shell | — | `su` |
| modded UI | `dji_glasses` (DJI's binary), child of `tgd` | `tgd` (fork, exec with `LD_PRELOAD`) | `dji_services` | `dji_services` |
| loader, `core.display`, `core.menu`, mod libraries (`background`, `sounds`) | inside that `dji_glasses` | `LD_PRELOAD` (loader first) | same as the UI | same as the UI |
| apps: `core.settings` (`tinkerglass_settings`), PC Display (`pcdisplay_bridge`) | their own processes, children of `dji_glasses` | `core.menu` (fork/exec, own session, no `LD_PRELOAD`) | `dji_services` | `dji_services` |
| hub (`tinkerglass_hub`, core.hub) | its own process, child of `tgd` | `tgd` (with the session, right after the UI; restarted with a backoff; stopped with the session) | `dji_services` | `dji_services` |
| the hub's IMU helper and stopper | the hub binary again (fork + exec); the helper in its own session | the hub (helper while the IMU has subscribers, stopper after a helper died); `tgd` (stopper at the end of a session that left the IMU marker) | same as the hub | same as the hub |
| `tinkerglass_hub -Z`, `pcdisplay_bridge -Z` by hand | short-lived | the ADB shell (eyepiece-pc's safety stop) | — | `su` |
| stock UI | `dji_glasses` | init (`dji.glasses_service=1`) | `dji_services`; `tgd` stops it for a session and starts it again after | same |

Consequences: everything of ours runs in `dji_services`, the stock UI's own domain, so the policy
DJI wrote for its UI is what our code gets (see the label choices above and the known limits in
[safety.md](safety.md)). SELinux is permissive for all of it (safety.md, I8): `tgd boot` clears
the kernel's enforce flag after its boot gates through `/dev/mem` (labelled `device`, which
`dji_domain` may map), and a host switches goggles that booted stock when its ADB connection
opens. No stock domain logs a denial on the goggles, so this changes nothing for DJI's services;
mods need it (e.g. `ptrace` of the camera service). `core.display` and the other libraries
never run as processes of their own: the menu patches EW objects and `core.display` changes the
GUI plane's blending, both of which only the UI process can do.
`dji_glasses`' own children (DJI's helpers) may inherit `LD_PRELOAD`; the loader and
`core.display` stay inactive in any process where they were not initialised.

The hub's socket: the policy lets `dji_domain` connect to its own Unix sockets and lets
`dji_services` create socket files in `system_data_file` directories and execute its own
binaries, so the hub can re-execute itself for its helper. The ADB shell's `su` may connect to
`dji_services` only while permissive, which a session always is.

## Decisions

### Menu framework and display overlay

Options considered for each piece of shared infrastructure:

| Option | Good | Bad |
|---|---|---|
| Bake into the loader | one file, always there | the loader (the safety-critical part) becomes firmware-specific: a changed EW symbol or HAL function breaks every session, and a broken hook can't be skipped on its own |
| Optional mods | flexible | users can deselect what other mods need ("requires overlay"), dependency handling in the UI |
| Services in a separate process | crash isolation | impossible for these two: the menu patches EW objects inside `dji_glasses`, and only the process that owns a display plane may change its blending |
| **Core modules + service registry** (chosen) | loader stays generic and tiny; each core module is a separate always-installed `.so` that can fail or be skipped on its own; mods use a versioned C API, not symbols | three small files instead of one |

Result:

- **`core.menu`** (`device/core/menu`). Entries come from mod manifests (`menu` blocks): the
  host writes them to the version's `menu` file, `core.menu` reads it at start. App mods
  therefore need no `.so` at all. A tap starts the mod's binary with `posix_spawn` and `setsid`,
  no shell string. Mods that need dynamic entries call the `menu` service. `Postreload` is
  resolved by name (`MxBindableAbstractMenu_Postreload`), not by vtable slot, and there is no
  entry limit.
- **`core.display`** (`device/core/display`). The atomic `push_frame` detour (frame counter for
  the health check, finds the GUI plane), the GUI lease (an app holds `flock` on
  `run/display/gui_hide`, whose line gives the GUI's alpha and the app's keys: 0 hides the UI,
  above 0 shows it at that opacity over the app's picture; when the lock disappears, also when the
  app dies, the stock GUI comes back), the `EVIOCGRAB` block (so apps can grab the buttons where
  the policy allows it), the key filter (the UI's own `read`/`__read_chk` of the input devices
  lose the button presses an app takes: all of them while the UI is hidden, only the lease's keys
  while it shows and is not busy, for apps that don't `EVIOCGRAB` them (under enforcing `dji_services` may not); a release
  passes only after a press the UI got), the UI's busy state (`run/display/ui_busy`: its menu, a
  panel, the quick bar or a dialog shows; found by class through the exported `__vmt_` symbols),
  the suppression of the home picture while a shown GUI lies over an app's picture (the
  background layer's opacity, set to 0 and back: never its visibility, which the UI reads back as
  state; hiding the layer moved the UI's key focus to it and could leave the UI blank), and
  screenshots on request (`run/display/screencap.req`).
  It also draws the status icons (`badge.h`): a card left of DJI's bottom readouts, as tall as
  their icons (`contract/device.json` `status_badge`), with three pills in a fixed order so the
  state reads at a glance: the network (an antenna for a hotspot, a fan for a joined network, from
  the configured mode while it is down; green up, amber connecting or stopping or a joined link
  below `weak_dbm`, red when the last `network up` failed and the mode is not off, grey off),
  Screen Cast (blue on, green while someone watches, with the viewer count from
  `run/screencast/viewers` and only while the bridge in `bridge.pid` lives; grey off) and the
  devices on the hotspot (green with the ARP count; grey otherwise). A grey pill is a muted
  outline, a coloured one a solid fill with dark ink. The network mod's `status_icons` setting
  picks all three (default), only the coloured ones, or none. The worker samples the files once
  per `poll_ms`; only a change posts a new card to the UI thread, which replaces a disabled group
  (never focused, takes no keys) in the UI's root and restacks an open popup above it. It is
  hidden while an app holds the GUI lease or the UI is busy.

### Failure handling: fall back to stock, name the suspect

There is no per-mod quarantine. Any failure ends in the stock UI, and the logs say which mod is
most likely responsible:

- the loader writes a breadcrumb (`run/breadcrumb`) before each mod init; a death during init
  names that mod;
- a best-effort crash handler in the loader records the faulting address and the library that
  contains it (`run/crash`), then chains to the previous handler;
- `tgd` copies both into `state/last_crash` (removed again when a later start is healthy) and the log; the web app shows "Mods stopped after a
  crash. Suspected: <mod>" with "Reinstall without it" (a normal reinstall).

Per-mod quarantine would add state, retries and partial sessions for a case the user resolves in
one click anyway.

### Health check

A start counts as healthy when, 35 s after `dji_glasses` started, the process is still the one
`tgd` started and the loader reports that every expected module initialised (`run/health`,
written at 10, 20 and 30 s). The number of frames the UI pushed is logged but not required: with
the screens off (presence sensor) the UI may not render. A boot that never reaches healthy
(crash, hang, or the user power-cycling within 35 s) leaves the boot attempt counter raised; two
such boots remove the trigger and pause boot start until it is re-armed.

Hosts (`tg` and the app, `host/core/src/session.ts`) *show* the mods as running earlier: as soon
as a loader report belongs to the UI `tgd` started, says every module loaded and the UI drew
frames. The loader reports every second until that is so, then at the contract's 10/20/30 s. That is display only: finalize, arming and the rollback decision wait for
`healthy=1`, and a start that dies after the early report is rolled back like any other.

### Updates while the mods run

`tgd` never stops a UI younger than `ui_settle_s` (15 s; see safety.md). An update that
stopped the session first brought the stock UI back, so the next start waited for that young
stock UI: about 13–15 s per update. Now a running session switches in place: the host uploads
and commits while the session runs (the commit writes the new version next to the running one
and swaps `current`; the running UI keeps its mapped files), then writes `run/switch.req`.
`tgd` loads the new version (index, preload, hub), stops the menu's apps, the hub and the
modded UI (which is past its settle time), then executes the new version's `tgd` in the same
process (`tgd resume <fd>`: the session lock, pending requests and the stopped stock UI carry
over), which starts the new version's UI at once, with no stock UI in between. So nothing of the
session runs from the old version afterwards. Health, finalize and rollback work as for a
start. Not switched in place: a move between RAM and `/vendor` (the commit stops the session
then), and a new `tgd` (the host stops and starts the session for it, so the handover is always
between identical `tgd` binaries; when the new version's `tgd` is the very file already running,
the switch stays in the process). If the new `tgd` cannot take over or does not run, the old one
keeps the session: it holds the lock of its own version and of the loaded one, and lets go of an
intermediate version at the next switch. A boot session that is healthy but not yet stable counts
as a good boot when it switches. Restarting a running session (`tg start`, the app's Restart) uses
the reload request the same way.

### Starting apps from a host

`core.menu` starts an entry's app when `run/menu/launch.req` holds `<entry or mod id> [args]`:
the same environment and SELinux domain as a tap (`dji_services`), the args after the entry's
own. `tg dev open`, the PC Display panel and eyepiece-pc use it. An app started from the ADB shell
runs as `su` instead, with the shell's environment. The request needs the mods running; nothing
else picks it up.

### No panic combo

A frozen but "healthy" UI is handled by power-cycling with BACK held (boot bypass) or by
power-cycling twice within 30 s of boot (attempt counter). A key combo during a session would
need a process reading input next to the UI and conflicts with apps that grab the buttons, for no
extra safety.

### Previous version on `/vendor`

An install writes the new version next to the running one and swaps `current`. The previous
version is kept only until the new one has reported healthy once; the installer then drops it
(`tgd finalize`). If the new version never gets healthy, the installer swaps back
(`tgd rollback`). There is no long-term rollback copy.

A dropped version is never deleted in place: it is renamed into the trash,
`/vendor/tinkerglass/.trash-<boot id>-<n>-<dir>`. A program that still runs or maps a file of it
(the UI's preloaded libraries, `tg-usbd`, a session's `tgd`) keeps a linked file, and ext4
refuses the read-only remount of `/vendor` only for unlinked files in use. The trash is emptied
at commit, finalize, rollback and uninstall, never at boot: an entry goes when it is from an
earlier boot (the boot id says so) or nobody holds its version lock, waiting up to
`trash_wait_ms` (5 s) for the old version's programs to finish exiting. What is still held stays,
inert (no `current` points at it), until the next of those commands. `/vendor` is read-write only
to rename into the trash and to delete; waiting for a lock happens read-only, and it is remounted
for the deletion only when an entry can go. When `finalize` lists the previous version among the
entries that stayed (`left`), the host asks once more `finalize_retry_ms` (3 s) later. A commit
that finds too little room on `/vendor` empties the trash first and then looks again.

Every entry that stays is logged with the reason: the lock that is still held, the holder of
unknown version, or the file that could not be removed.

Version locks are files in `run/versions/<dir>`, held shared by every long-running process of
that version: the session's `tgd` (inherited by the UI, the hub, the link, the menu's apps and
their children, so an orphan of a killed `tgd` holds it too), `tg-usbd`, and `tgd usb enter`.
`run/session.lock` and `run/usbd.lock` name the version their holder runs; a session or a
running `tg-usbd` that names none (a version from before version locks, or a failed lock) keeps
all of this boot's trash. A version from before version locks (no `handover` file in the version
dir) stays until a command after the next boot. Rollback and uninstall run from a copy of `tgd`
in `run/`, so the version they drop is not theirs. `tgd status` counts the trash (`trash`); it
is not one of `other_versions`.

`tg-usbd` follows `current`: when another version is current (checked every `usbd_follow_ms`,
2 s), it executes that version's `tg-usbd` with its open `ep0` files (`--adopt`): the functions
stay bound, USB does not drop, and the old version is free.

Uninstall leaves nothing of ours on `/vendor` or in `run/`. It stops the session and `tg-usbd`
(`ctl.stop tinkerglass_usbd`: our interfaces stay configured but quiet, ADB keeps working), then,
before it removes anything, looks for processes that still hold a version: a descriptor of a
version lock or of a file under the vendor root, an executable or a mapping there (`/proc/<pid>/fd`,
`exe`, `maps`; readable because the session is permissive, I8). If any is left after
`trash_wait_ms`, uninstall fails with their pids and names (`uninstall refused, nothing was
removed: … pid 1234 (tinkerglass_hub, v0.3.0-…)`), starts `tg-usbd` again (in the USB mode its
restart rebinds the gadget: ADB drops for a moment), and leaves the install in place (boot
trigger, boot rc, `current`; the session stays stopped). Otherwise the trigger, the rc, every
version and trash entry and `run/` (with its version locks) go. The USB mode stays bound without
`tg-usbd` until a restart; `tgd status` says so (`usb.daemon: false`), and a host install or
start then starts `tg-usbd` again (`tgd usb switch`), which rebinds the gadget.

### USB mode

A boot start puts the goggles into the tinkerglass USB mode (`tg dev usb on|off`, on by default; `tg dev usb switch` enters it now),
about 3 s after the mods take over the UI. Without a boot start the host can ask for it:
`tgd usb switch` (run in the session's domain, like `start`; the web app's Install step, the
"DJI USB mode" chip on the overview and the PC Display panel use it; `tg install`, `tg start`
and `tg boot on` do it too; `tg dev usb off` turns the mode off for good). A real install does it as one of its own steps,
after the commit and before the session starts (`install()` in host/core, so `tg` and the web app
share it: `enterUsbMode`, which also restarts a session that was started from the shell). tgd has
init parse `boot.rc` first when no boot did (the functions and `tg-usbd` come from it; `boot.rc`
answers a ping to show it is loaded) and starts the init service `tinkerglass_usbswitch`
(`tgd usb enter`). It has to be init's: `sys.usb.config=none` stops adbd, and init kills
everything in adbd's cgroup, setsid children of an ADB shell and a session started from it
included (the first try, from a detached child, left USB unbound and the goggles dark). The
service switches about 3 s after tgd answered, which ends the host's ADB connection. The goggles come back as the same USB device (same VID/PID; only bcdDevice and the
interfaces differ), so the browser's access carries over and the page reconnects over the
control link by itself. The mode then lasts until the goggles restart. A RAM try has no
`boot.rc`, so it cannot switch. The interfaces:

| Interface | Function | Use |
|---|---|---|
| 0 | `ffs.tgc0`, control 0 | the web app or `tg`, by convention |
| 1 | `ffs.tgc1`, control 1 | the PC app, by convention |
| 2 | DJI's mass storage | SD card |
| 3–7 | DJI's five bulk channels, unchanged | 4 is DUML (`/bulk/pc`) |
| 8 | ADB | maintenance; up without a DUML enable |
| 9 | `ffs.tgv`, video | one streaming program at a time (PC Display or Screen Cast; `run/video.lock`, `device/lib/usbvideo`) |

Control 0 and control 1 are identical: same protocol, same data. The two exist so a browser and
a PC app can be connected at the same time; each USB interface is held by one program. Video is
the only interface with its own purpose. DJI's RNDIS is left out: the controller has 11 IN and
11 OUT endpoints, and this layout uses 10. Values: `contract/device.json` `usb.*`.

- **Windows binds WinUSB without a driver step.** Each of our interfaces is its own one-interface
  FunctionFS function (Windows' composite driver fails with code 10 on a function with several)
  carrying an MS OS descriptor (`WINUSB` + `DeviceInterfaceGUID`); the mode has its own
  bcdDevice so Windows asks for it. Our interfaces never sit on 3–7: DJI Assistant's driver
  claims those numbers. On this kernel the FunctionFS MS OS flag is bit 4 (bit 3 is
  SuperSpeedPlus).
- **Who does what.** `tgd boot`, after every boot gate, sets `dji.tinkerglass.usb`; init
  (`boot.rc`) creates and mounts the functions and starts `tg-usbd`, which only holds their
  `ep0`. Once the endpoints exist `tgd` sets `sys.usb.config=tinkerglass` the way DJI switches its
  own modes, checks that it bound and otherwise restores the previous mode. `boot.rc`'s extra
  `none` action removes our links, so DJI's modes (the DUML enable) come back clean.
- **`tg-usbd` outlives sessions.** `tgd stop` leaves it alone. If it dies the functions pause
  (`no_disconnect`); init restarts it, the kernel then unbinds the gadget, and the new `tg-usbd`
  binds the mode again (about 2 s without USB).

### Control link

`core.link` (`tinkerglass_link`, started by `tgd` with every session) serves control 0 and 1 with
the protocol of [contract/tinkerglass-control.proto](../contract/tinkerglass-control.proto)
(protobuf in a small frame, one message per bulk transfer; nanopb on the goggles, ts-proto's
generated code under [link.ts](../host/core/src/link.ts), prost in eyepiece-pc; `./tg dev proto`
regenerates both, while `./tg dev proto --ts-only` regenerates only TypeScript using Node).
CI checks the generated TypeScript against the committed files. It is what a client uses
for everything a user sees or changes; ADB stays for what needs a root shell.

| Request | What it does |
|---|---|
| `status` | the session, the apps, and tgd's own status (`tgd status`, as JSON) |
| `get_config` / `set_config` | a mod's settings, through the one writer (below); with `apply`, a change that is not live reloads the UI |
| `read_file` / `write_file` | any file the session may read; writes anywhere but `/system` and `/vendor`, whole files only (next to it, renamed at the end) — nothing is restricted beyond what prevents an accident: ADB is root anyway |
| `get_schema` | one mod's settings as the schema has them (type, label, choices, range, default, live): enough to show them without its `mod.json` (eyepiece-pc does) |
| `disk_usage` | `df -k` of the mounted block devices |
| `reload` | a fresh UI with the mods (`run/reload.req`) |
| `launch` | an app, as a tap in the menu starts it (below) |
| `power` | reboot, or switch off as the power button does: the session does it, as for `tgd power` (`run/power.req`; it stops the apps, the hub and the link first, so the answer comes before the link closes; `CODE_NO_UI` when no session runs). No capability: older goggles answer `CODE_UNKNOWN_REQUEST` |

A client may `Subscribe` to events: `status` (the session's run files or tgd's state changed) and
`config` (a mod's settings changed, from any client or the goggles' menu). An event names what
changed; the client asks for the new state. Each interface has its own event thread, so a client
that stops reading holds up only its own events. The link exists only while a session runs: a
client takes silence on control 0 as "the mods are not running".

Events are not a heartbeat: they fire on a change, not repeatedly. The web app therefore reads the
status again every 5 s while it is connected, and WebUSB's `disconnect` event covers a pulled cable
at once. Two failed reads in a row (one is a hiccup) drop a control link that stopped answering and
read the status over ADB, which also works when nothing runs: a session that was stopped or disabled
elsewhere then shows as stopped, not as the last sighting. An ADB transport is reconnected first. If
neither answers, the connection is lost: the overview says so and offers Reconnect. The goggles
coming back on USB, or that button, picks them up again — the link if the mods answer, else ADB.

The status also carries the goggles' own battery (`tgd`'s JSON, so `tg status`, the web app's chip
and every link client see it). Its only source is the pack's MCU: dji_sys logs its report about
every two seconds (`DUSS7F ... real_soc:97,bat_on_charge:0,...,temperature:250,...`), and `tgd`
parses the tail of that log — there is no `/sys/class/power_supply` and no battery service on this
build. Both the session's domain and the ADB shell may read the log (measured).

What stays ADB: install, update, uninstall, start and stop, start at power-on, the kill switch,
the support report, the root terminal and the remote
screen. The web app connects ADB for such a step and releases it right after; `tg` always uses
ADB (on Windows, libusb would open every interface of the goggles, the control interfaces too).
The web app reboots or switches off over the link only (older goggles answer
`CODE_UNKNOWN_REQUEST`); `tg reboot` and `tg shutdown` ask the same session through ADB's
`tgd power` until `tg` speaks the control protocol too (#42).
Head tracking is not part of the control link: PC Display's poses travel with its video, on the
video interface, where they are produced and used.

### Mods are all-or-nothing per install

Every installed mod is loaded. Choosing mods happens at install, update means reinstall with the
same selection, and settings live in `config/<id>.conf` (a feature that is off is a setting, not
an unloaded mod). The tested configuration is the installed configuration, and toggling never
writes to `/vendor`.

### Head tracking (IMU)

A provider in the hub (see "Shared hardware" below), not per mod. Implemented: PC Display's
bus code moved into `core.hub`, and the bridge is the hub's first client (it no longer touches
DJI's bus). Host-tested; not yet validated on hardware.

### Settings belong on the goggles

Everything that can be set on the goggles is set there, so there is one place for each setting
and no web form to keep in sync. The web app keeps what only a computer can do: install and
update, uploads (pictures), logs and reports, the developer tools. Until the goggles have the
tinkerglass settings app, the web app's form for a mod's `config` stays as the fallback.

### UI on the goggles: data for settings, code for apps

| What | How | Why |
|---|---|---|
| Settings (toggles, choices, numbers) | **data**: the `config` schema in `mod.json`, rendered by the tinkerglass settings app (one entry in More) | one look and one joystick model for every mod; nothing of the mod runs to show its settings, so a broken or crashing mod can still be configured or turned off; the CLI, the app and agents read the same schema |
| Anything richer (lists of content, live views, games, setup flows) | **code, in the app's own process**, with a small UI toolkit from the SDK (list, text, value, image, dialog; draws into a buffer on the app's plane; fonts from the PC Display text code) | complex UI needs real code; out of `dji_glasses` it can't freeze or crash the stock UI |
| Changes to DJI's own screens | only entries in DJI's menus (`core.menu`) and narrow hooks (`background`) | patching DJI's widget objects per mod breaks with every firmware and takes the stock UI down with it |

Implemented: `device/lib/ui` (`tg_ui.h`; a program opts in with `"use": ["ui"]`) and the
settings app `core.settings` (More → Tinkerglass). Its one list has sections: Status (read-only
rows with a coloured dot: Wi-Fi and Screen Cast, live), Controls (the mods' menu entries by their
`kind`: Screen Cast is a switch, Wi-Fi a page; the Wi-Fi page (`mods/network/page`) is the only
place that turns the link on and off and picks the mode), Mod settings (a page per mod) and System
(reboot, stop, off: buttons that ask first). `background` is the sample with two settings, one of
them live. One popup shows at a time (`run/display/popup.lock`, holding its app's pid): a newer
one asks the holder to close (SIGTERM, only when that pid has the lock open), so the Wi-Fi page
Screen Cast opens on a failed `network up` comes to the front. The host writes the settings schema into the installed version (`settings`), the app
saves to `config/<id>.conf` and, after a change, asks `tgd` to reload the UI (`run/reload.req`).
A setting marked `"live"` in `mod.json` skips the reload: its mod notices the change itself, so a
choice can be heard or seen at once. The System section acts on tinkerglass itself, not on a
mod's settings: reboot the goggles, stop the mods until the next power-on (`run/stop.req`), and
turn tinkerglass off for good (the kill switch, `state/disabled`, then the same stop). All three
end the app; the session does the rest.

### Settings: one schema, one writer

The installed schema is the only place that knows a setting: its type, choices, range and
default. `config/<id>.conf` holds only what someone set. Every reader and writer goes through the
same code ([tgc.c](../device/runtime/common/tgc.c), `tgc_cfg_*`):

- **Reading** (`cfg_get` for the mods, the settings app, the link, `tgd config get`): the stored
  value, checked against the schema, or the default. An unknown choice (a removed picture, say)
  or a bool or number that is not one reads as the default; numbers stay in their range. A mod
  needs no defaults or fallbacks of its own, and an install writes no config files.
- **Writing** (the settings app, the link's `set_config`, `tgd config set` for ADB clients): the
  given keys only, checked the same way, merged with the file's other lines under a lock and
  written atomically. Two clients changing different settings at the same time both win.
- **Noticing a change**: the loader watches each module's config file and data folder (twice a
  second, one thread for all) and calls the module's optional `tg_mod_changed(what)`. `background`
  redraws on it, `sounds` plays the new choice once; a mod that only uses a value when something
  happens just calls `cfg_get` then.
An app is in front while it holds the screen (below); BACK always gets it out, holding BACK
closes it from anywhere.

### Shared hardware: one owner in core (the hub)

Some hardware has room for one user at a time:

| Resource | Why it can't be shared directly | Model in the hub |
|---|---|---|
| Head IMU attitude | one on/off switch on the MCU; the stream goes to one bus address (`test:3`); a second user's "stop" breaks the first, a forgotten stop floods the system log | shared stream: the first subscriber starts it, the last one (or its death, when its socket closes) stops it; 100 Hz fan-out (**implemented**) |
| Screen (video plane + GUI hidden or shown over it) | one plane, one GUI lease | exclusive "foreground" grant; ends when the app exits or dies (not yet: `core.display`'s lease) |
| Buttons | `EVIOCGRAB` is exclusive (and refused to `dji_services` under enforcing; sessions are permissive) | the foreground app reads them; core.display's key filter keeps them from the hidden UI; BACK ends the grant if the app doesn't (not yet) |

Decision: this is **core, not extensible**. One process, `hub`, started and restarted by `tgd`
with each session, outside `dji_glasses` (a crash never takes the UI down). Its providers are
compiled in and each has a versioned interface in the SDK; mods are clients over a Unix socket
in `run/`. Mod-supplied providers would bring back the conflicts between mods, and the cleanup
that matters for safety (stop the MCU stream, restore the USB mode) would live in code outside
this repository. New providers come through this repository; if a need appears that core can't
cover, the socket protocol can admit external providers later. First provider: the IMU
(PC Display's `headtrack.c` moves into the hub and becomes its first client).

Implemented (`device/core/hub`, client interface `device/sdk/tg_hub.h`; host-tested, not yet
validated on hardware):

- **Lifecycle.** `tgd` starts `core/bin/tinkerglass_hub` from the resolved version dir right after
  `dji_glasses`, notices a death in its session loop (`WNOHANG`) and restarts it after 1 s,
  doubling to 60 s while it keeps dying. A hub death is never a UI crash; the health check, the
  attempt ladder and the stable period don't look at it, and a version without the hub runs
  without one. At the end of a session `tgd` sends SIGTERM before it stops the UI, waits up to
  5 s after the stock UI is back, then kills. The hub sets a parent-death signal, so it doesn't
  outlive `tgd`, and holds `run/hub/hub.lock` (one hub at a time).
- **Protocol.** A `SOCK_SEQPACKET` socket, `run/hub/hub.sock`, one message per packet: a fixed
  16-byte header (magic, version, type, topic, status, seq), then a payload whose size is fixed
  per type and version and checked by both sides. `HELLO` names the client and carries its
  version; another version gets `TG_HUB_E_VERSION` and the hub's version in the same fixed
  header, then the hub closes. `SUB`/`UNSUB` per topic; samples count in `seq`, so a gap is
  what a slow client missed; events tell subscribers when a provider can't start or failed. One
  thread and one `poll` loop; a client's full socket costs that client samples, never anyone
  else's, and a reply waits in a one-message slot. At most 16 clients.
- **Providers.** Compiled in (`hub.h`): a provider says what the first subscriber and the last
  one gone mean for its hardware (`start`, `stop`), gets polled (`fd`, `readable`, `tick`) and
  must leave the hardware stopped at `shutdown`; the core does clients, reference counts and
  fan-out. An exclusive resource (the screen grant) would refuse a second subscriber.
- **IMU.** The hub never loads DJI's bus framework. While the topic has subscribers it runs a
  helper, the hub binary again (`--imu-helper`, fork + exec), which joins the bus as `test:7`,
  takes `test:3` (or gives up: DJI's liveview uses it), sends the start and pipes each packet
  that is a unit quaternion to the hub. `test:3` is held only while someone subscribes. The stop
  goes out on every way the stream can end: last unsubscribe or client death (the hub closes the
  helper's control pipe; the helper stops and exits), the hub's exit (bounded wait, then SIGKILL
  and the stopper), the hub's death (control-pipe EOF and a parent-death signal; the helper has
  its own session), the helper's death or an unacknowledged stop (the hub runs the stopper,
  `tinkerglass_hub -Z -f`), and both dying (the helper writes `run/hub/imu_on` before its first
  start and removes it after an acknowledged stop; the next hub start and `tgd` at the end of
  the session run the stopper when they find it). Only the two fixed payloads ever reach
  `imu:2` (`mcu.h` has nothing else). `tinkerglass_hub -Z` by hand sends the stop unless a hub
  runs (that hub owns the stream; a stop from outside would break its clients); `-f` sends it
  anyway.

### Backgrounds

The stock UI loads its home screen picture (`background_disconnect.jpg` in
`/system/etc/extern_bitmap`) once when it starts, and decodes it with the hardware JPEG decoder.
Mod `background` interposes `open`/`openat` and serves another file for it. The screensaver's
pictures stay DJI's: the screensaver changes pictures while the goggles are worn but idle,
which a fixed picture would defeat.

Four calm, dark presets (tinkerglass, the branded default: the mark over the contour map;
Aurora, Stars, Contours), the user's uploaded picture and DJI's, chosen on the goggles or
from the pictures in the web app (setting `picture`). The presets are JPEG files shipped as
assets of the mod (60–170 KB each at 1920×1080, about 0.4 MB together, counted in the
bundle's size budget), served from the installed files. Options considered:

| Option | Good | Bad |
|---|---|---|
| drawn on the goggles on demand (the first version) | about 30 KB of code for any number of presets; a file in `data/` only for the chosen one | a JPEG encoder and a generator on the goggles; floating point that had to give the same bytes there and in tests; the first start after a choice waits for the drawing |
| **JPEG files shipped in the bundle** (chosen) | no generator or encoder to keep exact, a new preset is a file; nothing to wait for | about 0.5 MB of the bundle; every new preset grows every install |

Live: a new background shows at once, without a UI reload. The mod's watcher thread notices a
new choice or upload (every 0.5 s), then has
`core.display` run the home bitmap's `Reload` on the UI thread (`ui_post`, display API v2:
Embedded Wizard state may only be touched there; `core.display` runs queued functions after
`EwProcessSignals` in the UI's main loop). `stat` of the stock path is redirected too, so the
image loader's cache key changes with the picture. Without the symbols (another firmware) a
choice shows after the next UI start.

### Button sounds

The buzzer is a piezo on a PWM output, owned by DJI's `BuzzerManager` in `libapp_util.so`. The
UI asks for a sound by WAV name (`buzzer_play`); the manager maps the name to a note list and
plays it note by note through `BuzzerManager::playBack(freq, duty %, ms)`.

Mod `sounds` interposes `buzzer_play` and plays its own note lists through that same
`playBack` from its own thread, so it writes nothing the stock UI doesn't write and DJI's mute
flag and buzzer mutex still apply. Options considered: changing pitches inside
`gs_buzzer_playback` (only pitch, every sound alike, warnings too), replacing `playEffect` (sees
only the pattern name, so a warning and a click can't be told apart), writing the PWM files
ourselves (gapless, but device access of our own under the UI's policy). A set replaces the
navigation clicks (move, select, back) and the connected chime; warnings, recording and every
other sound stay stock in every choice, "Off" included, because a silent low-battery warning is
worse than an unwanted beep. Known limit: `playBack` switches the output off around every note
(~6 ms), so glides and decays are made of steps of 8 ms or more.

Volume: a piezo's loudness follows the PWM duty cycle (the fundamental's amplitude is
sin(π·duty), loudest at 50 %; the stock click uses 8 %, a quarter of the possible amplitude).
The `volume` setting (10–200 %) scales the duty of every note the mod plays by that amplitude.
Away from 100 %, "Original" plays DJI's own click patterns (`B_DI`, `B_DIDI`) through the mod,
scaled; at 100 % it is the untouched stock path. Warnings keep the stock volume.

### Remote access (people and agents)

`tg dev snap` (screenshot of the GUI plane, scale 1/2/4) and `tg dev key` (evdev taps from the
contract's key map) use the same host-core calls as the app's Remote panel (Developer mode):
the screenshot with the joystick and BACK laid over it. An agent loop is
`tg dev push` → `tg dev key … --snap=ui.png` → read the picture → repeat. The screenshot follows the
buffer the UI pushed last (its frame descriptor's memory object holds the mapped address);
the video plane is not captured.

### Web app: offline, one version at a time

The web app is a static site (SvelteKit, every page prerendered; `/app` runs in the browser
only) with the mod bundle of the same build in it (`static/bundle/tinkerglass.zip`, copied in by
`tg web` and CI). Rule: **the app and the bundle are one pair from one deploy**; a page never
installs a bundle of another deploy, and a new app never meets an old bundle.

| Part | Where | Does |
|---|---|---|
| service worker | [offline.ts](../host/web/src/lib/offline.ts) (entry `src/service-worker`) | precaches the whole build into one cache per version (`tinkerglass <base path> <version>`): every prerendered page, SvelteKit's hashed assets and version file, the static files and the bundle; serves those only from that cache |
| page side | [update.svelte.ts](../host/web/src/lib/update.svelte.ts), `UpdateNotice` | registers the worker (production builds only), shows "new version ready" and switches on the user's click |
| build | [vite.config.ts](../host/web/vite.config.ts), [site.ts](../host/web/src/lib/site.ts) | the bundle's sha256, compiled into the app and the worker |
| manifest, icons | [pwa.ts](../host/web/src/lib/pwa.ts), `routes/manifest.webmanifest`, `routes/icons/[file]` | generated at build time; previews get their own name and colour |

Why the pair can't come apart:

- Cache-first for everything of the build, network for nothing of it: a page, its code and the
  bundle it fetches all come from the cache of the version that is running. Network-first pages
  would mix a new page with an old cache.
- A new version installs into a cache of its own, fetching past the HTTP cache, and only if
  every file arrives and the bundle has the hash it was built with (a CDN still serving the old
  zip fails the install; the browser tries again later). Until then the old version stays.
- It takes over only when the page asks (the user's Reload, disabled while `app.busy`; other
  tabs are seen through a shared Web Lock that every operation holds) or when no tab uses the
  old version. Activation deletes the older caches of the same base path.
- The app checks the bundle's hash itself before using it, for what the worker can't rule out
  (a tab switched under it by another tab, an evicted cache, no service worker at all).

Previews run the same worker; each preview has an origin of its own, so its caches, installed
app, USB permission and stored ADB key are separate from production's. `tg web` (vite dev)
registers no worker, so a dev server always serves the working tree.

Considered: Workbox (a dependency and a build step for what is about 100 lines here), SVG-only
icons (Chrome on Android wants PNGs for installed apps; drawn at build time instead, without an
image library), a static manifest (can't name a preview as such).

### Web app: the flow

One primary action per screen ([routes/app](../host/web/src/routes/app/+page.svelte),
[app.svelte.ts](../host/web/src/lib/app.svelte.ts)):

1. **Connect.** One button. Goggles in the tinkerglass USB mode with the mods running: the
   control link on control 0, no ADB (status, settings, uploads, logs, memory and storage, a
   restart all go over it; settings changed on the goggles or by another client show up through
   its events). Otherwise ADB: enabling it over DUML asks about an untested firmware first; the
   goggles re-enumerate and the app picks them up (polled twice a second). Only when the browser
   needs a fresh permission for the ADB device does it ask for a second click. With the link in
   use, a step that needs ADB (install, stop, start, power-on start, the report, developer mode)
   connects it, and the app releases it afterwards and opens the link again.
2. **Install.** The mods as cards, the bundle's defaults ticked; Install (on `/vendor`, starts the
   mods now) or "Just try it" (RAM until the goggles restart; first on PR previews). Boot start
   is never switched on here: off on a first install, an armed one stays armed on an update.
   On an untested firmware without the connect-time question, Install asks once.
3. **Progress.** Steps, a ring and the time left ([progress.ts](../host/web/src/lib/progress.ts)):
   the upload from measured bytes per second (an earlier upload's speed until then), the stock
   UI's settle wait (`ui_settle_s`) after the running session was stopped or as `tgd` logs it,
   the health check from the modded UI's age on the goggles' clock, a few seconds for the
   round trips; "estimating" while a part is unknown. At the early report the app switches to
   the overview with a "final health check" bar; a failure after that is reported with the
   rollback. Live settings stay editable in that window (the mods run, and a config write
   touches no `/vendor` file); everything that would change `/vendor` or restart the mods is
   locked until the check, finalize and arming are done — and looks locked.
4. **Overview.** Status and chips (connection, firmware, version, power-on start), Restart/Stop,
   then **Start automatically at power-on**: the switch arms or disarms boot start
   (`setBootStart`: the `/cache` trigger and state, no restart), with the rules when it steps
   aside by itself ([bootstart.ts](../host/core/src/bootstart.ts), the same text `tg boot on`
   prints), the last boot and the failed-start counter. Tabs: Mods (settings, uploads), Logs
   (the goggles' log, the PC Display bridge's, this computer's USB/ADB log, the report), More
   (pause, developer mode, uninstall, disconnect).

While the connected goggles run an untested or unknown firmware, every page shows a sticky
warning ([firmware.ts](../host/web/src/lib/firmware.ts)). Saving a setting that needs a reload
writes `run/reload.req` (what the goggles' settings app does: a new UI without the stock UI in
between) instead of a full restart. `./tg web` serves `/app/?demo=<screen>` with made-up state
for design work ([demo.ts](../host/web/src/lib/demo.ts); not in builds).

## Boot start

Boot start is **opt-in** (`tg boot on`, or an install with `--boot-start`) and offered per firmware
(`contract/firmware.json`). On fw 01.00.1600 init reads no rc file from writable storage, so
the start goes through DJI's saved-command hook: `tgd` plants one fixed command line in
`/cache/upgrade_test`, `upgrade_test` runs it once on the next boot, it makes init parse
`/vendor/tinkerglass/boot.rc` (`ctl.loadrc`) and sets the property that starts `tgd boot` in the
stock UI's domain. Every failure ends in the stock UI. Details, gates and the recovery ladder:
[safety.md](safety.md). Without boot start, sessions start from the host (the ADB shell).
