// Install, update (= reinstall), "try" (RAM until reboot), uninstall.
// The same code runs in the web app and in `tg install` / `tg dev push`.
import type { Bundle } from "./bundle.ts";
import { device, devPath, type FirmwareInfo } from "./contract.ts";
import { retrying, shq, shOk, sleep, type Device } from "./device.ts";
import { tgd, tgdOk, isHealthy, journal, log as tgdLog, start, status, suspect, switchUsb, type TgdStatus } from "./tgd.ts";
import { detectLegacy, removeLegacy } from "./legacy.ts";
import { dirName } from "./manifest.ts";
import { makePlan, type Plan, type Selection } from "./plan.ts";
import { requirePermissive } from "./selinux.ts";
import { kv, sessionView, waitHealthy, type SessionProgress } from "./session.ts";

export type Step = "check" | "prepare" | "upload" | "commit" | "start" | "health" | "finish";

export interface InstallOpts {
  firmware: FirmwareInfo;
  /** "vendor" = real install; "ram" = tmpfs over /vendor/tinkerglass, gone after a reboot */
  target: "vendor" | "ram";
  log: (s: string) => void;
  step?: (s: Step) => void;
  progress?: (done: number, total: number) => void;
  healthTimeoutMs?: number;
  /** label for the device journal, e.g. "web 0.1.0" */
  client?: string;
  /** the one-time natartos migration: look for natartos and its leftovers, remove them with a
   *  real install (the web app always; `tg` only with --replace-natartos) */
  replaceNatartos?: boolean;
  /** a running session was stopped (the stock UI is back and must settle before the mods
   *  start again); not called when the session switches to the new version in place */
  stopped?: () => void;
  /** the session start, polled once a second (steps "start" and "health") */
  session?: (p: SessionProgress) => void;
  /** the mods run (the loader's early report); tgd's health check, finalize, arming and the
   *  rollback decision still follow */
  running?: (s: TgdStatus) => void;
  /** asked right before the install arms boot start (after the health check): false when the
   *  user turned it off meanwhile. Turning it on is not possible before the check is done. */
  bootStartWanted?: () => boolean;
  /** Put the goggles into the tinkerglass USB mode as part of a real install (after the commit,
   *  before the session starts: nothing to kill yet, see `enterUsbMode`). The switch ends the
   *  ADB connection; `reconnect` opens a new one in the new mode, `reconnected` hands it to the
   *  caller, who keeps using it. Without this the USB mode comes with a boot start only. */
  usbSwitch?: { reconnect: () => Promise<Device>; release?: () => Promise<void>; reconnected?: (d: Device) => void };
}

/** How the host runs sessions, the same in `tg` and the web app: as at boot (the stock UI's
 * domain, SELinux permissive). */
export interface SessionOpts {
  log: (s: string) => void;
  healthTimeoutMs?: number;
  session?: (p: SessionProgress) => void;
  running?: (s: TgdStatus) => void;
}

export interface SessionResult {
  ok: boolean;
  status: TgdStatus | null;
}

export interface InstallResult {
  ok: boolean;
  plan: Plan;
  status: TgdStatus | null;
  rolledBack: boolean;
  error?: string;
  /** the rollback failed or left /vendor writable (also part of error) */
  rollbackError?: string;
  /** set when the health check failed (null: no suspect); absent when a later step failed */
  suspect?: string | null;
}

async function upload(dev: Device, stage: string, plan: Plan, opts: InstallOpts): Promise<void> {
  const dirs = new Set<string>([`${stage}/files`]);
  for (const f of plan.files) dirs.add(`${stage}/files/${f.path}`.replace(/\/[^/]+$/, ""));
  await shOk(dev, `umask 022; mkdir -p ${[...dirs].map(shq).join(" ")}`);
  let done = 0;
  const total = plan.files.reduce((s, f) => s + f.data.length, 0);
  for (const f of plan.files) {
    await dev.push(`${stage}/files/${f.path}`, f.data, Number.parseInt(f.entry.mode, 8));
    done += f.data.length;
    opts.progress?.(done, total);
  }
  await dev.push(`${stage}/${device.files.index}`, new TextEncoder().encode(plan.index), 0o644);
  await shOk(dev, `chmod 755 ${shq(`${stage}/files/${device.files.tgd}`)}`);
}

