// Made-up state for looking at every screen without goggles (screenshots, design work).
// Loaded only by the dev server (`./tg web`, `?demo=<name>` on /app/); builds strip it.
import { firmwareInfo } from "#core/contract.ts";
import type { TgdStatus } from "#core/tgd.ts";
import { app } from "./app.svelte.ts";
import { AdbGoggles } from "#core/goggles.ts";
import { connection } from "./connection.svelte.ts";
import { timeline } from "./progress.ts";
import type { WebAdbDevice } from "./webadb.ts";
import { seam } from "#mods/screencast/web/cast.ts";
import { accessUnits, replayInterface } from "#mods/screencast/web/replay.ts";

// memory and storage for the overview (an SD card with some recordings on it)
const SYSINFO = `MemTotal: 459856 kB\nMemAvailable: 201344 kB\n@@df
Filesystem              1K-blocks    Used Available Use% Mounted on
/dev/block/dm-0            607576  559772     47804  93% /system
/dev/block/mmcblk0p16      141024   56308     84716  40% /vendor
/dev/block/mmcblk0p22      499656   33724    465932   7% /data
/dev/block/mmcblk0p20      316888    2884    314004   1% /cache
/dev/block/vold/sdcard0  15564032 4121600  11442432  27% /mnt/media_rw/sdcard0
`;

const fakeDev = {
  label: "USB demo",
  sh: async (cmd: string) => ({ out: cmd.includes("/proc/meminfo") ? SYSINFO : "", code: 0 }),
  push: async () => {},
  pull: async () => new Uint8Array(),
  close: async () => {},
  reconnect: async () => {},
} as unknown as WebAdbDevice;

function status(p: Partial<TgdStatus> = {}, running = true, healthy = true): TgdStatus {
  const mods = (app.bundle?.meta.mods ?? []).filter((m) => m.manifest.default || m.manifest.id.startsWith("core."))
    .map((m) => ({ id: m.manifest.id, version: m.manifest.version, kind: m.manifest.id.startsWith("core.") ? "core" as const : "mod" as const }));
  return {
    ok: true, tgd: "0.1.0", installed: true, version: app.bundle?.meta.version ?? "0.1.0", dir: "v0.1.0", mods, other_versions: [],
    boot_start_installed: true, boot_trigger: false, armed: false, disabled: false, attempts: 0, attempts_max: 2,
    build: { current: "10.00.67.17", installed: "10.00.67.17" }, last_boot: null, last_crash: null,
    session: running ? { running: true, info: `mode=start tgd=100 ui=200 started=${Date.now() - 40000} healthy=${healthy ? 1 : 0}`, health: "pid=200 loaded=4 expected=4 frames=310 t=30" }
      : { running: false, info: null, health: null },
    stock_ui: running ? "stopped" : "running", vendor_ro: true, ram: false, tree: null,
    battery: { soc: 82, charging: true, temp_c10: 275 }, ...p,
  };
}

