// Watching a session start, shared by `tg` and the web app: what the goggles are doing between
// `tgd start` and the health check, read from fields tgd's status already has.
//
//   run/session  "mode=start tgd=<pid> ui=<pid> started=<epoch ms> healthy=0|1"   (session.info)
//   run/health   "pid=<pid> loaded=<n> expected=<n> frames=<n> t=<s>"            (session.health)
//
// The loader writes run/health every second until the mods run (all modules loaded, the UI
// drew), then at 10, 20 and 30 s (contract health_reports_s); tgd decides
// "healthy" once, health_check_s after the UI started. The early report is enough to *show*
// that the mods run; everything that changes the goggles (finalize, arming, rollback) still
// waits for tgd's healthy=1.
import { TGD, device } from "./contract.ts";
import { retrying, sleep, type Device } from "./device.ts";
import { isHealthy, type TgdStatus } from "./tgd.ts";

/** "a=1 b=2" → { a: 1, b: 2 } (numbers only; anything else is left out) */
export function kv(line: string | null | undefined): Record<string, number> {
  const out: Record<string, number> = {};
  for (const m of (line ?? "").matchAll(/([a-z_]+)=(-?\d+)/g)) out[m[1]] = Number(m[2]);
  return out;
}

export interface SessionView {
  running: boolean;
  /** pid of the modded UI tgd started last; null before it spawned */
  ui: number | null;
  /** device epoch ms when that UI was started (or, once healthy, when it became healthy) */
  started: number | null;
  healthy: boolean;
  /** the loader's latest report for *this* UI (a report of an earlier UI is ignored) */
  report: { loaded: number; expected: number; frames: number; t: number } | null;
}

export function sessionView(s: TgdStatus | null): SessionView {
  const info = kv(s?.session.info), h = kv(s?.session.health);
  const ui = info.ui > 0 ? info.ui : null;
  const report = ui !== null && h.pid === ui && "loaded" in h && "expected" in h
    ? { loaded: h.loaded, expected: h.expected, frames: h.frames ?? -1, t: h.t ?? 0 } : null;
  return { running: !!s?.session.running, ui, started: info.started ?? null, healthy: isHealthy(s), report };
}

/** The mods run: tgd's health check passed, or the loader's early report (usually a few
 *  seconds after the UI started) says every module loaded and the UI draws. For showing "running" only; decisions
 *  wait for `isHealthy`. */
export function isRunning(s: TgdStatus | null): boolean {
  const v = sessionView(s);
  if (v.healthy) return true;
  return v.running && !!v.report && v.report.expected >= 0 && v.report.loaded === v.report.expected && v.report.frames > 0;
}

/** What a start is waiting for, for progress displays. */
export type SessionPhase =
  | "stopping"    // tgd waits for a young UI before stopping it (ui_settle_s), or stops the stock UI
  | "starting"    // the modded UI is up, no report yet
  | "running"     // the early report is good, tgd's check is still to come
  | "healthy"
  | "ended";      // the session is gone (crash loop, not healthy, stopped)

export interface SessionProgress {
  phase: SessionPhase;
  status: TgdStatus | null;
  /** ms since the current modded UI started (device clock, ±1 s); null before it started */
  uiAgeMs: number | null;
  /** tgd logged that it waits for a young UI to settle: ms of that wait still left */
  settleLeftMs: number | null;
}

const SETTLE_RE = /started (\d+) ms ago; waiting (\d+) ms before stopping it/;
const STARTING_RE = /: starting dji_glasses with \d+ module/;

/** The settle wait tgd logged for the start in progress (the last "starting dji_glasses" line
 *  and after it a "waiting N ms" line), as ms still left at device time `nowMs`. */
export function settleLeft(log: string, nowMs: number): number | null {
  const lines = log.split("\n");
  let from = -1;
  for (let i = lines.length - 1; i >= 0; i--) if (STARTING_RE.test(lines[i])) { from = i; break; }
  if (from < 0) return null;
  for (let i = lines.length - 1; i > from; i--) {
    const m = SETTLE_RE.exec(lines[i]);
    if (!m) continue;
    const at = Date.parse(lines[i].split(" ")[0]);
    if (Number.isNaN(at)) return null;
    return Math.max(0, at + Number(m[2]) - nowMs);
  }
  return null;
}

