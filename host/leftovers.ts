// Test processes that outlive their test. Every temp directory a test creates goes through
// `tmpDir`, under one per-process base, so "belongs to this run" is a path prefix: a process counts
// when its command line or its environment (TG_ROOT and friends, or TG_TEST_RUN, which every child
// inherits) mentions the base. The process check reads /proc, so it runs on Linux only; elsewhere
// only the temp directories are removed.
import { mkdtempSync, readdirSync, readFileSync, realpathSync, rmSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";

let base: string | undefined;
function runBase(): string {
  if (base !== undefined) return base;
  // Canonical, because processes see the resolved path when TMPDIR is a symlink. The short name
  // keeps unix socket paths under test roots inside sun_path.
  base = realpathSync(mkdtempSync(join(tmpdir(), "tgt-")));
  // Inherited through exec, so a descendant whose arguments name no test path (the command that
  // `flock` runs) still counts as this run's.
  process.env.TG_TEST_RUN = base;
  return base;
}

/** A fresh temp directory inside this process's base (`prefix` plus random suffix). */
export function tmpDir(prefix: string): string {
  return mkdtempSync(join(runBase(), prefix));
}

/** `alive`: still running after `reap` (it could not signal it, or it did not die). */
export interface Leftover { pid: number; cmd: string; alive?: true }

const text = (pid: number, file: string) => {
  try { return readFileSync(`/proc/${pid}/${file}`, "utf8"); } catch { return ""; }
};

/** Live processes (zombies excepted) other than this one that mention `under`. */
export function leftovers(under: string = runBase()): Leftover[] {
  if (process.platform !== "linux") return [];
  const found: Leftover[] = [];
  for (const name of readdirSync("/proc")) {
    const pid = Number(name);
    if (!Number.isInteger(pid) || pid === process.pid) continue;
    const stat = text(pid, "stat");
    if (stat === "" || /^\d+ \(.*\) Z/s.test(stat)) continue;
    const cmd = text(pid, "cmdline");
    if (cmd.includes(under) || text(pid, "environ").includes(under)) found.push({ pid, cmd: cmd.replace(/\0+/g, " ").trim() });
  }
  return found;
}

const wait = (ms: number) => Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0, ms);

/** Kill what `leftovers(under)` finds: SIGTERM, up to 1 s, then SIGKILL for up to 1 s more.
 *  Returns what was found first plus what appeared meanwhile; what is still running is `alive`. */
export function reap(under: string = runBase()): Leftover[] {
  const first = leftovers(under);
  if (first.length === 0) return first;
  const signal = (sig: NodeJS.Signals, list: Leftover[]) => {
    for (const p of list) { try { process.kill(p.pid, sig); } catch { /* gone, or not ours to signal */ } }
  };
  signal("SIGTERM", first);
  for (let t = 0; t < 1000 && leftovers(under).length > 0; t += 20) wait(20);
  let rest = leftovers(under);
  for (let i = 0; i < 50 && rest.length > 0; i++) {
    signal("SIGKILL", rest);
    wait(20);
    rest = leftovers(under);
  }
  const alive = new Set(rest.map((p) => p.pid));
  const found = new Set(first.map((p) => p.pid));
  return [...first, ...rest.filter((p) => !found.has(p.pid))]
    .map((p) => (alive.has(p.pid) ? { ...p, alive: true } : p));
}

export const describeLeftovers = (list: Leftover[]) =>
  list.map((p) => `${p.pid}${p.alive ? " (still running)" : ""} ${p.cmd}`).join("\n  ");

// At exit, anything of this run still alive fails the test file: the pids and command lines go to
// stderr, the processes are killed and the exit code is 1. A forgotten child keeps Node's event
// loop alive, so the test script runs with --test-force-exit to get here once the tests are done.
// The base stays when something could not be stopped: it may still be using it.
process.on("exit", () => {
  if (base === undefined) return;
  const left = reap();
  if (left.length > 0) {
    process.stderr.write(`\nprocesses left running by the tests (${left.length}):\n  ${describeLeftovers(left)}\n`);
    process.exitCode = 1;
  }
  if (left.some((p) => p.alive)) process.stderr.write(`could not stop all of them; kept ${base}\n`);
  else rmSync(base, { recursive: true, force: true });
});
