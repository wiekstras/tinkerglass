# Safety

The goggles have no recovery partition and no known way to reflash them. "Bricked" means they no
longer boot. The known ways to get there: writing `/system` (dm-verity with
`restart_on_corruption`), corrupting a boot-critical file on `/vendor` (SELinux policy, init `.rc`,
libraries loaded at boot), raw partition writes, or touching the boot slot or bootloader.
Everything below is designed around avoiding those, and around always getting back to the stock
menu.

## Invariants

| # | Invariant | Enforced by |
|---|---|---|
| I1 | We write only `/vendor/tinkerglass/**` (including the fixed `boot.rc`), `/data/vendor/tinkerglass/**`, and exactly the two boot-trigger files in `/cache/upgrade_test/`. No stock file is changed, so there is nothing to back up or restore. | `tgd commit` writes only below the version dir plus `boot.rc`; index paths are validated; `boot.c` writes only the trigger pair; tests |
| I2 | No code of ours runs in `init`, `dji_sys`, `dji_network`, `adbd`, `dji_upgrade`. | the loader does nothing outside `dji_glasses`; only `tgd` sets `LD_PRELOAD`, only for `dji_glasses`; apps get none; `core.display`'s `read`/`ioctl` interposers are inactive in any process where it was not initialised (`dji_glasses`' children may inherit `LD_PRELOAD`); the boot trigger is one fixed command line that runs in `start_dji_system`'s domain and only calls `setprop` |
| I3 | Every failure of our code ends with the stock `dji_glasses` running. | `tgd` supervisor; tests |
| I4 | Missing or unreadable state means "not armed" / "paused". | `tgd boot`; tests |
| I5 | `/vendor` is read-write only inside `tgd commit`/`finalize`/`rollback`/`uninstall`, and verified read-only afterwards. | `vendor_ro()`; tests |
| I6 | State files are written atomically (tmp, fsync, rename, fsync dir). | `tgc_write_atomic` |
| I7 | Bounded flash writes: ring log of 2 × 256 KiB, rate-limited; no per-frame files. | `tgc_log` |
| I8 | One kernel-memory write per boot, only after every boot gate of `tgd boot` has passed (kill switch, boot mode, firmware build unchanged since install, BACK bypass, attempt ladder): it clears the enforce byte of `selinux_state` through `/dev/mem`, only at a firmware-matrix address whose word has the expected signature. A bypassed or skipped boot writes nothing. A failed switch (no address matches, `/dev/mem` not openable or mappable) starts no session, keeps the stock UI and counts as a failed start, so the attempt ladder pauses boot start after repeated failures (`last_boot`: "skipped: SELinux switch failed"). A host switches a stock-booted unit the same way (busybox `devmem`) once, when its ADB connection opens, independent of those gates (a BACK-bypassed unit is switched when a host connects); a reboot resets it. Where no address matches, the host writes nothing and refuses what needs permissive; the kill switch (`never`, a state file) is still tried (host-tested only). | `tgd` `selinux.c`, called once in `session.c` after the gates; addresses from `contract/firmware.json`; tests |
| I9 | Every directory has the mode and label the contract gives it (`contract/device.json` `tree`), however it was created first. tgd creates and repairs them at commit and at every start, with umask 022; host code creates only the upload stage (with the same mode). Symlinks in the tree are refused, never followed. | `device/runtime/tgd/tree.c`; tests |
| I11 | The USB mode changes the gadget only through init (`boot.rc` actions on `dji.tinkerglass.usb` and `sys.usb.config`), only in a boot session after every boot gate (BACK bypass included), and only once `tg-usbd`'s endpoints exist; if it does not bind, the previous mode comes back. DJI's functions are linked unchanged and never opened (no `ep0` of theirs, no `bulk4` access); our extra `none` action removes our links, so DJI's own modes come back clean. | `tgd` `usb.c`, `boot.rc`, `tg dev build`'s check of `boot.rc` against the contract; validated on hardware |
| I10 | The MCU head-attitude stream is switched only by the hub's IMU helper and stopper, with only the two fixed payloads, and every way the stream ends sends the stop (a forgotten stop writes a router error per packet into `/blackbox`: unbounded flash writes). | `core.hub` (`mcu.h` has no other command; the helper stops on unsubscribe, hub exit and hub death; the hub's stopper after a helper death; the `run/hub/imu_on` marker checked at every hub start and by `tgd` at the end of a session); tests |