async function uploadAndCommit(dev: Device, plan: Plan, opts: InstallOpts) {
  const ram = opts.target === "ram", stage = devPath("uploads", crypto.randomUUID());
  const m = device.tree.data.mode, root = shq(device.paths.data_root), uploads = shq(device.paths.uploads);
  opts.log(`upload stage: ${stage}`);
  let allocated = false;
  try {
    await shOk(dev, `umask 022; [ ! -L ${root} ] && mkdir -p -m ${m} ${root} && [ ! -L ${uploads} ] && mkdir -p -m ${m} ${uploads} && mkdir -m ${m} ${shq(stage)}`);
    allocated = true;
    await upload(dev, stage, plan, opts);
    opts.step?.("commit");
    opts.log(ram ? "installing into RAM…" : "installing (atomic swap, /vendor read-only afterwards)…");
    const commit = await tgd(dev, `commit ${shq(stage)}${ram ? " --ram" : ""}`, `${stage}/files/${device.files.tgd}`);
    if (!commit.ok) throw new Error(`install failed: ${commit.error}`);
    return commit;
  } catch (e) {
    const why = e instanceof Error ? e.message : String(e);
    if (!allocated) throw new Error(`${why}; could not confirm allocation of upload stage: ${stage}`);
    const cleanup = await dev.sh(`[ ! -L ${root} ] && [ ! -L ${uploads} ] && rm -rf ${shq(stage)}`).catch(() => null);
    if (cleanup?.code !== 0) throw new Error(`${why}; upload stage cleanup not confirmed: ${stage}`);
    throw e;
  }
}

/** How a host switches the goggles into the tinkerglass USB mode, the same in `tg` and the web
 * app. `tgd usb switch` has init run the switch (a child of the ADB shell would die with adbd,
 * which `sys.usb.config=none` stops); it ends this ADB connection, so `reconnect` is polled until
 * the goggles answer in the new mode. A session started from the shell dies with adbd as well:
 * a running one is started again here. Returns the new connection; when tgd refuses (mode off,
 * rc not loadable) the old one comes back unchanged. */
export async function enterUsbMode(dev: Device, o: SessionOpts & { reconnect: () => Promise<Device>; release?: () => Promise<void> }): Promise<Device> {
  requirePermissive(dev);
  const { log } = o;
  const wasRunning = !!(await status(dev).catch(() => null))?.session.running;
  try {
    const r = await switchUsb(dev);
    if (!r.switching) return dev;
  } catch (e) {
    log(`USB mode not switched: ${(e as Error).message}`);
    return dev;
  }
  log("switching USB to the tinkerglass mode; ADB drops for a few seconds…");
  await o.release?.();   // the connection ends in about 3 s: let go of it first
  await sleep(5000);
  let d: Device | null = null;
  for (let i = 0; i < 40 && !d; i++) {
    try {
      const c = await o.reconnect();
      const u = await tgd(c, "usb");
      // the start that follows needs permissive: a connection whose switch did not settle is retried
      if (u.ok && u.active) { requirePermissive(c); d = c; }
    } catch (e) { log(`waiting for ADB in the new mode: ${(e as Error).message}`); }
    if (!d) await sleep(1500);
  }
  if (!d) {
    let why = "";
    try {
      const c = await o.reconnect();
      why = (await tgdLog(c, 80)).split("\n").filter((l) => /\busb\b/i.test(l)).slice(-4).join(" | ");
    } catch { /* no ADB either */ }
    throw new Error(`the goggles did not switch to the tinkerglass USB mode${why ? `: ${why}` : ""}`);
  }
  log("in the tinkerglass USB mode");
  if (wasRunning && !(await status(d).catch(() => null))?.session.running) {
    log("the switch ended the session started from this shell; starting it again");
    await startSession(d, o);
  }
  return d;
}

