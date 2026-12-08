# Development

## Setup

| Tool | Why |
|---|---|
| Node ≥ 24 and pnpm | host code, web app, `./tg` (`pnpm install` once) |
| Android NDK r25+ | only to compile the code that runs on the goggles (`ANDROID_NDK_HOME`, or the newest `~/Android/Sdk/ndk/*`; Windows: `%LOCALAPPDATA%\Android\Sdk\ndk\<version>`, where the zip from developer.android.com can simply be unpacked). Without it, `./tg web` and `./tg dev push --pr=<n>` use the bundle CI built |
| adb (platform-tools) | talking to the goggles from the CLI |
| gh | `./tg dev push --pr=<n>`, `./tg web` without an NDK |
| a C compiler on Linux, or Docker/Podman | the host tests of the C code (`tgd`, hub, link, core modules, bridge): `./tg dev test` runs them natively on Linux with a C compiler, elsewhere in a container (`host/dev/Dockerfile`); without either they are reported as skipped |

`./tg doctor` says what is missing (and checks the goggles when connected). Without the NDK you can still work on the web app: `./tg web`
downloads the bundle CI built for the current commit.

### Nix

`nix develop` provides Node, pnpm, adb, gh, Git, the protobuf generators, and (on
x86_64 Linux and macOS) Android NDK r27. The flake accepts Google's Android SDK license
and enables unfree packages for the NDK. Run `pnpm install` in the shell before using
`./tg`. On aarch64 Linux the shell does not supply an NDK: install one separately if
available, or use the CI bundle. The complete native C tests still require Linux;
on macOS, `./tg dev test` needs a separately installed Docker or Podman runtime.

On x86_64 Linux and macOS, `nix build` (or `nix build .#bundle`) builds the release
device ZIP; `nix build .#site` builds the static site with that ZIP embedded. The site
uses the default root base path, like `./tg web --build`. The CLI runs from the
checkout in the dev shell, since its development commands write into the working tree.

Linux, USB access for the browser and adb (`/etc/udev/rules.d/51-dji-goggles.rules`, then
`sudo udevadm control --reload` and replug):

```
SUBSYSTEM=="usb", ATTR{idVendor}=="2ca3", MODE="0660", TAG+="uaccess"
```

Windows: `tg` runs as `tg.cmd` (`.\tg dev build`, …) or `pnpm tg …` anywhere; build, the device
commands and `tg web` work. `pnpm test` runs here too, but skips (and says so) every test that
compiles C for the host: those need a C compiler, most of them also Linux. `./tg dev test` runs
them in the container (Docker Desktop or Podman); nothing else (no WSL setup, no local gcc) is needed.

