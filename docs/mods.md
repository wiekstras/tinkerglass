# Writing a mod

A mod is a folder `mods/<id>/` with a `mod.json` and its sources. Start from
[mods/template](../mods/template). The build compiles it with the Android NDK (bionic, API 28)
and puts it into the bundle; the app and `./tg` install it.

## What a mod can contain

Mods are not typed: what a mod does follows from what it contains, and one mod can contain
several of these.

| Part | In `mod.json` | Runs / ends up |
|---|---|---|
| Code inside the stock UI | `build.preload` | a library preloaded into `dji_glasses` (hooks, looks, services) |
| Programs | `build.bins` | `mods/<id>/bin/<name>`, own processes |
| Menu entries | `menu` | entries in the goggles' More menu that start a program |
| Settings | `config` | shown on the goggles by the tinkerglass settings app; stored in `config/<id>.conf` |
| User data | `data` | upload slots in the app; stored in `data/<id>/` |
| Files | `assets` | installed next to the code |
| A web panel | `web.panel` | first-party only |

A mod needs code inside the stock UI or a program (or both). Modules whose id starts with
`core.` are first-party and always installed (display, menu, settings, hub); nothing else differs.

## mod.json

```json
{
  "schema": 2,
  "id": "my_mod",                       // 2–32 chars, [a-z0-9_]; non-official mods: <owner>_<name>; not "versions"
  "name": "My Mod",
  "version": "1.0.0",
  "summary": "One sentence for the install list.",
  "description": "Longer text for the details and the mods page.",
  "authors": ["you"],
  "license": "AGPL-3.0-or-later",
  "links": { "source": "…", "homepage": "…", "issues": "…",
             "companions": [{ "label": "PC app", "url": "…" }] },
  "firmware": ["01.00.1600"],           // tested on; the app warns elsewhere
  "requires": ["core.menu"], "conflicts": [],
  "default": false,                     // preselected at install
  "experimental": false,                // hidden unless Developer mode; not in release bundles
  "capabilities": ["what it does, in plain words"],
  "build": {
    "preload": { "src": ["*.c"], "libs": [], "cflags": [] },
    "bins": { "my_tool": { "src": ["tool/*.c"], "libs": ["m"], "use": ["ui"] } }
  },
  "assets": ["assets/*"],               // installed to mods/<id>/assets/
  "menu": [{ "label": "My Tool", "subtitle": "…", "icon": "assets/icon.rgba",
             "run": "my_tool", "args": ["-x"], "priority": 300,
             "kind": "app" }],             // app | toggle (+ "state") | action | hidden
  "config": { "enabled": { "type": "bool", "label": "On", "default": true },
              "tone": { "type": "enum", "label": "Tone", "default": "Soft", "options": ["Soft", "Bright"], "live": true },
              "speed": { "type": "int", "label": "Speed", "default": 3, "min": 1, "max": 10, "step": 1 },
              "style": { "type": "enum", "label": "Style", "default": "Calm", "options": ["Calm", "Lively"] } },
  "data": { "image": { "label": "Picture", "accept": "image/*", "file": "pic.jpg", "max_kb": 2048 } },
  "home": { "glyph": "signal", "idle": "Off", "card": true, "footer": "Mine" },  // see Home below
  "web": { "panel": "web/Panel.svelte" } // first-party mods only
}
```

- `int` settings are sliders on the goggles and in the app (`min`, `max`, `step`, optional
  `unit` such as `"%"`).