/** Real install, goggles reachable, the mode enabled and not active: the USB switch applies. */
export const usbSwitchWanted = (s: TgdStatus | null) => !!s?.installed && !s.ram && !!s.usb?.enabled && !s.usb.active;

/** `enterUsbMode` when `usbSwitchWanted` (any start of the mods from a host goes through this, in
 * `tg` and the web app, before the session starts: nothing to kill then); else `dev` unchanged. */
export async function maybeEnterUsbMode(dev: Device, o: SessionOpts & { reconnect: () => Promise<Device>; release?: () => Promise<void> }): Promise<Device> {
  return usbSwitchWanted(await status(dev).catch(() => null)) ? enterUsbMode(dev, o) : dev;
}

export async function install(dev: Device, bundle: Bundle, sel: Selection, opts: InstallOpts): Promise<InstallResult> {
  requirePermissive(dev);
  const { log } = opts;
  const ram = opts.target === "ram";
  opts.step?.("check");
  const legacy = opts.replaceNatartos ? await detectLegacy(dev) : null;
  // natartos never starts by itself (no init script); a running one was started from a shell
  if (legacy?.running) throw new Error("natartos is running on the goggles; restart them, then try again");
  // boot start only where the contract knows a boot trigger; the rc itself is
  // installed either way and is inert until `tgd arm`
  const bootStart = sel.bootStart && !ram && opts.firmware.bootStart;
  if (sel.bootStart && !ram && !opts.firmware.bootStart)
    log(`this firmware has no known boot trigger (${opts.firmware.bootStartNote ?? "untested"}); installing without boot start`);
  if (ram && sel.bootStart) log("a RAM install cannot start at boot; installing without boot start");
  const plan = await makePlan(bundle, { ...sel, bootStart }, opts.firmware.version);
  for (const w of plan.warnings) log(`warning: ${w}`);
  const before = await status(dev);

  opts.step?.("prepare");
  // a real install replaces natartos; a RAM try leaves /vendor alone (inactive files are harmless)
  if (legacy && (legacy.present || legacy.leftovers) && !ram) await removeLegacy(dev, log);
  // A running session switches to the new version after the commit, without the stock UI in
  // between (which tgd would have to let settle for ui_settle_s before starting the mods). Not
  // when the install moves between RAM and /vendor (the commit stops the session then), nor
  // when tgd itself changes: the running tgd stays until the next start.
  // The USB switch (below) ends sessions started from the shell, so with it the session is
  // stopped here, as for any install that cannot switch in place.
  const wantUsb = !ram && !!opts.usbSwitch && (before?.usb ? before.usb.enabled && !before.usb.active : true);
  const switching = before?.session.running && !wantUsb ? await canSwitch(dev, before, plan, ram, log) : false;
  // otherwise stop it now, not after the upload: the stock UI this brings back settles meanwhile
  if (before?.session.running && !switching) {
    log("stopping the running session…");
    await retrying(dev, () => tgdOk(dev, "stop"), 4, log);
    opts.stopped?.();
  }

  opts.step?.("upload");
  log(`uploading ${plan.files.length} files…`);
  const commit = await uploadAndCommit(dev, plan, opts);
  if (!ram && (typeof commit.install_id !== "string" || !/^[0-9a-f]{32}$/.test(commit.install_id))) {
    const error = "version committed, but this tgd did not return an install ID; not starting, settling or reverting it";
    log(error);
    return { ok: false, plan, status: await status(dev).catch(() => null), rolledBack: false, error };
  }
  const receipt = `${shq(plan.dir)} ${shq(String(commit.install_id))}`;
  const previous = typeof commit.previous === "string" ? commit.previous : null;
  await journal(dev, `${ram ? "RAM install" : "install"} ${plan.dir} (${plan.mods.map((m) => m.manifest.id).join(",")}) by ${opts.client ?? "host"}`);

  // PC apps need the tinkerglass USB mode, which a boot start enters by itself; a host install
  // enters it here: the new files are in place (boot.rc, tg-usbd) and no session runs yet
  if (wantUsb) {
    const u = (await status(dev).catch(() => null))?.usb;
    if (u && u.enabled && !u.active) {
      dev = await enterUsbMode(dev, {
        log, healthTimeoutMs: opts.healthTimeoutMs,
        reconnect: opts.usbSwitch!.reconnect, release: opts.usbSwitch!.release,
      });
      opts.usbSwitch!.reconnected?.(dev);
    }
  }

  opts.step?.("start");
  const oldUi = sessionView(before).ui ?? undefined;
  let switched = switching && await requestSwitch(dev, log);
  if (!switched) {
    if (switching) { await retrying(dev, () => tgdOk(dev, "stop"), 4, log); opts.stopped?.(); }
    log("starting…");
    await retrying(dev, () => start(dev), 4, log);
  }

  opts.step?.("health");
  log(`waiting for the health check (${device.limits.health_check_s} s after the UI started)…`);
  const after = await waitHealthy(dev, {
    log, timeoutMs: opts.healthTimeoutMs, progress: opts.session, running: opts.running,
    notUi: switched ? oldUi : undefined, dir: plan.dir,
  });

  opts.step?.("finish");
  if (isHealthy(after)) {
    // the rc is in place; arming is what plants the trigger for the next boot
    if (!ram) {
      // arming resets the attempt ladder: say so when it had paused boot start
      if (plan.bootStart && before?.armed && before.attempts >= before.attempts_max)
        log(`boot start had paused after ${before.attempts} starts that never became healthy; this install arms it again`);
      // start at power-on may have been turned off while the check ran (turning it on waits for it)
      const arm = plan.bootStart && (opts.bootStartWanted?.() ?? true);
      if (plan.bootStart && !arm) log("start at power-on was turned off during the check: leaving it off");
      const st = await retrying(dev, () => tgd(dev, `settle ${receipt} ${arm ? "arm" : "disarm"}`), 4, log);
      if ("cleanup" in st && st.cleanup) log(`version retirement: cleanup ${String(st.cleanup)}`);
      if (!st.ok || st.boot !== (arm ? "armed" : "off")) {
        const why = st.ok ? `requested boot setting not confirmed (got ${String(st.boot)})` : st.error;
        const error = `${plan.dir} started healthy but was not settled: ${why}`;
        log(error);
        return { ok: false, plan, status: await status(dev).catch(() => null), rolledBack: false, error };
      }
      if (previous && !st.cleanup) {
        const left = await status(dev).catch(() => null);
        log(left?.other_versions.includes(previous) ? `kept the previous version ${previous}: a program from it still runs`
          : `retired the previous version ${previous}: an install after the goggles restart deletes it`);
      }
      log(arm ? "boot start armed: the next normal boot starts the platform" : "boot start off");
    }
    log(`${plan.dir} is running and healthy`);
    return { ok: true, plan, status: await status(dev), rolledBack: false };
  }

  const who = suspect(after);
  const error = `the new version did not become healthy${who ? ` (suspect: ${who})` : ""}`;
  log(error);
  let rolledBack = false, rollbackError: string | undefined;
  if (previous && !ram) {
    log(`rolling back to ${previous}…`);
    const rb = await tgd(dev, `revert ${receipt} ${shq(previous)}`);
    rolledBack = "swapped" in rb && rb.swapped === true;
    if (!rb.ok) {
      rollbackError = `rollback: ${rb.error}`;
      log(rollbackError);
    }
    if (rolledBack) await retrying(dev, () => start(dev), 4, log).catch(() => {});
  }
  return {
    ok: false, plan, status: await status(dev).catch(() => null), rolledBack,
    error: rollbackError ? `${error}; ${rollbackError}` : error, rollbackError, suspect: who,
  };
}