## Recovery ladder

| Level | Trigger | Needs | Result |
|---|---|---|---|
| 1 | `dji_glasses` crashes | nothing | restarted; 3 crashes in 120 s → stock menu |
| 2 | the start never becomes healthy (35 s) | nothing | stock menu; the log names the suspected module |
| 3 | 2 boots in a row that never ran stably: not healthy, a crash loop, a hang, power-cycling within 35 s, or anything that ends the boot within 2.5 min of a healthy start without an orderly shutdown (a kernel panic, a hard reset); a stop, reboot, power-off or update from a host never counts | nothing | boot start pauses until re-armed |
| 4 | tap BACK repeatedly from power-on until about 25 s in (the stock menu shows from ~10 s, `tgd boot` looks for BACK at ~17–20 s; under enforcing it sees key events, not a held key, since the policy blocks `EVIOCGKEY` and the keys have no autorepeat) | the goggles | stock menu for this boot |
| 5 | the app: Stop, start at power-on off, Uninstall; `tg boot never` (the kill switch: no start at all, also refused from the host, until `tg boot on` or `off`) | PC/phone + USB | stock menu |

**Health** = 35 s after start, the `dji_glasses` that `tgd` started is still running and the loader
reports that every expected module initialised. Frames pushed by the UI are logged but not
required: with the screens off (presence sensor) the UI may not render. A boot session stays counted as a boot attempt until it has run 150 s after the health check (2.5 min, shorter than DJI's 3-minute idle timeout; time asleep counts)
(`boot_stable_s`), the unit shuts down in order (init's SIGTERM) or a host stops, reboots, switches off or updates it: a failure that shows only
minutes later still moves the ladder (a kernel panic once followed a UI kill by about two
minutes, see Known gaps).

**Suspect** = the module whose `tg_mod_init` was running when the process died (breadcrumb), else
the library that contains the crash address (best effort, recorded by the loader's signal
handler).

## Boot start (opt-in)

On fw 01.00.1600 init reads no rc from writable storage: it parses `/init.rc`,
`/init.environ.rc`, `/init.devtmpfs.rc` and `/system/etc/init` only. It does run a caller-controlled command line, though: `product_debug_config` runs
`start_upgrade_test.sh -r` on every boot, `upgrade_test load_cmd` reads
`/cache/upgrade_test/upgrade_info` and `UP_INFO_BLK_UP_TEST_SAVED_CMD`, deletes both and runs the
string as root in `u:r:start_dji_system:s0`. `tgd` plants exactly one fixed command there,
compiled into the binary and never read from a file:

```
/system/bin/setprop ctl.loadrc /vendor/tinkerglass/boot.rc; /system/bin/setprop dji.tinkerglass.boot 1; : upgrade_test
```

`ctl.loadrc` makes init parse `/vendor/tinkerglass/boot.rc` in RAM (synchronously, in the
property-service thread; a runtime-loaded `on property:` action matches later property changes),
and `dji.tinkerglass.boot=1` starts `tinkerglass_boot`. `tgd` is labeled `dji_services_exec`, so init's
existing transition runs it in `u:r:dji_services:s0`. Every failure (missing or mismatched
trigger files, missing rc, mislabeled binary) ends with init doing nothing: the stock UI runs.

`tgd boot` leaves the stock UI alone unless: armed, kill switch off, `bootmode` 0 (a charger boot
is not ours), `/data/dji/amt/state` not an aging mode, firmware build unchanged since the
install, BACK not held, fewer than 2 failed starts, and then the switch to permissive SELinux
succeeds (I8; after a failed one the next boot tries again). Every early exit decides what the
*next* boot finds, because the boot that used the trigger consumed it: retry after a bypass or an early
error; nothing after disarm, the kill switch, a firmware change or the attempt ladder.

The two files are derived state: `/cache` is wiped by the stock clean-log path, by factory/aging
scripts, by `fs_mgr` on a mount failure and possibly by an OTA. `tgd boot` plants them before it
touches the UI (so a crash during the start retries once), a manual `tgd start` repairs a wiped
`/cache` while armed, and `tg boot off`, `tg uninstall` and a commit without a `boot_rc` all remove
them. The kill switch keeps an armed trigger: the next boot still runs it and starts `tgd boot`,
which exits before touching the UI and plants nothing (the stock reader already consumed the
files), so the boot after that is plain stock. That lets the first boot on new hardware prove the
handoff without taking over the stock UI.

`tg boot never` is that kill switch (`tgd safe on`, after stopping a running session); `tg boot
on` and `tg boot off` end it, in an order where no step in between
allows more than the end state: `off` disarms (removing the trigger) before the kill switch goes;
`on` lifts it only right before arming (tgd refuses to arm while it is on) and puts it back if
arming fails. tgd itself is unchanged: `arm`, `disarm` and `safe on|off` are its commands.

The same tag carries DJI's own saved command (upgrade_test's resume after a reboot). When the
stock reader would run a command that is not ours on the next boot (the tag names a size, the
block holds that many bytes with the marker, and it is not our payload), `tgd` neither overwrites
nor removes it: `tgd arm` refuses ("power-cycle once"), a session start skips the plant and logs
it, and that boot belongs to DJI. A missing or damaged pair runs nothing and is simply replaced.

Known gaps: an interrupted charger boot can lose the trigger. Switched off on USB, the unit
boots into charger mode, where the stock reader consumes the trigger at ~5 s and `tgd boot`
plants it again milliseconds later; powering on within that window leaves the next boots stock
until a host session (`tg arm`, `tg start`) plants it again. Safe, but boot start silently
stops. Also: the unit once panicked (`hung_task`, the only panic in more than a hundred recorded
boots) about two minutes after an install had restarted the UI twice within two seconds: DJI
daemons hung in `optee_open_session` from 10 s after a stock `dji_glasses` was SIGKILLed 1.5 s
into its start. Not reproduced, cause not proven. Hence the stable period above, and `tgd` never
stops a `dji_glasses` (stock or ours) that started less than 15 s ago (`ui_settle_s`): it waits,
except on an orderly power-off. In-process mods need the restart: `LD_PRELOAD` is read only at
exec, and the trigger runs ~11 s after the stock UI started. If `tgd` itself dies after stopping
the stock UI, nothing restarts the stock UI for that boot (the counter catches it on later
boots); stop sessions with `tgd stop`, never `setprop ctl.stop tinkerglass` (init kills the whole
process group and the UI stays down until a restart). An rc failure can't loop the unit: the
services are not `critical`, syntax errors are skipped, a missing or mislabeled `tgd` is simply
not started. The one write that could stop a boot is damage to `/vendor` during an rw window
(first-stage init loads the SELinux policy from `/vendor/etc/selinux`), which is why rw windows
stay short and verified.

## Validated vs. not yet validated

Hardware results are on fw 01.00.1600. `contract/firmware.json` also lists 01.00.0900 and
01.00.1500 as untested: the ADB and SELinux values (one set for every firmware) are reported
working there; nothing of tinkerglass is validated on them and boot start is off.

| Item | Status |
|---|---|
| tgd install transaction, boot decisions, supervisor, fallback, RAM installs, directory tree | host tests (`device/runtime/tgd/test`, `host/core/test`) |
| TS planner ↔ C index parser | host test |
| ADB enable over DUML (`tg adb`) | **validated on hardware** |
| SELinux mode detection and the host's permissive switch (busybox `devmem`) | **validated on hardware** (while enforcing, reading the mode is denied: that denial is what "enforcing" looks like) |
| `tgd boot`'s permissive switch (I8) | **validated on hardware** (a normal boot switches before the modded UI; a charger boot and a BACK-bypassed boot write nothing and stay enforcing); host-tested against a fake `/dev/mem` |
| RAM install: tgd mounts the tmpfs, labels on tmpfs files, empty mount point created once | **validated on hardware** |
| Development-site update tried over an existing install | host-tested for RAM target, boot state and no `/vendor` remount; restored install after reboot and web UI **not yet validated** on hardware |
| Sessions: health, stop, restart, crash fallback | **validated on hardware** |
| Real install on `/vendor`: atomic swap, labels, `/vendor` read-only afterwards, natartos removed, `/vendor` otherwise byte-identical to stock | **validated on hardware** |
| Mods and host sessions in `dji_services` | **validated on hardware**, under enforcing (before sessions became permissive) |
| Boot start: `ctl.loadrc` of the runtime rc, its `on property:` action, `tgd boot` in `dji_services` | **validated on hardware** (kill-switch boot; a boot that takes over the UI, 2026-12-06) |
| `tg boot on\|off\|never` (the order of arm, disarm and the kill switch) | host-tested (`host/core/test/install.test.ts`, against the host `tgd`); **not yet validated** on hardware |
| Labels persisting across a reboot, nothing starting by itself | **not yet tested** |
| `tg reboot` / `tg shutdown` from a host session (hub, link and apps stop first; `sys.powerctl reboot`, or SysMode level 6 as the power button) | **validated on hardware** (2026-12-01): back on USB ~20 s after a reboot; switched off like the stock power-off (charger mode on USB), on again with a normal press. A kernel power-off (`sys.powerctl shutdown`) is not used: the power MCU then ignored the button until a 30 s press |
| Reboot / power-off over the control link, the web app's only way (core.link's `power` writes the same `run/power.req` as `tgd power`) | host-tested (`device/core/link/test`); **not yet validated** on hardware |
| Bypass key at boot | **validated on hardware** (BACK taps at power-on: stock menu for that boot; tested by hand, recorded 2026-12-01) |
| ADB enable while the UI is stopped or crash-looping | **not yet tested** (expected to work: the handler runs in `dji_network`) |
| core.display detour, GUI-hide lease, `EVIOCGRAB` block | **validated on hardware** |
| Background suppression while a shown GUI lies over an app's picture (layer opacity only; visibility and key focus untouched) | **validated on hardware**: background gone, OSD shown during the stream, menu and BACK work afterwards; unit host-tested (`device/core/display/test/bgsupp.test.ts`) |
| Key filter in core.display | host-tested (`device/core/display/test`); **not yet validated** on hardware |
| core.menu: entries from manifests, apps started with fork/exec | **validated on hardware** |
| UI toolkit and settings app (self-drawn frames on the video plane, buttons, screenshots, save, reload) | **validated on hardware** |
| Popup mode (the settings card drawn by the UI itself through core.display, live GUI around it, BACK closes it; each frame copies and redraws only what changed) | **validated on hardware** under enforcing; the frame protocol (`tg_popup.h`: changed area, seqlock) host-tested (`device/core/display/test`) |
| Settings applied through `run/reload.req` from the web app | host-tested; **not yet validated** on hardware |
| PC Display: bridge, hardware decode, display output, BACK exit, also under enforcing | **validated on hardware** with eyepiece-pc 0.3 |
| Background mod: uploaded picture | **validated on hardware** |
| Background presets (shipped JPEGs served by the mod), live refresh | host-tested (`mods/background/test`); **not yet validated** on hardware |
| OSD fonts (`osd_fonts`): own atlases for the Betaflight/INAV overlay (`font`, `icons`) | **validated on hardware** with an aircraft sending a Betaflight OSD: text and symbol layers composed on the goggles, the live switch between them and back to DJI's; the INAV canvas **not yet validated**; composition and damaged packs host-tested (`mods/osd_fonts/test`) |
| OSD fonts (`osd_fonts`): glyphs of the goggles' four OSD text faces from an atlas (`goggles_font`) | bundled atlases **validated on hardware** as a separate library (DJI's spacing kept, icons and other fonts untouched, `dji` serves nothing); atlas checks host-tested (`mods/osd_fonts/test`); upload from the app and both parts active in one UI **not yet validated** on hardware |
| Sounds mod (sets, live setting with preview, volume slider) | **validated on hardware**; loudness per volume step not yet judged by ear |
| Screenshots (`tg dev snap`) and buttons (`tg dev key`) | **validated on hardware** |
| Video-interface lock shared by PC Display and Screen Cast; a Screen Cast bridge signals the holder only when it is a live Screen Cast bridge (pid, start time and binary checked through a pidfd, then signalled through it; without a pidfd nothing is sent and the bridge says "close it first", the log naming the pidfd error) | host-tested (`device/lib/usbvideo/test`); **not yet validated** on hardware |
| The same lock, permissive (#59), RAM push of `feat/screencast-usb` a5e4fc0 (O3 Air Unit linked) | **validated on hardware**: with the first `tg screencast` killed (`kill -9`, its bridge left running), a second one replaced that bridge (the bridge log names it by pid and start time) and cast 44.7 fps liveview; a PC Display menu launch during a cast waited with the goggles' UI shown (`tg dev snap`), took the interface only when the cast ended, and Back ended it. That build could fall back to `kill()` without a pidfd; the pidfd-only takeover (kernel 5.4.123 has pidfds) is host-tested only and needs a hardware re-check |
| Screen Cast over USB on the stack build v0.3.0-c02ab090 (permissive, #59; USB liveview, no drone linked): a 12 s `tg screencast --source=liveview` | **validated on hardware** (2026-12-07): 44.7 fps, 1920x1080 H.264, 492 frames decoded by `ffprobe` |
| The same build: `tg screencast` killed with `kill -9` (its bridge left running), then a second `tg screencast` | **validated on hardware** (2026-12-07): the second cast replaced the first bridge (a new bridge pid, the old one gone) and cast 44.6 fps, 484 frames decoded. The replacement came from the launch (core.menu replaces a running instance of the same entry), so the bridge's own pidfd takeover (`take_interface`) did not run and its log lines were not seen: that path stays **not yet validated** on hardware. A second `tg screencast` while the first was alive was refused by the host ("video interface is in use by another program") |
| The same build: stop from the menu during a cast | **validated on hardware** (2026-12-07): Apps showed Screen Cast on with LIVE "Casting"; the bridge logged `session ended: stopped`, the CLI printed "the goggles ended the cast: the bridge was stopped", the toggle went off and no bridge process remained. The CLI's exit code was not captured |
| Screen Cast, liveview source (`--source=liveview`): the bridge subscribes to DJI's media data channel `zv900_app_liveview_chn` through DJI's client libraries (dlopen from `/system/lib64`, read only) and forwards the H.264 access units | **validated on hardware** (RAM push, SELinux enforcing, no denials from the bridge): a 20 s run gave 947 frames at 44.7 fps and 3.3 to 3.8 Mbit/s, `ffprobe` reads High profile, level 5.2, 1920x1080, a decoded frame matches `tg dev snap`; the bridge uses about 13 MB and no measurable CPU. The browser panel's WebCodecs player was run in Chrome on Linux against an installed build and showed the live stream; with a drone (O3 Air Unit) linked it showed live video at 49.9 fps and 20.0 Mbit/s. The structure layouts of DJI's client calls were found on this firmware (01.00.1600) only; other firmware may change them. **Not validated**: a long run, and the second PC-side consumer of the same channel while DJI's own phone-app share is on |
| Screen Cast, drone source (`--source=drone`): the bridge subscribes to the media data channel `zv900_liveview_pigeon_chn` (the camera picture before the OSD is drawn) through DJI's client libraries and forwards the decoded NV12 frames raw | **validated on hardware** (RAM push, SELinux enforcing, no bridge denials, O3 Air Unit linked): 1440x1080 NV12 frames (stride 1536), a decoded frame shows the camera picture with no OSD or menus (O3 Air Unit, and an O4 Air Unit); the source delivers about 50 fps; USB 2.0 (480M) carried 1440x1080 at 9 to 10 fps (168 to 187 Mbit/s, about 150 ms callback to write) and 720x540 at 27 to 29 fps (125 Mbit/s, about 30 ms). CPU use of the bridge was not measured. `liveview_wlvdec_chn` gave no frame with the drone linked. **Not validated**: the browser panel's NV12 view; the second channel's behaviour with the drone off; no hardware encoder path was tried, so raw frames are all it carries |
| Changes to Screen Cast and PC Display made after the runs above (review fixes): the takeover's SIGKILL reaches only the holder that got SIGTERM; a later HELO for the same stream gets its own INFO, one for another stream sees its INFO and the reason, and an earlier session's QUIT read with a later HELO is ignored; the drone source's first frame is reserved for INFO; no record follows one sent in part; the web app refuses a second video pipe in one page; a cast whose bridge goes silent or whose USB write fails ends as failed; `tg screencast` picks the goggles (or `--serial`) and exits non-zero on a USB failure mid-cast or an output not written out; the lock never names a dead holder, a holder that cannot write its name lets go, and the takeover waits up to a second for a holder still naming itself; a bridge without its ready marker gives the interface back; the NV12 rate is an average with at most one frame of burst (N+1 frames in any N periods); a stop during the drone source's first-frame wait skips the fallback channel; STAT's interval ends when the counters were read; the web panel gives up a pending start when it goes away | host-tested (`device/lib/usbvideo/test`, `mods/screencast/test`, `host/core/test/link-video.test.ts`, `host/cli/test/screencast-sink.test.ts`); **not yet validated** on hardware. Not host-tested (no harness): a drone fallback channel starts with an empty queue and drops an earlier subscription's frames; PC Display resets a stale 3D timing before any thread, keeps the GUI until it has the video interface (a `-1` bridge that cannot open it exits) and bounds its stop's last writes |
| Hub: lifecycle under `tgd`, IMU fan-out, the MCU stop on every exit path (I10) | host-tested with a fake MCU (`device/core/hub/test`); **not yet validated** on hardware |
| Hub socket from the ADB shell (`su`) in a permissive session | **validated on hardware** (under enforcing `su` may not connect) |
| PC Display head tracking through the hub | host-tested (`mods/pcdisplay/test`); **not yet validated** on hardware |
| Web app on hardware (connect, install, remote, PC Display panel) | **not yet tested** |
| `tgd usb switch` in a host session (`ctl.loadrc` of `boot.rc` and the switch from the session's domain; the page reconnecting without a new device choice) | **validated on hardware** from an init service (`tinkerglass_usbswitch`): `ctl.loadrc` of `boot.rc` and the function setup work from the session's domain, the mode binds in about 0.2 s, ADB is back in it. A first try from a detached child of the ADB shell hung the goggles (init's `stop adbd` kills adbd's whole cgroup between `none` and `tinkerglass`: USB unbound, screen dark until a power-cycle, the unsynced boot trigger lost). A session started from the shell dies with adbd as well, so the host switches before it starts one or starts it again afterwards |
| USB mode at boot start (control 0/1, video; ADB without DUML), BACK bypass leaves stock USB, `tg stop`/install keep USB, `tg-usbd` restart | **validated on hardware** under enforcing (fw 01.00.1600, Windows 11 host); Linux and macOS hosts **not yet tested** |
| The permissive switch (`tgd boot` and the host) | covers the kernel's checks only: init's property service keeps enforcing, so the shell can't change the USB mode or other protected properties |