export async function demo(name: string) {
  await app.loadBundle().catch(() => {});
  const fw = name.includes("untested") ? firmwareInfo("01.00.1500") : firmwareInfo("01.00.1600");
  const connect = () => {
    app.dev = fakeDev;
    app.g = new AdbGoggles(fakeDev);
    app.fw = fw;
    connection.fw = fw;
    connection.connected = true;
  };
  app.lines = ["connected (USB demo)", "tinkerglass 0.1.0 found"];
  const now = Date.now();
  const base = name.replace(/-untested$/, "");
  switch (base) {
    case "connecting": app.screen = "connecting"; app.stage = "waiting"; app.busy = "Connecting"; break;
    case "needclick": app.needClick = true; break;
    case "install": connect(); app.status = null; app.screen = "install"; break;
    case "natartos": connect(); app.status = null; app.legacy = { present: true, running: false, version: "1.4", leftovers: true }; app.screen = "install"; break;
    case "fwdialog": connect(); app.status = null; app.screen = "install"; app.fwQuestion = { fw: firmwareInfo("01.00.1500"), when: "install", answer: () => {} }; break;
    case "upload": {
      connect(); app.screen = "working"; app.busy = "Installing"; app.op = { kind: "install", title: "Installing tinkerglass" };
      const t = timeline(["check", "prepare", "upload", "commit", "start", "health"], now - 7000, { totalHint: 420_000 });
      t.step = "upload"; t.stepAt = now - 2500; t.upload = { done: 260_000, total: 420_000, firstAt: now - 2400, firstDone: 20_000 };
      app.progress = t;
      break;
    }
    case "health": {
      connect(); app.screen = "working"; app.busy = "Updating"; app.op = { kind: "update", title: "Updating to 0.2.0" };
      const t = timeline(["check", "prepare", "upload", "commit", "start", "health"], now - 16000, { stoppedAt: now - 12000 });
      t.step = "health"; t.stepAt = now - 4000; t.upload = { done: 420_000, total: 420_000, firstAt: now - 12000, firstDone: 0 };
      t.session = { phase: "starting", status: null, uiAgeMs: 4000, settleLeftMs: null }; t.sessionAt = now;
      app.progress = t;
      break;
    }
    case "settle": {
      connect(); app.screen = "working"; app.busy = "Updating"; app.op = { kind: "update", title: "Updating to 0.2.0" };
      const t = timeline(["check", "prepare", "upload", "commit", "start", "health"], now - 9000, { stoppedAt: now - 5000 });
      t.step = "health"; t.stepAt = now - 1000; t.upload = { done: 420_000, total: 420_000, firstAt: now - 5000, firstDone: 0 };
      t.session = { phase: "stopping", status: null, uiAgeMs: null, settleLeftMs: 9000 }; t.sessionAt = now;
      app.progress = t;
      break;
    }
    case "final": {
      connect(); app.screen = "overview"; app.busy = "Installing"; app.finalCheck = true; app.op = { kind: "install", title: "Installing tinkerglass" };
      app.status = status({}, true, false);
      const t = timeline(["check", "prepare", "upload", "commit", "start", "health"], now - 24000);
      t.step = "health"; t.stepAt = now - 12000; t.upload = { done: 420_000, total: 420_000, firstAt: now - 20000, firstDone: 0 };
      t.session = { phase: "running", status: null, uiAgeMs: 12000, settleLeftMs: null }; t.sessionAt = now;
      app.progress = t;
      break;
    }
    case "overview": connect(); app.status = status(); app.screen = "overview"; break;
    case "lost": connect(); app.status = status(); app.screen = "overview"; app.lost = true; break;
    case "try": connect(); app.status = status({ ram: true }); app.screen = "overview"; break;
    case "boot-on": connect(); app.status = status({ armed: true, boot_trigger: true, last_boot: "2026-11-23T08:12:40.000Z ok" }); app.screen = "overview"; break;
    case "boot-paused": connect(); app.status = status({ armed: true, attempts: 2, last_boot: "2026-11-23T08:12:40.000Z failed: boot start paused until `tg arm`" }, false); app.screen = "overview"; break;
    case "crash": connect(); app.status = status({ last_crash: "2026-11-23T08:12:40Z SIGSEGV in dji_glasses; suspect=pcdisplay; breadcrumb init" }, false); app.screen = "overview"; break;
    case "update": connect(); app.status = status({ version: "0.0.9", armed: true, last_boot: "2026-11-22T19:02:11.000Z bypassed: BACK at power-on" }); app.screen = "overview"; break;
    case "error": connect(); app.status = status(); app.screen = "overview"; app.error = "The mods started, but stopped before their final check (most likely pcdisplay). The previous version is back."; break;
    case "busy": app.error = "The goggles' ADB is in use by another program; close it, then Connect again:\n" +
      "- an adb server: run adb kill-server (Android Studio and scrcpy start one)\n- another tab or window with this app"; break;
    case "disconnected": app.disconnected = true; break;
    case "mod-update": {
      // the same tinkerglass version, an older mod on the goggles
      connect();
      const s = status();
      s.mods = s.mods?.map((m, i) => (m.kind === "mod" && i === s.mods!.findIndex((x) => x.kind === "mod") ? { ...m, version: "0.0.1" } : m));
      app.status = s; app.screen = "overview"; break;
    }
    case "cast": {
      // Screen Cast playing a recording of the liveview (a `tg screencast --out` file served as /demo-liveview.h264)
      connect();
      const s = status();
      const cast = app.bundle?.meta.mods.find((m) => m.manifest.id === "screencast");
      if (cast) s.mods = [...(s.mods ?? []), { id: "screencast", version: cast.manifest.version, kind: "mod" as const }];
      app.status = s; app.screen = "overview";
      // the replay is in place before Start can be pressed, and bound to this fake device as the
      // panel sees it ($state wraps the object): real goggles connected later in the page cast for real
      const units = accessUnits(new Uint8Array(await (await fetch("/demo-liveview.h264")).arrayBuffer()));
      app.usb = {} as USBDevice;
      seam.usb = app.usb;
      seam.video = async () => replayInterface(units, { fps: 30 });
      app.link = { launch: async () => ({ pid: 0 }), close: async () => {} } as unknown as typeof app.link;
      break;
    }
    case "more": connect(); app.status = status(); app.screen = "overview"; app.setDevMode(true); break;
    case "network":
    case "network-join": {
      // the Network panel: the hotspot with the public password, or a joined network
      connect();
      const s = status();
      const m = app.bundle?.meta.mods.find((x) => x.manifest.id === "network");
      if (m) s.mods = [...(s.mods ?? []), { id: "network", version: m.manifest.version, kind: "mod" as const }];
      app.status = s; app.screen = "overview";
      let config: Record<string, string> = base === "network-join" ? { mode: "join", ssid: "home", psk: "correct horse" } : { mode: "ap" };
      const g = app.g!;
      g.getConfig = async () => ({ ...config });
      g.setConfig = async (_mod, values) => {
        config = { ...config, ...values };
        return { config: { ...config }, reload: false };
      };
      break;
    }
  }
}