/** Whether a running session can switch to `plan` in place (see install). */
async function canSwitch(dev: Device, before: TgdStatus, plan: Plan, ram: boolean, log: (s: string) => void): Promise<boolean> {
  if (!!before.ram !== ram) return false;
  const tgdFile = plan.files.find((f) => f.path === device.files.tgd);
  const pid = kv(before.session.info).tgd;
  if (!tgdFile || !pid) return false;
  const r = await dev.sh(`sha256sum /proc/${pid}/exe 2>/dev/null`);
  const same = r.out.split(/\s/)[0] === tgdFile.entry.sha256;
  if (!same) log("tgd itself changes: the session restarts");
  return same;
}

/** Ask the running tgd to switch to the installed version; false when it does not take the
 *  request (a tgd from before switch.req). */
async function requestSwitch(dev: Device, log: (s: string) => void): Promise<boolean> {
  log("switching the running session to the new version…");
  const req = devPath("run", device.files.switch_req);
  await dev.sh(`echo switch > ${shq(req)}`);
  for (let i = 0; i < 20; i++) {
    await sleep(100);
    if ((await dev.sh(`[ -e ${shq(req)} ]`)).code !== 0) return true;
  }
  await dev.sh(`rm -f ${shq(req)}`);
  log("the running tgd does not know the switch: the session restarts");
  return false;
}