export function sessionPhase(s: TgdStatus | null): SessionPhase {
  const v = sessionView(s);
  if (!v.running) return "ended";
  if (v.healthy) return "healthy";
  if (isRunning(s)) return "running";
  return v.ui ? "starting" : "stopping";
}

/** One round trip: status, the device clock and (while the UI is not up yet) the log's tail. */
interface Polled { status: TgdStatus | null; now: number; log: string }
async function poll(dev: Device, withLog: boolean): Promise<Polled> {
  const r = await dev.sh(`echo TG_NOW=$(date +%s); ${TGD} status 2>&1${withLog ? `; ${TGD} log -n 12 2>&1` : ""}`);
  const now = Number(/TG_NOW=(\d+)/.exec(r.out)?.[1] ?? 0) * 1000;
  let status: TgdStatus | null = null, log = "";
  for (const line of r.out.split("\n")) {
    if (!line.startsWith("{")) continue;
    const j = JSON.parse(line) as Record<string, unknown>;
    if ("session" in j) status = j as unknown as TgdStatus;
    else if (typeof j.log === "string") log = j.log;
    else if (j.ok === false) throw new Error(String(j.error));
  }
  if (!status) throw new Error(`tgd status: no answer (${r.out.trim().slice(-200) || `exit ${r.code}`})`);
  return { status, now, log };
}

export interface WatchOpts {
  log: (s: string) => void;
  timeoutMs?: number;
  /** every poll */
  progress?: (p: SessionProgress) => void;
  /** once, when the mods run (early report or healthy), before tgd's check completes */
  running?: (s: TgdStatus) => void;
  /** a UI pid to ignore (the one before a reload) */
  notUi?: number | null;
  dir?: string;
}

/** How long a session that was never seen running may take to appear before it counts as
 *  failed to start (the old fixed 3 s wait before the first look, plus margin). */
const START_GRACE_MS = 5000;

/** Poll until tgd's health check passed or the session ended (or the timeout). Polls once a
 *  second; the first look comes right away (a start returns after tgd detached). */
export async function waitHealthy(dev: Device, o: WatchOpts): Promise<TgdStatus | null> {
  const t0 = Date.now(), end = t0 + (o.timeoutMs ?? 90_000);
  let last: TgdStatus | null = null, toldRunning = false, seen = false;
  for (let first = true; Date.now() < end; first = false) {
    if (!first) await sleep(1000);
    try {
      const view: SessionView | null = last ? sessionView(last) : null;
      const r: Polled = await retrying(dev, () => poll(dev, !view?.ui || view.ui === o.notUi), 4, o.log);
      let s: TgdStatus | null = r.status;
      const v = sessionView(s);
      // a reload: the old UI's report still stands until tgd swapped it
      if (s && ((o.notUi && v.ui === o.notUi) || (o.dir && !s.session.info?.split(/\s+/).includes(`dir=${o.dir}`))))
        s = { ...s, session: { ...s.session, info: null, health: null } };
      last = s;
      const phase = sessionPhase(s);
      o.progress?.({
        phase, status: s,
        uiAgeMs: v.ui && v.ui !== o.notUi && v.started && r.now ? Math.max(0, r.now - v.started) : null,
        settleLeftMs: phase === "stopping" && r.now ? settleLeft(r.log, r.now) : null,
      });
      if (!toldRunning && isRunning(s) && s) {
        toldRunning = true;
        const rep = sessionView(s).report;
        if (!isHealthy(s)) o.log(`the mods are running (${rep?.loaded}/${rep?.expected} modules loaded, the UI draws); the full check follows at ${device.limits.health_check_s} s`);
        o.running?.(s);
      }
      if (isHealthy(s)) return s;
      // the session ended: failed. A detached tgd takes the session lock a moment after
      // `start` returned, so "not running" counts only once it ran, or after a grace period.
      if (s?.session.running) seen = true;
      else if (seen || Date.now() - t0 >= START_GRACE_MS) return s;
    } catch (e) {
      o.log(`waiting: ${e instanceof Error ? e.message : e}`);
    }
  }
  return last;
}
