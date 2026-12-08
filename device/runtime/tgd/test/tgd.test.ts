// Host tests for tgd: the install transaction and the boot/session safety
// logic, run against a temporary root ($TG_ROOT) with a fake dji_glasses.
// Run: pnpm test (or tsx --test device/runtime/tgd/test/tgd.test.ts)
import assert from "node:assert/strict";
import { spawn, spawnSync, type ChildProcess } from "node:child_process";
import { createHash } from "node:crypto";
import { chmodSync, closeSync, constants, existsSync, mkdirSync, mkdtempSync, openSync, readdirSync, readFileSync, readlinkSync, readSync, realpathSync, rmSync, statSync, symlinkSync, unlinkSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { linuxC } from "../../../../host/testing.ts";
import { fileURLToPath } from "node:url";
import { buildHostTgd, FAKE_HUB, FAKE_LINK, fakeEnv, fakeMem, makeFakeRoot, MEM_A, MEM_B } from "./hostbuild.ts";

const { after, before, describe, test } = linuxC;

const REPO = resolve(dirname(fileURLToPath(import.meta.url)), "../../../..");
const BIN_DIR = mkdtempSync(join(tmpdir(), "tgd-bin-"));
const TGD = join(BIN_DIR, "tgd");

before(() => buildHostTgd(REPO, TGD));
after(() => rmSync(BIN_DIR, { recursive: true, force: true }));

// ---- fixtures ----------------------------------------------------------------

function makeRoot(base = tmpdir()): Root {
  const dir = mkdtempSync(join(base, "tgd-root-"));
  makeFakeRoot(dir);
  return { dir, env: fakeEnv(dir) };
}

/** The same goggles after a restart: tgd sees another boot id. */
const rebooted = (r: Root): Root => ({ ...r, env: { ...r.env, TG_TEST_BOOT_ID: "f".repeat(32) } });
const withEnv = (r: Root, env: NodeJS.ProcessEnv): Root => ({ ...r, env: { ...r.env, ...env } });
const vendorEntries = (r: Root) => readdirSync(join(r.dir, "vendor/tinkerglass")).sort();
const retired = (r: Root, dir: unknown) =>
  vendorEntries(r).some((e) => new RegExp(`^\\.retired-[0-9a-f]{32}-\\d+-${String(dir).replace(/\./g, "\\.")}$`).test(e));

function leaseBase(info = readFileSync("/proc/self/mountinfo", "utf8")): string | null {
  const unesc = (s: string) => s.replace(/\\([0-7]{3})/g, (_, o: string) => String.fromCharCode(parseInt(o, 8)));
  const mounts = info.trim().split("\n").map((l) => {
    const [pre, post] = l.split(" - ");
    const f = pre.split(" ");
    return { point: unesc(f[4]), opts: f[5].split(","), fstype: post.split(" ")[0] };
  });
  for (const base of [tmpdir(), "/dev/shm"]) {
    if (!existsSync(base)) continue;
    const real = realpathSync(base);
    const under = mounts.filter((m) => m.point === "/" || real === m.point || real.startsWith(m.point + "/"));
    const m = under.reduce((best, x) => (x.point.length >= best.point.length ? x : best));
    if (m.fstype !== "overlay" && !m.opts.includes("noexec")) return base;
  }
  return null;
}

const leasePrerequisite = "needs an executable non-overlay temp directory; ./tg dev test --container supplies one";

interface Root {
  dir: string;
  env: NodeJS.ProcessEnv;
}

const sha = (b: Buffer | string) => createHash("sha256").update(b).digest("hex");

interface StageFile { path: string; data: string | Buffer; mode?: string; label?: string }

/** Write a stage dir and return its device path. */
function stage(r: Root, opts: { version?: string; rc?: boolean; extra?: string[]; files?: StageFile[]; binaries?: Record<string, Buffer>; corrupt?: string; hub?: string; link?: string } = {}) {
  const st = join(r.dir, "data/vendor/tinkerglass/stage");
  rmSync(st, { recursive: true, force: true });
  const files: StageFile[] = opts.files ?? [
    { path: "bin/tgd", data: "tgd-binary", mode: "0755", label: "exec" },
    { path: "lib/loader.so", data: "loader", label: "lib" },
    { path: "core/display.so", data: "display", label: "lib" },
    { path: "mods/demo/demo.so", data: "demo " + (opts.version ?? "1"), label: "lib" },
    { path: "boot.rc", data: "service tinkerglass_boot /x\n", label: "file" },
    { path: "menu", data: "", label: "file" },
  ];
  if (opts.hub !== undefined) files.push({ path: "core/bin/tinkerglass_hub", data: opts.hub, mode: "0755", label: "exec" });
  if (opts.link !== undefined) files.push({ path: "core/bin/tinkerglass_link", data: opts.link, mode: "0755", label: "exec" });
  for (const f of files) f.data = opts.binaries?.[f.path] ?? f.data;
  const lines = ["tinkerglass-index 1", `version ${opts.version ?? "0.1.0"}`];
  lines.push(`id ${sha(files.map((f) => f.path + sha(f.data)).join()).slice(0, 8)}`, "sdk 1");
  for (const f of files) {
    const p = join(st, "files", f.path);
    mkdirSync(dirname(p), { recursive: true });
    writeFileSync(p, f.path === opts.corrupt ? f.data + "x" : f.data);
    lines.push(`file ${f.path} ${f.mode ?? "0644"} ${f.label ?? "file"} ${sha(f.data)} ${Buffer.byteLength(f.data)}`);
  }
  lines.push("preload lib/loader.so", "preload core/display.so", "preload mods/demo/demo.so");
  lines.push("mod core.display 0.1.0 core", "mod demo 1.0.0 hook", "dir display", "dir demo");
  if (opts.hub !== undefined) lines.push("mod core.hub 1.0.0 core", "dir hub");
  if (opts.link !== undefined) lines.push("mod core.link 1.0.0 core", "dir link");
  if (opts.rc !== false) lines.push("boot_rc boot.rc");
  lines.push(...(opts.extra ?? []));
  writeFileSync(join(st, "index"), lines.join("\n") + "\n");
  return "/data/vendor/tinkerglass/stage";
}

function tgd(r: Root, ...args: string[]): { ok: boolean; [k: string]: unknown } {
  const p = spawnSync(TGD, args, { env: r.env, encoding: "utf8", timeout: 20000 });
  const line = p.stdout.trim().split("\n").filter(Boolean).pop() ?? "{}";
  try {
    return JSON.parse(line);
  } catch {
    throw new Error(`tgd ${args.join(" ")}: bad output ${JSON.stringify(p.stdout)} ${p.stderr}`);
  }
}

const read = (r: Root, p: string) => (existsSync(join(r.dir, p)) ? readFileSync(join(r.dir, p), "utf8") : "");
const ctl = (r: Root) => read(r, "props/ctl.log");
const installId = (r: Root) => ["install_id", "install_id.next"].map(f => read(r, `data/vendor/tinkerglass/state/${f}`).trim().split(" "))
  .find(([, , dir]) => dir === readlinkSync(join(r.dir, "vendor/tinkerglass/current")))?.[1] ?? "";
const vendorRo = (r: Root) => !existsSync(join(r.dir, "mounts/vendor.rw"));
const sleep = (ms: number) => new Promise((res) => setTimeout(res, ms));

async function until(f: () => boolean, ms = 8000) {
  const end = Date.now() + ms;
  while (Date.now() < end) { if (f()) return; await sleep(50); }
  throw new Error("timed out");
}

function session(r: Root, mode: "boot" | "start"): ChildProcess {
  return spawn(TGD, [mode], { env: r.env, stdio: "ignore" });
}

const exited = (c: ChildProcess) => new Promise<number | null>((res) => {
  if (c.exitCode !== null || c.signalCode !== null) res(c.exitCode); else c.once("exit", (code) => res(code));
});

async function finishUninstall(remove: ChildProcess, met: boolean) {
  if (met) { await exited(remove); return; }
  if (remove.exitCode === null && remove.signalCode === null) remove.kill("SIGKILL");
  await until(() => remove.exitCode !== null || remove.signalCode !== null, 2000);
}

async function withHealthy(r: Root, check: () => void) {
  const worker = session(r, "start");
  try {
    await until(() => read(r, "data/vendor/tinkerglass/run/session").includes("healthy=1"));
    check();
  } finally { tgd(r, "stop"); await exited(worker); }
}

function installArmed(r: Root) {
  assert.equal(tgd(r, "commit", stage(r)).ok, true);
  assert.equal(tgd(r, "arm").ok, true);
}

const CACHE = "cache/upgrade_test";
const triggerFiles = (r: Root) => ({
  tag: read(r, `${CACHE}/upgrade_info`),
  block: read(r, `${CACHE}/UP_INFO_BLK_UP_TEST_SAVED_CMD`),
});
const triggerPresent = (r: Root) => tgd(r, "status").boot_trigger === true;

function memWord(r: Root, at: number): number {
  const fd = openSync(join(r.dir, "dev/mem"), "r");
  const b = Buffer.alloc(4);
  readSync(fd, b, 0, 4, at);
  closeSync(fd);
  return b.readUInt32LE();
}

// ---- install transaction -------------------------------------------------------

describe("commit", () => {
  test("low space retires an idle non-target after the running install settled", async () => {
    const r = makeRoot(), pad = { binaries: { menu: Buffer.alloc(200_000) } };
    const small = withEnv(r, { TG_TEST_VENDOR_BYTES: String(4 * 1024 * 1024 + 500_000) });
    const a = tgd(small, "commit", stage(r, pad)), fd = openSync(join(r.dir, "vendor/tinkerglass", String(a.dir), "index"), "r");
    try {
      const b = tgd(small, "commit", stage(r, { version: "0.2.0", ...pad }));
      await withHealthy(r, () => assert.equal(tgd(r, "settle", String(b.dir), String(b.install_id), "disarm").ok, true));
    } finally { closeSync(fd); }
    const full = tgd(small, "commit", stage(r, { version: "0.3.0", ...pad }));
    assert.match(String(full.error), /restart/);
    assert.ok(retired(r, a.dir));
    assert.equal(tgd(rebooted(small), "commit", stage(r, { version: "0.3.0", ...pad })).ok, true);
  });

  for (const fault of ["receipt", "swap"]) test(`a failed ${fault} does not remove the current armed boot rc`, () => {
    const r = makeRoot();
    installArmed(r);
    const rc = read(r, "vendor/tinkerglass/boot.rc"), cur = tgd(r, "status").dir;
    mkdirSync(join(r.dir, fault === "receipt" ? "data/vendor/tinkerglass/state/install_id.next" : "vendor/tinkerglass/.current.new"));
    const res = tgd(r, "commit", stage(r, { version: "0.2.0", rc: false }));
    assert.equal(res.ok, false);
    assert.equal(tgd(r, "status").dir, cur);
    assert.equal(read(r, "vendor/tinkerglass/boot.rc"), rc);
    assert.equal(triggerPresent(r), true);
  });

  test("an identical retry reports its published receipt when the directory sync fails", () => {
    const r = makeRoot(), a = tgd(r, "commit", stage(r));
    const first = tgd(r, "commit", stage(r, { version: "0.2.0" }));
    const retry = tgd(withEnv(r, { TG_TEST_FSYNC_FAIL: "1" }), "commit", stage(r, { version: "0.2.0" }));
    assert.equal(retry.ok, false);
    assert.equal(retry.install_id, installId(r));
    assert.notEqual(retry.install_id, first.install_id);
    assert.equal(retry.previous, a.dir);
    assert.match(String(retry.error), /published.*not synced/);
    assert.equal(tgd(r, "revert", String(first.dir), String(retry.install_id), String(a.dir)).current, a.dir);
  });

  test("revert refuses a missing or mismatched target index before stopping the healthy session", async () => {
    const r = makeRoot(), a = tgd(r, "commit", stage(r));
    const b = tgd(r, "commit", stage(r, { version: "0.2.0" }));
    const target = join(r.dir, "vendor/tinkerglass", String(a.dir), "index");
    await withHealthy(r, () => {
      const before = read(r, "data/vendor/tinkerglass/run/session");
      for (const corrupt of [() => unlinkSync(target), () => writeFileSync(target, read(r, `vendor/tinkerglass/${b.dir}/index`))]) {
        corrupt();
        assert.equal(tgd(r, "revert", String(b.dir), String(b.install_id), String(a.dir)).ok, false);
        assert.equal(tgd(r, "status").dir, b.dir);
        assert.equal(read(r, "data/vendor/tinkerglass/run/session"), before);
      }
    });
  });

  test("a selected switch target stays published through subsequent commits", async () => {
    const r = makeRoot();
    assert.equal(tgd(r, "commit", stage(r)).ok, true);
    const worker = session(withEnv(r, { TG_TEST_SETTLE_MS: "2500" }), "start");
    try {
      await until(() => !!read(r, "ui.log"));
      const b = tgd(r, "commit", stage(r, { version: "0.2.0" }));
      writeFileSync(join(r.dir, "data/vendor/tinkerglass/run/switch.req"), "switch\n");
      await until(() => read(r, "data/vendor/tinkerglass/log/tinkerglass.log").includes(`switching to ${b.dir}`));
      for (const version of ["0.3.0", "0.4.0"]) assert.equal(tgd(r, "commit", stage(r, { version })).ok, true);
      assert.ok(existsSync(join(r.dir, "vendor/tinkerglass", String(b.dir))), "preload paths remain published");
      await until(() => read(r, "data/vendor/tinkerglass/run/session").includes(`healthy=1 dir=${b.dir}`));
    } finally { worker.kill(); await exited(worker); }
  });

  test("overlay tmp and noexec shm have no executable lease-test base", () => {
    assert.equal(leaseBase("1 0 0:1 / / rw - overlay overlay rw\n2 1 0:2 / /dev/shm rw,noexec - tmpfs tmpfs rw"), null);
  });

  test("an uninstall whose FIFO rendezvous was missed is reaped", async () => {
    const r = makeRoot(), tag = join(r.dir, CACHE, "upgrade_info");
    assert.equal(tgd(r, "commit", stage(r)).ok, true);
    mkdirSync(dirname(tag), { recursive: true });
    assert.equal(spawnSync("mkfifo", [tag]).status, 0);
    const remove = spawn(TGD, ["uninstall"], { env: r.env, stdio: "ignore" });
    let timedOut = false;
    const guard = setTimeout(() => { timedOut = true; remove.kill("SIGKILL"); }, 1500);
    try { await finishUninstall(remove, false); } finally { clearTimeout(guard); }
    assert.equal(timedOut, false, "cleanup needed the test watchdog");
  });
  for (const op of ["replacement commit", "guarded revert"]) test(`a failed ${op} before the swap keeps the current rollback receipt`, () => {
    const r = makeRoot(), a = tgd(r, "commit", stage(r)), b = tgd(r, "commit", stage(r, { version: "0.2.0" }));
    const block = join(r.dir, "vendor/tinkerglass/.current.new");
    if (op === "replacement commit") {
      mkdirSync(block);
      assert.match(String(tgd(r, "commit", stage(r, { version: "0.3.0" })).error), /swap current/);
      rmSync(block, { recursive: true });
    } else {
      const fail = tgd(withEnv(r, { TG_TEST_REMOUNT_FAIL: "1" }), "revert", String(b.dir), String(b.install_id), String(a.dir));
      assert.equal(fail.swapped, false);
    }
    assert.equal(tgd(r, "status").dir, b.dir);
    assert.equal(installId(r), b.install_id);
    const retry = tgd(r, "commit", stage(r, { version: "0.2.0" }));
    assert.equal(retry.previous, a.dir);
    assert.equal(tgd(r, "revert", String(b.dir), String(retry.install_id), String(a.dir)).current, a.dir);
  });
  test("an identical pending update returns its idle rollback target to the second installer", async () => {
    const r = makeRoot();
    const a = tgd(r, "commit", stage(r)).dir;
    const b = tgd(r, "commit", stage(r, { version: "0.2.0" }));
    const ram = tgd(r, "commit", stage(r, { version: "0.3.0" }), "--ram");
    assert.equal(ram.ok, false, "a RAM try cannot erase the pending real rollback receipt");
    const retry = tgd(r, "commit", stage(r, { version: "0.2.0" }));
    assert.equal(retry.previous, a);
    assert.equal(tgd(r, "revert", String(b.dir), String(b.install_id), String(a)).ok, false);
    writeFileSync(join(r.dir, "ui.mode"), "silent");
    assert.notEqual(await exited(session(r, "start")), 0);
    assert.equal(tgd(r, "revert", String(retry.dir), String(retry.install_id), String(a)).current, a);
  });

  test("boot does not outwait the BACK window on a contended admission lock", async () => {
    const r = makeRoot(), ready = join(r.dir, "locked"), release = join(r.dir, "release");
    installArmed(r);
    for (const f of readdirSync(join(r.dir, CACHE))) unlinkSync(join(r.dir, CACHE, f));
    const holder = spawn("flock", [join(r.dir, "vendor"), "sh", "-c", ': > "$1"; while [ ! -e "$2" ]; do sleep 0.05; done', "sh", ready, release], { stdio: "ignore" });
    let boot: ChildProcess | undefined;
    try {
      await until(() => existsSync(ready));
      boot = session(r, "boot");
      await until(() => boot!.exitCode !== null, 1500);
      assert.equal(boot.exitCode, 0);
      assert.equal(read(r, "ui.log"), "");
      assert.equal(triggerPresent(r), false);
    } finally {
      if (boot?.exitCode === null) { boot.kill(); await exited(boot); }
      writeFileSync(release, ""); await exited(holder);
    }
  });

  test("settle refuses another version's healthy supervisor before retiring or arming", async () => {
    const r = makeRoot(), a = tgd(r, "commit", stage(r));
    const worker = session(r, "start");
    try {
      await until(() => read(r, "data/vendor/tinkerglass/run/session").includes("healthy=1"));
      const b = tgd(r, "commit", stage(r, { version: "0.2.0" }));
      assert.equal(tgd(r, "settle", String(b.dir), String(b.install_id), "arm").ok, false);
      assert.equal(tgd(r, "status").armed, false);
      assert.deepEqual(tgd(r, "status").other_versions, [a.dir]);
    } finally { tgd(r, "stop"); await exited(worker); }
  });

  test("settle does not credit a dead supervisor's report during a session lock probe", async () => {
    const r = makeRoot(), b = tgd(r, "commit", stage(r)), run = join(r.dir, "data/vendor/tinkerglass/run");
    const dead = spawnSync("true").pid, ready = join(r.dir, "locked"), release = join(r.dir, "release");
    writeFileSync(join(run, "session"), `mode=start tgd=${dead} ui=${dead} started=1 healthy=1 dir=${b.dir}\n`);
    const probe = spawn("flock", [join(run, "session.lock"), "sh", "-c", ': > "$1"; while [ ! -e "$2" ]; do sleep 0.05; done', "sh", ready, release], { stdio: "ignore" });
    try {
      await until(() => existsSync(ready));
      assert.equal(tgd(r, "settle", String(b.dir), String(b.install_id), "arm").ok, false);
      assert.equal(tgd(r, "status").armed, false);
    } finally { writeFileSync(release, ""); await exited(probe); }
  });
  test("two same-content commits cannot settle or revert on each other's behalf", async () => {
    const r = makeRoot();
    const a = tgd(r, "commit", stage(r, { version: "0.1.0" }));
    const keep = openSync(join(r.dir, "vendor/tinkerglass", String(a.dir), "index"), "r");
    try {
      const first = tgd(r, "commit", stage(r, { version: "0.2.0" }));
      const latest = tgd(r, "commit", stage(r, { version: "0.2.0" }));
      assert.equal(latest.dir, first.dir);
      assert.notEqual(latest.install_id, first.install_id);
      const args = (c: typeof first) => [String(c.dir), String(c.install_id)];
      assert.equal(tgd(r, "revert", ...args(first), String(a.dir)).ok, false);
      await withHealthy(r, () => {
        assert.equal(tgd(r, "settle", ...args(latest), "disarm").ok, true);
        assert.equal(tgd(r, "settle", ...args(first), "arm").ok, false);
        assert.equal(tgd(r, "status").armed, false);
      });
      assert.equal(tgd(r, "commit", stage(r, { version: "0.2.0" })).previous, null);
    } finally { closeSync(keep); }
  });

  test("a start at admission while uninstall is removing the install leaves no supervisor", async () => {
    const r = makeRoot(), tag = join(r.dir, CACHE, "upgrade_info");
    assert.equal(tgd(r, "commit", stage(r)).ok, true);
    mkdirSync(dirname(tag), { recursive: true });
    assert.equal(spawnSync("mkfifo", [tag]).status, 0);
    const remove = spawn(TGD, ["uninstall"], { env: r.env, stdio: "ignore" });
    let writer: number | undefined, start: ChildProcess | undefined, met = false;
    try {
      await until(() => {
        try { writer = openSync(tag, constants.O_WRONLY | constants.O_NONBLOCK); return true; }
        catch (e) { if ((e as NodeJS.ErrnoException).code !== "ENXIO") throw e; return false; }
      });
      start = session(r, "start");
      met = true;
      const fds = `/proc/${start.pid}/fd`;
      await until(() => read(r, "ui.log").length > 0 || readdirSync(fds).some(fd => {
        try { return readlinkSync(join(fds, fd)) === join(r.dir, "vendor"); }
        catch { return false; }
      }));
      closeSync(writer!); writer = undefined;
      assert.equal(await exited(remove), 0);
      await until(() => start!.exitCode !== null || read(r, "ui.log").length > 0);
      assert.notEqual(start.exitCode, null, "no session survives removal of its lock");
      assert.equal(existsSync(join(r.dir, "data/vendor/tinkerglass/run/session.lock")), false);
    } finally {
      if (writer !== undefined) closeSync(writer);
      await finishUninstall(remove, met);
      if (start && start.exitCode === null) { start.kill(); await exited(start); }
    }
  });
  test("installs, swaps current, leaves /vendor read-only, creates data dirs", () => {
    const r = makeRoot();
    const res = tgd(r, "commit", stage(r));
    assert.equal(res.ok, true, JSON.stringify(res));
    const cur = readlinkSync(join(r.dir, "vendor/tinkerglass/current"));
    assert.match(cur, /^v0\.1\.0-[0-9a-f]{8}$/);
    assert.equal(read(r, `vendor/tinkerglass/${cur}/mods/demo/demo.so`), "demo 1");
    assert.ok(vendorRo(r));
    for (const d of ["config", "data/demo", "state", "log", "run/display", "run/demo"])
      assert.ok(existsSync(join(r.dir, "data/vendor/tinkerglass", d)), d);
    assert.match(read(r, "data/vendor/tinkerglass/state/build"), /10\.00\.67\.17\|test-build/);
    assert.ok(existsSync(join(r.dir, "vendor/tinkerglass/boot.rc")), "the boot rc is part of every version");
    assert.ok(!existsSync(join(r.dir, "data/vendor/tinkerglass/stage")), "stage removed");
    const s = tgd(r, "status");
    assert.equal(s.installed, true);
    assert.equal(s.version, "0.1.0");
    assert.equal(s.vendor_ro, true);
  });

  test("refuses a staged file with the wrong hash and changes nothing", () => {
    const r = makeRoot();
    const res = tgd(r, "commit", stage(r, { corrupt: "mods/demo/demo.so" }));
    assert.equal(res.ok, false);
    assert.match(String(res.error), /hash mismatch/);
    assert.ok(!existsSync(join(r.dir, "vendor/tinkerglass")));
    assert.ok(vendorRo(r));
  });

  test("refuses path traversal and unknown records", () => {
    const r = makeRoot();
    let res = tgd(r, "commit", stage(r, { extra: ["file ../etc/x 0644 file " + "a".repeat(64) + " 1"] }));
    assert.equal(res.ok, false);
    assert.match(String(res.error), /bad path/);
    res = tgd(r, "commit", stage(r, { extra: ["exec rm -rf /"] }));
    assert.equal(res.ok, false);
    assert.match(String(res.error), /unknown record/);
    assert.ok(!existsSync(join(r.dir, "vendor/tinkerglass")));
  });

  test("fails cleanly when /vendor can't be remounted", () => {
    const r = makeRoot();
    const res = tgd(r, "commit", stage(r));
    assert.equal(res.ok, true);
    const before = readlinkSync(join(r.dir, "vendor/tinkerglass/current"));
    const p = spawnSync(TGD, ["commit", stage(r, { version: "0.2.0" })], {
      env: { ...r.env, TG_TEST_REMOUNT_FAIL: "1" }, encoding: "utf8",
    });
    assert.match(p.stdout, /"ok":false/);
    assert.equal(readlinkSync(join(r.dir, "vendor/tinkerglass/current")), before);
  });

  test("keeps the previous version until finalize; rollback swaps back", () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r, { version: "0.1.0" }));
    const v1 = readlinkSync(join(r.dir, "vendor/tinkerglass/current"));
    const res = tgd(r, "commit", stage(r, { version: "0.2.0" }));
    assert.equal(res.previous, v1);
    const v2 = readlinkSync(join(r.dir, "vendor/tinkerglass/current"));
    assert.deepEqual(tgd(r, "status").other_versions, [v1]);
    const rb = tgd(r, "rollback");
    assert.equal(rb.ok, true);
    assert.equal(readlinkSync(join(r.dir, "vendor/tinkerglass/current")), v1);
    assert.ok(retired(r, v2), "the replaced version leaves its name, its files stay linked");
    tgd(r, "commit", stage(r, { version: "0.3.0" }));
    assert.equal(tgd(r, "finalize").ok, true);
    assert.deepEqual(tgd(r, "status").other_versions, []);
    assert.ok(retired(r, v1) && retired(r, v2));
    assert.equal(tgd(rebooted(r), "finalize").ok, true);
    assert.deepEqual(vendorEntries(r), ["boot.rc", "current", String(readlinkSync(join(r.dir, "vendor/tinkerglass/current")))],
      "a later boot deletes what an earlier one retired");
    assert.ok(vendorRo(r));
  });

  test("revert: refused unless `from` is current; when the swap is done, it says so even if /vendor stays writable", () => {
    const r = makeRoot();
    const a = tgd(r, "commit", stage(r, { version: "0.1.0" })).dir;
    const b = tgd(r, "commit", stage(r, { version: "0.2.0" })).dir;
    const stale = tgd(r, "revert", String(a), installId(r), String(b));
    assert.equal(stale.ok, false);
    assert.match(String(stale.error), /a later install replaced it/);
    writeFileSync(join(r.dir, "mounts/ro-fail"), "");
    const res = tgd(r, "revert", String(b), installId(r), String(a));
    assert.deepEqual([res.ok, res.swapped, res.current], [false, true, a]);
    assert.match(String(res.error), /rolled back, but \/vendor is NOT read-only/);
  });

  test("finalize keeps the switched session's executable linked until it stops", async t => {
    const base = leaseBase();
    if (!base) return t.skip(leasePrerequisite);
    const r = makeRoot(base), run = "data/vendor/tinkerglass/run", binaries = { "bin/tgd": readFileSync(TGD) };
    const first = tgd(r, "commit", stage(r, { binaries }));
    const exe = join(r.dir, "vendor/tinkerglass", String(first.dir), "bin/tgd");
    const info = () => read(r, `${run}/session`);
    assert.equal(spawnSync(exe, ["start", "--detach"], { env: r.env }).status, 0);
    try {
      await until(() => info().includes("healthy=1"));
      const before = info(), procExe = `/proc/${/tgd=(\d+)/.exec(before)![1]}/exe`;
      const next = tgd(r, "commit", stage(r, { version: "0.2.0", binaries }));
      assert.equal(next.previous, first.dir);
      assert.equal(tgd(r, "revert", String(first.dir), String(first.install_id), String(next.dir)).ok, false);
      assert.equal(info(), before, "a refused revert leaves the session running");
      writeFileSync(join(r.dir, run, "switch.req"), "switch\n");
      await until(() => read(r, "ui.log").includes(`${next.dir}/lib/loader.so`) && info() !== before && info().includes("healthy=1"));
      assert.equal(tgd(r, "finalize").ok, true);
      assert.equal(readlinkSync(procExe), exe);   // not "(deleted)" nor renamed, even though current changed
      assert.deepEqual(tgd(r, "status").other_versions, [first.dir]);
      assert.ok(vendorRo(r));
    } finally { assert.equal(tgd(r, "stop").ok, true); }
    assert.equal(tgd(r, "finalize").ok, true);
    assert.ok(!existsSync(exe) && retired(r, first.dir));
    assert.ok(vendorRo(r));
  });

  test("a mapping alone pins a version without making the next install roll back to it", async t => {
    const base = leaseBase();
    if (!base) return t.skip(leasePrerequisite);
    const r = makeRoot(base), so = join(BIN_DIR, "pin.so");
    assert.equal(spawnSync("cc", ["-shared", "-fPIC", "-x", "c", "/dev/null", "-o", so]).status, 0);
    const a = tgd(r, "commit", stage(r, { binaries: { "lib/loader.so": readFileSync(so) } })).dir;
    const mapped = join(r.dir, "vendor/tinkerglass", String(a), "lib/loader.so");
    const holder = spawn("sleep", ["60"], { env: { ...process.env, LD_PRELOAD: mapped }, stdio: "ignore" });
    try {
      const maps = () => readFileSync(`/proc/${holder.pid}/maps`, "utf8");
      await until(() => maps().includes(mapped));
      const b = tgd(r, "commit", stage(r, { version: "0.2.0" })).dir;
      const c = tgd(r, "commit", stage(r, { version: "0.3.0" })).dir;
      assert.deepEqual(tgd(r, "revert", String(c), installId(r), String(b)), { ok: true, swapped: true, current: b });
      assert.deepEqual(tgd(r, "status").other_versions, [a]);
      assert.ok(maps().includes(mapped + "\n"));
      assert.ok(vendorRo(r));
    } finally { holder.kill(); await exited(holder); }
    assert.equal(tgd(r, "finalize").ok, true);
    assert.ok(!existsSync(mapped) && retired(r, a));
    assert.ok(vendorRo(r));
  });

  test("low space: only versions an earlier boot retired are reclaimed, a pending rollback target stays", () => {
    const r = makeRoot(), pad = { binaries: { menu: Buffer.alloc(200_000) } };
    const small = withEnv(r, { TG_TEST_VENDOR_BYTES: String(4 * 1024 * 1024 + 500_000) });
    const a = tgd(small, "commit", stage(r, { version: "0.1.0", ...pad })).dir;
    const b = tgd(small, "commit", stage(r, { version: "0.2.0", ...pad })).dir;
    // no finalize: the host lost the goggles during the health check
    const full = tgd(small, "commit", stage(r, { version: "0.3.0", ...pad }));
    assert.equal(full.ok, false);
    assert.match(String(full.error), /not enough space/);
    assert.deepEqual(tgd(r, "revert", String(b), installId(r), String(a)), { ok: true, swapped: true, current: a });
    assert.equal(tgd(small, "commit", stage(r, { version: "0.3.0", ...pad })).ok, false, "retired in this boot: kept");
    assert.ok(retired(r, b));
    const c = tgd(rebooted(small), "commit", stage(r, { version: "0.3.0", ...pad }));
    assert.equal(c.ok, true, JSON.stringify(c));
    assert.ok(!retired(r, b));
    assert.ok(vendorRo(r));
  });

  test("low space under a RAM try: what an earlier boot retired on /vendor is reclaimed from below it", () => {
    const r = makeRoot(), pad = { binaries: { menu: Buffer.alloc(200_000) } };
    const small = withEnv(r, { TG_TEST_VENDOR_BYTES: String(4 * 1024 * 1024 + 500_000) });
    const a = tgd(small, "commit", stage(r, { version: "0.1.0", ...pad })).dir;
    tgd(small, "commit", stage(r, { version: "0.2.0", ...pad }));
    assert.equal(tgd(small, "finalize").ok, true);
    assert.ok(retired(r, a));
    const later = rebooted(small);
    assert.equal(tgd(later, "commit", stage(r, { version: "0.9.0", ...pad }), "--ram").ok, true);
    assert.ok(!retired(r, a), "hidden under the RAM try");
    const c = tgd(later, "commit", stage(r, { version: "0.3.0", ...pad }));
    assert.equal(c.ok, true, JSON.stringify(c));
    assert.equal(c.ram, false);
    assert.ok(!vendorEntries(r).some((e) => e.startsWith(".retired-")));
    assert.ok(vendorRo(r));
  });

  test("commands that change the install wait for each other", async () => {
    const r = makeRoot(), locked = join(r.dir, "locked"), release = join(r.dir, "release");
    tgd(r, "commit", stage(r));
    const holder = spawn("flock", [join(r.dir, "vendor"), "sh", "-c", ': > "$1"; while [ ! -e "$2" ]; do sleep 0.05; done', "sh", locked, release], { stdio: "ignore" });
    try {
      await until(() => existsSync(locked));
      const before = remounts(r);
      const fin = spawn(TGD, ["finalize"], { env: r.env, stdio: ["ignore", "pipe", "ignore"] });
      let outp = "";
      fin.stdout!.on("data", (b: Buffer) => { outp += b; });
      await sleep(500);
      assert.equal(fin.exitCode, null, "finalize waits for the lock");
      assert.equal(remounts(r), before, "and has not touched /vendor");
      writeFileSync(release, "");
      assert.equal(await exited(fin), 0);
      assert.match(outp, /"ok":true/);
    } finally { writeFileSync(release, ""); await exited(holder); }
  });

  test("a vendor root that is a symlink: nothing behind it is touched", () => {
    const r = makeRoot(), outside = join(r.dir, "outside");
    mkdirSync(join(outside, "v9.9.9-dead"), { recursive: true });
    writeFileSync(join(outside, "boot.rc"), "x");
    symlinkSync(outside, join(r.dir, "vendor/tinkerglass"));
    assert.equal(tgd(r, "finalize").ok, false);
    assert.equal(tgd(r, "uninstall").ok, false);
    assert.equal(tgd(r, "commit", stage(r)).ok, false);
    assert.deepEqual(readdirSync(outside).sort(), ["boot.rc", "v9.9.9-dead"]);
    assert.ok(vendorRo(r));
  });

  test("an unreadable current fails closed: nothing is retired", () => {
    const r = makeRoot();
    const a = tgd(r, "commit", stage(r, { version: "0.1.0" })).dir;
    const b = tgd(r, "commit", stage(r, { version: "0.2.0" })).dir;
    const cur = join(r.dir, "vendor/tinkerglass/current");
    const id = installId(r);
    for (const bad of [() => writeFileSync(cur, "not a symlink"), () => symlinkSync(`${b}/`, cur)]) {
      unlinkSync(cur);
      bad();
      assert.equal(tgd(r, "finalize").ok, false);
      assert.equal(tgd(r, "commit", stage(r, { version: "0.3.0" })).ok, false);
      assert.equal(tgd(r, "revert", String(b), id, String(a)).ok, false);
      assert.ok(existsSync(join(r.dir, "vendor/tinkerglass", String(a))) && existsSync(join(r.dir, "vendor/tinkerglass", String(b))));
    }
  });

  test("rollback with operands of an older syntax is refused, not done unguarded", () => {
    const r = makeRoot();
    const a = tgd(r, "commit", stage(r, { version: "0.1.0" })).dir;
    const b = tgd(r, "commit", stage(r, { version: "0.2.0" })).dir;
    const p = spawnSync(TGD, ["rollback", String(a), String(b)], { env: r.env, encoding: "utf8" });
    assert.equal(p.status, 2);
    assert.equal(readlinkSync(join(r.dir, "vendor/tinkerglass/current")), b);
  });

  test("settle: bound to the install that asks, boot start included; a cleanup failure is a warning", async () => {
    const r = makeRoot();
    const a = tgd(r, "commit", stage(r, { version: "0.1.0" })).dir;
    const b = tgd(r, "commit", stage(r, { version: "0.2.0" })).dir;
    const stale = tgd(r, "settle", String(a), installId(r), "arm");
    assert.match(String(stale.error), /a later install replaced it/);
    assert.equal(tgd(r, "status").armed, false, "boot start untouched");
    await withHealthy(r, () => {
      const noBoot = tgd(withEnv(r, { TG_TEST_BOOT_ID: "not-an-id" }), "settle", String(b), installId(r), "arm");
      assert.deepEqual([noBoot.ok, noBoot.cleanup, noBoot.boot], [true, "failed (see the log)", "armed"]);
      assert.ok(existsSync(join(r.dir, "vendor/tinkerglass", String(a))));
      assert.ok(vendorRo(r));
      writeFileSync(join(r.dir, "mounts/ro-fail"), "");
      const ro = tgd(r, "settle", String(b), installId(r), "disarm");
      assert.equal(ro.ok, false);
      assert.match(String(ro.error), /NOT read-only/);
      assert.equal(tgd(r, "status").armed, true, "no boot start change after a hard failure");
    });
  });

  test("revert reports the swap even when the directory could not be synced", () => {
    const r = makeRoot();
    const a = tgd(r, "commit", stage(r, { version: "0.1.0" })).dir;
    const b = tgd(r, "commit", stage(r, { version: "0.2.0" })).dir;
    const res = tgd(withEnv(r, { TG_TEST_FSYNC_FAIL: "1" }), "revert", String(b), installId(r), String(a));
    assert.deepEqual([res.ok, res.swapped, res.current], [false, true, a]);
    assert.match(String(res.error), /not synced/);
    assert.equal(readlinkSync(join(r.dir, "vendor/tinkerglass/current")), a);
  });

  test("retired names: only the exact form from an earlier boot is deleted; a legacy .tmp- tree is retired first", () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r, { version: "0.1.0" }));
    const vroot = join(r.dir, "vendor/tinkerglass");
    const later = rebooted(r), earlier = "e".repeat(32);
    const names = [`.retired-${"F".repeat(32)}-0-v1.0`, `.retired-${earlier}-`, `.retired-${earlier}-00-v1.0`, `.retired-${earlier}-0-x`,
      `.retired-${earlier}-0-v9.9.9-x`, ".tmp-v8.8.8-x"];
    for (const n of names) { mkdirSync(join(vroot, n)); writeFileSync(join(vroot, n, "f"), "x"); }
    assert.equal(tgd(later, "finalize").ok, true);
    const left = vendorEntries(r);
    assert.ok(!left.includes(`.retired-${earlier}-0-v9.9.9-x`), "the canonical earlier one is deleted");
    for (const n of names.slice(0, 4)) assert.ok(left.includes(n), n);
    assert.ok(!left.includes(".tmp-v8.8.8-x") && left.includes(`.retired-${"f".repeat(32)}-0-v8.8.8-x`),
      "an interrupted withdrawal of the older build is retired in this boot, not deleted");
  });

  test("low space with nothing current: orphaned versions are retired, and a restart lets the retry through", () => {
    const r = makeRoot(), pad = { binaries: { menu: Buffer.alloc(200_000) } };
    const small = withEnv(r, { TG_TEST_VENDOR_BYTES: String(4 * 1024 * 1024 + 500_000) });
    tgd(small, "commit", stage(r, { version: "0.1.0", ...pad }));
    const later = rebooted(small);
    const b = tgd(later, "commit", stage(r, { version: "0.2.0", ...pad })).dir;
    unlinkSync(join(r.dir, "vendor/tinkerglass/current"));   // as an older uninstall left a busy version
    const full = tgd(later, "commit", stage(r, { version: "0.3.0", ...pad }));
    assert.equal(full.ok, false);
    assert.match(String(full.error), /restart the goggles and retry/);
    assert.ok(retired(r, b));
    const c = tgd(withEnv(small, { TG_TEST_BOOT_ID: "d".repeat(32) }), "commit", stage(r, { version: "0.3.0", ...pad }));
    assert.equal(c.ok, true, JSON.stringify(c));
  });

  test("in a RAM try, replaced versions stay until it ends", () => {
    const r = makeRoot();
    const a = tgd(r, "commit", stage(r, { version: "0.1.0" }), "--ram").dir;
    tgd(r, "commit", stage(r, { version: "0.2.0" }), "--ram");
    tgd(r, "commit", stage(r, { version: "0.3.0" }), "--ram");
    assert.ok(retired(r, a));
    assert.equal(tgd(r, "leave-ram").ok, true);
    assert.deepEqual(vendorEntries(r), []);
  });

  test("a full RAM try refuses a new version but takes one it already holds", () => {
    const r = withEnv(makeRoot(), { TG_TEST_RAM_BYTES: "600000" }), pad = { binaries: { menu: Buffer.alloc(200_000) } };
    const a = tgd(r, "commit", stage(r, { version: "0.1.0", ...pad }), "--ram").dir;
    assert.equal(tgd(r, "commit", stage(r, { version: "0.2.0", ...pad }), "--ram").ok, true);
    const full = tgd(r, "commit", stage(r, { version: "0.3.0", ...pad }), "--ram");
    assert.match(String(full.error), /the RAM try is full/);
    const again = tgd(r, "commit", stage(r, { version: "0.1.0", ...pad }), "--ram");
    assert.equal(again.ok, true, JSON.stringify(again));
    assert.equal(again.dir, a);
  });

  test("low space with only an unrecognised retired name: no restart advice", () => {
    const r = makeRoot(), pad = { binaries: { menu: Buffer.alloc(200_000) } };
    const small = withEnv(r, { TG_TEST_VENDOR_BYTES: String(4 * 1024 * 1024 + 500_000) });
    tgd(small, "commit", stage(r, { version: "0.1.0", ...pad }));
    tgd(small, "commit", stage(r, { version: "0.2.0", ...pad }));
    mkdirSync(join(r.dir, "vendor/tinkerglass", `.retired-${"e".repeat(32)}-`));
    const full = tgd(small, "commit", stage(r, { version: "0.3.0", ...pad }));
    assert.match(String(full.error), /not enough space/);
    assert.doesNotMatch(String(full.error), /restart/);
  });

  test("uninstall --purge from the installed tgd works past a broken data dir", () => {
    const r = makeRoot();
    const v = tgd(r, "commit", stage(r, { binaries: { "bin/tgd": readFileSync(TGD) } })).dir;
    const cfg = join(r.dir, "data/vendor/tinkerglass/config");
    rmSync(cfg, { recursive: true });
    writeFileSync(cfg, "not a directory");
    const p = spawnSync(join(r.dir, "vendor/tinkerglass", String(v), "bin/tgd"), ["uninstall", "--purge"], { env: r.env, encoding: "utf8" });
    assert.match(p.stdout, /"ok":true/, p.stdout + p.stderr);
    assert.ok(!existsSync(join(r.dir, "data/vendor/tinkerglass")));
  });

  test("the boot rc is installed at a fixed path; a reinstall keeps it byte-identical", () => {
    const r = makeRoot();
    installArmed(r);
    assert.equal(read(r, "vendor/tinkerglass/boot.rc"), "service tinkerglass_boot /x\n");
    assert.equal(tgd(r, "status").boot_start_installed, true);
    tgd(r, "commit", stage(r, { version: "0.2.0" }));
    assert.equal(read(r, "vendor/tinkerglass/boot.rc"), "service tinkerglass_boot /x\n");
    assert.equal(tgd(r, "status").armed, true, "a reinstall keeps the armed state");
  });

  test("a version without a boot_rc record removes it and disarms", () => {
    const r = makeRoot();
    installArmed(r);
    tgd(r, "commit", stage(r, { version: "0.2.0", rc: false }));
    assert.ok(!existsSync(join(r.dir, "vendor/tinkerglass/boot.rc")));
    assert.equal(tgd(r, "status").armed, false);
    assert.equal(triggerPresent(r), false);
  });

  test("a no-rc commit cannot report success if the armed marker stays", () => {
    const r = makeRoot();
    installArmed(r);
    const marker = join(r.dir, "data/vendor/tinkerglass/state/armed");
    unlinkSync(marker); mkdirSync(marker);
    const res = tgd(r, "commit", stage(r, { version: "0.2.0", rc: false }));
    assert.equal(res.ok, false);
    assert.match(String(res.error), /armed marker/);
    assert.equal(res.install_id, installId(r));
    assert.equal(triggerPresent(r), false);
  });

  test("a stale boot rc after a swap cannot boot a version that declares none", async () => {
    const r = makeRoot();
    installArmed(r);
    const idx = join(r.dir, "vendor/tinkerglass/current/index");
    writeFileSync(idx, readFileSync(idx, "utf8").replace(/^boot_rc .*\n/m, ""));
    const worker = session(r, "boot");
    try {
      await until(() => worker.exitCode !== null || !!read(r, "ui.log"));
      assert.equal(read(r, "ui.log"), "");
      assert.equal(triggerPresent(r), false);
    } finally { if (worker.exitCode === null) worker.kill(); await exited(worker); }
  });

  test("tgd never touches /vendor/etc/init", () => {
    const r = makeRoot();
    mkdirSync(join(r.dir, "vendor/etc/init"), { recursive: true });
    installArmed(r);
    assert.equal(tgd(r, "uninstall").ok, true);
    assert.deepEqual(readdirSync(join(r.dir, "vendor/etc/init")), []);
  });

  test("usb switch: refused while the mode is off, a no-op when it is active", () => {
    const r = makeRoot();
    mkdirSync(join(r.dir, "data/vendor/tinkerglass/state"), { recursive: true });
    assert.equal(tgd(r, "usb", "off").enabled, false);
    const off = tgd(r, "usb", "switch");
    assert.equal(off.ok, false);
    assert.match(String(off.error), /USB mode is off/);
    assert.equal(tgd(r, "usb", "on").enabled, true);
    mkdirSync(join(r.dir, "props"), { recursive: true });
    writeFileSync(join(r.dir, "props/sys.usb.state"), "tinkerglass");
    const udc = join(r.dir, "sys/kernel/config/usb_gadget/g1/UDC");
    mkdirSync(dirname(udc), { recursive: true });
    writeFileSync(udc, "musb-hdrc.0\n");
    const on = tgd(r, "usb", "switch");
    assert.deepEqual([on.ok, on.switching, on.active], [true, false, true]);
  });

  test("arm needs the boot rc installed", () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r, { rc: false }));
    const res = tgd(r, "arm");
    assert.equal(res.ok, false);
    assert.match(String(res.error), /not installed/);
  });

  test("arm plants both trigger files, disarm removes them and keeps other tags", () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r));
    mkdirSync(join(r.dir, CACHE), { recursive: true });
    writeFileSync(join(r.dir, CACHE, "upgrade_info"), "upgrade_tag:someone_else\nvalue:1\n");
    assert.equal(tgd(r, "arm").ok, true);
    const t = triggerFiles(r);
    assert.match(t.tag, /^upgrade_tag:someone_else\nvalue:1\n/m, "the foreign tag is kept first");
    const len = Buffer.byteLength(t.block);
    assert.match(t.tag, new RegExp(`upgrade_tag:client_saved_cmd_size\\nvalue:0x${len.toString(16)}\\n`));
    assert.match(t.block, /setprop dji\.tinkerglass\.boot 1/);
    assert.match(t.block, /upgrade_test/);
    assert.ok(len < 4096);
    assert.equal(triggerPresent(r), true);
    assert.equal(tgd(r, "disarm").ok, true);
    assert.equal(triggerFiles(r).tag, "upgrade_tag:someone_else\nvalue:1\n");
    assert.equal(triggerFiles(r).block, "");
    assert.equal(tgd(r, "status").armed, false);
  });

  test("arming twice does not duplicate the tag", () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r));
    assert.equal(tgd(r, "arm").ok, true);
    assert.equal(tgd(r, "arm").ok, true);
    assert.equal(triggerFiles(r).tag.match(/upgrade_tag:client_saved_cmd_size/g)?.length, 1);
  });

  test("arm refuses while the kill switch is on, and needs a real install", () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r));
    assert.equal(tgd(r, "safe", "on").ok, true);
    const res = tgd(r, "arm");
    assert.equal(res.ok, false);
    assert.match(String(res.error), /kill switch/);
    assert.equal(tgd(r, "safe", "off").ok, true);
    tgd(r, "commit", stage(r, { version: "0.2.0" }), "--ram");
    const ram = tgd(r, "arm");
    assert.equal(ram.ok, false);
    assert.match(String(ram.error), /RAM/);
  });

  test("uninstall removes /vendor files and state, keeps config and data", () => {
    const r = makeRoot();
    installArmed(r);
    writeFileSync(join(r.dir, "data/vendor/tinkerglass/config/demo.conf"), "x=1\n");
    const res = tgd(r, "uninstall");
    assert.equal(res.ok, true);
    assert.equal(res.left, 1);
    assert.deepEqual(vendorEntries(r).map((e) => e.replace(/[0-9a-f]{32}/, "B").replace(/-v0\.1\.0-.*/, "")), [".retired-B-0"],
      "the version that ran this boot stays, inert: no current, no boot rc");
    assert.equal(triggerFiles(r).tag + triggerFiles(r).block, "", "no trigger left for the next boot");
    assert.ok(!existsSync(join(r.dir, "data/vendor/tinkerglass/state")));
    assert.equal(read(r, "data/vendor/tinkerglass/config/demo.conf"), "x=1\n");
    assert.ok(vendorRo(r));
    assert.equal(tgd(rebooted(r), "uninstall", "--purge").left, 0);
    assert.ok(!existsSync(join(r.dir, "vendor/tinkerglass")), "a later boot's uninstall removes the rest");
    assert.ok(!existsSync(join(r.dir, "data/vendor/tinkerglass")));
  });
});