/** `left`: versions that stay on /vendor without current or boot start until a later boot's tgd
 *  retires or deletes them; null when unknown (nothing to ask, or a tgd that doesn't say). */
export async function uninstall(dev: Device, purge: boolean, log: (s: string) => void): Promise<{ left: number | null }> {
  requirePermissive(dev);
  const s = await status(dev);
  if (!s) {
    log("nothing installed");
    if ((await dev.sh(`[ -d ${shq(device.paths.uploads)} ]`)).code === 0)
      log("uploads left alone: remove an abandoned upload only by its exact upload stage path in the failed install log, after its host has stopped");
    return { left: null };
  }
  log(purge ? "removing tinkerglass, its settings and data…" : "removing tinkerglass (settings and data are kept)…");
  const r = await tgdOk(dev, `uninstall${purge ? " --purge" : ""}`);
  const left = typeof r.left === "number" ? r.left : null;
  log(`removed${r.ram ? " (including the RAM try)" : ""}; the stock UI is running`);
  if (left) log(`${left} version(s) stay on /vendor without current or boot start; an install after a restart deletes them`);
  return { left };
}

export interface ConfigResult {
  /** every setting of the mod, as stored (checked against the schema, defaults filled in) */
  config: Record<string, string>;
  /** a changed setting is not live: the UI shows it after a reload */
  reload: boolean;
}

/** A mod's settings over ADB (`tgd config get`; the control link has GetConfig). */
export async function getConfig(dev: Device, mod: string): Promise<Record<string, string>> {
  return (await tgdOk(dev, `config get ${shq(mod)}`)).config as Record<string, string>;
}

/** Change some settings of a mod over ADB, through the goggles' one writer (`tgd config set`:
 *  checked against the installed schema, merged with the others, written atomically). */
export async function setConfig(dev: Device, mod: string, values: Record<string, string>): Promise<ConfigResult> {
  const args = Object.entries(values).map(([k, v]) => shq(`${k}=${v}`)).join(" ");
  const r = await tgdOk(dev, `config set ${shq(mod)} ${args}`);
  return { config: r.config as Record<string, string>, reload: !!r.reload };
}

/** Upload a user-data file (e.g. a background picture) for a mod: written next to it and renamed,
 * so a mod that watches the file (background) never reads a half-written one. */
