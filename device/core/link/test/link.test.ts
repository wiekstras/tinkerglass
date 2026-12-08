// Host tests for the link (core.link): the host build (-DTG_HOST: paths under $TG_ROOT) with
// fifos as its endpoint files, the TypeScript client of host/core/src/link.ts as the host (so
// they also check that client's hand-written protobuf against the nanopb code), and the test
// playing core.menu (it takes run/menu/launch.req and starts the app).
// Run: pnpm test (or tsx --test device/core/link/test/link.test.ts); Linux and a C compiler (mkfifo, /proc; skipped elsewhere).
import assert from "node:assert/strict";
import { execFileSync, spawn, type ChildProcess } from "node:child_process";
import { copyFileSync, createReadStream, createWriteStream, existsSync, mkdirSync, mkdtempSync, readFileSync, realpathSync, rmSync, symlinkSync, unlinkSync, writeFileSync, type ReadStream, type WriteStream } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { linuxC } from "../../../../host/testing.ts";
import { fileURLToPath } from "node:url";
import { buildHostLink } from "../../../runtime/tgd/test/hostbuild.ts";
import { ClientMessage, Code, ControlLink, FILE_CHUNK, FRAME_HEADER, LinkError, PowerAction, Role, ServerMessage, Topic, frame, settings, type LinkEvent, type Pipe } from "../../../../host/core/src/link.ts";
import { LinkGoggles } from "../../../../host/core/src/goggles.ts";

const { after, before, describe, test } = linuxC;

const REPO = resolve(dirname(fileURLToPath(import.meta.url)), "../../../..");
const BIN = mkdtempSync(join(tmpdir(), "link-bin-"));
const LINK = join(BIN, "tinkerglass_link");
// the apps: our own programs, compiled here. Not copies of sleep/true: where coreutils is one
// multi-call binary (uutils, Ubuntu 26.04) a copy named "app" is neither.
const APPS = { demo: join(BIN, "sleeper"), quick: join(BIN, "exiter") };
const APP_SRC = {
  // a second argument "worker": also a child running this same program, as a network Screen Cast session is
  demo: "#include <stdlib.h>\n#include <unistd.h>\nint main(int c, char **v) { if (c > 2 && fork() == 0) { sleep(30); _exit(0); } sleep(c > 1 ? (unsigned)atoi(v[1]) : 30); return 0; }\n",
  quick: "int main(void) { return 0; }\n",
};
const procs: ChildProcess[] = [];
const sleep = (ms: number) => new Promise((r) => setTimeout(r, ms));
async function until(f: () => boolean, ms = 5000, what = "condition") {
  const end = Date.now() + ms;
  while (Date.now() < end) { if (f()) return; await sleep(20); }
  throw new Error(`timed out waiting for ${what}`);
}

before(() => {
  buildHostLink(REPO, LINK);
  for (const [m, out] of Object.entries(APPS)) {
    writeFileSync(`${out}.c`, APP_SRC[m as keyof typeof APPS]);
    execFileSync("cc", ["-O1", "-o", out, `${out}.c`], { stdio: "inherit" });
  }
});
after(() => {
  for (const p of procs) p.kill("SIGKILL");
  rmSync(BIN, { recursive: true, force: true });
});

interface Root { dir: string; version: string; run: string; env: NodeJS.ProcessEnv; menu?: NodeJS.Timeout }

const MENU = [
  // <id> <priority> <label> <subtitle> <icon> <run> <args>
  "demo.app\t100\tDemo\tA demo\t\tmods/demo/bin/app\t-b",
  "quick.app\t90\tQuick\t\t\tmods/quick/bin/app\t",
  "core.settings.app\t80\tSettings\t\t\tcore/bin/settings\t",
];

const SETTINGS = [
  "tinkerglass-settings\t1",
  "mod\tdemo\tDemo",
  "enum\tdemo\tcolour\tteal\tColour\tteal|amber|ink",
  "live\tdemo\tcolour",
  "int\tdemo\tvolume\t100\tVolume\t10|200|10|%",
  "live\tdemo\tvolume",
  "bool\tdemo\tfast\t0\tFast",
  "string\tdemo\tname\tgoggles\tName",
  "mod\tquick\tQuick",
  "bool\tquick\ton\t1\tOn",
];