// ---- boot and sessions ---------------------------------------------------------

describe("config", () => {
  const SETTINGS = ["tinkerglass-settings\t1", "mod\tdemo\tDemo", "enum\tdemo\tcolour\tteal\tColour\tteal|amber", "live\tdemo\tcolour",
    "int\tdemo\tlevel\t5\tLevel\t0|9|1", "bool\tdemo\ton\t1\tOn"].join("\n") + "\n";
  const withSettings = (r: Root) => {
    const files: StageFile[] = [
      { path: "bin/tgd", data: "tgd-binary", mode: "0755", label: "exec" },
      { path: "lib/loader.so", data: "loader", label: "lib" },
      { path: "core/display.so", data: "display", label: "lib" },
      { path: "mods/demo/demo.so", data: "demo", label: "lib" },
      { path: "boot.rc", data: "service tinkerglass_boot /x\n", label: "file" },
      { path: "menu", data: "", label: "file" },
      { path: "settings", data: SETTINGS, label: "file" },
    ];
    assert.equal(tgd(r, "commit", stage(r, { files })).ok, true);
  };

  test("get: the schema's defaults; set: checked, merged, atomic; says when a reload is needed", () => {
    const r = makeRoot();
    withSettings(r);
    assert.deepEqual(tgd(r, "config", "get", "demo").config, { colour: "teal", level: "5", on: "1" });
    const conf = join(r.dir, "data/vendor/tinkerglass/config/demo.conf");
    writeFileSync(conf, "kept=yes\n");
    let res = tgd(r, "config", "set", "demo", "colour=amber");
    assert.deepEqual([res.ok, res.reload], [true, false], "a live setting");
    res = tgd(r, "config", "set", "demo", "level=42", "on=off");
    assert.deepEqual([res.ok, res.reload], [true, true]);
    assert.deepEqual(res.config, { colour: "amber", level: "9", on: "0" }, "clamped, bool words understood");
    assert.equal(readFileSync(conf, "utf8"), "kept=yes\ncolour=amber\nlevel=9\non=0\n");
    writeFileSync(conf, "colour=purple\nlevel=x\n");
    assert.deepEqual(tgd(r, "config", "get", "demo").config, { colour: "teal", level: "5", on: "1" }, "bad stored values read as the defaults");
    res = tgd(r, "config", "set", "demo", "ghost=1");
    assert.equal(res.ok, false);
    assert.match(String(res.error), /no setting "ghost"/);
    assert.equal(tgd(r, "config", "set", "demo", "novalue").ok, false);
  });
});

