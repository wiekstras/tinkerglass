// Host tests for tgd: the install transaction and the boot/session safety
// logic, run against a temporary root ($TG_ROOT) with a fake dji_glasses.
// Run: pnpm test (or tsx --test device/runtime/tgd/test/tgd.test.ts)
import assert from "node:assert/strict";
import { spawn, spawnSync, type ChildProcess } from "node:child_process";
import { createHash } from "node:crypto";
import { chmodSync, closeSync, copyFileSync, existsSync, mkdirSync, openSync, readdirSync, readFileSync, readlinkSync, readSync, rmSync, statSync, symlinkSync, writeFileSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { linuxC } from "../../../../host/testing.ts";
import { fileURLToPath } from "node:url";
import { buildHolder, buildHostTgd, FAKE_HUB, FAKE_LINK, fakeEnv, fakeMem, makeFakeRoot, MEM_A, MEM_B } from "./hostbuild.ts";
import { describeLeftovers, leftovers, reap, tmpDir } from "../../../../host/leftovers.ts";

const { after, afterEach, before, describe, test } = linuxC;

const REPO = resolve(dirname(fileURLToPath(import.meta.url)), "../../../..");
const BIN_DIR = tmpDir("tgd-bin-");
const TGD = join(BIN_DIR, "tgd");

before(() => buildHostTgd(REPO, TGD));
after(() => rmSync(BIN_DIR, { recursive: true, force: true }));

// ---- fixtures ----------------------------------------------------------------

const roots: string[] = [];
const sessions: ChildProcess[] = [];

/** After each test its sessions are stopped as init would stop them: `tgd stop` for each root
 *  (boot and start detach, so a session outlives the tgd the test spawned), SIGTERM and then
 *  SIGKILL after 5 s for the tgds it spawned. What is still alive after that (a UI orphaned by a
 *  tgd the test killed, a forgotten helper) is killed and fails the test, naming it; a test that
 *  orphans on purpose reaps in its own body. */
afterEach(async () => {
  const dirs = roots.splice(0);
  for (const dir of dirs) spawnSync(TGD, ["stop"], { env: fakeEnv(dir), timeout: 10000 });
  for (const c of sessions.splice(0)) {
    if (c.exitCode !== null || c.signalCode !== null) continue;
    c.kill("SIGTERM");
    const gone = await Promise.race([exited(c).then(() => true), sleep(5000).then(() => false)]);
    if (!gone) { c.kill("SIGKILL"); await exited(c); }
  }
  const end = Date.now() + 3000;   // a stopping session needs a moment to wind down
  while (Date.now() < end && dirs.some((dir) => leftovers(dir).length > 0)) await sleep(50);
  const left = dirs.flatMap((dir) => reap(dir));
  if (left.length > 0) assert.fail(`left running by the test:\n  ${describeLeftovers(left)}`);
});

function makeRoot(): Root {
  const dir = tmpDir("tgd-root-");
  roots.push(dir);
  makeFakeRoot(dir);
  return { dir, env: fakeEnv(dir) };
}

interface Root {
  dir: string;
  env: NodeJS.ProcessEnv;
}

const sha = (b: Buffer | string) => createHash("sha256").update(b).digest("hex");

interface StageFile { path: string; data: string | Buffer; mode?: string; label?: string }

/** Write a stage dir and return its device path. */
function stage(r: Root, opts: { version?: string; rc?: boolean; extra?: string[]; files?: StageFile[]; corrupt?: string; hub?: string; link?: string } = {}) {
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
  const lines = ["tinkerglass-index 1", `version ${opts.version ?? "0.1.0"}`];
  lines.push(`id ${sha(files.map((f) => f.path + f.data).join()).slice(0, 8)}`, "sdk 1");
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
const vendorRo = (r: Root) => !existsSync(join(r.dir, "mounts/vendor.rw"));
const sleep = (ms: number) => new Promise((res) => setTimeout(res, ms));

async function until(f: () => boolean, ms = 8000) {
  const end = Date.now() + ms;
  while (Date.now() < end) { if (f()) return; await sleep(50); }
  throw new Error("timed out");
}

function session(r: Root, mode: "boot" | "start"): ChildProcess {
  const c = spawn(TGD, [mode], { env: r.env, stdio: "ignore" });
  sessions.push(c);
  return c;
}

const exited = (c: ChildProcess) => new Promise<number | null>((res) => {
  if (c.exitCode !== null) res(c.exitCode); else c.on("exit", (code) => res(code));
});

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
    assert.ok(!existsSync(join(r.dir, "vendor/tinkerglass", v2)));
    tgd(r, "commit", stage(r, { version: "0.3.0" }));
    assert.equal(tgd(r, "finalize").ok, true);
    assert.deepEqual(tgd(r, "status").other_versions, []);
    assert.ok(vendorRo(r));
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

  test("tgd never touches /vendor/etc/init", () => {
    const r = makeRoot();
    mkdirSync(join(r.dir, "vendor/etc/init"), { recursive: true });
    installArmed(r);
    assert.equal(tgd(r, "uninstall").ok, true);
    assert.deepEqual(readdirSync(join(r.dir, "vendor/etc/init")), []);
  });

  test("usb switch: refused while the mode is off, a no-op when it is active; starts a stopped tg-usbd", () => {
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
    writeFileSync(join(r.dir, "props/init.svc.tinkerglass_usbd"), "running");
    const on = tgd(r, "usb", "switch");
    assert.deepEqual([on.ok, on.switching, on.active], [true, false, true]);
    // an uninstall stopped tg-usbd and the mode stayed bound: a reinstall gets it running again
    writeFileSync(join(r.dir, "props/init.svc.tinkerglass_usbd"), "stopped");
    assert.deepEqual(tgd(r, "status").usb, { enabled: true, active: true, daemon: false });
    const again = tgd(r, "usb", "switch");
    assert.deepEqual([again.ok, again.switching], [true, true]);
    assert.match(ctl(r), /ctl\.start tinkerglass_usbd\n$/);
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
    assert.ok(!existsSync(join(r.dir, "vendor/tinkerglass")));
    assert.equal(triggerFiles(r).tag + triggerFiles(r).block, "", "no trigger left for the next boot");
    assert.ok(!existsSync(join(r.dir, "data/vendor/tinkerglass/state")));
    assert.equal(read(r, "data/vendor/tinkerglass/config/demo.conf"), "x=1\n");
    assert.ok(vendorRo(r));
    tgd(r, "uninstall", "--purge");
    assert.ok(!existsSync(join(r.dir, "data/vendor/tinkerglass")));
  });

  // ext4 refuses the read-only remount while a deleted file of /vendor is still mapped or open
  // (the host build's remount checks /proc the same way). Pruned versions are renamed into the
  // trash instead and deleted only once nothing holds their version lock.
  const vroot = (r: Root) => join(r.dir, "vendor/tinkerglass");
  const currentDir = (r: Root) => readlinkSync(join(vroot(r), "current"));
  const trash = (r: Root) => existsSync(vroot(r)) ? readdirSync(vroot(r)).filter((n) => n.startsWith(".trash-")) : [];
  const lockOf = (r: Root, v: string) => join(r.dir, "data/vendor/tinkerglass/run/versions", v);
  const tgdLog = (r: Root) => read(r, "data/vendor/tinkerglass/log/tinkerglass.log");

  let holderBin = "", holderSo = "";
  /** A process that runs `rel` of version dir `v` with `lib/holder.so` of it preloaded (mapped),
   *  holding the lock file `lock` (shared) when given, as a program of ours holds its version;
   *  for `ms` when given, else until killed. */
  async function runFrom(r: Root, v: string, rel: string, lock?: string, ms?: number): Promise<ChildProcess> {
    if (!holderBin) {
      holderBin = join(BIN_DIR, "holder");
      holderSo = join(BIN_DIR, "holder.so");
      buildHolder(holderBin);
      const cc = spawnSync("cc", ["-shared", "-fPIC", "-x", "c", "-o", holderSo, "-"], { input: "int tg_holder;\n" });
      assert.equal(cc.status, 0, String(cc.stderr));
    }
    const p = join(vroot(r), v, rel), so = join(vroot(r), v, "lib/holder.so");
    for (const [from, to] of [[holderBin, p], [holderSo, so]]) {
      mkdirSync(dirname(to), { recursive: true });
      rmSync(to, { force: true });
      copyFileSync(from, to);
      chmodSync(to, 0o755);
    }
    const args = lock ? (ms ? [lock, String(ms)] : [lock]) : [];
    const c = spawn(p, args, { stdio: "ignore", env: { ...process.env, LD_PRELOAD: so } });
    await until(() => {
      try {
        return readFileSync(`/proc/${c.pid}/maps`, "utf8").includes(so) &&
          (!lock || readdirSync(`/proc/${c.pid}/fd`).some((fd) => { try { return readlinkSync(`/proc/${c.pid}/fd/${fd}`) === lock; } catch { return false; } }));
      } catch { return false; }
    });
    return c;
  }
  const stopChild = async (c: ChildProcess) => { c.kill("SIGKILL"); await exited(c); };

  test("a pruned version a program still runs from waits in the trash, /vendor goes read-only; it goes once the program ends", async () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r, { version: "0.1.0" }));
    const v1 = currentDir(r);
    const c = await runFrom(r, v1, "bin/tg-usbd", lockOf(r, v1));
    try {
      tgd(r, "commit", stage(r, { version: "0.2.0" }));
      const res = tgd(r, "commit", stage(r, { version: "0.3.0" }));
      assert.equal(res.ok, true, JSON.stringify(res));
      assert.equal(res.trash, 1);
      assert.ok(!existsSync(join(vroot(r), v1)));
      assert.equal(trash(r).length, 1);
      assert.ok(trash(r)[0].endsWith(`-${v1}`));
      assert.ok(vendorRo(r), "nothing in use was unlinked: the remount went through");
      const fin = tgd(r, "finalize");
      assert.deepEqual([fin.ok, fin.trash], [true, 1]);
      assert.match(tgdLog(r), new RegExp(`kept ${v1} in the trash \\(a program of it still holds \\S+/run/versions/${v1}\\)`));
      const s = tgd(r, "status");
      assert.equal(s.trash, 1);
      assert.deepEqual(s.other_versions, [], "finalize dropped the previous version too; the trash is no other version");
      assert.ok(vendorRo(r));
    } finally {
      await stopChild(c);
    }
    assert.deepEqual([tgd(r, "finalize").trash, trash(r)], [0, []]);
    assert.ok(!existsSync(lockOf(r, v1)), "its lock file goes with it");
    assert.ok(vendorRo(r));
  });

  test("a prune waits for the old version's programs with /vendor read-only, and goes on once they let go", async () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r, { version: "0.1.0" }));
    const v1 = currentDir(r);
    tgd(r, "commit", stage(r, { version: "0.2.0" }));
    const c = await runFrom(r, v1, "bin/tg-usbd", lockOf(r, v1));
    const lines = () => remounts(r).split("\n").filter(Boolean);
    const before = lines().length;
    const env = { ...r.env, TG_TEST_TRASH_WAIT_MS: "60000" };
    const commit = spawn(TGD, ["commit", stage(r, { version: "0.3.0" })], { env, stdio: ["ignore", "pipe", "ignore"] });
    let out = "";
    commit.stdout!.on("data", (d) => { out += d; });
    // the window that moves v1 into the trash is closed; the commit now waits for the lock
    await until(() => lines().length - before >= 2);
    assert.deepEqual(lines().slice(before), ["/vendor rw", "/vendor ro"]);
    assert.equal(trash(r).length, 1);
    assert.equal(commit.exitCode, null, "still waiting for the lock");
    assert.ok(vendorRo(r), "/vendor stays read-only during the wait");
    await stopChild(c);
    await exited(commit);
    assert.match(out, /"trash":0/, "removed once the lock was free");
    assert.deepEqual(lines().slice(before), ["/vendor rw", "/vendor ro", "/vendor rw", "/vendor ro"], "a second window only for the deletion");
    assert.deepEqual(trash(r), []);
  });

  test("the wait for a lock is bounded: what is still held stays in the trash", async () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r, { version: "0.1.0" }));
    const v1 = currentDir(r);
    tgd(r, "commit", stage(r, { version: "0.2.0" }));
    const c = await runFrom(r, v1, "bin/tg-usbd", lockOf(r, v1));
    try {
      const res = spawnSync(TGD, ["commit", stage(r, { version: "0.3.0" })], { env: { ...r.env, TG_TEST_TRASH_WAIT_MS: "300" }, encoding: "utf8" });
      assert.match(res.stdout, /"trash":1/);
      assert.ok(vendorRo(r));
    } finally {
      await stopChild(c);
    }
  });

  test("/vendor is not remounted when nothing can be dropped or deleted", async () => {
    const r = makeRoot();
    r.env.TG_TEST_TRASH_WAIT_MS = "100";
    tgd(r, "commit", stage(r, { version: "0.1.0" }));
    const v1 = currentDir(r);
    const c = await runFrom(r, v1, "bin/tg-usbd", lockOf(r, v1));
    try {
      tgd(r, "commit", stage(r, { version: "0.2.0" }));
      tgd(r, "commit", stage(r, { version: "0.3.0" }));
      tgd(r, "finalize");   // v2 goes; v1 is held and stays
      rmSync(join(r.dir, "mounts/remount.log"), { force: true });
      const res = spawnSync(TGD, ["finalize"], { env: { ...r.env, TG_TEST_TRASH_WAIT_MS: "100" }, encoding: "utf8" });
      assert.match(res.stdout, /"trash":1,"left":\["v/);
      assert.equal(remounts(r), "", "nothing to drop, nothing to delete: no read-write window");
    } finally {
      await stopChild(c);
    }
  });

  test("finalize names the entries that stay", async () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r, { version: "0.1.0" }));
    const v1 = currentDir(r);
    const c = await runFrom(r, v1, "bin/tg-usbd", lockOf(r, v1));
    try {
      tgd(r, "commit", stage(r, { version: "0.2.0" }));
      const fin = spawnSync(TGD, ["finalize"], { env: { ...r.env, TG_TEST_TRASH_WAIT_MS: "100" }, encoding: "utf8" });
      assert.deepEqual(JSON.parse(fin.stdout.trim()).left, [v1]);
    } finally {
      await stopChild(c);
    }
    assert.deepEqual(tgd(r, "finalize").left, []);
  });

  test("a finalize whose deletion remount fails still names the entry that stays", async () => {
    const r = makeRoot();
    r.env.TG_TEST_TRASH_WAIT_MS = "100";
    tgd(r, "commit", stage(r, { version: "0.1.0" }));
    const v1 = currentDir(r);
    const c = await runFrom(r, v1, "bin/tg-usbd", lockOf(r, v1));
    try {
      tgd(r, "commit", stage(r, { version: "0.2.0" }));
      tgd(r, "commit", stage(r, { version: "0.3.0" }));
      assert.deepEqual(tgd(r, "finalize").left, [v1], "the previous version went, the held one stays");
    } finally {
      await stopChild(c);
    }
    const fin = JSON.parse(spawnSync(TGD, ["finalize"], { env: { ...r.env, TG_TEST_REMOUNT_FAIL: "1" }, encoding: "utf8" }).stdout.trim());
    assert.deepEqual([fin.ok, fin.trash, fin.left], [true, 1, [v1]], "free now, but not deleted: the host must not hear it is gone");
    assert.ok(vendorRo(r));
  });

  test("a version with nothing running is pruned by the commit that follows", () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r, { version: "0.1.0" }));
    const v1 = currentDir(r);
    tgd(r, "commit", stage(r, { version: "0.2.0" }));
    tgd(r, "commit", stage(r, { version: "0.3.0" }));
    assert.ok(!existsSync(join(vroot(r), v1)));
    assert.deepEqual(trash(r), []);
  });

  test("a session's version stays in the trash while its UI runs, also after tgd itself died", async () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r, { version: "0.1.0" }));
    const v1 = currentDir(r);
    const c = session(r, "start");
    await until(() => read(r, "ui.log").includes("start"));
    const ui = Number(/start pid=(\d+)/.exec(read(r, "ui.log"))![1]);
    assert.equal(read(r, "data/vendor/tinkerglass/run/session.lock"), `${v1}\n`, "the session names its version");
    tgd(r, "commit", stage(r, { version: "0.2.0" }));
    tgd(r, "commit", stage(r, { version: "0.3.0" }));
    assert.equal(trash(r).length, 1);
    await stopChild(c);                        // tgd gone, its UI (with the inherited lock) not
    assert.equal(tgd(r, "finalize").trash, 1, "the orphaned UI still holds the version");
    process.kill(ui, "SIGKILL");
    await until(() => tgd(r, "finalize").trash === 0);
    assert.deepEqual(trash(r), []);
    assert.ok(vendorRo(r));
  });

  test("a switch hands the session to the new version's tgd (same process), so the old version goes at once", async () => {
    const r = makeRoot();
    const files = (v: string): StageFile[] => [
      { path: "bin/tgd", data: readFileSync(TGD), mode: "0755", label: "exec" },
      { path: "lib/loader.so", data: "loader", label: "lib" },
      { path: "core/display.so", data: "display", label: "lib" },
      { path: "mods/demo/demo.so", data: "demo " + v, label: "lib" },
      { path: "menu", data: "", label: "file" },
    ];
    tgd(r, "commit", stage(r, { version: "0.1.0", files: files("1"), rc: false }));
    const v1 = currentDir(r);
    const c = session(r, "start");
    try {
      await until(() => read(r, "ui.log").includes("start"));
      tgd(r, "commit", stage(r, { version: "0.2.0", files: files("2"), rc: false }));
      const v2 = currentDir(r);
      writeFileSync(join(r.dir, "data/vendor/tinkerglass/run/switch.req"), "switch\n");
      await until(() => /switched to v0\.2\.0/.test(tgdLog(r)));
      assert.equal(readlinkSync(`/proc/${c.pid}/exe`), join(vroot(r), v2, "bin/tgd"), "the same pid runs the new tgd");
      assert.equal(read(r, "data/vendor/tinkerglass/run/session.lock"), `${v2}\n`);
      assert.ok(!/starting the stock UI/.test(tgdLog(r)), "no stock UI in between");
      await until(() => (read(r, "ui.log").match(/start pid=/g) ?? []).length === 2);
      const res = tgd(r, "commit", stage(r, { version: "0.3.0", files: files("3"), rc: false }));
      assert.deepEqual([res.ok, res.trash], [true, 0]);
      assert.ok(!existsSync(join(vroot(r), v1)), "nothing of the session runs from the first version");
      assert.ok(vendorRo(r));
      assert.equal(tgd(r, "stop").ok, true);
      assert.equal(await exited(c), 0);
      assert.match(ctl(r), /ctl\.start dji_glasses\n$/, "the stock UI is back after the handed-over session stops");
    } finally {
      c.kill("SIGKILL");
    }
  });

  const oldTrash = (r: Root) => {
    const old = join(vroot(r), ".trash-00000000-0-v0.0.1-deadbeef");
    mkdirSync(join(old, "bin"), { recursive: true });
    writeFileSync(join(old, "bin/tgd"), "old");
    return old;
  };

  test("a boot never touches the trash or remounts /vendor, whether it starts the session or ends at a gate", async () => {
    const gates: [string, (r: Root) => void][] = [
      ["session started", () => {}],
      ["firmware build changed", (r) => writeFileSync(join(r.dir, "props/ro.build.display.id"), "new-build")],
      ["bypass key", (r) => { r.env.TG_TEST_KEY_HELD = "158"; }],
      ["attempt ladder", (r) => writeFileSync(join(r.dir, "data/vendor/tinkerglass/state/attempts"), "2")],
    ];
    for (const [name, set] of gates) {
      const r = makeRoot();
      installArmed(r);
      const old = oldTrash(r);
      set(r);
      rmSync(join(r.dir, "mounts/remount.log"), { force: true });
      const c = session(r, "boot");
      if (name === "session started") {
        await until(() => read(r, "ui.log").includes("start"));
        assert.equal(tgd(r, "stop").ok, true);
      }
      await exited(c);
      if (name !== "session started") assert.equal(ctl(r), "", name);
      assert.ok(existsSync(old), `${name}: the trash stays`);
      assert.equal(remounts(r), "", `${name}: /vendor never remounted`);
    }
  });

  test("a switch that keeps this tgd (the new one does not run) holds the version of its binary and the loaded one only", async () => {
    const r = makeRoot();
    r.env.TG_TEST_TRASH_WAIT_MS = "200";
    tgd(r, "commit", stage(r, { version: "0.1.0" }));
    const v1 = currentDir(r);
    const c = session(r, "start");
    const uiStarts = () => (read(r, "ui.log").match(/start pid=/g) ?? []).length;
    const switchTo = async (version: string, n: number) => {
      tgd(r, "commit", stage(r, { version }));
      writeFileSync(join(r.dir, "data/vendor/tinkerglass/run/switch.req"), "switch\n");
      await until(() => uiStarts() === n);
    };
    try {
      await until(() => uiStarts() === 1);
      await switchTo("0.2.0", 2);
      const v2 = currentDir(r);
      assert.match(tgdLog(r), /cannot run \S+\/bin\/tgd/);
      const ui = Number([...read(r, "ui.log").matchAll(/start pid=(\d+)/g)].pop()![1]);
      const held = readdirSync(`/proc/${ui}/fd`).map((fd) => { try { return readlinkSync(`/proc/${ui}/fd/${fd}`); } catch { return ""; } });
      assert.ok(held.includes(lockOf(r, v2)), "the new UI holds the loaded version");
      const fdOf = readdirSync(`/proc/${ui}/fd`).filter((fd) => { try { return readlinkSync(`/proc/${ui}/fd/${fd}`) === lockOf(r, v2); } catch { return false; } });
      assert.ok(fdOf.length === 1 && Number(fdOf[0]) >= 10, `the inherited lock stays clear of the helper fds 3 and 4 (fd ${fdOf})`);
      assert.ok(!held.includes(lockOf(r, v1)), "and not the version of tgd's binary, which is tgd's own");
      await switchTo("0.3.0", 3);
      const res = tgd(r, "commit", stage(r, { version: "0.4.0" }));
      assert.equal(res.ok, true);
      assert.ok(!existsSync(join(vroot(r), v2)), "the intermediate version was let go of and is gone, not kept in the trash");
      assert.equal(trash(r).length, 1);
      assert.ok(trash(r)[0].endsWith(`-${v1}`), "the first version is the binary's: it stays");
    } finally {
      tgd(r, "stop");
      await exited(c);
    }
  });

  test("resume refuses what is no session lock descriptor; a bad one brings the stock UI back", () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r));
    for (const arg of ["x", "-1", "2", "7x"]) {
      const p = spawnSync(TGD, ["resume", arg], { env: r.env, encoding: "utf8" });
      assert.notEqual(p.status, 0, arg);
      assert.match(p.stdout, /bad descriptor/, arg);
    }
    assert.equal(ctl(r), "", "no session stuff for a refused argument");
    const p = spawnSync(TGD, ["resume", "9"], { env: r.env, encoding: "utf8" });
    assert.equal(p.status, 1);
    assert.match(ctl(r), /ctl\.start dji_glasses\n$/, "the old image had stopped the modded UI");
  });

  test("resume leaves a running session alone when the descriptor is not its lock", async () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r));
    const v1 = currentDir(r);
    const session = join(r.dir, "data/vendor/tinkerglass/run/session.lock");
    const c = await runFrom(r, v1, "bin/tg-usbd", session);
    const other = join(r.dir, "unrelated");
    writeFileSync(other, "");
    const fd = openSync(other, "r");
    try {
      const p = spawnSync(TGD, ["resume", "9"], { env: r.env, encoding: "utf8", stdio: ["ignore", "pipe", "pipe", "ignore", "ignore", "ignore", "ignore", "ignore", "ignore", fd] });
      assert.equal(p.status, 1);
      assert.match(tgdLog(r), /resume: 9 is not run\/session\.lock/);
      assert.equal(ctl(r), "", "the running session keeps its UI");
      assert.ok(existsSync(session));
    } finally {
      closeSync(fd);
      await stopChild(c);
    }
  });

  test("finalize names every entry that stays, however many", () => {
    const r = makeRoot();
    const bootId = join(r.dir, "proc/sys/kernel/random/boot_id");
    mkdirSync(dirname(bootId), { recursive: true });
    writeFileSync(bootId, "aaaaaaaa-1111-2222-3333-444444444444\n");
    tgd(r, "commit", stage(r, { version: "0.1.0" }));
    const names = Array.from({ length: 40 }, (_, i) => `v${String(i).padStart(2, "0")}-${"x".repeat(50)}`);
    for (const n of names) mkdirSync(join(vroot(r), `.trash-aaaaaaaa-0-${n}`));   // no version locks: they stay
    const fin = tgd(r, "finalize");
    assert.deepEqual((fin.left as string[]).slice().sort(), names);
  });

  test("a version that cannot be moved into the trash fails the finalize", () => {
    const r = makeRoot();
    const bootId = join(r.dir, "proc/sys/kernel/random/boot_id");
    mkdirSync(dirname(bootId), { recursive: true });
    writeFileSync(bootId, "aaaaaaaa-1111-2222-3333-444444444444\n");
    tgd(r, "commit", stage(r, { version: "0.1.0" }));
    mkdirSync(join(vroot(r), "vstale"));
    for (let k = 0; k < 100; k++) mkdirSync(join(vroot(r), `.trash-aaaaaaaa-${k}-vstale`));   // every trash name taken
    const fin = tgd(r, "finalize");
    assert.equal(fin.ok, false);
    assert.match(String(fin.error), /cannot move vstale into the trash/);
    assert.ok(existsSync(join(vroot(r), "vstale")));
  });

  test("a finalize with nothing to drop still brings /vendor back to read-only", () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r));
    writeFileSync(join(r.dir, "mounts/vendor.rw"), "rw");   // an earlier failed remount left it writable
    const bad = spawnSync(TGD, ["finalize"], { env: { ...r.env, TG_TEST_REMOUNT_FAIL: "1" }, encoding: "utf8" });
    assert.match(bad.stdout, /NOT read-only/);
    assert.equal(tgd(r, "finalize").ok, true);
    assert.ok(vendorRo(r));
  });

  test("a version from before version locks stays in this boot's trash, and goes after a reboot", () => {
    const r = makeRoot();
    const bootId = join(r.dir, "proc/sys/kernel/random/boot_id");
    mkdirSync(dirname(bootId), { recursive: true });
    writeFileSync(bootId, "aaaaaaaa-1111-2222-3333-444444444444\n");
    tgd(r, "commit", stage(r, { version: "0.1.0" }));
    const v1 = currentDir(r);
    rmSync(join(vroot(r), v1, "handover"));     // as an older tgd installed it
    tgd(r, "commit", stage(r, { version: "0.2.0" }));
    tgd(r, "commit", stage(r, { version: "0.3.0" }));
    assert.deepEqual(trash(r), [`.trash-aaaaaaaa-0-${v1}`]);
    assert.equal(tgd(r, "finalize").trash, 1);
    assert.match(tgdLog(r), /predates version locks/);
    writeFileSync(bootId, "bbbbbbbb-1111-2222-3333-444444444444\n");
    assert.equal(tgd(r, "finalize").trash, 0, "nothing of an earlier boot runs");
    assert.deepEqual(trash(r), []);
  });

  test("a session or tg-usbd that does not name its version keeps this boot's trash", async () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r, { version: "0.1.0" }));
    tgd(r, "commit", stage(r, { version: "0.2.0" }));
    // a session of an older tgd: it holds the session lock and names nothing
    const c = await runFrom(r, currentDir(r), "bin/tg-usbd", join(r.dir, "data/vendor/tinkerglass/run/session.lock"));
    try {
      assert.equal(tgd(r, "commit", stage(r, { version: "0.3.0" })).trash, 1);
      assert.match(tgdLog(r), /a session of unknown version runs/);
    } finally {
      await stopChild(c);
    }
    writeFileSync(join(r.dir, "props/init.svc.tinkerglass_usbd"), "running");   // and no usbd.lock
    assert.equal(tgd(r, "finalize").trash, 2, "the previous version joins it");
    assert.match(tgdLog(r), /tg-usbd of unknown version runs/);
    writeFileSync(join(r.dir, "props/init.svc.tinkerglass_usbd"), "stopped");
    assert.equal(tgd(r, "finalize").trash, 0);
  });

  test("uninstall refuses while a program holds a version: it names the program, removes nothing, starts tg-usbd again", async () => {
    const r = makeRoot();
    r.env.TG_TEST_TRASH_WAIT_MS = "300";
    installArmed(r);
    writeFileSync(join(r.dir, "props/init.svc.tinkerglass_usbd"), "running");
    const v1 = currentDir(r);
    const c = await runFrom(r, v1, "bin/tg-usbd", lockOf(r, v1));
    try {
      const before = readdirSync(vroot(r)).sort();
      rmSync(join(r.dir, "mounts/remount.log"), { force: true });
      const res = tgd(r, "uninstall");
      assert.equal(res.ok, false);
      assert.match(String(res.error), new RegExp(`uninstall refused, nothing was removed: .*pid ${c.pid} \\(tg-usbd, ${v1}\\)`));
      assert.deepEqual(readdirSync(vroot(r)).sort(), before, "current, the version and the boot rc stay");
      assert.equal(triggerPresent(r), true, "the next boot still starts it");
      assert.ok(existsSync(lockOf(r, v1)));
      assert.match(ctl(r), /ctl\.stop tinkerglass_usbd\nctl\.start tinkerglass_usbd\n$/);
      assert.equal(remounts(r), "", "/vendor was never read-write");
    } finally {
      await stopChild(c);
    }
    const res = tgd(r, "uninstall");
    assert.equal(res.ok, true, JSON.stringify(res));
    assert.ok(!existsSync(vroot(r)));
    assert.ok(!existsSync(join(r.dir, "data/vendor/tinkerglass/run")), "no version locks left");
    assert.ok(vendorRo(r));
  });

  test("uninstall names a program of a trashed version that holds no lock (one from before version locks)", async () => {
    const r = makeRoot();
    r.env.TG_TEST_TRASH_WAIT_MS = "300";
    installArmed(r);
    const old = oldTrash(r);
    const c = await runFrom(r, ".trash-00000000-0-v0.0.1-deadbeef", "bin/tg-usbd");
    try {
      const res = tgd(r, "uninstall");
      assert.match(String(res.error), new RegExp(`uninstall refused, nothing was removed: .*pid ${c.pid} \\(tg-usbd, v0\\.0\\.1-deadbeef\\)`));
      assert.ok(existsSync(old) && existsSync(join(vroot(r), "current")));
    } finally {
      await stopChild(c);
    }
    assert.equal(tgd(r, "uninstall").ok, true);
    assert.ok(!existsSync(vroot(r)));
  });

  test("uninstall leaves nothing: a version that waited in the trash goes, and so do the version locks", async () => {
    const r = makeRoot();
    r.env.TG_TEST_TRASH_WAIT_MS = "100";
    tgd(r, "commit", stage(r, { version: "0.1.0" }));
    const v1 = currentDir(r);
    const c = await runFrom(r, v1, "bin/tg-usbd", lockOf(r, v1));
    try {
      tgd(r, "commit", stage(r, { version: "0.2.0" }));
      tgd(r, "commit", stage(r, { version: "0.3.0" }));
      assert.equal(trash(r).length, 1);
    } finally {
      await stopChild(c);
    }
    const res = tgd(r, "uninstall");
    assert.equal(res.ok, true, JSON.stringify(res));
    assert.ok(!existsSync(vroot(r)));
    assert.ok(!existsSync(join(r.dir, "data/vendor/tinkerglass/run")));
    assert.ok(vendorRo(r));
  });

  test("when /vendor will not go read-only the error names the deleted file that pins it", async () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r));
    const c = await runFrom(r, currentDir(r), "bin/tg-usbd");
    try {
      rmSync(join(vroot(r), currentDir(r), "bin/tg-usbd"));   // what no tgd path does any more
      const res = tgd(r, "commit", stage(r, { version: "0.2.0" }));
      assert.equal(res.ok, false);
      assert.match(String(res.error), /NOT read-only: Device or resource busy/);
      assert.match(String(res.error), new RegExp(`pid ${c.pid} \\S+/bin/tg-usbd`));
    } finally {
      await stopChild(c);
    }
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

  test("a failed switch (no address with the signature, no /dev/mem): no session, stock UI, not an attempt", async () => {
    for (const [mem, why] of [[true, /no known selinux_state address matched/], [false, /cannot open \/dev\/mem/]] as const) {
      const r = makeRoot();
      installArmed(r);
      if (mem) fakeMem(r.dir, { [MEM_A]: 0x01000101, [MEM_B]: 0 });
      else rmSync(join(r.dir, "dev/mem"));
      assert.equal(await exited(session(r, "boot")), 0);
      if (mem) assert.deepEqual([memWord(r, MEM_A), memWord(r, MEM_B)], [0x01000101, 0], "nothing written");
      assert.equal(read(r, "ui.log"), "", "no modded UI");
      assert.doesNotMatch(ctl(r), /ctl\.stop dji_glasses/, "the stock UI was never stopped");
      assert.equal(read(r, "data/vendor/tinkerglass/state/attempts").trim(), "0");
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
    assert.ok(reap(r.dir).length > 0, "the UI outlives its killed tgd (and is killed here)");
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
      assert.match(describeLeftovers(reap(r.dir)), /dji_glasses/, "the UI outlives its tgd (init's shutdown would end it; killed here)");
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

  // (the host simulation doesn't keep what is below a tmpfs, so the real install reappearing is
  // a hardware check)
  test("leave-ram ends a RAM try at once, without touching /vendor; nothing to leave is fine", () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r, { version: "0.1.0" }));
    tgd(r, "commit", stage(r, { version: "0.2.0" }), "--ram");
    assert.equal(tgd(r, "arm").ok, false, "a RAM try can't arm");
    const before = remounts(r);
    const res = tgd(r, "leave-ram");
    assert.equal(res.ok, true, JSON.stringify(res));
    assert.equal(res.ram, true);
    assert.ok(!tmpfs(r));
    assert.equal((tgd(r, "status") as unknown as { ram: boolean }).ram, false);
    assert.equal(tgd(r, "leave-ram").ram, false);
    assert.equal(remounts(r), before, "/vendor never remounted");
    assert.ok(vendorRo(r));
  });

  test("uninstall of a RAM try unmounts it and keeps a real install below only if asked to remove everything", () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r, { version: "0.1.0" }));
    tgd(r, "commit", stage(r, { version: "0.2.0" }), "--ram");
    assert.match(readlinkSync(join(r.dir, "vendor/tinkerglass/current")), /^v0\.2\.0-/);
    const res = tgd(r, "uninstall");
    assert.equal(res.ok, true, JSON.stringify(res));
    assert.equal(res.ram, true);
    assert.ok(!tmpfs(r));
    assert.ok(!existsSync(join(r.dir, "vendor/tinkerglass")), "uninstall removes everything");
    assert.ok(vendorRo(r));
  });

  test("uninstall with nothing on /vendor does not remount it", () => {
    const r = makeRoot();
    tgd(r, "commit", stage(r), "--ram");
    const before = remounts(r);
    rmSync(join(r.dir, "vendor/tinkerglass"), { recursive: true });   // like a reboot without the mount point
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
