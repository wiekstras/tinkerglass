// Device commands of `tg`. Each prints a short human answer, or with --json
// one JSON object; exit code 0 means success.
import { execFileSync, spawnSync } from "node:child_process";
import { existsSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { dirname, join } from "node:path";
import { readBundle, type Bundle } from "../../core/src/bundle.ts";
import { device, devPath, firmware, INTERACTIVE_SHELL, type FirmwareInfo } from "../../core/src/contract.ts";
import { shq, sleep, type Device } from "../../core/src/device.ts";
import { tgd, tgdOk, isHealthy, log as tgdLog, status, suspect, type TgdStatus } from "../../core/src/tgd.ts";
import { bootStartText, stateUnreadable } from "../../core/src/bootstart.ts";
import { launchApp } from "../../core/src/apps.ts";
import { BOOT_MODES, enterUsbMode, install, maybeEnterUsbMode, reloadSession, getConfig, setBootMode, setConfig, startSession, uninstall, type BootMode } from "../../core/src/install.ts";
import { isKey, KEYS, pressKeys, type KeyName } from "../../core/src/input.ts";
import { detectLegacy } from "../../core/src/legacy.ts";
import { hiddenSettings, type Manifest } from "../../core/src/manifest.ts";
import { defaultSelection } from "../../core/src/plan.ts";
import { encodePng } from "../../core/src/png.ts";
import { collectReport } from "../../core/src/report.ts";
import { screenshot } from "../../core/src/screen.ts";
import { requirePermissive, stayedEnforcing } from "../../core/src/selinux.ts";
import { sessionView } from "../../core/src/session.ts";
import { adbAvailable, adbDevices, connectDevice, type AdbDevice } from "./adb.ts";
import { build, discoverMods, findNdk, ndkMissing } from "./build.ts";
import { DEV, ROOT, register, type Args, type Out } from "./registry.ts";
import { containerRuntime, nativeComplete, noRuntimeReason } from "./devtest.ts";
import { ciBundle } from "./web.ts";
import { screencast } from "./screencast.ts";
import { installedNetwork, NETWORK_USAGE, networkChanges, networkJson, networkText } from "./network.ts";
import { toConfig } from "../../../mods/network/web/settings.ts";
import { explainUnopenable, windowsDrivers } from "./winusb.ts";
import { enablePlan } from "../../core/src/duml.ts";

/** `--serial S` (with a space) parses as a bare flag and a positional: refused, or the command would act on
 *  whichever goggles are connected */
const serial = (a: Args) => {
  const s = a.flags.get("serial");
  if (s === undefined) return undefined;
  if (typeof s !== "string" || !s) throw new Error("--serial needs a value: --serial=SERIAL");
  return s;
};
/** A bare switch such as --show-secrets; `--show-secrets=false` is refused, not taken as yes */
const shows = (a: Args, k: string) => {
  const v = a.flags.get(k);
  if (typeof v === "string") throw new Error(`--${k} takes no value`);
  return v === true;
};
const flagStr = (a: Args, k: string) => (typeof a.flags.get(k) === "string" ? String(a.flags.get(k)) : undefined);
/** Progress lines, each with the seconds since the command started (where the time goes). */
const T0 = Date.now();
const progress = (a: Args, out: Out) =>
  (a.json ? () => {} : (s: string) => out(`  ${((Date.now() - T0) / 1000).toFixed(1).padStart(5)}s ${s}`));

/** Read once when the connection opened (connectDevice). */
const deviceFirmware = (dev: Device): FirmwareInfo => (dev as AdbDevice).firmware;

async function loadBundle(a: Args, out: Out): Promise<Bundle> {
  const file = flagStr(a, "bundle");
  if (file) return readBundle(new Uint8Array(readFileSync(file)), "local");
  // every built file only with --verbose; otherwise what changed in the tree and a summary
  const verbose = a.flags.has("verbose");
  const r = await build(ROOT, {
    experimental: a.flags.has("experimental"),
    log: a.json ? undefined : (s) => { if (verbose || s.startsWith("updated ")) out(s); },
  });
  for (const w of r.warnings) out(`warning: ${w}`);
  progress(a, out)(`built ${r.version}: ${r.mods.join(", ")} (${r.files.length} files, ${Math.round(r.bytes / 1024)} KB)`);
  return readBundle(new Uint8Array(readFileSync(join(ROOT, r.zip))), "local");
}

/** tgd's check does not require frames (with the screens off the UI may draw nothing), but a
 *  healthy session that drew none is worth a word: a leftover app may hold the display. */
async function framesNote(dev: Device, out: Out): Promise<void> {
  const r = sessionView(await status(dev).catch(() => null)).report;
  if (r && r.frames === 0)
    out(`warning: the UI drew no frames in its first ${r.t} s (screens off? something else holding the display? ./tg logs --all)`);
}

function describe(s: TgdStatus | null): string {
  if (!s) return "tinkerglass is not installed";
  const lines = [
    `tinkerglass ${s.version ?? "?"} (${s.dir ?? "no current version"}), tgd ${s.tgd}`,
    `session: ${s.session.running ? (isHealthy(s) ? "running, healthy" : "running, not yet healthy") : "not running"}; stock UI ${s.stock_ui || "?"}`,
    stateUnreadable(s) ? `boot start: unknown (${stateUnreadable(s)})` :
    s.disabled ? "boot start: NEVER (the kill switch: no session starts, at power-on or by hand, until ./tg boot on or off)" :
    `boot start: ${s.armed ? `armed (${s.attempts}/${s.attempts_max} failed starts)${s.boot_trigger === false ? ", but NO TRIGGER planted (./tg boot on)" : s.boot_trigger === null ? ", trigger not readable (access denied)" : ""}` : s.boot_start_installed ? "installed, not armed" : "off"}` +
      `${s.ram && s.armed ? " (from the /vendor install; the RAM try has no boot rc)" : ""}`,
    `mods: ${(s.mods ?? []).map((m) => `${m.id} ${m.version}`).join(", ") || "none"}${s.ram ? " (RAM try: a restart brings back what is on /vendor)" : ""}`,
    `/vendor: ${s.vendor_ro ? "read-only" : "READ-WRITE"}`,
  ];
  if (s.usb) lines.push(`USB mode: ${s.usb.enabled ? "on" : "off"} at boot start, ${s.usb.active ? "active now" : "not active now"}`);
  if (s.tree && !stateUnreadable(s)) lines.push(`directories: ${s.tree} (repaired at the next start)`);
  if (s.last_boot) lines.push(`last boot: ${s.last_boot}`);
  if (s.last_crash) lines.push(`last crash: ${s.last_crash}`);
  if (s.other_versions.length) lines.push(`other versions: ${s.other_versions.join(", ")}`);
  return lines.join("\n");
}

const png = (w: number, h: number, rgba: Uint8Array) => Buffer.from(encodePng(w, h, rgba));

register("status", {
  summary: "what is installed and running on the goggles",
  usage: "tg status [--serial=S]",
  run: async (a, out) => {
    const dev = await connectDevice(serial(a));
    const s = await status(dev);
    out(describe(s), { ok: true, installed: !!s, status: s, suspect: suspect(s) });
    return 0;
  },
});

/** --since: "90s", "5m", "2h", "session" (the running session's UI start) or a date → epoch ms */
async function sinceMs(dev: Device, v: string | undefined, now: number): Promise<number | null> {
  if (!v) return null;
  const m = /^(\d+)(s|m|h)$/.exec(v);
  if (m) return now - Number(m[1]) * { s: 1e3, m: 6e4, h: 36e5 }[m[2] as "s" | "m" | "h"];
  if (v === "session") {
    // a session is one tgd process: the first line of the tgd that logged the last start/boot
    const log = (await tgdLog(dev, 2000)).split("\n");
    const pid = log.findLast((l) => / tgd\[\d+\] (start|boot): /.test(l))?.match(/ tgd\[(\d+)\]/)?.[1];
    const first = pid ? log.find((l) => l.includes(` tgd[${pid}] `)) : undefined;
    const t = first ? Date.parse(first.slice(0, 24)) : NaN;
    if (Number.isNaN(t)) throw new Error("--since=session: no session start in the log");
    return t;
  }
  const t = Date.parse(v);
  if (Number.isNaN(t)) throw new Error(`--since=${v}: use 90s, 5m, 2h, session or a date`);
  return t;
}

/** One timeline: tinkerglass's log (wall time), the bridge's log (ms since boot) and the kernel
 *  log (s since boot), all in wall time, sorted. */
async function timeline(dev: Device, lines: number): Promise<{ t: number; line: string }[]> {
  const [first, up] = (await dev.sh("date +%s%3N; cat /proc/uptime 2>/dev/null")).out.trim().split("\n");
  const now = Number(first), boot = now - parseFloat(up) * 1000;
  // a line whose number is no time (or out of Date's range) must not end the whole command
  const iso = (t: number) => { const d = new Date(t); return Number.isNaN(d.getTime()) ? "????-??-??T??:??:??.???Z" : d.toISOString(); };
  const out: { t: number; line: string }[] = [];
  const note = (what: string) => { const t = Number.isFinite(now) ? now : Date.now(); out.push({ t, line: `${iso(t)} (tg) ${what}` }); };
  for (const l of (await tgdLog(dev, lines)).split("\n")) {
    const t = Date.parse(l.slice(0, 24));
    if (l && !Number.isNaN(t)) out.push({ t, line: l });
  }
  // without a clock or an uptime the bridge and kernel lines can't be placed: leave them out
  if (!Number.isFinite(boot)) {
    note("bridge and kernel lines left out: the goggles' uptime is not readable");
    return out.sort((x, y) => x.t - y.t);
  }
  for (const [mod, tag] of [["pcdisplay", "bridge"], ["screencast", "screencast"]]) {
    const bridge = await dev.sh(`tail -n ${lines} ${shq(devPath("run", `${mod}/bridge.log`))} 2>/dev/null`);
    for (const l of bridge.out.split("\n")) {
      const m = /^(\d+) (.*)$/.exec(l);
      if (m) { const t = boot + Number(m[1]); out.push({ t, line: `${iso(t)} B ${tag} ${m[2]}` }); }
    }
  }
  // periodic chatter of the radio, the DSPs, the clock and /blackbox, at every few seconds
  const noise = "WCN BASE: info: (tx|rx):|\\[DSPF\\]: dsp:[0-9] monitor thread|\\(sys_time_record\\)|\\(spc_manager\\) INFO, path";
  // dmesg's own error (e.g. "klogctl: Permission denied") says the kernel log is unreadable,
  // unlike a readable log without matching lines
  const k = (await dev.sh(`dmesg 2>&1 | grep -Ev '${noise}' | tail -n ${lines}`)).out;
  for (const l of k.split("\n")) {
    const m = /^\[\s*(\d+\.\d+)\]\s*(.*)$/.exec(l);
    if (m) { const t = boot + parseFloat(m[1]) * 1000; out.push({ t, line: `${iso(t)} K ${m[2]}` }); }
    else if (l.startsWith("dmesg:")) note(`kernel log: ${l.slice(6).trim()}`);
  }
  return out.sort((x, y) => x.t - y.t);
}

register("logs", {
  summary: "the goggles' tinkerglass log (-f: follow; --mod=<id>: one module; --since=90s|5m|session|<date>; --grep=<regex>; --all: one timeline with the PC Display and Screen Cast bridge (B) and kernel (K) logs, in wall time; --bridge: PC Display bridge log alone; --report=file.json: every log, whole, as the app's report)",
  usage: "tg logs [-f|--follow] [--mod=<id>] [--lines=N] [--since=90s|5m|session|<date>] [--grep=<regex>] [--all] [--bridge] [--report=file.json]",
  run: async (a, out) => {
    const dev = await connectDevice(serial(a));
    if (a.flags.has("report")) {
      const file = flagStr(a, "report") ?? `tinkerglass-report-${Date.now()}.json`;
      const s = await status(dev).catch(() => null);
      const r = await collectReport(dev, { client: "tg", firmware: deviceFirmware(dev).version, status: s });
      writeFileSync(file, JSON.stringify(r, null, 2) + "\n");
      out(`${file}: ${Object.keys(r.logs).join(", ")}`, { ok: true, file });
      return 0;
    }
    const mod = flagStr(a, "mod");
    const lines = Number(flagStr(a, "lines") ?? 300);
    if (a.flags.has("bridge")) {
      const r = await dev.sh(`tail -n ${lines} ${shq(devPath("run", "pcdisplay/bridge.log"))} 2>/dev/null`);
      out(r.out.trimEnd(), { ok: true, log: r.out });
      return 0;
    }
    const grep = flagStr(a, "grep") ? new RegExp(flagStr(a, "grep")!, "i") : null;
    const since = await sinceMs(dev, flagStr(a, "since"), Date.now());
    const keep = (l: string) => !!l && (!mod || l.includes(` ${mod}[`)) && (!grep || grep.test(l)) &&
      (since === null || Date.parse(l.slice(0, 24)) >= since);
    if (a.flags.has("all")) {
      const all = (await timeline(dev, lines)).map((x) => x.line).filter(keep);
      out(all.join("\n"), { ok: true, lines: all });
      return 0;
    }
    const filter = (t: string) => t.split("\n").filter(keep);
    let seen = filter(await tgdLog(dev, lines));
    out(seen.join("\n"), { ok: true, lines: seen });
    if (!a.flags.has("follow") && !a.flags.has("f") && !a.pos.includes("-f")) return 0;
    for (;;) {
      await sleep(2000);
      const now = filter(await tgdLog(dev, 200));
      const last = seen[seen.length - 1];
      const i = last ? now.lastIndexOf(last) : -1;
      const fresh = i >= 0 ? now.slice(i + 1) : now;
      for (const l of fresh) out(l, { line: l });
      if (fresh.length) seen = now;
    }
  },
});

/** The USB mode for a command that starts or keeps a session (the same code the web app runs):
 * a session on goggles in DJI's USB mode switches them first. */
async function usbIfWanted(dev: Device, a: Args, out: Out): Promise<Device> {
  return maybeEnterUsbMode(dev, { log: progress(a, out), reconnect: () => connectDevice(serial(a)) });
}

async function installCmd(a: Args, out: Out, target: "vendor" | "ram"): Promise<number> {
  const pr = flagStr(a, "pr");
  if (pr !== undefined) return withPrBundle(a, out, pr, () => installCmd(a, out, target));
  const dev = await connectDevice(serial(a));
  const bundle = await loadBundle(a, out);
  const fw = deviceFirmware(dev);
  if (fw.status !== "supported") out(`warning: firmware ${fw.version ?? "unknown"} is ${fw.status}; only ${fw.latest} is supported`);
  const cur = await status(dev);
  const listed = flagStr(a, "mods")?.split(",").filter(Boolean);
  const pushed = a.pos.filter((p) => !p.startsWith("-"));
  const installed = (cur?.mods ?? []).filter((m) => m.kind !== "core").map((m) => m.id);
  const mods = listed ?? (pushed.length ? [...new Set([...installed, ...pushed])] : installed.length ? installed : defaultSelection(bundle));
  if (a.flags.has("boot-start") && !fw.bootStart)
    throw new Error(`boot start is not possible on firmware ${fw.version ?? "unknown"}: ${fw.bootStartNote ?? "untested"}`);
  // reinstalling keeps a boot start the user armed; it is never turned on implicitly
  const keep = !!cur?.armed && target === "vendor" && !a.flags.has("no-boot-start");
  if (a.flags.has("no-boot-start") && cur?.armed) out("boot start will be off after this install");
  let live: Device = dev;   // the USB switch replaces the ADB connection
  const res = await install(dev, bundle, { mods, bootStart: a.flags.has("boot-start") || keep }, {
    firmware: fw, target, log: progress(a, out), client: `tg ${bundle.meta.version}${pr ? ` PR #${pr}` : ""}`,
    replaceNatartos: a.flags.has("replace-natartos"),
    usbSwitch: target === "vendor"
      ? { reconnect: () => connectDevice(serial(a)), reconnected: (d) => { live = d; } } : undefined,
  });
  out(res.ok
    ? `${res.plan.dir} ${target === "ram" ? "running from RAM (a reboot restores the previous state)" : "installed"} and healthy`
    : `failed: ${res.error}${res.rolledBack ? " (rolled back)" : ""}`,
  { ok: res.ok, dir: res.plan.dir, mods: res.plan.mods.map((m) => m.manifest.id), rolledBack: res.rolledBack, error: res.error, suspect: res.suspect, warnings: res.plan.warnings });
  if (res.ok && !a.json) await framesNote(live, out);
  return res.ok ? 0 : 1;
}

register("install", {
  summary: "install on /vendor (persistent); --bundle=zip or the working tree; --replace-natartos: the one-time migration, removes natartos and its leftovers",
  usage: "tg install [--bundle=zip|--pr=<n>] [--mods=a,b] [--boot-start|--no-boot-start] [--replace-natartos]",
  run: (a, out) => installCmd(a, out, "vendor"),
});

register(`${DEV}push`, {
  summary: "build the working tree (or a pull request's CI bundle: --pr=<n>, needs gh) and install it to RAM (gone after a reboot) — the dev loop; --undo: end the RAM try now, as a restart would",
  usage: "tg dev push [mod...] [--bundle=zip|--pr=<n> [--repo=owner/name]] [--experimental] | tg dev push --undo",
  run: async (a, out) => {
    if (!a.flags.has("undo")) return installCmd(a, out, "ram");
    const dev = await connectDevice(serial(a));
    requirePermissive(dev);   // unmounts the RAM try
    const r = await tgdOk(dev, "leave-ram");
    out(r.ram ? "RAM try ended: the stock UI is back; the version on /vendor (if any) is current again (./tg start runs it)"
      : "no RAM try was running", r);
    return 0;
  },
});

register("uninstall", {
  summary: "remove tinkerglass from the goggles (--purge: also settings and data)",
  usage: "tg uninstall [--purge]",
  run: async (a, out) => {
    const dev = await connectDevice(serial(a));
    await uninstall(dev, a.flags.has("purge"), progress(a, out));
    out("removed", { ok: true });
    return 0;
  },
});

/** What boot start does by itself, for safety (the web app shows the same note, host/core). */
const ARMED_NOTE = `armed. ${bootStartText("with ./tg boot on")}\n./tg status shows the last boot.`;

register("stop", {
  summary: "stop the mods; the stock UI comes back",
  usage: "tg stop",
  run: async (a, out) => {
    const r = await tgd(await connectDevice(serial(a)), "stop");
    out(r.ok ? "done" : `failed: ${r.error}`, r);
    return r.ok ? 0 : 1;
  },
});

register("reboot", {
  summary: "reboot the goggles (the running session does it: init refuses that to the ADB shell)",
  usage: "tg reboot",
  run: async (a, out) => {
    const r = await tgd(await connectDevice(serial(a)), "power reboot");
    out(r.ok ? "the goggles are rebooting" : `failed: ${r.error}`, r);
    return r.ok ? 0 : 1;
  },
});

register("shutdown", {
  summary: "switch the goggles off (the running session does it, as for a reboot; the power button turns them on)",
  usage: "tg shutdown",
  run: async (a, out) => {
    const r = await tgd(await connectDevice(serial(a)), "power off");
    out(r.ok ? "the goggles are switching off" : `failed: ${r.error}`, r);
    return r.ok ? 0 : 1;
  },
});

register("rollback", {
  summary: "swap back to the previous version (if one is kept); tg start runs it",
  usage: "tg rollback",
  run: async (a, out) => {
    const dev = await connectDevice(serial(a));
    requirePermissive(dev);   // remounts /vendor
    const r = await tgdOk(dev, "rollback");
    out("done", r);
    return 0;
  },
});

register(`${DEV}usb`, {
  summary: "tinkerglass USB mode: control 0, control 1 and video next to DJI's interfaces, ADB without a DUML enable. on|off: the setting for boot start (on by default); switch: enter the mode now in this session, without a boot start (lasts until the goggles restart; ADB drops for a few seconds)",
  usage: "tg dev usb [on|off|switch]",
  run: async (a, out) => {
    const arg = a.pos[0];
    if (arg && !["on", "off", "switch"].includes(arg)) throw new Error("usage: tg dev usb [on|off|switch]");
    const dev = await connectDevice(serial(a));
    if (arg === "switch") {
      // the mode now, without a boot start (until the goggles restart): ADB drops for a few seconds
      const d = await enterUsbMode(dev, { log: progress(a, out), reconnect: () => connectDevice(serial(a)) });
      const u = await tgdOk(d, "usb");
      out(u.active ? `in the tinkerglass USB mode (sys.usb.config ${u.config})` : "not switched (see above)", u);
      return u.active ? 0 : 1;
    }
    const r = await tgdOk(dev, arg ? `usb ${arg}` : "usb");
    out(`USB mode ${r.enabled ? "on" : "off"} at boot start (${r.active ? "active now" : "not active now"}; sys.usb.config ${r.config})`, r);
    return 0;
  },
});

register("boot", {
  summary: "start at power-on: on = at every normal power-on (also re-arms after it paused itself), off = only when started (tg start, the app), never = the kill switch: no session at all, at power-on or by hand, until on or off",
  usage: "tg boot on|off|never",
  run: async (a, out) => {
    const mode = a.pos[0] as BootMode;
    if (!BOOT_MODES.includes(mode)) throw new Error(`usage: tg boot ${BOOT_MODES.join("|")}`);
    const dev = await connectDevice(serial(a));
    const s = await status(dev).catch(() => null);
    if (mode === "on" && s?.ram) throw new Error("a RAM try is running: ./tg dev push --undo (or restart the goggles) first, then ./tg boot on");
    const r = await setBootMode(dev, mode);
    if (mode === "on") await usbIfWanted(dev, a, out);
    out(mode === "on" ? ARMED_NOTE
      : mode === "never" ? "never: no session starts, at power-on or by hand (the kill switch), until ./tg boot on or off"
      : `boot start off (the trigger is removed)${s?.ram ? "; to turn it on again: ./tg dev push --undo (or a restart), then ./tg boot on" : ""}`, r);
    return 0;
  },
});

register("start", {
  summary: "start the mods exactly as at boot (stock UI's SELinux domain, permissive), wait until healthy; a running session reloads its UI instead (no stock UI in between, no settle wait); --full: stop it and start anew",
  usage: "tg start [--full]",
  run: async (a, out) => {
    const dev = await usbIfWanted(await connectDevice(serial(a)), a, out);
    const o = { log: progress(a, out) };
    const r = a.flags.has("full") ? await startSession(dev, o) : await reloadSession(dev, o);
    out(r.ok ? "running and healthy"
      : r.status?.session.running ? "not healthy after 90 s; see ./tg logs" : `stopped: ${r.status?.last_crash ?? "see ./tg logs"}`,
    { ok: r.ok, status: r.status });
    if (r.ok && !a.json) await framesNote(dev, out);
    return r.ok ? 0 : 1;
  },
});

/** Show a mod's settings, or change some through the goggles' one writer (`tgd config set`:
 *  checked against the installed schema); a change that is not live reloads the session. */
async function config(a: Args, out: Out, mod: string, values: Record<string, string>) {
  const dev = await connectDevice(serial(a));
  if (!Object.keys(values).length) return { config: await getConfig(dev, mod), reload: false };
  const r = await setConfig(dev, mod, values);
  if (r.reload) {
    const s = await reloadSession(dev, { log: progress(a, out) });
    if (!s.ok) throw new Error("the mods did not come back after the reload (./tg logs)");
  }
  return r;
}

/** This checkout's manifest of a mod; undefined (everything hidden) when the checkout cannot say. */
function localManifest(mod: string): Manifest | undefined {
  try { return discoverMods(ROOT).find((m) => m.manifest.id === mod)?.manifest; }
  catch { return undefined; }   // a broken mod.json elsewhere must not fail a change already made
}

register("config", {
  summary: "show or change a mod's settings (checked by the goggles against the installed version; a change that is not live reloads the UI with the mods); passwords, and settings this checkout's mod.json does not declare, show only with --show-secrets",
  usage: "tg config <mod> [key=value ...] [--show-secrets]",
  run: async (a, out) => {
    const [mod, ...sets] = a.pos;
    if (!mod) throw new Error("usage: tg config <mod> [key=value ...]");
    const values: Record<string, string> = {};
    for (const s of sets) {
      const i = s.indexOf("=");
      if (i < 1) throw new Error(`expected key=value, got ${s}`);
      values[s.slice(0, i)] = s.slice(i + 1);
    }
    const showAll = shows(a, "show-secrets");
    const r = await config(a, out, mod, values);
    const manifest = localManifest(mod);
    const hidden = showAll ? [] : hiddenSettings(manifest, r.config);
    const shown = Object.fromEntries(Object.entries(r.config).filter(([k]) => !hidden.includes(k)));
    const text = Object.entries(r.config).map(([k, v]) => {
      if (!hidden.includes(k)) return `${k}=${v}`;
      const unknown = !(manifest?.config && Object.hasOwn(manifest.config, k));
      return `${k}=(hidden: ${unknown ? "not in this checkout's mod.json; " : ""}--show-secrets shows it)`;
    });
    out(text.join("\n"), { ok: true, config: shown, hidden, reload: r.reload });
    return 0;
  },
});

register(`${DEV}shell`, {
  summary: "run a command in the goggles' root shell, stdout and stderr together (no args: interactive adb shell)",
  usage: "tg dev shell [command...]",
  run: async (a, out) => {
    // -t: a terminal even with a command (the command skips DJI's debug-password rc)
    const dev = await connectDevice(serial(a));
    if (!a.pos.length) return spawnSync("adb", [...(serial(a) ? ["-s", serial(a)!] : []), "shell", "-t", INTERACTIVE_SHELL], { stdio: "inherit" }).status ?? 1;
    const r = await dev.sh(`{ ${a.pos.join(" ")}\n} 2>&1`);
    out(r.out.trimEnd() + (r.code ? `${r.out.trim() ? "\n" : ""}(exit ${r.code})` : ""), { ok: r.code === 0, code: r.code, out: r.out });
    return r.code === 0 ? 0 : 1;
  },
});

register(`${DEV}open`, {
  summary: "start a mod's app as a tap in the goggles' menu does (e.g. tg dev open pcdisplay); --args=\"-V -H\": extra arguments; --snap=file.png screenshots afterwards",
  usage: "tg dev open <entry|mod> [--args=\"...\"] [--snap=file.png] [--scale=1|2|4]",
  run: async (a, out) => {
    const name = a.pos[0];
    if (!name) throw new Error("usage: tg dev open <entry|mod> (see the menu file: tg dev shell cat /vendor/tinkerglass/current/menu)");
    const dev = await connectDevice(serial(a));
    await launchApp(dev, name, (flagStr(a, "args") ?? "").split(/\s+/).filter(Boolean));
    const snap = flagStr(a, "snap");
    if (snap) {
      await sleep(Number(flagStr(a, "settle") ?? 1500));
      const shot = await screenshot(dev, { scale: Number(flagStr(a, "scale") ?? 2) });
      writeFileSync(snap, png(shot.w, shot.h, shot.rgba));
    }
    out(`started ${name}${snap ? `; ${snap}` : ""}`, { ok: true, app: name, snap });
    return 0;
  },
});

register(`${DEV}snap`, {
  summary: "screenshot of the goggles' UI as PNG (needs a running session); --scale=2|4 for a smaller, faster one",
  usage: "tg dev snap [file.png] [--scale=1|2|4] [--alpha]",
  run: async (a, out) => {
    const dev = await connectDevice(serial(a));
    const shot = await screenshot(dev, { scale: Number(flagStr(a, "scale") ?? 1), opaque: !a.flags.has("alpha") });
    const file = a.pos[0] ?? `snap-${Date.now()}.png`;
    writeFileSync(file, png(shot.w, shot.h, shot.rgba));
    out(file, { ok: true, file, w: shot.w, h: shot.h });
    return 0;
  },
});

register(`${DEV}key`, {
  summary: `press goggle buttons (${KEYS.join(", ")}), e.g. tg dev key DOWN DOWN OK; --snap=file.png screenshots afterwards`,
  usage: "tg dev key <KEY>... [--hold=ms] [--gap=ms] [--snap=file.png] [--scale=1|2|4]",
  run: async (a, out) => {
    const keys = a.pos.map((k) => k.toUpperCase());
    const bad = keys.filter((k) => !isKey(k));
    if (!keys.length || bad.length) throw new Error(`usage: tg dev key <KEY>... (keys: ${KEYS.join(", ")})${bad.length ? `; unknown: ${bad.join(", ")}` : ""}`);
    const dev = await connectDevice(serial(a));
    await pressKeys(dev, keys as KeyName[], { holdMs: Number(flagStr(a, "hold") ?? device.key_hold_ms), gapMs: Number(flagStr(a, "gap") ?? 250) });
    const snap = flagStr(a, "snap");
    if (!snap) { out(`pressed ${keys.join(" ")}`, { ok: true, keys }); return 0; }
    await sleep(Number(flagStr(a, "settle") ?? 400));
    const shot = await screenshot(dev, { scale: Number(flagStr(a, "scale") ?? 2) });
    writeFileSync(snap, png(shot.w, shot.h, shot.rgba));
    out(`pressed ${keys.join(" ")}; ${snap}`, { ok: true, keys, file: snap, w: shot.w, h: shot.h });
    return 0;
  },
});

register("doctor", {
  summary: "read-only check of this machine's tools (what is missing, how to get it) and of the goggles",
  usage: "tg doctor [--replace-natartos]",
  run: async (a, out) => {
    const checks: { name: string; ok: boolean; detail: string }[] = [];
    const add = (name: string, ok: boolean, detail: string) => checks.push({ name, ok, detail });
    const has = (c: string, arg = "--version") => spawnSync(c, [arg], { encoding: "utf8" }).status === 0;
    add("node >= 24", Number(process.versions.node.split(".")[0]) >= 24, `${process.versions.node}${Number(process.versions.node.split(".")[0]) >= 24 ? "" : " — https://nodejs.org"}`);
    add("dependencies", existsSync(join(ROOT, "node_modules/fflate")), existsSync(join(ROOT, "node_modules/fflate")) ? "installed" : "pnpm install");
    add("adb", adbAvailable(), adbAvailable() ? "found" : "Android platform-tools: https://developer.android.com/tools/releases/platform-tools");
    add("ndk", !!findNdk(), findNdk() ?? ndkMissing());
    add("gh", has("gh"), has("gh") ? "found" : "only for --pr and ./tg web without an NDK: https://cli.github.com");
    // the host tests: all of them natively on Linux with a C compiler, else in a container
    const native = nativeComplete(), rt = native ? null : containerRuntime();
    add("tests", native || !!rt, native ? "Linux with a C compiler: ./tg dev test runs every test here"
      : rt ? `${rt}: ./tg dev test runs them in host/dev/Dockerfile's container`
      : `only for ./tg dev test: ${noRuntimeReason()} (until then, what needs Linux and a C compiler is skipped)`);
    if (process.platform === "win32") {
      const iface = enablePlan(firmware.adb_cmd_id, []).ports[0].iface;
      const duml = windowsDrivers(device.usb.vid, device.usb.pid).find((d) => d.iface === iface);
      if (duml) add("usb driver", /^winusb$/i.test(duml.service), /^winusb$/i.test(duml.service)
        ? `DUML interface ${iface}: WinUSB`
        : `DUML interface ${iface}: ${duml.service || "none"}; tg adb and the browser need WinUSB (Zadig, see docs/dev.md)`);
    }
    // connecting makes the goggles permissive where the firmware allows it (selinux.ts)
    const dev = adbAvailable() && (await adbDevices()).some((d) => d.state === "device")
      ? await connectDevice(serial(a)).catch((e: Error) => { add("goggles", false, e.message); return null; })
      : (add("goggles", false, "no ADB device (./tg adb)"), null);
    if (dev) {
      const fw = deviceFirmware(dev);
      add("firmware", fw.status === "supported", `${fw.version ?? "unknown"} (${fw.status}; latest ${fw.latest})`);
      add("selinux", dev.permissive, dev.permissive ? "permissive" : stayedEnforcing(fw));
      const ro = (await dev.sh("grep ' /vendor ' /proc/mounts")).out;
      add("/vendor read-only", /\sro[,\s]/.test(ro), ro.trim().split(" ").slice(3, 4).join("") || "?");
      const df = (await dev.sh("df /vendor /data 2>/dev/null | tail -n 2")).out.trim().replace(/\s+/g, " ");
      add("free space", true, df);
      if (a.flags.has("replace-natartos")) {
        const legacy = await detectLegacy(dev);
        add("no old natartos", !legacy.present && !legacy.leftovers, legacy.present || legacy.leftovers
          ? `natartos ${legacy.version ?? ""} ${legacy.present ? "files" : "leftovers in /data"} present${legacy.running ? ", running" : ""} (tg install --replace-natartos removes them)` : "none");
      }
      const s = await status(dev).catch((e: Error) => { add("tinkerglass", false, e.message); return undefined; });
      if (s !== undefined) {
        add("tinkerglass", true, s ? `${s.version}${s.ram ? " (RAM try)" : ""} ${isHealthy(s) ? "healthy" : s.session.running ? "starting" : "not running"}` : "not installed");
        if (s) add("directories", !s.tree, s.tree ?? "all present, modes and labels as in the contract");
      }
      const ui = (await dev.sh("getprop init.svc.dji_glasses")).out.trim();
      add("stock UI service", ui === "running" || !!s?.session.running, `init.svc.dji_glasses=${ui || "?"}${s?.session.running ? " (session running)" : ""}`);
    }
    out(checks.map((c) => `${c.ok ? "ok  " : "WARN"} ${c.name.padEnd(18)} ${c.detail}`).join("\n"), { ok: checks.every((c) => c.ok), checks });
    return 0;
  },
});

register("network", {
  summary: "show or change the Network mod's hotspot or join settings; passwords show only with --show-psk. More → Network turns the link on or off; More → Screen Cast can use it to stream to tg screencast --discover",
  usage: NETWORK_USAGE,
  run: async (a, out) => {
    const show = shows(a, "show-psk");
    const r = await config(a, out, "network", toConfig(networkChanges(a.flags, a.pos)));
    const n = installedNetwork(r.config);
    out(networkText(n, show), { ok: true, network: networkJson(n, show), reload: r.reload });
    return 0;
  },
});

register("screencast", {
  summary: "watch the goggles' H.264 liveview (drone video + OSD) or the drone's own picture (raw NV12) here (Screen Cast mod, over USB or the network)",
  usage: "tg screencast [--serial=S | --host=HOST[:PORT] | --discover [--discovery-port=PORT]] [--source=liveview|drone] [--scale=1|2|4] [--fps=1..30] [--out=FILE | --stdout | --tcp[=PORT]]",
  run: (a, out) => stdoutErrors(a, async () => {
    // a flag that takes a value must have one: `--fps` alone is an error, not the default
    for (const k of ["source", "scale", "fps", "out", "serial"])
      if (a.flags.has(k) && typeof a.flags.get(k) !== "string") throw new Error(`--${k} needs a value (--${k}=…)`);
    const num = (k: string, ok: (n: number) => boolean, what: string) => {
      const v = flagStr(a, k);
      if (v === undefined) return undefined;
      const n = Number(v);
      if (!Number.isInteger(n) || !ok(n)) throw new Error(`--${k} must be ${what}`);
      return n;
    };
    const scale = num("scale", (n) => device.limits.screencap_scales.includes(n), device.limits.screencap_scales.join(", ")) as 1 | 2 | 4 | undefined;
    const fps = num("fps", (n) => n >= 1 && n <= device.limits.screencast_fps_max, `1..${device.limits.screencast_fps_max}`);
    // the liveview unless a drone option (size, rate) asks for the drone's picture
    const source = flagStr(a, "source") ?? (scale !== undefined || fps !== undefined ? "drone" : "liveview");
    if (source !== "liveview" && source !== "drone") throw new Error("--source must be liveview or drone");
    if (source === "liveview" && (scale !== undefined || fps !== undefined))
      throw new Error("--source=liveview is H.264 at the size and rate the goggles encode it: no --scale or --fps");
    const format = source === "drone" ? "nv12" : "h264";
    const host = flagStr(a, "host");
    const discover = a.flags.has("discover");
    if (a.flags.has("host") && !host) throw new Error("--host needs HOST or HOST:PORT");
    if (host && discover) throw new Error("use --host or --discover, not both");
    const discoveryPort = num("discovery-port", (n) => n >= 1 && n <= 65535, "a port (1..65535)");
    if (a.flags.has("discovery-port") && (discoveryPort === undefined || !discover)) throw new Error("--discovery-port=PORT goes with --discover");
    const networked = !!host || discover;
    if (networked && serial(a)) throw new Error("--serial selects a USB device; use it without --host or --discover");
    if (a.pos.length) throw new Error(`unexpected screencast argument: ${a.pos[0]}`);
    if (networked && format === "nv12" && scale !== undefined && scale !== 4) throw new Error("NV12 over the network needs --scale=4");
    const castScale = networked && format === "nv12" ? 4 : scale;
    const tcp = a.flags.get("tcp");
    const port = typeof tcp === "string" ? num("tcp", (n) => n >= 1 && n <= 65535, "a port (1..65535)") : undefined;
    const file = flagStr(a, "out");
    const sink = tcp !== undefined ? "tcp" : file ? "file" : a.flags.has("stdout") ? "stdout" : "ffplay";
    // with --stdout the frames own stdout: say everything else on stderr
    const log = sink === "stdout" ? (s: string) => void process.stderr.write(`${s}\n`) : progress(a, out);
    const why = await screencast({ want: { format, scale: castScale, fps }, sink, file, port, serial: serial(a), host, discover, discoveryPort, log });
    if (sink === "stdout") log(`screen cast ended: ${why}`);
    else out(`screen cast ended: ${why}`, { ok: true, ended: why });
    return 0;
  }),
});

/** With --stdout the frames own stdout: errors (bad flags, no goggles, a broken sink) go to stderr. */
async function stdoutErrors(a: Args, run: () => Promise<number>): Promise<number> {
  if (!a.flags.has("stdout") || a.flags.has("tcp") || flagStr(a, "out")) return run();
  try { return await run(); }
  catch (e) { process.stderr.write(`error: ${e instanceof Error ? e.message : String(e)}\n`); return 1; }
}

register("adb", {
  summary: "enable root ADB over USB (DUML); --scan: also try unknown cmd_ids (risky)",
  usage: "tg adb [--serial=S] [--scan] [--yes]",
  run: async (a, out) => {
    const ser = serial(a) ?? process.env.ANDROID_SERIAL;
    let usbMod: UsbModule;
    try {
      usbMod = (await import("usb")) as unknown as UsbModule;
    } catch {
      throw new Error("the 'usb' package is not installed (pnpm install; it needs libusb on Linux)");
    }
    const { enableAdb } = await import("../../core/src/usb.ts");
    const usb = new usbMod.WebUSB({ allowAllDevices: true });
    const devs = await usb.getDevices();
    const dji = devs.filter((x) => x.vendorId === device.usb.vid);
    const matches = ser ? dji.filter((x) => x.serialNumber === ser) : dji;
    if (ser && !matches.length) throw new Error("no DJI USB device matches the requested serial; no device was switched");
    if (ser && matches.length > 1) throw new Error("several DJI USB devices match the requested serial; no device was switched");
    const d = matches.find((x) => /goggle/i.test(x.productName ?? "")) ?? matches[0];
    if (!d) throw new Error(unopenedReason(usbMod));
    const r = await enableAdb(usb, {
      log: progress(a, out),
      pick: async () => d,
      allowScan: a.flags.has("scan"),
      confirmFirmware: async (fw) => {
        if (fw.status === "supported") return true;
        out(`firmware ${fw.version ?? "unknown"} is not supported (latest supported: ${fw.latest})`);
        return a.flags.has("yes");
      },
    });
    // wait until the goggles are back in ADB mode
    let up = false, last: Error | null = null;
    for (let i = 0; i < 20 && !up; i++) {
      try { await connectDevice(ser); up = true; } catch (e) { last = e as Error; await sleep(1000); }
    }
    if (!up) throw new Error(`ADB did not come up${last ? `: ${last.message}` : " (adb devices)"}`);
    out(r.alreadyEnabled ? "ADB already enabled" : `ADB enabled; firmware ${r.firmware.version}`, { ok: true, ...r });
    return 0;
  },
});

interface UsbModule {
  WebUSB: new (o: { allowAllDevices: boolean }) => USB;
  getDeviceList(): { deviceDescriptor: { idVendor: number; idProduct: number }; open(): void; close(): void }[];
}

/**
 * The WebUSB layer of the `usb` package skips devices it cannot open. Tell a
 * missing device apart from one it could not open (Windows: wrong driver).
 */
function unopenedReason(usbMod: UsbModule): string {
  const raw = usbMod.getDeviceList().find((x) => x.deviceDescriptor.idVendor === device.usb.vid);
  if (!raw) return "no DJI device on USB (check the cable and that the goggles are switched on)";
  let err = "unknown error";
  try { raw.open(); raw.close(); } catch (e) { err = (e as Error).message; }
  const iface = enablePlan(firmware.adb_cmd_id, []).ports[0].iface;
  return explainUnopenable(device.usb.vid, raw.deviceDescriptor.idProduct, iface, err);
}

/** Install a pull request's CI bundle (push/install --pr=<n>; needs gh). */
async function withPrBundle(a: Args, out: Out, pr: string, run: () => Promise<number>): Promise<number> {
  if (!/^\d+$/.test(pr)) throw new Error("--pr needs a pull request number");
  const repo = flagStr(a, "repo") ? ["-R", flagStr(a, "repo")!] : [];
  const sha = execFileSync("gh", ["pr", "view", pr, ...repo, "--json", "headRefOid", "-q", ".headRefOid"]).toString().trim();
  out(`PR #${pr} (${sha.slice(0, 8)}): downloading its CI bundle…`);
  const zip = ciBundle(sha, repo);
  try {
    a.flags.delete("pr");
    a.flags.set("bundle", zip);
    return await run();
  } finally {
    rmSync(dirname(zip), { recursive: true, force: true });
  }
}