describe("boot", () => {
  test("does nothing unless armed", async () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r));
    const code = await exited(session(r, "boot"));
    assert.equal(code, 0);
    assert.equal(ctl(r), "");
    assert.equal(read(r, "ui.log"), "");
  });

  test("a trigger left over from a previous arm is removed when not armed", async () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r));
    assert.equal(tgd(r, "arm").ok, true);
    rmSync(join(r.dir, "data/vendor/tinkerglass/state/armed"));   // state lost, trigger still there
    assert.equal(triggerPresent(r), true);
    await exited(session(r, "boot"));
    assert.equal(triggerFiles(r).tag, "");
    assert.equal(triggerFiles(r).block, "");
    assert.equal(ctl(r), "", "stock UI untouched");
  });

  test("the next boot's trigger is back right away, not after the bypass window", async () => {
    const r = makeRoot();
    installArmed(r);
    rmSync(join(r.dir, CACHE, "UP_INFO_BLK_UP_TEST_SAVED_CMD"));   // the stock reader consumed it
    writeFileSync(join(r.dir, CACHE, "upgrade_info"), "");
    r.env.TG_TEST_BYPASS_MS = "3000";
    const t0 = Date.now();
    const c = session(r, "boot");
    try {
      await until(() => triggerPresent(r), 2500);
      assert.ok(Date.now() - t0 < 2500, "planted before the 3 s bypass window ended");
    } finally {
      c.kill("SIGTERM");
      await exited(c);
    }
  });

  test("a saved command of DJI's is never overwritten or removed", async () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r));
    const tag = "upgrade_tag:client_saved_cmd_size\nvalue:0x1e\n", block = "upgrade_test -t loop --count 3\n";
    mkdirSync(join(r.dir, CACHE), { recursive: true });
    writeFileSync(join(r.dir, CACHE, "upgrade_info"), tag);
    writeFileSync(join(r.dir, CACHE, "UP_INFO_BLK_UP_TEST_SAVED_CMD"), block);
    const arm = tgd(r, "arm");
    assert.equal(arm.ok, false);
    assert.match(String(arm.error), /DJI has a saved command pending/);
    assert.equal(tgd(r, "status").armed, false);
    assert.equal(tgd(r, "disarm").ok, true);
    assert.deepEqual(triggerFiles(r), { tag, block }, "arm and disarm left it byte for byte");
    // armed earlier, DJI's command appears later: the boot yields, nothing is planted over it
    writeFileSync(join(r.dir, "data/vendor/tinkerglass/state/armed"), "armed\n");
    writeFileSync(join(r.dir, "data/vendor/tinkerglass/state/attempts"), "0\n");
    writeFileSync(join(r.dir, "ui.mode"), "crash");          // the session ends by itself
    await exited(session(r, "boot"));
    assert.deepEqual(triggerFiles(r), { tag, block });
    assert.match(read(r, "data/vendor/tinkerglass/log/tinkerglass.log"), /not ours is pending/);
  });

  test("our trigger from an older version is replaced, not taken for DJI's", () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r));
    const old = "/system/bin/setprop ctl.loadrc /vendor/tinkerglass/boot.rc; /system/bin/sleep 2; /system/bin/setprop dji.tinkerglass.boot 1; : upgrade_test";
    mkdirSync(join(r.dir, CACHE), { recursive: true });
    writeFileSync(join(r.dir, CACHE, "upgrade_info"), `upgrade_tag:client_saved_cmd_size\nvalue:0x${old.length.toString(16)}\n`);
    writeFileSync(join(r.dir, CACHE, "UP_INFO_BLK_UP_TEST_SAVED_CMD"), old);
    assert.equal(tgd(r, "arm").ok, true);
    assert.ok(!triggerFiles(r).block.includes("sleep"), "the current payload replaced it");
    assert.equal(triggerPresent(r), true);
  });

  test("a tag line cut off at the end of the file is replaced, not duplicated", () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r));
    mkdirSync(join(r.dir, CACHE), { recursive: true });
    writeFileSync(join(r.dir, CACHE, "upgrade_info"), "upgrade_tag:someone_else\nvalue:1\nupgrade_tag:client_saved_cmd_size");
    assert.equal(tgd(r, "arm").ok, true);
    const t = triggerFiles(r).tag;
    assert.equal(t.match(/upgrade_tag:client_saved_cmd_size/g)?.length, 1);
    assert.match(t, /^upgrade_tag:someone_else\nvalue:1\nupgrade_tag:client_saved_cmd_size\nvalue:0x[0-9a-f]+\n$/);
    assert.equal(triggerPresent(r), true);
  });

  test("a charger boot leaves the stock UI alone and keeps the trigger", async () => {
    const r = makeRoot();
    installArmed(r);
    writeFileSync(join(r.dir, "sys/devices/platform/soc/soc:bootmode/bootmode"), "1\n");
    await exited(session(r, "boot"));
    assert.equal(ctl(r), "");
    assert.equal(read(r, "ui.log"), "");
    assert.equal(read(r, "data/vendor/tinkerglass/state/attempts").trim(), "0", "a charger boot is not an attempt");
    assert.equal(triggerPresent(r), true, "the next normal boot still starts us");
    assert.match(read(r, "data/vendor/tinkerglass/state/last_boot"), /not a normal boot/);
  });

  test("the kill switch keeps the trigger: the next boot proves the handoff and cleans it", async () => {
    const r = makeRoot();
    installArmed(r);
    assert.equal(tgd(r, "safe", "on").ok, true);
    assert.equal(triggerPresent(r), true, "still planted, so the next boot can prove the chain");
    await exited(session(r, "boot"));
    assert.equal(ctl(r), "", "no UI work at all");
    assert.equal(read(r, "ui.log"), "");
    assert.equal(triggerPresent(r), false, "tgd boot removed it on the way out");
    assert.match(read(r, "data/vendor/tinkerglass/log/tinkerglass.log"), /boot: started in host/);
    assert.equal(tgd(r, "safe", "off").ok, true);
    assert.equal(triggerPresent(r), true, "safe off re-plants for the next boot");
  });

  test("an aging boot is skipped the same way", async () => {
    const r = makeRoot();
    installArmed(r);
    mkdirSync(join(r.dir, "data/dji/amt"), { recursive: true });
    writeFileSync(join(r.dir, "data/dji/amt/state"), "aging_test\n");
    await exited(session(r, "boot"));
    assert.equal(ctl(r), "");
    assert.equal(triggerPresent(r), true);
    assert.match(read(r, "data/vendor/tinkerglass/state/last_boot"), /aging mode/);
  });

  test("an unreadable bootmode keeps the platform out and retries next boot", async () => {
    const r = makeRoot();
    installArmed(r);
    rmSync(join(r.dir, "sys/devices/platform/soc/soc:bootmode/bootmode"));
    await exited(session(r, "boot"));
    assert.equal(ctl(r), "");
    assert.equal(triggerPresent(r), true);
  });

  test("the trigger is planted before the UI starts and survives a crash", async () => {
    const r = makeRoot();
    installArmed(r);
    writeFileSync(join(r.dir, "ui.mode"), "crash");
    await exited(session(r, "boot"));
    assert.equal(triggerPresent(r), true);
  });

  test("a damaged block is repaired before the UI starts", async () => {
    const r = makeRoot();
    installArmed(r);
    writeFileSync(join(r.dir, CACHE, "UP_INFO_BLK_UP_TEST_SAVED_CMD"), "short");
    assert.equal(triggerPresent(r), false);
    r.env.TG_TEST_HEALTH_MS = "300";
    const c = session(r, "boot");
    try {
      await until(() => triggerPresent(r));
      assert.equal(tgd(r, "stop").ok, true);
    } finally {
      c.kill("SIGTERM");
      await exited(c);
    }
  });

  test("healthy boot: stock stopped, loader first in LD_PRELOAD, attempts reset, stop restores stock", async () => {
    const r = makeRoot();
    installArmed(r);
    const c = session(r, "boot");
    await until(() => read(r, "data/vendor/tinkerglass/state/last_boot").includes("ok"));
    assert.equal(read(r, "data/vendor/tinkerglass/state/attempts").trim(), "0");
    assert.match(ctl(r), /^ctl\.stop dji_glasses/);
    const start = read(r, "ui.log").split("\n")[0];
    assert.match(start, /preload=[^:]*\/lib\/loader\.so:[^:]*\/core\/display\.so:[^:]*\/mods\/demo\/demo\.so expect=2/);
    const s = tgd(r, "status") as unknown as { session: { running: boolean } };
    assert.equal(s.session.running, true);
    assert.equal(tgd(r, "stop").ok, true);
    assert.equal(await exited(c), 0);
    assert.match(read(r, "ui.log"), /stop pid=/);
    assert.match(ctl(r), /ctl\.start dji_glasses\n$/);
  });

  test("a healthy boot stays counted until it has been stable", async () => {
    const r = makeRoot();
    installArmed(r);
    r.env.TG_TEST_BOOT_STABLE_MS = "60000";
    const c = session(r, "boot");
    try {
      await until(() => read(r, "data/vendor/tinkerglass/state/last_boot").includes("not yet stable"));
      assert.equal(read(r, "data/vendor/tinkerglass/state/attempts").trim(), "1",
        "a panic now (no code of ours runs) must still count on the next boot");
    } finally {
      tgd(r, "stop");
      await exited(c);
    }
    assert.equal(read(r, "data/vendor/tinkerglass/state/attempts").trim(), "0", "a host's stop is not a failed start");
    assert.match(read(r, "data/vendor/tinkerglass/state/last_boot"), /stopped from a host/);
  });

  test("a host's stop before the boot is healthy resolves the attempt too", async () => {
    const r = makeRoot();
    installArmed(r);
    r.env.TG_TEST_HEALTH_MS = "60000";
    const c = session(r, "boot");
    await until(() => read(r, "ui.log").includes("start"));
    assert.equal(read(r, "data/vendor/tinkerglass/state/attempts").trim(), "1");
    tgd(r, "stop");
    await exited(c);
    assert.equal(read(r, "data/vendor/tinkerglass/state/attempts").trim(), "0");
  });

  test("an orderly shutdown (SIGTERM) after a healthy start resolves the attempt", async () => {
    const r = makeRoot();
    installArmed(r);
    r.env.TG_TEST_BOOT_STABLE_MS = "60000";
    const c = session(r, "boot");
    try {
      await until(() => read(r, "data/vendor/tinkerglass/state/last_boot").includes("not yet stable"));
    } finally {
      c.kill("SIGTERM");
      await exited(c);
    }
    assert.equal(read(r, "data/vendor/tinkerglass/state/attempts").trim(), "0");
    assert.match(read(r, "data/vendor/tinkerglass/state/last_boot"), /shut down before the stable period/);
  });

  test("a boot past every gate makes SELinux permissive: one byte, at the address with the signature", async () => {
    const r = makeRoot();
    installArmed(r);
    fakeMem(r.dir, { [MEM_A]: 0x12345678, [MEM_B]: 0x01000100 });
    const c = session(r, "boot");
    try {
      await until(() => read(r, "ui.log").includes("start"));
    } finally {
      tgd(r, "stop");
      await exited(c);
    }
    assert.equal(memWord(r, MEM_B), 0x01000000, "the enforce byte (offset 1) cleared");
    assert.equal(memWord(r, MEM_A), 0x12345678, "no signature: never written");
    const log = read(r, "data/vendor/tinkerglass/log/tinkerglass.log");
    assert.match(log, /boot: SELinux permissive \(selinux_state at 0x17e6888\)/);
    assert.ok(log.indexOf("SELinux permissive") < log.indexOf("starting dji_glasses"), "before the modded session");
  });

  test("a failed switch (no address with the signature, no /dev/mem): no session, stock UI, a failed start", async () => {
    for (const [mem, why] of [[true, /no known selinux_state address matched/], [false, /cannot open \/dev\/mem/]] as const) {
      const r = makeRoot();
      installArmed(r);
      if (mem) fakeMem(r.dir, { [MEM_A]: 0x01000101, [MEM_B]: 0 });
      else rmSync(join(r.dir, "dev/mem"));
      assert.equal(await exited(session(r, "boot")), 0);
      if (mem) assert.deepEqual([memWord(r, MEM_A), memWord(r, MEM_B)], [0x01000101, 0], "nothing written");
      assert.equal(read(r, "ui.log"), "", "no modded UI");
      assert.doesNotMatch(ctl(r), /ctl\.stop dji_glasses/, "the stock UI was never stopped");
      assert.equal(read(r, "data/vendor/tinkerglass/state/attempts").trim(), "1", "counted like any failed start");
      assert.match(read(r, "data/vendor/tinkerglass/state/last_boot"), /skipped: SELinux switch failed/);
      assert.equal(triggerPresent(r), true, "the next boot tries again");
      const log = read(r, "data/vendor/tinkerglass/log/tinkerglass.log");
      assert.match(log, why);
      assert.match(log, /boot: SELinux switch failed, stock UI/);
    }
  });

  test("a bypassed, skipped or manual start never writes kernel memory", async () => {
    const r = makeRoot();
    installArmed(r);
    fakeMem(r.dir, { [MEM_B]: 0x01000100 });
    r.env.TG_TEST_KEY_HELD = "158";
    await exited(session(r, "boot"));
    delete r.env.TG_TEST_KEY_HELD;
    writeFileSync(join(r.dir, "sys/devices/platform/soc/soc:bootmode/bootmode"), "1\n");   // a charger boot
    await exited(session(r, "boot"));
    writeFileSync(join(r.dir, "sys/devices/platform/soc/soc:bootmode/bootmode"), "0\n");
    const c = session(r, "start");
    try {
      await until(() => read(r, "ui.log").includes("start"));
    } finally {
      tgd(r, "stop");
      await exited(c);
    }
    assert.equal(memWord(r, MEM_B), 0x01000100, "still enforcing");
    assert.doesNotMatch(read(r, "data/vendor/tinkerglass/log/tinkerglass.log"), /SELinux/);
  });

  test("bypass key held: stock UI untouched", async () => {
    const r = makeRoot();
    installArmed(r);
    r.env.TG_TEST_KEY_HELD = "158";
    await exited(session(r, "boot"));
    assert.equal(ctl(r), "");
    assert.match(read(r, "data/vendor/tinkerglass/state/last_boot"), /bypassed/);
    assert.equal(triggerPresent(r), true, "one boot only: the next one starts us");
  });

  test("firmware build changed since install: skipped", async () => {
    const r = makeRoot();
    installArmed(r);
    writeFileSync(join(r.dir, "props/ro.build.display.id"), "new-build");
    await exited(session(r, "boot"));
    assert.equal(ctl(r), "");
    assert.match(read(r, "data/vendor/tinkerglass/state/last_boot"), /build changed/);
    assert.equal(triggerPresent(r), false, "a firmware update invalidates the arm");
  });

  test("two starts that never got healthy pause boot start; missing counter means paused", async () => {
    const r = makeRoot();
    installArmed(r);
    writeFileSync(join(r.dir, "ui.mode"), "silent");
    for (let i = 0; i < 2; i++) await exited(session(r, "boot"));
    assert.equal(read(r, "data/vendor/tinkerglass/state/attempts").trim(), "2");
    assert.match(read(r, "data/vendor/tinkerglass/state/last_boot"), /paused until/);
    assert.equal(triggerPresent(r), false, "the ladder removes the trigger");
    const uiStarts = read(r, "ui.log").split("\n").filter((l) => l.startsWith("start")).length;
    await exited(session(r, "boot"));
    assert.match(read(r, "data/vendor/tinkerglass/state/last_boot"), /paused/);
    assert.equal(read(r, "ui.log").split("\n").filter((l) => l.startsWith("start")).length, uiStarts);
    rmSync(join(r.dir, "data/vendor/tinkerglass/state/attempts"));
    await exited(session(r, "boot"));
    assert.match(read(r, "data/vendor/tinkerglass/state/last_boot"), /paused/);
  });

  test("power cut before health keeps the attempt counted", async () => {
    const r = makeRoot();
    installArmed(r);
    writeFileSync(join(r.dir, "ui.mode"), "silent");
    r.env.TG_TEST_HEALTH_MS = "60000";
    const c = session(r, "boot");
    await until(() => read(r, "ui.log").includes("start"));
    c.kill("SIGKILL");   // like losing power: no cleanup at all
    await exited(c);
    assert.equal(read(r, "data/vendor/tinkerglass/state/attempts").trim(), "1");
  });

  test("crash loop falls back to stock and names the suspect", async () => {
    const r = makeRoot();
    installArmed(r);
    writeFileSync(join(r.dir, "ui.mode"), "crash-in-init");
    const code = await exited(session(r, "boot"));
    assert.equal(code, 1);
    const starts = read(r, "ui.log").split("\n").filter((l) => l.startsWith("start")).length;
    assert.equal(starts, 3);
    assert.match(ctl(r), /ctl\.start dji_glasses\n$/);
    const crash = read(r, "data/vendor/tinkerglass/state/last_crash");
    assert.match(crash, /signal 11; suspect=bad; died during init/);
    assert.match(read(r, "data/vendor/tinkerglass/state/last_boot"), /crash loop/);
    assert.equal(read(r, "data/vendor/tinkerglass/state/attempts").trim(), "1");
  });
});