function makeRoot(): Root {
  const dir = realpathSync(mkdtempSync(join(tmpdir(), "link-")));
  const version = join(dir, "vendor/tinkerglass/v1-test");
  const run = join(dir, "data/vendor/tinkerglass/run");
  for (const d of ["menu", "link", "demo", "quick"]) mkdirSync(join(run, d), { recursive: true });
  mkdirSync(join(dir, "data/vendor/tinkerglass/log"), { recursive: true });
  for (const f of ["tgc0", "tgc1"]) {
    mkdirSync(join(dir, "dev/usb-ffs", f), { recursive: true });
    for (const ep of ["ep1", "ep2"]) execFileSync("mkfifo", [join(dir, "dev/usb-ffs", f, ep)]);
  }
  // the apps, copied per root (their /proc/<pid>/exe is the copy): demo sleeps, quick exits at once
  for (const [m, bin] of Object.entries(APPS)) {
    mkdirSync(join(version, "mods", m, "bin"), { recursive: true });
    copyFileSync(bin, join(version, "mods", m, "bin/app"));
    execFileSync("chmod", ["755", join(version, "mods", m, "bin/app")]);
  }
  writeFileSync(join(version, "menu"), MENU.join("\n") + "\n");
  writeFileSync(join(version, "settings"), SETTINGS.join("\n") + "\n");
  symlinkSync(version, join(dir, "vendor/tinkerglass/current"));
  mkdirSync(join(dir, "data/vendor/tinkerglass/config"), { recursive: true });
  mkdirSync(join(dir, "data/vendor/tinkerglass/state"), { recursive: true });
  writeFileSync(join(run, "session"), "mode=boot tgd=1 ui=2 started=3 healthy=1\n");
  return { dir, version, run, env: { ...process.env, TG_ROOT: dir } };
}

function startLink(r: Root): ChildProcess {
  const p = spawn(LINK, [r.version], { env: r.env, stdio: "ignore" });
  procs.push(p);
  return p;
}

/** core.menu's part: take the request, start the app; `ready` after readyMs (demo writes it). */
function playMenu(r: Root, opts: { readyMs?: number; startMs?: number; onRequest?: () => void } = {}): string[] {
  const lines: string[] = [];
  const req = join(r.run, "menu/launch.req");
  r.menu = setInterval(() => {
    if (!existsSync(req)) return;
    const line = readFileSync(req, "utf8").trim();
    unlinkSync(req);
    lines.push(line);
    opts.onRequest?.();
    const mod = line.split(" ")[0].split(".")[0];
    setTimeout(() => {
      const app = spawn(join(r.version, "mods", mod, "bin/app"), ["30"], { stdio: "ignore", detached: true });
      procs.push(app);
      if (mod === "demo" && opts.readyMs !== undefined)
        setTimeout(() => writeFileSync(join(r.run, "demo/ready"), `${app.pid}\n`), opts.readyMs);
    }, opts.startMs ?? 0);
  }, 20);
  return lines;
}

function cleanup(r: Root) {
  if (r.menu) clearInterval(r.menu);
}

/** The host end of one control interface: write frames into ep1, read ep2. */
function fifoPipe(r: Root, n: 0 | 1): Pipe & { raw(b: Uint8Array): void } {
  const dir = join(r.dir, "dev/usb-ffs", `tgc${n}`);
  const w: WriteStream = createWriteStream(join(dir, "ep1"));
  const rd: ReadStream = createReadStream(join(dir, "ep2"));
  const chunks: Buffer[] = [];
  let wake: (() => void) | null = null;
  rd.on("data", (c) => { chunks.push(c as Buffer); wake?.(); });
  return {
    raw: (b) => { w.write(b); },
    send: async (b) => { await new Promise<void>((ok, fail) => w.write(b, (e) => (e ? fail(e) : ok()))); },
    recv: async () => {
      while (!chunks.length) await new Promise<void>((ok) => { wake = ok; });
      wake = null;
      return new Uint8Array(chunks.shift()!);
    },
    close: async () => { w.end(); rd.destroy(); },
  };
}

async function connect(r: Root, n: 0 | 1 = 1): Promise<ControlLink & { fifo: ReturnType<typeof fifoPipe> }> {
  const pipe = fifoPipe(r, n);
  const link = new ControlLink(pipe) as ControlLink & { fifo: ReturnType<typeof fifoPipe> };
  link.fifo = pipe;
  return link;
}