export async function writeData(dev: Device, mod: string, file: string, data: Uint8Array): Promise<void> {
  if (!/^[A-Za-z0-9._-]{1,64}$/.test(file)) throw new Error("bad file name");
  const path = devPath("data", `${dirName(mod)}/${file}`);
  await dev.push(`${path}.part`, data, 0o644);
  await shOk(dev, `mv -f ${shq(`${path}.part`)} ${shq(path)}`);
}

/** Boot start on (plant the trigger; also re-arms after boot start paused itself) or off. */
export async function setBootStart(dev: Device, on: boolean) {
  requirePermissive(dev);
  return tgdOk(dev, on ? "arm" : "disarm");
}

/** Kill switch: on stops the session first; off plants the trigger again if armed. "on" is only
 *  our state file, so it is tried also under enforcing. */
export async function setSafeMode(dev: Device, on: boolean) {
  if (!on) requirePermissive(dev);
  if (on) await tgd(dev, "stop");
  return tgdOk(dev, `safe ${on ? "on" : "off"}`);
}

/** Start at power-on: "on" at every normal power-on (also re-arms after boot start paused
 * itself), "off" only when started (tg start, the app), "never" the kill switch: no session at
 * all, at power-on or by hand (a running one stops) until "on" or "off". */
export type BootMode = "on" | "off" | "never";
export const BOOT_MODES: readonly BootMode[] = ["on", "off", "never"];

/** Set the start at power-on (tgd: arm, disarm, safe on|off). No step in between opens
 * anything: "off" disarms before the kill switch goes; "on" lifts it right
 * before arming (arm refuses while it is on) and puts it back if arming fails. */
export async function setBootMode(dev: Device, mode: BootMode) {
  if (mode === "never") return setSafeMode(dev, true);
  requirePermissive(dev);
  const s = await status(dev).catch(() => null);
  // a RAM try hides the installed boot rc: arming waits for the real install to be current again
  if (mode === "on" && s?.ram) throw new Error("a RAM try is running: end it first (restart the goggles, or tg dev push --undo), then turn start at power-on on");
  const never = s?.disabled !== false;   // unknown: lift it anyway (a no-op when it is off)
  if (mode === "off") {
    const r = await tgdOk(dev, "disarm");
    if (never) await tgdOk(dev, "safe off");
    return r;
  }
  if (never) await tgdOk(dev, "safe off");
  try {
    return await tgdOk(dev, "arm");
  } catch (e) {
    if (s?.disabled) await tgd(dev, "safe on").catch(() => {});
    throw e;
  }
}

/** (Re)start the session as at boot: tgd in the stock UI's domain, SELinux permissive; wait for
 * health. */
export async function startSession(dev: Device, o: SessionOpts): Promise<SessionResult> {
  requirePermissive(dev);
  const { log } = o;
  log("starting the mods…");
  await retrying(dev, () => tgdOk(dev, "stop"), 4, log).catch(() => {});
  await retrying(dev, () => start(dev), 4, log);
  const s = await waitHealthy(dev, { log, timeoutMs: o.healthTimeoutMs, progress: o.session, running: o.running });
  return { ok: isHealthy(s), status: s };
}

/** Apply changed settings: a running session reloads its UI (what the goggles' settings app
 * does: no stock UI in between, so no settle wait for it), anything else starts a session.
 * Waits for health like a start. */
export async function reloadSession(dev: Device, o: SessionOpts): Promise<SessionResult> {
  const s = await status(dev);
  const ui = sessionView(s).ui;
  if (!s?.session.running || !ui) return startSession(dev, o);
  const { log } = o;
  log("reloading the mods…");
  await shOk(dev, `echo host > ${shq(devPath("run", device.files.reload_req))}`);
  const after = await waitHealthy(dev, { log, timeoutMs: o.healthTimeoutMs, progress: o.session, running: o.running, notUi: ui });
  return { ok: isHealthy(after) && sessionView(after).ui !== ui, status: after };
}