describe("start", () => {
  test("kill switch blocks manual starts", () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r));
    tgd(r, "safe", "on");
    const res = tgd(r, "start");
    assert.equal(res.ok, false);
    assert.match(String(res.error), /kill switch/);
    assert.equal(read(r, "ui.log"), "");
  });

  test("a UI is never stopped in its first seconds", async () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r));
    r.env.TG_TEST_SETTLE_MS = "1500";
    r.env.TG_TEST_STOCK_AGE_MS = "300";        // the stock UI was just (re)started
    const c = session(r, "start");
    await until(() => read(r, "ui.log").includes("start"));
    const log = () => read(r, "data/vendor/tinkerglass/log/tinkerglass.log");
    assert.match(log(), /the stock UI started 300 ms ago; waiting 1200 ms before stopping it/);
    const t0 = Date.now();
    assert.equal(tgd(r, "stop").ok, true);       // right after the start
    await exited(c);
    assert.match(log(), /the modded UI started \d+ ms ago; waiting \d+ ms before stopping it/);
    assert.ok(Date.now() - t0 >= 500, "the stop waited for the UI to settle");
  });

  test("a stop while the stock UI settles leaves it alone: no modded UI in between", async () => {
    const r = makeRoot();
    installArmed(r);
    r.env.TG_TEST_SETTLE_MS = "20000";          // longer than a stop used to wait
    r.env.TG_TEST_STOCK_AGE_MS = "300";
    const logPath = join(r.dir, "data/vendor/tinkerglass/log/tinkerglass.log");
    const log = () => read(r, "data/vendor/tinkerglass/log/tinkerglass.log");
    for (const mode of ["start", "boot"] as const) {
      const before = read(r, "data/vendor/tinkerglass/state/attempts").trim();
      writeFileSync(logPath, "");
      const c = session(r, mode);
      await until(() => /the stock UI started 300 ms ago/.test(log()));
      const t0 = Date.now();
      assert.equal(tgd(r, "stop").ok, true);
      assert.equal(await exited(c), 0);
      assert.ok(Date.now() - t0 < 5000, "answered without waiting for the settle time");
      assert.match(log(), new RegExp(`${mode}: stop requested before the stock UI was stopped; it stays`));
      assert.equal(read(r, "ui.log"), "", "no modded UI started");
      assert.doesNotMatch(ctl(r), /ctl\.stop dji_glasses/, "the stock UI was never stopped");
      assert.equal(read(r, "data/vendor/tinkerglass/state/attempts").trim(), before, "not counted as an attempt");
      assert.equal((tgd(r, "status") as unknown as { session: { running: boolean } }).session.running, false);
    }
  });

  test("the battery comes from the MCU's report in dji_sys' log, the last line wins", () => {
    const r = makeRoot();
    const res = tgd(r, "status");
    assert.equal(res.battery, null, "no log, no battery");
    mkdirSync(join(r.dir, "blackbox/system"), { recursive: true });
    const line = (soc: number, charging: number, temp: number) =>
      `I DUSS7F  : 1,10,real_soc:${soc},bat_on_charge:${charging},full_capacity:2,current:0,temperature:${temp},len:43\n`;
    // a tail long enough to need the seek, and an older report before the newest one
    writeFileSync(join(r.dir, "blackbox/system/system.log"), "x".repeat(70000) + line(61, 0, 240) + line(97, 1, 251));
    const b = tgd(r, "status").battery as { soc: number; charging: boolean; temp_c10: number };
    assert.deepEqual(b, { soc: 97, charging: true, temp_c10: 251 });
  });

  for (const [what, line] of [["reboot", /rebooting the goggles/], ["off", /powering the goggles off/]] as const) {
    test(`power ${what} asks the running session, which stops its part and asks`, async () => {
      const r = makeRoot();
      tgd(r, "commit", stage(r));
      const no = tgd(r, "power", what);
      assert.equal(no.ok, false);
      assert.match(String(no.error), /no session runs/);
      const c = session(r, "start");
      await until(() => read(r, "ui.log").includes("start"));
      assert.equal(tgd(r, "power", what).ok, true);
      assert.equal(await exited(c), 0);
      assert.match(read(r, "data/vendor/tinkerglass/log/tinkerglass.log"), line);
      assert.doesNotMatch(ctl(r), /ctl\.start dji_glasses\s*$/, "the UI stays for the shutdown");
      assert.ok(!existsSync(join(r.dir, "data/vendor/tinkerglass/run/power.req")), "the request is consumed");
    });
  }

  test("an invalid power request is ignored", async () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r));
    const c = session(r, "start");
    await until(() => read(r, "ui.log").includes("start"));
    const req = join(r.dir, "data/vendor/tinkerglass/run/power.req");
    writeFileSync(req, "off-anyway\n");
    await until(() => read(r, "data/vendor/tinkerglass/log/tinkerglass.log").includes("ignoring invalid power request"));
    assert.equal((tgd(r, "status") as unknown as { session: { running: boolean } }).session.running, true);
    assert.ok(!existsSync(req), "the invalid request is removed");
    assert.doesNotMatch(read(r, "data/vendor/tinkerglass/log/tinkerglass.log"), /powering the goggles off|rebooting the goggles/);
    assert.equal(tgd(r, "stop").ok, true);
    await exited(c);
  });

  test("a stop request written before the session took its lock is stale", async () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r));
    writeFileSync(join(r.dir, "data/vendor/tinkerglass/run/stop.req"), "stop\n");
    const c = session(r, "start");
    try {
      await until(() => read(r, "ui.log").includes("start"));
      assert.equal((tgd(r, "status") as unknown as { session: { running: boolean } }).session.running, true);
    } finally {
      assert.equal(tgd(r, "stop").ok, true);
      await exited(c);
    }
  });

  test("apps started from the menu stop before the UI does", async () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r));
    // A menu app runs detached, in its own session, from the install area.
    const bin = join(r.dir, "vendor/tinkerglass/vX/mods/app/bin/fake_app");
    mkdirSync(dirname(bin), { recursive: true });
    // a binary of its own: a copy of `sleep` is no good where coreutils is one multi-call
    // binary that picks the tool from argv[0] (Ubuntu 26.04)
    const cc = spawnSync("cc", ["-x", "c", "-o", bin, "-"], { input: "#include <unistd.h>\nint main(void) { for (;;) pause(); }\n" });
    assert.equal(cc.status, 0, String(cc.stderr));
    const app = spawn(bin, [], { detached: true, stdio: "ignore" });
    const appExit = exited(app);
    const c = session(r, "start");
    await until(() => read(r, "ui.log").includes("start"));
    assert.equal(tgd(r, "stop").ok, true);
    await exited(c);
    assert.equal(await Promise.race([appExit.then(() => "gone"), sleep(1000).then(() => "running")]), "gone");
    const log = read(r, "data/vendor/tinkerglass/log/tinkerglass.log");
    assert.match(log, /stopping fake_app \(pid \d+\), started from the menu/);
    assert.doesNotMatch(log, /ignored SIGTERM/);
    assert.ok(log.indexOf("stopping fake_app") < log.indexOf("starting the stock UI"), "the app stops before the stock UI is back");
  });

  test("only one session at a time", async () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r));
    const c = session(r, "start");
    await until(() => read(r, "ui.log").includes("start"));
    const res = tgd(r, "start");
    assert.equal(res.ok, false);
    assert.match(String(res.error), /already running/);
    tgd(r, "stop");
    await exited(c);
  });

  test("--detach returns at once and the session keeps running", async () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r));
    const res = tgd(r, "start", "--detach");
    assert.equal(res.detached, true);
    await until(() => (tgd(r, "status") as unknown as { session: { info: string | null } }).session.info?.includes("healthy=1") ?? false);
    assert.equal(tgd(r, "stop").ok, true);
  });

  test("reload.req restarts the UI without counting a crash", async () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r));
    assert.equal(tgd(r, "start", "--detach").ok, true);
    await until(() => read(r, "ui.log").includes("start"));
    writeFileSync(join(r.dir, "data/vendor/tinkerglass/run/reload.req"), "settings\n");
    await until(() => read(r, "ui.log").split("\n").filter((l) => l.startsWith("start")).length === 2);
    assert.ok(!existsSync(join(r.dir, "data/vendor/tinkerglass/run/reload.req")), "request consumed");
    assert.equal(read(r, "data/vendor/tinkerglass/state/last_crash"), "", "not a crash");
    await until(() => (tgd(r, "status") as unknown as { session: { info: string | null } }).session.info?.includes("healthy=1") ?? false);
    assert.equal(tgd(r, "stop").ok, true);
  });

  test("a healthy session forgets an earlier crash", async () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r));
    const crash = join(r.dir, "data/vendor/tinkerglass/state/last_crash");
    writeFileSync(crash, "2026-01-01T00:00:00Z killed by signal 11; suspect=demo\n");
    const c = session(r, "start");
    await until(() => (tgd(r, "status") as unknown as { session: { info: string | null } }).session.info?.includes("healthy=1") ?? false);
    assert.equal(existsSync(crash), false, "last_crash removed once healthy");
    assert.equal((tgd(r, "status") as unknown as { last_crash: string | null }).last_crash, null);
    assert.equal(tgd(r, "stop").ok, true);
    await exited(c);
  });

  test("status and log are valid JSON with journal lines", () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r));
    tgd(r, "journal", "installed", "by", "test");
    const log = tgd(r, "log", "-n", "5");
    assert.equal(log.ok, true);
    assert.match(String(log.log), /I journal\[\d+\] installed by test/);
  });

  test("log: NUL bytes from a power cut don't hide the lines after them", () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r));
    const f = join(r.dir, "data/vendor/tinkerglass/log/tinkerglass.log");
    writeFileSync(f, "a before\n\0\0\0\0b after\n", { flag: "a" });
    const log = String(tgd(r, "log", "-n", "1000").log);
    assert.match(log, /a before\nb after\n$/);
    assert.ok(!log.includes("\0"));
  });
});