// a timeout for the suite (~10 s): a read on a fifo waits for ever, so a broken link would hang the run
describe("core.link", { timeout: 60_000 }, () => {
  test("hello on either interface: the same server, the interface's number, its capabilities", async () => {
    const r = makeRoot();
    startLink(r);
    for (const n of [0, 1] as const) {
      const l = await connect(r, n);
      const w = await l.hello(Role.PC_APP, "test 1.0", 4000);
      assert.deepEqual(w, { protocol: 1, version: "test", interface: n, capabilities: [1, 2, 3, 4, 5, 6, 7] });
      await l.close();
    }
    assert.match(readFileSync(join(r.dir, "data/vendor/tinkerglass/log/tinkerglass.log"), "utf8"), /control 1: hello from "test 1.0" \(role 2, protocol 1\)/);
  });

  test("status: version, session, the installed apps and which of them run", async () => {
    const r = makeRoot();
    startLink(r);
    const l = await connect(r);
    await l.hello(Role.CLI, "test", 4000);
    const app = spawn(join(r.version, "mods/demo/bin/app"), ["30"], { stdio: "ignore" });
    procs.push(app);
    writeFileSync(join(r.run, "demo/ready"), `${app.pid}\n`);
    await sleep(100);
    const s = await l.status();
    assert.equal(s.version, "test");
    assert.equal(s.session, "boot");
    assert.equal(s.healthy, true);
    assert.deepEqual(s.apps.map((a) => a.entry), ["demo.app", "quick.app", "core.settings.app"]);
    assert.deepEqual(s.apps[0], { entry: "demo.app", label: "Demo", pid: app.pid, ready: true });
    assert.equal(s.apps[1].pid, 0);
    app.kill("SIGKILL");
    await l.close();
  });

  test("launch: through the menu's request, waits for ready, answers with the pid", async () => {
    const r = makeRoot();
    startLink(r);
    const lines = playMenu(r, { readyMs: 300 });
    try {
      const l = await connect(r);
      await l.hello(Role.PC_APP, "test", 4000);
      const t0 = performance.now();            // monotonic: the wall clock may be adjusted meanwhile
      const res = await l.launch({ entry: "demo", args: ["-1", "-x"], replace: true, readyTimeoutMs: 5000 });
      assert.equal(res.code, Code.OK);
      assert.equal(res.ready, true);
      assert.ok(performance.now() - t0 >= 250, "answered after ready, not at the start");
      assert.deepEqual(lines, ["demo.app -1 -x"], "the mod id resolves to its entry; args after it");
      assert.equal(readFileSync(join(r.run, "demo/ready"), "utf8").trim(), String(res.pid));

      // running: without replace the answer says so; with replace it starts again (the app takes over)
      const again = await l.launch({ entry: "demo.app", readyTimeoutMs: 1000 });
      assert.equal(again.code, Code.ALREADY_RUNNING);
      assert.equal(again.pid, res.pid);
      assert.equal(again.ready, true);
      const replaced = await l.launch({ entry: "demo.app", replace: true, readyTimeoutMs: 5000 });
      assert.equal(replaced.code, Code.OK);
      assert.notEqual(replaced.pid, res.pid, "a new process, not the old one's ready marker");
      await l.close();
    } finally { cleanup(r); }
  });

  test("launch over a running app: its workers are not the app (the old one leaving, the new one not yet there)", async () => {
    const r = makeRoot();
    startLink(r);
    const old = spawn(join(r.version, "mods/demo/bin/app"), ["30", "worker"], { stdio: "ignore", detached: true });
    procs.push(old);
    const children = `/proc/${old.pid}/task/${old.pid}/children`;
    await until(() => existsSync(children) && readFileSync(children, "utf8").trim() !== "", 5000, "the old app's worker");
    const worker = Number(readFileSync(children, "utf8").trim().split(" ")[0]);
    writeFileSync(join(r.run, "demo/ready"), `${old.pid}\n`);
    // the menu takes the request: the old app stops its worker at 100 ms and leaves at 200 ms, the new app comes at 500 ms
    playMenu(r, { readyMs: 100, startMs: 500, onRequest: () => {
      setTimeout(() => process.kill(worker, "SIGKILL"), 100);
      setTimeout(() => process.kill(old.pid!, "SIGKILL"), 200);
    } });
    try {
      const l = await connect(r);
      await l.hello(Role.PC_APP, "test", 4000);
      const res = await l.launch({ entry: "demo.app", replace: true, readyTimeoutMs: 5000 });
      assert.equal(res.code, Code.OK, "a worker that left is not a start that failed");
      assert.equal(res.ready, true);
      assert.notEqual(res.pid, old.pid);
      assert.notEqual(res.pid, worker);
      assert.equal(readFileSync(join(r.run, "demo/ready"), "utf8").trim(), String(res.pid));
      await l.close();
    } finally { cleanup(r); }
  });

  test("launch errors: unknown entry, bad argument, no menu, exits at start, never ready", async () => {
    const r = makeRoot();
    startLink(r);
    const l = await connect(r);
    await l.hello(Role.PC_APP, "test", 4000);
    const code = async (p: Promise<unknown>) => { try { await p; return -1; } catch (e) { return (e as LinkError).code; } };
    assert.equal(await code(l.launch({ entry: "nope" })), Code.NOT_INSTALLED);
    assert.equal(await code(l.launch({ entry: "demo", args: ["a b"] })), Code.INVALID);
    assert.equal(await code(l.launch({ entry: "" })), Code.INVALID);
    assert.equal(await code(l.launch({ entry: "demo", readyTimeoutMs: 1000 })), Code.NO_UI, "nobody takes the request");
    assert.ok(!existsSync(join(r.run, "menu/launch.req")), "an untaken request is removed");
    playMenu(r);                                   // demo never writes ready
    try {
      assert.equal(await code(l.launch({ entry: "quick", readyTimeoutMs: 2000 })), Code.FAILED);
      assert.equal(await code(l.launch({ entry: "demo", replace: true, readyTimeoutMs: 400 })), Code.TIMEOUT);
      const started = await l.launch({ entry: "quick" });   // no wait: answered once it started
      assert.equal(started.code, Code.OK);
    } catch (e) {
      // `true` may be gone before the link sees it: then it is FAILED, which is right too
      assert.equal((e as LinkError).code, Code.FAILED);
    } finally { cleanup(r); }
    await l.close();
  });

  test("unknown requests, broken frames and a client that went away", async () => {
    const r = makeRoot();
    startLink(r);
    const l = await connect(r);
    l.fifo.raw(Uint8Array.from([0x58, 1, 0, 0, 0, 0, 0, 0]));         // not 'T'
    await sleep(100);
    l.fifo.raw(frame(Uint8Array.from([0x12, 0x05, 0x08, 0x07, 0xf2, 0x01, 0x00])));   // Request{id 7, field 30: unknown}
    // the unknown request is answered; read it raw
    const got = await l.fifo.recv();
    assert.equal(got[0], 0x54);
    const body = got.subarray(FRAME_HEADER);
    assert.deepEqual([...body.subarray(0, 2)], [0x12, body.length - 2], "a Response");
    assert.ok(Buffer.from(body).includes(Buffer.from([0x08, 0x07, 0x10, 0x01])), "id 7, CODE_UNKNOWN_REQUEST");
    await l.close();
    // the next client gets a fresh start
    await sleep(700);
    const l2 = await connect(r);
    assert.equal((await l2.hello(Role.WEB_APP, "again", 4000)).interface, 1);
    await l2.close();
  });

  test("settings: defaults from the schema, values checked, merged key by key, other lines kept", async () => {
    const r = makeRoot();
    startLink(r);
    const conf = join(r.dir, "data/vendor/tinkerglass/config/demo.conf");
    writeFileSync(conf, "colour=amber\nlegacy=1\n");
    const l = await connect(r);
    await l.hello(Role.WEB_APP, "test", 4000);
    const config = async (mod?: string) => Object.fromEntries((await l.getConfig(mod)).mods.map((m) => [m.mod, settings(m.values)]));
    assert.deepEqual(await config("demo"), { demo: { colour: "amber", volume: "100", fast: "0", name: "goggles" } });
    assert.deepEqual(Object.keys(await config()), ["demo", "quick"], "every mod with settings");
    // live keys: no reload; a bad choice and an out-of-range number are corrected
    let set = await l.setConfig("demo", { colour: "purple", volume: "500" }, true);
    assert.deepEqual({ ...set, values: settings(set.values) }, { values: { colour: "teal", volume: "200" }, reloadNeeded: false, reloading: false });
    assert.equal(readFileSync(conf, "utf8"), "colour=teal\nlegacy=1\nvolume=200\n", "merged, the unknown line kept");
    // a key that is not live: a reload, requested with apply
    set = await l.setConfig("demo", { fast: "true" }, true);
    assert.deepEqual({ ...set, values: settings(set.values) }, { values: { fast: "1" }, reloadNeeded: true, reloading: true });
    assert.ok(existsSync(join(r.run, "reload.req")), "tgd's reload request");
    unlinkSync(join(r.run, "reload.req"));
    set = await l.setConfig("demo", { fast: "1" }, true);
    assert.equal(set.reloadNeeded, false, "the same value again changes nothing");
    await assert.rejects(l.setConfig("demo", { nope: "1" }, false), (e: LinkError) => e.code === Code.NOT_FOUND && /no setting "nope"/.test(e.message));
    await assert.rejects(l.getConfig("ghost"), (e: LinkError) => e.code === Code.NOT_FOUND);
    await l.reload();
    assert.ok(existsSync(join(r.run, "reload.req")));
    const schema = await l.getSchema("demo");
    assert.equal(schema.name, "Demo");
    assert.deepEqual(schema.fields.map((f) => [f.key, f.type, f.defaultValue, f.live]),
      [["colour", "enum", "teal", true], ["volume", "int", "100", true], ["fast", "bool", "0", false], ["name", "string", "goggles", false]]);
    assert.deepEqual(schema.fields[0].options, ["teal", "amber", "ink"]);
    assert.deepEqual([schema.fields[1].min, schema.fields[1].max, schema.fields[1].step, schema.fields[1].unit], [10, 200, 10, "%"]);
    await assert.rejects(l.getSchema("ghost"), (e: LinkError) => e.code === Code.NOT_FOUND);
    await l.close();
  });

  test("power: tgd's power request for the session; an action and a session are needed", async () => {
    const r = makeRoot();
    startLink(r);
    const l = await connect(r);
    const req = join(r.run, "power.req");
    l.fifo.raw(frame(ClientMessage.encode({ body: { $case: "request", value: { id: 9, body: { $case: "power", value: { action: PowerAction.UNSPECIFIED } } } } }).finish()));
    const bad = ServerMessage.decode((await l.fifo.recv()).subarray(FRAME_HEADER)).body;
    assert.ok(bad?.$case === "response" && bad.value.id === 9 && bad.value.code === Code.INVALID, "no action");
    assert.ok(!existsSync(req));
    await l.hello(Role.WEB_APP, "test", 4000);
    await assert.rejects(l.power(false), (e: LinkError) => e.code === Code.NO_UI && /no session runs/.test(e.message));
    assert.ok(!existsSync(req), "nobody would take it");
    // the session's lock, held as tgd start holds it
    const lock = join(r.run, "session.lock");
    const holder = spawn("flock", ["-x", lock, "sleep", "30"], { stdio: "ignore" });
    procs.push(holder);
    const held = () => { try { execFileSync("flock", ["-xn", lock, "true"]); return false; } catch { return true; } };
    await until(held, 2000, "the session lock");
    await l.power(false);
    assert.equal(readFileSync(req, "utf8"), "reboot\n");
    await l.power(true);
    assert.equal(readFileSync(req, "utf8"), "off\n", "as `tgd power off` writes it");
    await l.close();
  });

  test("files: read pieces (from the end too), write whole files in pieces, delete; /system and /vendor refused", async () => {
    const r = makeRoot();
    startLink(r);
    const l = await connect(r);
    await l.hello(Role.WEB_APP, "test", 4000);
    const big = Uint8Array.from({ length: FILE_CHUNK * 2 + 100 }, (_, i) => i % 251);
    const path = "/data/vendor/tinkerglass/data/demo/pic.jpg";
    await l.writeFile(path, big);
    const real = join(r.dir, path);
    assert.deepEqual(new Uint8Array(readFileSync(real)), big);
    assert.ok(!existsSync(`${real}.part`), "renamed into place");
    assert.deepEqual(await l.readWhole(path), big);
    const end = await l.readFile(path, -10);
    assert.deepEqual([end.size, end.offset, end.data.length], [big.length, big.length - 10, 10]);
    assert.equal((await l.readFile("/data/nothing/here")).exists, false);
    await l.writeFile("/data/vendor/tinkerglass/data/demo/empty", new Uint8Array());
    assert.equal(readFileSync(join(r.dir, "data/vendor/tinkerglass/data/demo/empty")).length, 0);
    await l.removeFile(path);
    assert.ok(!existsSync(real));
    await assert.rejects(l.writeFile("/vendor/tinkerglass/x", new Uint8Array([1])), (e: LinkError) => e.code === Code.DENIED);
    await assert.rejects(l.writeFile("/system/etc/x", new Uint8Array([1])), (e: LinkError) => e.code === Code.DENIED);
    await assert.rejects(l.readFile("relative/path"), (e: LinkError) => e.code === Code.INVALID);
    await assert.rejects(l.writeFile("/data/../vendor/x", new Uint8Array([1])), (e: LinkError) => e.code === Code.INVALID);
    for (const sneaky of ["//system/etc/x", "/data//x", "//vendor/tinkerglass/x", "/data/x/"])
      await assert.rejects(l.writeFile(sneaky, new Uint8Array([1])), (e: LinkError) => e.code === Code.INVALID, sneaky);
    assert.ok(!existsSync(join(r.dir, "system/etc/x")) && !existsSync(join(r.dir, "vendor/tinkerglass/x")));
    assert.match(await l.diskUsage(), /^Filesystem 1K-blocks Used Available Use% Mounted on\n/);
    await l.close();
  });

  test("the web app's view: tgd's status, the log's last lines across its rotation, memory", async () => {
    const r = makeRoot();
    const tgd = join(r.dir, "fake-tgd");
    writeFileSync(tgd, "#!/bin/sh\necho 'tgd: noise'\necho '{\"ok\":true,\"installed\":true,\"version\":\"9.9\"}'\n");
    execFileSync("chmod", ["755", tgd]);
    const p = spawn(LINK, [r.version], { env: { ...r.env, TG_LINK_TGD: tgd }, stdio: "ignore" });
    procs.push(p);
    const log = join(r.dir, "data/vendor/tinkerglass/log/tinkerglass.log");
    await until(() => existsSync(log), 3000, "the link's first log line");
    const l = await connect(r);
    await l.hello(Role.WEB_APP, "test", 4000);
    const g = new LinkGoggles(l);
    assert.equal((await g.status())?.version, "9.9", "tgd's JSON line, the noise before it skipped");
    const lines = (n: number, from: number) => Array.from({ length: n }, (_, i) => `line ${from + i} ${"x".repeat(80)}`).join("\n") + "\n";
    writeFileSync(`${log}.1`, lines(300, 0));
    writeFileSync(log, lines(200, 300));
    const tail = (await g.log(250)).split("\n");
    assert.equal(tail.length, 250);
    assert.match(tail[0], /^line 250 /);
    assert.match(tail.at(-1)!, /^line 499 /);
    assert.equal(await g.tail("/data/none.log", 5), "");
    assert.ok((await g.systemInfo()).memory, "/proc/meminfo over the link");
    await l.close();
  });

  test("events: a subscriber hears of settings and status changes, between its answers", async () => {
    const r = makeRoot();
    startLink(r);
    const l = await connect(r);
    await l.hello(Role.WEB_APP, "test", 4000);
    const seen: LinkEvent[] = [];
    l.onEvent((e) => seen.push(e));
    await l.subscribe([Topic.STATUS, Topic.CONFIG]);
    await sleep(700);
    writeFileSync(join(r.dir, "data/vendor/tinkerglass/config/quick.conf"), "on=0\n");
    await until(() => seen.some((e) => e.$case === "config" && e.value.mod === "quick"), 3000, "the config event");
    writeFileSync(join(r.run, "session"), "mode=boot tgd=1 ui=5 started=4 healthy=0\n");
    await until(() => seen.some((e) => e.$case === "status"), 3000, "the status event");
    // answers still find their requests between events
    assert.equal(settings((await l.getConfig("quick")).mods[0].values).on, "0");
    await l.close();
  });

  test("SIGTERM stops it while it waits in its endpoints", async () => {
    const r = makeRoot();
    const p = startLink(r);
    const log = join(r.dir, "data/vendor/tinkerglass/log/tinkerglass.log");
    await until(() => existsSync(log) && readFileSync(log, "utf8").includes("started"), 3000, "start");
    await sleep(200);
    const t0 = Date.now();
    p.kill("SIGTERM");
    await new Promise((ok) => p.on("exit", ok));
    assert.ok(Date.now() - t0 < 2500, "bounded");
    assert.equal(p.exitCode, 0);
  });

  test("one link at a time", async () => {
    const r = makeRoot();
    startLink(r);
    await sleep(200);
    const p2 = startLink(r);
    await new Promise((ok) => p2.on("exit", ok));
    assert.equal(p2.exitCode, 1);
  });
});