The browser and `tg adb` (through the `usb` package, which is libusb) can only open the DUML
interface (interface 4) when Windows has bound it to **WinUSB**. DJI Assistant installs
libusb-win32 (`libusb0`) for interfaces 3–7 instead; libusb cannot open that, and the goggles then
look absent. `tg doctor` shows the driver (`usb driver`), `tg adb` names it. To switch: open
[Zadig](https://zadig.akeo.ie), Options → List All Devices, pick **BULK Interface (Interface 4)**
(USB ID `2CA3 0020 04`; all five DJI bulk interfaces have that name, only the number differs),
choose WinUSB, Replace Driver, replug. Only that interface changes; to undo, Device Manager → the
interface → Driver → Roll Back (or uninstall it and replug). DJI Assistant may want its own
driver back on that interface.

After the ADB enable the goggles come back as `acm,adb`, and Windows 10/11 binds the ADB
interface (`ff/42/01`) to its own `winusb.inf` by class: no second driver step. WinUSB lets one
program at a time open an interface: the browser cannot use ADB while an `adb` server holds it
(`adb kill-server`), and the other way round.

## Commands

`./tg help` lists them all. Every command takes `--json`. The ones for developing tinkerglass
itself (build this tree, try it in RAM, drive the goggles, test) are grouped under `tg dev`; their
old top-level names (`tg build`, `tg push`, …) still work but are no longer listed.

| Command | Does |
|---|---|
| `./tg dev build [--only=a,b] [--experimental]` | compile everything, write `out/tinkerglass-<version>.zip` (regenerates `device/sdk/tg_contract.h` from `contract/` first) |
| `./tg web [--bundle=zip] [--build] [--base=/x] [--experimental]` | start the app with the working tree's bundle (or build the static site); `--experimental` puts experimental mods into that bundle (Developer mode still has to be on in the app to see them) |
| `./tg web --pr=<n>` | serve the site CI built for pull request n on `localhost:2xxxx` (its own origin) |
| `./tg adb [--scan]` | enable ADB over USB (only the firmware's known command; `--scan` also tries unknown ones), then connects (permissive, as every connection) |
| `./tg status` / `./tg doctor` | what is installed and running / read-only checks of this machine's tools and the goggles |
| `./tg dev push [mod...] [--pr=<n>] [--verbose]` | install the working tree (or a PR's CI bundle) to RAM (a reboot undoes it), wait for health. A running session switches to the new version in place (no stock UI, no settle wait) unless tgd itself changed. Progress lines carry the seconds since the command started; `--verbose` lists every built file |
| `./tg dev push --undo` | end the RAM try now, as a restart would: stock UI back, the version on `/vendor` current again |
| `./tg install [--mods=a,b] [--boot-start] [--pr=<n>] [--replace-natartos]` | real install on `/vendor`; `--replace-natartos`: the one-time migration from natartos (removes it and its leftovers; the web app always does it) |
| `./tg start [--full]` / `./tg stop` | session control (exactly as at boot); `start` reloads a running session's UI (`--full`: stop and start anew) |
| `./tg dev open <entry\|mod> [--args="..."] [--snap=ui.png]` | start a mod's app as a tap in the goggles' menu does (core.menu's launch request: the UI's SELinux domain, so e.g. PC Display gets the hub) |
| `./tg reboot` | reboot the goggles: the running session stops its hub, link and apps and sets `sys.powerctl reboot` (refused to the ADB shell). The mods come back as they were, without a RAM try. The web app asks the same session over the control link (`power`) |
| `./tg shutdown` | switch the goggles off as the power button does: the running session stops its hub, link and apps and asks DJI's SysMode for level 6, which tells the power MCU. Never a kernel power-off (`sys.powerctl shutdown`): the MCU then ignores the button until a 30 s press |
| `./tg boot on\|off\|never` | start at power-on: `on` plants the `/cache` trigger (also re-arms after boot start paused itself, see safety.md), `off` removes it (sessions only when started), `never` is the kill switch: no session at all, at power-on or by hand (a running one stops), until `on` or `off` |
| `./tg dev usb [on\|off\|switch]` | the tinkerglass USB mode: `on`/`off` is the setting for boot start; `switch` enters the mode now without a boot start (until the goggles restart; ADB drops for a few seconds and comes back; a session started from the shell is started again). `tg install`, `tg start` and `tg boot on` do it too (`tg dev usb off` turns the mode off) |
| `./tg rollback` | swap back to the previous version |
| `./tg logs [-f] [--mod=<id>] [--since=90s\|5m\|session\|<date>] [--grep=<regex>] [--all] [--bridge] [--report=file.json]` | the goggles' log; `--all`: one timeline in wall time with the PC Display bridge (`B`) and kernel (`K`, periodic chatter left out) logs; `--since=session`: from the running session's start; `--report`: every log, whole, as JSON (what the app's "Download report" saves) |
| `./tg config <mod> [k=v...]` | show or change settings |
| `./tg dev snap [file.png] [--scale=2]` / `./tg dev shell [cmd]` | screenshot of the UI (GUI plane; refused when the UI has drawn nothing since it started, never a stale picture) / root shell, stdout and stderr together, the exit code shown |
| `./tg dev key DOWN DOWN OK [--snap=ui.png]` | press buttons (BACK, OK, UP, DOWN, LEFT, RIGHT), optionally screenshot afterwards |
| `./tg uninstall [--purge]` | remove everything (settings kept unless `--purge`) |

## Testing a branch or a PR

- Your own checkout: `./tg web` (one command), then Connect and "Just try it" in the browser,
  or `./tg dev push` from the CLI. Without goggles, `/app/?demo=<screen>` on the dev server shows
  each screen with made-up state (`install`, `upload`, `settle`, `health`, `final`, `overview`,
  `boot-on`, `boot-paused`, `crash`, `update`, `error`, `fwdialog`, `natartos`, `connecting`,
  `needclick`, `disconnected`, `cast` (Screen Cast playing a recorded liveview from
  `host/web/static/demo-liveview.h264`, recorded with `tg screencast --out`), `network` (the Network
  panel with the hotspot's default password), `network-join` (joined to a network). Start with
  `./tg web --experimental` for the cast and network panels; append `-untested` for the firmware
  warning, `#logs`/`#more` for a tab).
- Someone's PR, no checkout: `./tg web --pr=<n>` serves the site CI built for it (Connect, then
  "Try"), or `./tg dev push --pr=<n>` installs its bundle from the CLI. Both install into RAM; restarting
  the goggles brings back the previous state. Each PR gets its own localhost port, so it never
  shares the browser's USB permission or stored ADB key with your own dev server.

## CI, releases

- [ci.yml](../.github/workflows/ci.yml): checks, tests, device build, static site; artifacts
  `bundle` and `site`. It runs once per push to a pull request and on main; a branch without a PR
  runs by hand (`gh workflow run ci.yml --ref <branch>`). PR and main push builds are versioned
  `<version>-pr-<n>-<commit>` and `<version>-dev-<commit>` respectively (`TG_VERSION_SUFFIX`;
  locally `./tg dev build` leaves it off), so they differ from releases and other pushes.
- Release: bump `version` in `package.json`, tag `v<version>`, push the tag →
  [release.yml](../.github/workflows/release.yml). Every release file gets a build-provenance attestation: `gh attestation verify tinkerglass-<v>.zip -R
  tinkerglass-org/tinkerglass` shows the commit and workflow run that built it (no signing keys involved).
  The one zip is the device bundle (`tg install --bundle=<zip>`) plus the built web app, a dependency-free local
  server and a README (`node serve.mjs`, then open `http://localhost:5199/app/`): [host/release](../host/release).
- Production site: [site.yml](../.github/workflows/site.yml) deploys on every release tag to
  Cloudflare Workers (static assets only, [host/web/wrangler.jsonc](../host/web/wrangler.jsonc)): worker
  `tinkerglass` at `https://tinkerglass.org/`. It needs the secrets `CLOUDFLARE_API_TOKEN` and
  `CLOUDFLARE_ACCOUNT_ID` and skips with a notice without them.
- Development site: [dev-site.yml](../.github/workflows/dev-site.yml) deploys the latest successful
  main push's CI site to `https://dev.tinkerglass.org/`, with a warning and "Try" first.
  The separate worker `tinkerglass-dev` and custom domain are configured in Cloudflare;
  [wrangler.dev.jsonc](../host/web/wrangler.dev.jsonc) records the domain. The workflow reuses
  `CLOUDFLARE_API_TOKEN` and `CLOUDFLARE_ACCOUNT_ID` from production, skips stale builds when
  main has moved on, and leaves the previous deployment in place if CI fails.
- PR previews: `./tg web --pr=<n>` always works (local, CI's `site` artifact). Hosted previews
  on Cloudflare Workers: [preview.yml](../.github/workflows/preview.yml) deploys every
  successful PR build with `wrangler preview` to the worker `tinkerglass-previews`, at
  `https://pr-<n>.pr-previews.tinkerglass.org/app/` (one origin per PR), and keeps one comment
  on the PR up to date. It needs the same two secrets (setup steps in the workflow header), and
  nothing else depends on it. It only uploads the static site CI built, also for forks, and
  never runs PR code with the secrets. CI
  artifacts are kept 14 days.

## The web app offline and as an installed app

Once the site was opened online, it works without internet: all pages, the app's code, the
icons and the mod bundle are in the browser, so connecting and installing to the goggles need no
connection. Chrome and Edge offer to install it as an app (desktop: the install icon in the
address bar; Android: menu → "Install app"); it opens on the app page. WebUSB, and so the app,
works only in Chromium-based browsers: Chrome, Edge, Opera, Brave on a computer, Chrome on
Android. No browser on iPhone or iPad can connect; the start screen says so.

How (details in [architecture.md](architecture.md#web-app-offline-one-version-at-a-time)): a
service worker ([offline.ts](../host/web/src/lib/offline.ts)) keeps one cache per build and
serves everything of that build from it, so the page and the bundle are always from the same
deploy. Every build is a new version (also a rebuild of the same commit: the bundle records
when it was built).

Updates: after a deploy, the next visit still runs the cached version and fetches the new one
in the background (open pages check every 30 minutes too). If it is complete within 10 seconds of
the page opening and nothing is connected or running, the page switches and reloads by itself.
Otherwise a notice says "A new version of tinkerglass is ready" with **Reload**. Then nothing
switches by itself: Reload is
disabled while an operation runs (install, start, upload, …) and waits while another tab of
the site is busy; "Later" hides the notice. Closing every tab of the site also switches, at the
next visit. Reloading drops the USB connection; Connect again afterwards (the permission is
kept). If a page ever meets a bundle of another deploy (e.g. while a deploy is still
propagating), it refuses to install it and asks for a reload.

Where the service worker runs:

| Site | Service worker |
|---|---|
| `./tg web` (vite dev) | none; it also removes one left on `localhost:5173` from a static build |
| `./tg web --build`, the production site, releases | yes |
| Development site (`dev.tinkerglass.org`) | yes, isolated from production and PR previews. Its installed app is named "tinkerglass development (unstable)" and uses the warning colour |
| PR previews (Cloudflare) and `./tg web --pr=<n>` | yes, as in production. Each has an origin of its own (`pr-<n>.pr-previews.tinkerglass.org`, `localhost:2xxxx`), so its caches, its installed app, the USB permission and the ADB key never mix with production's. An installed preview is named "tinkerglass preview #n (unchecked code)", with an icon in the warning colour. Running `tg web --pr=<n>` again after a new push shows the update notice like production |

The manifest and the icons are generated at build time
([pwa.ts](../host/web/src/lib/pwa.ts), prerendered endpoints): its URLs are relative, so they
follow `--base`; the PNGs are drawn from the tinkerglass mark with the PNG encoder in host core
(no image files to keep in sync, no image tool).

Trying it locally (Chrome):

```sh
./tg web --build
python3 -m http.server -d host/web/build 4173     # any static server on localhost
```

1. Open `http://localhost:4173/app/`. DevTools → Application: "Service workers" shows it
   activated, "Cache storage" one cache `tinkerglass / <version>`, "Manifest" no errors.
2. Offline: stop the server (or DevTools → Network → Offline), reload; `/`, `/mods/`, `/about/`
   and `/app/` still load.
3. Update: start the server again, run `./tg web --build` again, reload the page: the notice
   appears; Reload switches, and Cache storage holds only the new cache.
4. Base path: `./tg web --build --base=/tinkerglass`, then serve a folder that contains the build
   as `tinkerglass/` and open `/tinkerglass/app/`.
5. Start over: DevTools → Application → Storage → "Clear site data".

Tests: `pnpm test` runs the worker's logic against a fake scope
([offline.test.ts](../host/web/test/offline.test.ts)) and the manifest and icons; when
`host/web/build` exists it also checks the built site ([site.test.ts](../host/web/test/site.test.ts):
the worker precaches every file of the build, accepts only its own bundle, the manifest's
icons exist). CI runs the site test after building the site (`TG_SITE_TEST=1`). Still to do on
real devices: install on Android, offline install to the goggles, the update notice after a
real deploy.

## UI work with screenshots (people and agents)

### Sessions run as at boot

The CLI and the web app share this code (`host/core`, `startSession` and `install`). Every
session the host starts (`push`, `install`, `start`, `config`, the app) runs `tgd`, the modded UI, its
mods and the apps in the stock UI's SELinux domain (`dji_services`), the domain they get at boot:
the shell switches with `runcon`.

SELinux is permissive whenever tinkerglass runs ([safety.md](safety.md), I8): a tinkerglass boot
is, and the host switches goggles that booted stock (BACK bypass, boot start off) once, when its
ADB connection opens (`tg`'s `connectDevice`, the app's ADB connect and reconnect); only a reboot
switches back. Everything after that assumes permissive (`runcon`, which `su` may not do under
enforcing; commits; `/cache` writes; the kernel log). Where no known `selinux_state` address
matches, the connection stays enforcing: status, logs, the support report and the shell work
(status and `logs --all` say what they could not read: the boot state, the `/cache` trigger, the kernel log);
install, start, boot start `on`/`off`, uninstall, rollback, `--undo` and the USB switch refuse;
the kill switch (`never`, a state file) is still tried. The control link needs no switch. Only
the boot path itself (trigger, init, charger boots, timing) still needs a power-cycle.

With a session running (`./tg dev push`):

```sh
./tg dev key OK --snap=ui.png          # open the menu, screenshot (960x540 by default with --snap)
./tg dev key DOWN DOWN --snap=ui.png   # move, look again
./tg dev key BACK
```

The joystick reports both axes mirrored; the contract's key map already accounts for it. Avoid
pressing OK inside DJI's settings pages unless that is the point: it changes real settings.
The same calls drive the app's Remote panel (Developer mode).

## Tests

`./tg dev test` runs every host test: the repository's `test` script (`pnpm test`) and the PC
Display bridge's C tests (`mods/pcdisplay/bridge/tests/run.sh`). On Linux with a C compiler it
runs them here; elsewhere in the container of `host/dev/Dockerfile` (Node, pnpm, gcc; Docker or
Podman), which gets the checkout read-only and tests a copy, so nothing in the tree changes and
this machine's `node_modules` never meet the container's (pnpm's store is a volume,
`tinkerglass-dev-pnpm-store`). `--native` runs here regardless, `--container` forces the
container. `tg doctor` says which way it will go.

`TG_ASAN=1 pnpm test` builds the drivers of mod C code (`ccSanitized` in `host/testing.ts`) with
ASan and UBSan, so an out-of-bounds access aborts the test. It is off by default: the ASan runtime
of gcc 12 (the container's) crashes at random at start-up on kernels with 32-bit mmap
randomisation, as on the CI runners.

If `docker` is installed but hangs (`docker info` never returns; Docker Desktop's backend log says
`connect tcp 192.168.65.7:2375: operation timed out`), its engine is stuck even though the Docker
Desktop window is open: restart Docker Desktop (Troubleshoot → Restart, or quit and start it).
`tg dev test` and `tg doctor` give up on an engine that does not answer within 10 s and say so.

`pnpm test` alone works on any OS: a test that compiles C for the host takes `test`, `before`
and `after` from [host/testing.ts](../host/testing.ts) (`hostC`: a C compiler; `linuxC`: Linux and
a C compiler, for device code using `SOCK_SEQPACKET`, `prctl`, `linux/input.h`, FIFOs), and is
reported as skipped, with the reason, where it can't run.

`pnpm test` runs:

- `device/runtime/tgd/test`: `tgd` built for the host (`-DTG_HOST`: paths under `$TG_ROOT`,
  simulated properties, mounts and keys) against a fake `dji_glasses` (and a fake hub): install
  transaction, rollback, boot gating, health, crash loop, suspects, RAM installs, the hub's
  start, restart and stop;
- `host/core/test`: DUML vectors, planner (including the TS → C index round trip), and the whole
  install flow against fake goggles.
- `device/core/hub/test`: the hub built for the host with a fake MCU (`mcu_fake.c`: its state
  is the file `$TG_ROOT/mcu`, so it outlives its process as on the goggles) and clients on the
  SDK helper: fan-out, reference counts, slow clients, every exit path of the MCU stop,
  protocol refusals, `-Z`, and the real hub under the real host `tgd`;
- `mods/pcdisplay/test`: the host bridge as a hub client, with a TCP client as the PC.