const remounts = (r: Root) => read(r, "mounts/remount.log");
const tmpfs = (r: Root) => existsSync(join(r.dir, "mounts/vendor/tinkerglass.tmpfs"));

describe("ram", () => {
  test("--ram mounts the tmpfs itself; with the mount point present /vendor is never remounted", () => {
    const r = makeRoot();
    mkdirSync(join(r.dir, "vendor/tinkerglass"));
    const res = tgd(r, "commit", stage(r), "--ram");
    assert.equal(res.ok, true, JSON.stringify(res));
    assert.equal(res.ram, true);
    assert.ok(tmpfs(r), "tmpfs mounted");
    assert.equal(remounts(r), "", "no remount happened");
    assert.ok(!existsSync(join(r.dir, "vendor/tinkerglass/boot.rc")), "a RAM install leaves no boot rc");
    assert.equal(tgd(r, "status").ram, true);
  });

  test("a fresh unit gets the empty mount point once, then /vendor is read-only again", () => {
    const r = makeRoot();
    assert.equal(tgd(r, "commit", stage(r), "--ram").ok, true);
    assert.equal(remounts(r), "/vendor rw\n/vendor ro\n");
    assert.ok(vendorRo(r));
    assert.equal(tgd(r, "commit", stage(r, { version: "0.2.0" }), "--ram").ok, true);
    assert.equal(remounts(r), "/vendor rw\n/vendor ro\n", "second RAM install: no remount");
  });

  test("a real install after a RAM try leaves the RAM install first", () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r, { version: "0.1.0" }), "--ram");
    const res = tgd(r, "commit", stage(r, { version: "0.2.0" }));
    assert.equal(res.ok, true, JSON.stringify(res));
    assert.equal(res.ram, false);
    assert.equal(res.previous, null, "the RAM version is not a previous version on /vendor");
    assert.ok(!tmpfs(r));
    assert.match(readlinkSync(join(r.dir, "vendor/tinkerglass/current")), /^v0\.2\.0-/);
    assert.ok(vendorRo(r));
  });

  test("leave-ram ends a RAM try at once, without touching /vendor; nothing to leave is fine", () => {
    const r = makeRoot();
    const a = tgd(r, "commit", stage(r, { version: "0.1.0" })).dir;
    tgd(r, "commit", stage(r, { version: "0.2.0" }), "--ram");
    assert.equal(tgd(r, "arm").ok, false, "a RAM try can't arm");
    const before = remounts(r);
    const res = tgd(r, "leave-ram");
    assert.equal(res.ok, true, JSON.stringify(res));
    assert.equal(res.ram, true);
    assert.ok(!tmpfs(r));
    assert.equal(readlinkSync(join(r.dir, "vendor/tinkerglass/current")), a, "the install below is current again");
    assert.equal((tgd(r, "status") as unknown as { ram: boolean }).ram, false);
    assert.equal(tgd(r, "leave-ram").ram, false);
    assert.equal(remounts(r), before, "/vendor never remounted");
    assert.ok(vendorRo(r));
  });

  test("uninstall of a RAM try unmounts it and uninstalls the real install below", () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r, { version: "0.1.0" }));
    tgd(r, "commit", stage(r, { version: "0.2.0" }), "--ram");
    assert.match(readlinkSync(join(r.dir, "vendor/tinkerglass/current")), /^v0\.2\.0-/);
    const res = tgd(r, "uninstall");
    assert.equal(res.ok, true, JSON.stringify(res));
    assert.equal(res.ram, true);
    assert.ok(!tmpfs(r));
    assert.ok(vendorEntries(r).every((e) => /^\.retired-[0-9a-f]{32}-0-v0\.1\.0-/.test(e)), vendorEntries(r).join());
    assert.ok(vendorRo(r));
  });

  test("uninstall with nothing on /vendor does not remount it", () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r), "--ram");
    const before = remounts(r);
    rmSync(join(r.dir, "vendor/tinkerglass"), { recursive: true });   // like a reboot without the mount point
    rmSync(join(r.dir, "mounts/vendor/tinkerglass.under"), { recursive: true });
    mkdirSync(join(r.dir, "data/vendor/tinkerglass/state"), { recursive: true });
    assert.equal(tgd(r, "uninstall").ok, true);
    assert.equal(remounts(r), before);
  });
});