- `string` settings are text fields in the app (the goggles' settings app leaves them out); with
  `"secret": true` (a password) the app's field is a password field and `tg config` hides the
  value unless `--show-secrets`.
- `config` keys land in `/data/vendor/tinkerglass/config/<id>.conf` as `key=value` (`bool` →
  `1`/`0`), only those someone set. Read them with `host->cfg_get()`: it returns the stored value
  checked against your `config` (an unknown choice or a bad number gives the default, numbers stay
  in range) or the default, so a mod needs no defaults or fallbacks of its own. It reads the file
  each time: call it when you use the value. Settings belong on the goggles (see architecture.md):
  the settings app renders this schema there; the web app shows it as a form too. Changing them
  reloads the UI with the mods, unless every changed setting is `"live": true`: then the mod
  promises to apply the change itself. Export `void tg_mod_changed(int what)` to hear of it: the
  loader calls it (on its watcher thread, a few hundred ms after the change) with
  `TG_CHANGED_CONFIG` for new settings and `TG_CHANGED_DATA` when a file in your data folder was
  added, replaced or removed (`mods/sounds` and `mods/background` do).
- A program with `"use": ["ui"]` gets the UI toolkit (`device/lib/ui/tg_ui.h`): it owns the
  screen and the buttons while open, draws into a canvas, and gets keys by name. Preview its
  screens on the PC: build it with `-DTG_HOST` (see `device/core/settings/test`), run it with
  `TG_UI_KEYS=OK,DOWN,…` and `TG_UI_DUMP=/tmp/f-%02d.ppm`.
  Its list screen draws each row kind so that what a key does shows before the press:

  | Kind | Looks like | Keys |
  |---|---|---|
  | `TG_ITEM_SUBMENU` | a row with a large `›` (a dimmed value before it) | OK or Right opens a page |
  | `TG_ITEM_TOGGLE` | a switch with ON (accent) or OFF (grey, outlined) | OK flips it |
  | `TG_ITEM_PICKER` | the value on an outlined chip with a down triangle | OK opens `tg_ui_pick`: every option with a radio ring, the current one filled; Up/Down, OK picks, Back cancels |
  | `TG_ITEM_CHOICE` | `‹ value ›`, the value on a chip (two options) | Left/Right step it |
  | `TG_ITEM_SLIDER` | a bar with a knob and the value | Left/Right adjust it |
  | `TG_ITEM_ACTION` | a pill-shaped button, words centred; `danger` red | OK runs it; ask first with `tg_ui_confirm` |
  | `TG_ITEM_TEXT` | no panel: label dimmed, value bright on the right, optional status `dot` | never selected |
  | `TG_ITEM_HEADER` | a small accent section title with a rule | never selected |

  `tg_ui_move` skips the rows that cannot be selected; the hint line starts with what the selected
  row's keys do. The settings app shows an `enum` with more than two options as a picker, two as a
  choice.
- Other SDK libraries for `use`: `nanopb` (protobuf runtime), `usbvideo` (the USB video
  interface as a byte stream, one program at a time: `device/lib/usbvideo/tg_usbvideo.h`) and
  `bearssl` (TLS: `tg dev build` downloads the pinned BearSSL release named in
  `device/lib/bearssl/bearssl.json`, checks its sha256 and compiles it, so nothing of it is in git; the
  linker keeps what the program calls, about 64 KB for Screen Cast's TLS 1.2 server).
  `use` is for programs (`build.bins`); a preload cannot have it.
- `data` slots appear as uploads in the app and land in `/data/vendor/tinkerglass/data/<id>/<file>`.
- The More menu shows only the core entries (Tinkerglass); the mods' entries are in the
  Tinkerglass console's Apps category, by `priority` (lower = higher up), and on its Home (below).
  `kind` says how:
  `app` (default) is a row with `›` that starts the program and closes the list (the program shows
  its own screen); `toggle` is a switch that starts the program and stays, on while the pid in the
  run-root file `state` (e.g. `screencast/bridge.pid`, the pid alone or a `pid=` line) lives;
  `action` is a button that starts the program; `hidden` is not listed (for launch requests from
  `tg`, the app or a Home `cycle`).
- Menu entries start `mods/<id>/bin/<run>` with fork/exec (no shell), in their own session,
  without `LD_PRELOAD`, with `TG_MOD_ID`, `TG_RUN_DIR`, `TG_DATA_DIR`, `TG_CONFIG_FILE` and
  `TG_RUN_ROOT` set.

## Home

The Tinkerglass console (core.settings) opens on Home: up to `cards` cards at the top, a row per
mod, DEVICES & VIEWERS, RECENT ERRORS; its rail has a LIVE footer, and its Logs category a source
pill per log. core.display draws pills by DJI's own readouts. None of it knows a mod by name: a mod
gets each part by declaring it in `home` and writing a status file. The limits (`cards`, `mods`,
`devices`, `errors`, `footer`, `logs`, `sources`, `pills`, `peers`) and the glyph names are in
`contract/device.json` `home`.

<img src="images/menu/01-home.png" alt="Home on the goggles: Wi-Fi and Screen Cast cards, a row per mod, devices, errors, the LIVE footer" width="600">
<img src="images/menu/07-dji-home-pills.png" alt="The pills by DJI's readouts: hotspot, its devices, Screen Cast" width="600">

```json
"home": {
  "order": 10,                 // place on Home, the footer and among the pills; lower first (default 500)
  "glyph": "signal",           // signal router wifi cast display picture person devices fault settings
  "status": "status",          // the file in run/<id>/ the mod writes (default "status")
  "idle": "Off",               // the reading while there is no live status
  "hint": "Mode is off",       // the line under it
  "card": true,                // a card at the top of Home
  "footer": "Wi-Fi",           // a line in the rail's LIVE footer, with this label
  "pills": ["signal", "person"],             // pills by DJI's readouts; these glyphs in grey while idle
  "cycle": { "key": "mode", "entry": 1 },    // Left/Right on its row step this enum setting, then run menu[1]
  "logs": [{ "label": "Network", "file": "network.log" }]   // files in run/<id>/ for the Logs screen
}
```

Every mod with menu entries or settings has a Home row anyway; `home` adds the rest. The row's
label is the first menu entry that is not hidden (else the mod's name). OK on it opens the mod's
`app` entry, else flips its `toggle`, else runs its `action`, else opens its settings page.
Left/Right step `cycle` (saved at once; `entry`, usually a hidden one, applies it), else flip the
toggle. Rows past `mods` collapse into "N more mods in Settings".

The status file is `key=value` lines, written whole ([device/sdk/tg_status.h](../device/sdk/tg_status.h):
`tg_status_store` renames a temporary file over it) and only when it changes, since `run/` is on
flash. core.settings and core.display only read it:

| Key | |
|---|---|
| `pid`, `start` | the writer; the file counts only while that process lives (`start`: field 22 of its `/proc/<pid>/stat`, against a reused pid). Without `pid` it counts until the session clears `run/` |
| `tone` | `grey`, `green`, `amber`, `red` or `blue`: the dot, the card, the footer |
| `value`, `detail` | the reading and the line under it (card; row as `value · detail`) |
| `short` | the footer's word |
| `tag`, `glyph`, `level` | the card's chip, a glyph instead of the declared one, the signal glyph's bars (0 to 4) |
| `pill` | `<glyph> <tone> <count or -> [<level>]`, one line per declared pill, in order |
| `device`, `viewer` | `<address>\t<name>`: a device on a network the mod runs, someone watching (`<name>` then says how, e.g. `50 fps`); rows of the same address merge |

The log files are plain lines (`<number> <text>` drops the number) or tinkerglass.log's format;
lines with "error", "fail", "cannot" or "refus" count as errors, "warn", "weak", "stale" or "retry"
as warnings. [mods/template](../mods/template) declares a row and writes its status from the stock
UI; mods/network, mods/screencast and mods/pcdisplay show the rest. The host tests in
`device/core/settings/test` run the console with a fake mod that is on Home only by declaring it.

## Code inside dji_glasses

```c
#include "tg.h"
TG_MOD("my_mod");

int tg_mod_init(const tg_host *h) {           /* called once, in preload order */
    char v[8] = "";
    h->cfg_get(NULL, "enabled", v, sizeof v);     /* the default when it is not set */
    int on = v[0] == '1';
    TG_LOG(h, TG_INFO, "ready, enabled=%d", on);
    const tg_menu_api *menu = h->service_get(TG_SERVICE_MENU, TG_MENU_VERSION);
    /* menu->add(&(tg_menu_item){ ... .on_select = fn }) */
    return 0;                                  /* < 0: counts as failed, start unhealthy */
}
```

Rules:

- Everything happens in `tg_mod_init`; no constructors (their order is undefined).
- Hooks run on the UI's threads: no blocking I/O, no sleeping, no locks the UI might hold.
- Interposed functions (`open`, `ioctl`, …) must also work in processes where `tg_mod_init` was
  never called: `dji_glasses`' children inherit `LD_PRELOAD`. Resolve the real function lazily.
- Mods interposing libc functions build with `"cflags": ["-U_FORTIFY_SOURCE"]`.
- Paths come from `h->path()`; never hard-code device paths.
- Log with `TG_LOG`; the log is shared, rate-limited and shown in the app.

Services: `menu` (`tg_menu_api`: add/remove entries with a callback) and `display`
(`tg_display_api`: frame count, GUI plane, whether the GUI is hidden). An app that shows its own
picture on a video plane takes the GUI lease: create and `flock(LOCK_EX)` the file
`$TG_RUN_ROOT/display/gui_hide` and keep it locked while showing (see the PC Display bridge).
Its one line is `<pid> [alpha=N] [keys=C,C...]`, rewritten in place (same length) when it changes:

- `alpha=0` (the default): the UI is hidden and gets no buttons; the app reads them itself.
- `alpha` 1–255: the UI is shown at that opacity over the app's picture (its home picture is
  suppressed), and it gets the buttons, except the `keys` (Linux key codes, e.g. 28 OK, 158 Back)
  while it is not busy. `display/ui_busy` exists while the UI shows something that needs its
  buttons (its menu, a panel, a quick bar, a dialog); the app ignores its keys then too.

`display/gui_hidden` acknowledges: it appears once the lease is applied and reads `alpha=N`.

## Shared hardware: the hub

Hardware that has room for one user belongs to the hub (`core.hub`, a core process `tgd` runs
with every session), not to a mod. A program uses it as a client through
[`device/sdk/tg_hub.h`](../device/sdk/tg_hub.h) (header only; include it, link `-lm` if you
use `tg_hub_imu_ypr`). Today there is one topic, the head IMU (`TG_HUB_TOPIC_IMU`): the MCU's
attitude at 100 Hz as a unit quaternion, no drone needed.

```c
#include "tg_hub.h"

tg_hub_welcome w;
int st, fd = tg_hub_open("my_mod", &w, &st);        /* $TG_RUN_ROOT/hub/hub.sock, HELLO */
if (fd < 0) { /* tg_hub_strerror(st): no session, other protocol version, too many clients */ }
tg_hub_subscribe(fd, TG_HUB_TOPIC_IMU);              /* the first subscriber starts the MCU */
tg_hub_msg m;
while (running && tg_hub_recv(fd, &m, 100) >= 0) {  /* 1 = message, 0 = timeout, -1 = hub gone */
    if (m.hdr.type == TG_HUB_SAMPLE && m.hdr.topic == TG_HUB_TOPIC_IMU) {
        float yaw, pitch, roll;                      /* degrees: + right, + up, + right ear down */
        tg_hub_imu_ypr(&m.u.imu, &yaw, &pitch, &roll);
    } else if (m.hdr.type == TG_HUB_EVENT) { /* unavailable now / provider failed: it retries */ }
}
tg_hub_close(fd);                                    /* unsubscribes; the last one stops the MCU */
```

Rules:

- Subscribe only while you need the data, and keep reading: the hub never waits for a client;
  what you don't read in time is dropped for you (the gap in `m.hdr.seq` says how much).
- Closing the socket, also by crashing, unsubscribes. Never switch the MCU stream yourself:
  the hub owns it and stops it on every exit path (docs/architecture.md).
- `-1` from `tg_hub_recv` means the hub went away (it is restarted by `tgd`): open again after
  a second. One connection per thread.
- Yaw drifts and has no fixed zero: use it relative to a moment you choose. Pitch and roll are
  gravity-referenced.
- Clients started from the ADB shell (`su`) reach the hub's socket: sessions run permissive.
- Recovery by hand: `tinkerglass_hub -Z` sends the MCU stop unless a hub runs (`-f` forces it).

New providers (screen grant, buttons) come through this repository as part of
`core.hub` (`device/core/hub/hub.h`); their topics will appear in `tg_hub.h`.

## Test

```sh
./tg dev build --only=my_mod      # compile, ELF dependency check, size budget
./tg dev push my_mod              # RAM install (ask before running on someone's goggles)
./tg logs -f --mod=my_mod
```