describe("tree", () => {
  const mode = (r: Root, p: string) => (statSync(join(r.dir, p)).mode & 0o7777).toString(8);

  test("commit creates every data dir with the contract mode, also over dirs a umask-000 shell made", () => {
    const r = makeRoot();
    mkdirSync(join(r.dir, "data/vendor/tinkerglass/log"), { recursive: true, mode: 0o777 });
    chmodSync(join(r.dir, "data/vendor/tinkerglass"), 0o777);
    chmodSync(join(r.dir, "data/vendor/tinkerglass/log"), 0o777);
    assert.equal(tgd(r, "commit", stage(r)).ok, true);
    for (const d of ["", "/config", "/data", "/state", "/log", "/run", "/run/demo", "/data/demo", "/run/display"])
      assert.equal(mode(r, `data/vendor/tinkerglass${d}`), "771", d || "data_root");
    const cur = readlinkSync(join(r.dir, "vendor/tinkerglass/current"));
    for (const d of ["vendor/tinkerglass", `vendor/tinkerglass/${cur}`, `vendor/tinkerglass/${cur}/mods/demo`])
      assert.equal(mode(r, d), "755", d);
    assert.equal(tgd(r, "status").tree, null);
  });

  test("a session start repairs a deleted dir; status reports problems without fixing them", async () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r));
    rmSync(join(r.dir, "data/vendor/tinkerglass/log"), { recursive: true });
    chmodSync(join(r.dir, "data/vendor/tinkerglass/config"), 0o777);
    assert.match(String(tgd(r, "status").tree), /log missing/);
    assert.ok(!existsSync(join(r.dir, "data/vendor/tinkerglass/log")), "status changes nothing");
    const res = tgd(r, "start", "--detach");
    assert.equal(res.ok, true, JSON.stringify(res));
    await until(() => existsSync(join(r.dir, "data/vendor/tinkerglass/log")));
    assert.equal(mode(r, "data/vendor/tinkerglass/config"), "771");
    tgd(r, "stop");
  });

  test("a symlink where a dir belongs is refused, not followed", () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r));
    rmSync(join(r.dir, "data/vendor/tinkerglass/log"), { recursive: true });
    mkdirSync(join(r.dir, "elsewhere"));
    symlinkSync(join(r.dir, "elsewhere"), join(r.dir, "data/vendor/tinkerglass/log"));
    const res = tgd(r, "start");
    assert.equal(res.ok, false);
    assert.match(String(res.error), /not a directory \(symlink\)/);
    assert.equal(read(r, "ui.log"), "", "no session");
  });

  test("boot does not touch the tree when not armed", async () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r));
    rmSync(join(r.dir, "data/vendor/tinkerglass/log"), { recursive: true });
    assert.equal(await exited(session(r, "boot")), 0);
    assert.ok(!existsSync(join(r.dir, "data/vendor/tinkerglass/log")));
  });
});

describe("hub", () => {
  const hubLog = (r: Root) => read(r, "hub.log").split("\n").filter(Boolean);
  const hubStarts = (r: Root) => hubLog(r).filter((l) => l.startsWith("start"));
  const pidOf = (line: string) => Number(line.match(/pid=(\d+)/)![1]);
  const alive = (pid: number) => { try { process.kill(pid, 0); return true; } catch { return false; } };
  const tgLog = (r: Root) => read(r, "data/vendor/tinkerglass/log/tinkerglass.log");

  test("starts with the session, after the UI, and stops with it", async () => {
    const r = makeRoot();
    assert.equal(tgd(r, "commit", stage(r, { hub: FAKE_HUB })).ok, true);
    assert.ok(existsSync(join(r.dir, "data/vendor/tinkerglass/run/hub")), "its run dir comes from the index");
    const c = session(r, "start");
    await until(() => hubStarts(r).length === 1);
    assert.match(read(r, "ui.log"), /^start /);
    const log = tgLog(r);
    assert.ok(log.indexOf("starting dji_glasses") < log.indexOf("hub started"), "the UI first");
    const pid = pidOf(hubStarts(r)[0]);
    assert.equal(tgd(r, "stop").ok, true);
    assert.equal(await exited(c), 0);
    assert.ok(hubLog(r).includes(`stop pid=${pid}`), "SIGTERM, an orderly stop");
    assert.ok(!alive(pid));
    assert.match(tgLog(r), /hub stopped/);
    assert.ok(!hubLog(r).some((l) => l.startsWith("stopper")), "no stopper without the IMU marker");
  });

  test("a hub that dies is restarted; the UI and the crash record are untouched", async () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r, { hub: FAKE_HUB }));
    const c = session(r, "start");
    try {
      await until(() => hubStarts(r).length === 1);
      process.kill(pidOf(hubStarts(r)[0]), "SIGKILL");
      await until(() => hubStarts(r).length === 2);
      assert.match(tgLog(r), /hub killed by signal 9 after \d+ ms; restarting in 100 ms/);
      assert.equal(read(r, "ui.log").split("\n").filter((l) => l.startsWith("start")).length, 1, "one UI start");
      assert.equal(read(r, "data/vendor/tinkerglass/state/last_crash"), "");
    } finally {
      tgd(r, "stop");
      await exited(c);
    }
  });

  test("a hub that keeps crashing backs off and changes nothing for health or boot start", async () => {
    const r = makeRoot();
    assert.equal(tgd(r, "commit", stage(r, { hub: FAKE_HUB })).ok, true);
    assert.equal(tgd(r, "arm").ok, true);
    writeFileSync(join(r.dir, "hub.mode"), "crash");
    const c = session(r, "boot");
    try {
      await until(() => read(r, "data/vendor/tinkerglass/state/last_boot").includes("ok"));
      assert.equal(read(r, "data/vendor/tinkerglass/state/attempts").trim(), "0", "the boot counts as good");
      await sleep(600);
      const n = hubStarts(r).length;
      assert.ok(n >= 3 && n <= 7, `${n} starts in ~2.5 s with 100, 200, 400, 800 ms between them`);
      assert.match(tgLog(r), /restarting in 800 ms/);
      assert.equal(read(r, "data/vendor/tinkerglass/state/last_crash"), "");
    } finally {
      tgd(r, "stop");
      await exited(c);
    }
  });

  test("a hub that ignores SIGTERM is killed, and a left IMU marker makes tgd run its stopper", async () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r, { hub: FAKE_HUB }));
    writeFileSync(join(r.dir, "hub.mode"), "stubborn");
    r.env.TG_TEST_HUB_STOP_MS = "300";
    const c = session(r, "start");
    await until(() => hubStarts(r).length === 1);
    await until(() => existsSync(join(r.dir, "data/vendor/tinkerglass/run/hub/imu_on")));
    const pid = pidOf(hubStarts(r)[0]);
    assert.equal(tgd(r, "stop").ok, true);
    assert.equal(await exited(c), 0);
    assert.ok(!alive(pid), "killed");
    assert.match(tgLog(r), /hub did not stop in 300 ms, killed/);
    assert.ok(hubLog(r).includes("stopper -Z"), "the stopper ran");
    assert.ok(!existsSync(join(r.dir, "data/vendor/tinkerglass/run/hub/imu_on")));
    assert.match(ctl(r), /ctl\.start dji_glasses\n$/, "the stock UI is back");
  });

  test("the link starts with the session (with the version dir), is no menu app, and stops with it", async () => {
    const r = makeRoot();
    assert.equal(tgd(r, "commit", stage(r, { hub: FAKE_HUB, link: FAKE_LINK })).ok, true);
    const linkLog = () => read(r, "link.log").split("\n").filter(Boolean);
    const c = session(r, "start");
    await until(() => linkLog().length === 1 && hubStarts(r).length === 1);
    const [start] = linkLog();
    assert.match(start, /^start pid=\d+ dir=\/.*\/vendor\/tinkerglass\/v[^/]+$/, "the resolved version dir");
    const pid = pidOf(start);
    process.kill(pid, "SIGKILL");
    await until(() => linkLog().filter((l) => l.startsWith("start")).length === 2);
    assert.match(tgLog(r), /link killed by signal 9 after \d+ ms; restarting in 100 ms/);
    const pid2 = pidOf(linkLog().filter((l) => l.startsWith("start"))[1]);
    assert.equal(tgd(r, "stop").ok, true);
    assert.equal(await exited(c), 0);
    assert.ok(linkLog().includes(`stop pid=${pid2}`), "SIGTERM, an orderly stop");
    assert.doesNotMatch(tgLog(r), /stopping tinkerglass_link/, "not stopped as a menu app");
    assert.match(tgLog(r), /link stopped/);
  });

  test("a version without the hub runs without one", async () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r));
    const c = session(r, "start");
    await until(() => (tgd(r, "status") as unknown as { session: { info: string | null } }).session.info?.includes("healthy=1") ?? false);
    tgd(r, "stop");
    await exited(c);
    assert.doesNotMatch(tgLog(r), /hub/);
  });
});
