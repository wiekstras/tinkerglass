// Host tests for the hub (core.hub) and its IMU provider: the hub built for the host (-DTG_HOST:
// paths under $TG_ROOT, a fake MCU whose state is the file $TG_ROOT/mcu and whose commands are
// lines in $TG_ROOT/mcu.log), clients built on the SDK helper (device/sdk/tg_hub.h).
// Run: pnpm test (or tsx --test device/core/hub/test/hub.test.ts)
import assert from "node:assert/strict";
import { execFileSync, spawn, spawnSync, type ChildProcess } from "node:child_process";
import { createHash } from "node:crypto";
import { existsSync, mkdirSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { linuxC } from "../../../../host/testing.ts";
import { fileURLToPath } from "node:url";
import { buildHostTgd, buildHostHub, fakeEnv, makeFakeRoot } from "../../../runtime/tgd/test/hostbuild.ts";
import { tmpDir } from "../../../../host/leftovers.ts";

const { after, before, describe, test } = linuxC;

const REPO = resolve(dirname(fileURLToPath(import.meta.url)), "../../../..");
const BIN = tmpDir("hub-bin-");
const HUB = join(BIN, "tinkerglass_hub");
const CLIENT = join(BIN, "client");
const TGD = join(BIN, "tgd");
const procs: ChildProcess[] = [];

before(() => {
  buildHostHub(REPO, HUB);
  buildHostTgd(REPO, TGD);
  execFileSync("cc", ["-O1", "-g", "-Wall", "-Wextra", "-Werror", "-std=gnu11", "-I", join(REPO, "device/sdk"),
    "-o", CLIENT, join(REPO, "device/core/hub/test/client.c"), "-lm"], { stdio: "inherit" });
});
after(() => {
  for (const p of procs) p.kill("SIGKILL");
  rmSync(BIN, { recursive: true, force: true });
});

interface Root { dir: string; env: NodeJS.ProcessEnv }

function makeRoot(env: NodeJS.ProcessEnv = {}): Root {
  const dir = tmpDir("hub-");
  for (const d of ["run/hub", "log"]) mkdirSync(join(dir, "data/vendor/tinkerglass", d), { recursive: true });
  const run = join(dir, "data/vendor/tinkerglass/run");
  assert.ok(join(run, "hub/hub.sock").length < 108, "socket path fits sun_path");
  return { dir, env: { ...process.env, TG_ROOT: dir, TG_RUN_ROOT: run, ...env } };
}

const sleep = (ms: number) => new Promise((r) => setTimeout(r, ms));
async function until(f: () => boolean, ms = 6000, what = "condition") {
  const end = Date.now() + ms;
  while (Date.now() < end) { if (f()) return; await sleep(25); }
  throw new Error(`timed out waiting for ${what}`);
}
const read = (r: Root, p: string) => (existsSync(join(r.dir, p)) ? readFileSync(join(r.dir, p), "utf8") : "");
const mcu = (r: Root) => read(r, "mcu").trim();                       // "on" | "off" | ""
const mcuLog = (r: Root) => read(r, "mcu.log").split("\n").filter(Boolean);
const starts = (r: Root) => mcuLog(r).filter((l) => l.startsWith("start")).length;
const stops = (r: Root) => mcuLog(r).filter((l) => l.startsWith("stop")).length;
const marker = (r: Root) => existsSync(join(r.dir, "data/vendor/tinkerglass/run/hub/imu_on"));
const log = (r: Root) => read(r, "data/vendor/tinkerglass/log/tinkerglass.log");
const exited = (c: ChildProcess) => new Promise<number | null>((res) => {
  if (c.exitCode !== null || c.signalCode !== null) res(c.exitCode); else c.on("exit", (code) => res(code));
});

async function startHub(r: Root): Promise<ChildProcess> {
  const h = spawn(HUB, [], { env: r.env, stdio: "ignore" });
  procs.push(h);
  await until(() => existsSync(join(r.dir, "data/vendor/tinkerglass/run/hub/hub.sock")), 4000, "hub socket");
  return h;
}

interface Client { p: ChildProcess; out: () => string }
function client(r: Root, ...args: string[]): Client {
  const p = spawn(CLIENT, args, { env: r.env, stdio: ["ignore", "pipe", "inherit"] });
  procs.push(p);
  let out = "";
  p.stdout!.on("data", (d) => { out += d; });
  return { p, out: () => out };
}
async function run(r: Root, ...args: string[]): Promise<string> {
  const c = client(r, ...args);
  await exited(c.p);
  return c.out();
}
/** samples counted by a `hold` client so far (it prints a line per 50) */
const held = (c: Client) => [...c.out().matchAll(/samples (\d+)/g)].reduce((s, m) => s + Number(m[1]), 0);

async function stopHub(h: ChildProcess) {
  h.kill("SIGTERM");
  await exited(h);
}

describe("hub: IMU provider", () => {
  test("a subscriber gets the stream at 100 Hz; the first subscriber starts it, the last unsubscribe stops it", async () => {
    const r = makeRoot();
    const h = await startHub(r);
    assert.equal(mcu(r), "", "nothing sent without subscribers");
    const t0 = Date.now();
    const out = await run(r, "a", "sub", "100");
    const ms = Date.now() - t0;
    assert.match(out, /welcome pid=\d+ topics=2\n/);
    assert.match(out, /subscribe 0\n/);
    assert.match(out, /samples 100 first=\d+ last=\d+ gaps=0 events=0\n/);
    assert.match(out, /unsubscribe 0\n/);
    assert.ok(ms > 800 && ms < 4000, `100 samples in ${ms} ms`);
    await until(() => mcu(r) === "off", 3000, "MCU off");
    assert.equal(starts(r), 1);
    assert.equal(stops(r), 1);
    // the hub removes the marker after the MCU acknowledges the stop, a moment after "off"
    await until(() => !marker(r), 3000, "marker removed after the acknowledged stop");
    await stopHub(h);
    assert.equal(stops(r), 1, "nothing more to stop at exit");
  });

  test("fan-out: several clients share one stream; refcounted start and stop; a dead client counts as gone", async () => {
    const r = makeRoot();
    const h = await startHub(r);
    const a = client(r, "a", "hold"), b = client(r, "b", "hold");
    await until(() => held(a) >= 50 && held(b) >= 50, 6000, "both clients streaming");
    const c = await run(r, "c", "sub", "50");
    assert.match(c, /samples 50 first=\d+ last=\d+ gaps=0/);
    assert.equal(starts(r), 1, "one MCU start for three subscribers");
    assert.equal(mcu(r), "on");
    a.p.kill("SIGKILL");                                        // dies without unsubscribing
    await exited(a.p);
    const before = held(b);
    await until(() => held(b) >= before + 50, 3000, "b keeps receiving");
    assert.equal(mcu(r), "on", "b still subscribed");
    assert.equal(stops(r), 0);
    b.p.kill("SIGKILL");
    await until(() => mcu(r) === "off", 3000, "MCU off after the last client died");
    assert.deepEqual([starts(r), stops(r)], [1, 1]);
    assert.match(log(r), /client b \(pid \d+\) left/);
    await stopHub(h);
  });

  test("a slow client loses samples, nobody else does", async () => {
    const r = makeRoot();
    const h = await startHub(r);
    const fast = client(r, "fast", "hold");
    const slow = client(r, "slow", "slow", "1500", "100");    // reads nothing for 1.5 s, then past its backlog
    await sleep(200);
    const t0 = Date.now();
    const other = await run(r, "other", "sub", "100");
    assert.match(other, /samples 100 .*gaps=0/, "a fast reader misses nothing while another one stalls");
    assert.ok(Date.now() - t0 < 2500, "and is not slowed down");
    await exited(slow.p);
    const m = slow.out().match(/samples (\d+) first=\d+ last=\d+ gaps=(\d+)/);
    assert.ok(m, slow.out());
    assert.equal(Number(m[1]), 100);
    assert.ok(Number(m[2]) > 50, `the slow client missed samples (gaps=${m[2]})`);
    assert.match(fast.out(), /gaps=0/);
    assert.doesNotMatch(fast.out(), /gaps=[1-9]/);
    fast.p.kill("SIGKILL");
    await until(() => mcu(r) === "off", 3000, "MCU off");
    assert.match(log(r), /client slow \(pid \d+\) left after [\d.]+ s: \d+ samples, [1-9]\d* dropped/);
    await stopHub(h);
  });

  test("the hub is killed: its helper sends the stop", async () => {
    const r = makeRoot();
    const h = await startHub(r);
    const a = client(r, "a", "hold");
    await until(() => held(a) >= 50, 6000, "streaming");
    h.kill("SIGKILL");
    await until(() => mcu(r) === "off", 3000, "MCU off after the hub died");
    assert.equal(stops(r), 1);
    const helper = mcuLog(r)[0].split(" ")[1];
    assert.equal(mcuLog(r)[1], `stop ${helper}`, "the helper itself (parent-death signal)");
    await until(() => !marker(r), 3000, "marker removed");
    assert.equal(await exited(a.p), 1, "the client saw the hub go");
    assert.match(a.out(), /closed/);
  });

  test("the helper dies: the hub sends the stop, tells the subscribers and starts it again", async () => {
    const r = makeRoot({ TG_TEST_IMU: "crash-once" });
    const h = await startHub(r);
    const a = client(r, "a", "hold");
    await until(() => starts(r) === 2, 8000, "second start");
    const l = mcuLog(r);
    assert.equal(l[0].split(" ")[0], "start");
    assert.equal(l[1].split(" ")[0], "stop", "stop before the new start");
    assert.notEqual(l[1].split(" ")[1], l[0].split(" ")[1], "sent by the stopper, not the dead helper");
    await until(() => mcu(r) === "on", 3000, "MCU on after the restart");   // the state file follows the start line
    await until(() => /event -6/.test(a.out()), 3000, "TG_HUB_E_FAILED event");
    const n = held(a);
    await until(() => held(a) >= n + 50, 4000, "streaming again");
    a.p.kill("SIGKILL");
    await until(() => mcu(r) === "off", 3000, "MCU off");
    assert.match(log(r), /helper killed by signal 11/);
    await stopHub(h);
  });

  test("hub and helper die together: the marker makes the next hub send the stop", async () => {
    const r = makeRoot();
    const h = await startHub(r);
    const a = client(r, "a", "hold");
    await until(() => held(a) >= 50, 6000, "streaming");
    const helper = Number(mcuLog(r)[0].split(" ")[1]);
    process.kill(helper, "SIGSTOP");                            // it can't react to its parent's death
    h.kill("SIGKILL");
    await exited(h);
    process.kill(helper, "SIGKILL");
    await sleep(100);
    assert.equal(mcu(r), "on", "the stream outlives both");
    assert.ok(marker(r));
    const h2 = await startHub(r);
    await until(() => mcu(r) === "off", 4000, "stopper of the new hub");
    await until(() => !marker(r), 3000, "marker removed");
    assert.match(log(r), /an earlier helper may have left the MCU stream on/);
    await stopHub(h2);
  });

  test("the helper hangs in its stop: the hub kills it at exit and runs the stopper", async () => {
    const r = makeRoot({ TG_TEST_IMU: "hang" });
    const h = await startHub(r);
    const a = client(r, "a", "hold");
    await until(() => held(a) >= 50, 6000, "streaming");
    const t0 = Date.now();
    await stopHub(h);
    const ms = Date.now() - t0;
    assert.equal(mcu(r), "off");
    assert.ok(ms >= 1400 && ms < 5000, `stopped in ${ms} ms`);
    assert.match(log(r), /helper did not stop in 1500 ms, killing it/);
    assert.match(log(r), /stopper done/);
  });

  test("test:3 unavailable: nothing is started, subscribers hear why, the hub retries", async () => {
    const r = makeRoot({ TG_TEST_IMU: "unavailable" });
    const h = await startHub(r);
    const a = client(r, "a", "hold");
    await until(() => /event -5/.test(a.out()), 3000, "TG_HUB_E_UNAVAILABLE event");
    assert.deepEqual(mcuLog(r), [], "neither start nor stop");
    a.p.kill("SIGKILL");
    await stopHub(h);
    assert.deepEqual(mcuLog(r), []);
  });

  test("packets that are not a unit quaternion are dropped by the helper", async () => {
    const r = makeRoot({ TG_TEST_IMU: "bad" });
    const h = await startHub(r);
    const out = await run(r, "a", "sub", "30");
    assert.match(out, /samples 30 .*gaps=0/, "the client exits with an error on a bad sample");
    await stopHub(h);
  });
});

describe("hub: protocol", () => {
  test("another protocol version is refused cleanly, others keep working", async () => {
    const r = makeRoot();
    const h = await startHub(r);
    const out = await run(r, "future", "version", "2");
    assert.match(out, /reply type=0x81 status=-1 version=1 seq=7\nthen closed\n/);
    assert.match(log(r), /speaks hub protocol 2, this hub 1: refused/);
    assert.match(await run(r, "a", "sub", "10"), /samples 10 /);
    await stopHub(h);
  });

  test("garbage and unknown topics are refused", async () => {
    const r = makeRoot();
    const h = await startHub(r);
    assert.match(await run(r, "x", "garbage"), /reply status=-2\nthen closed\n/);
    assert.match(await run(r, "x", "topic", "5"), /subscribe -3\n/);
    assert.equal(mcu(r), "");
    await stopHub(h);
  });

  test("no hub: clients get TG_HUB_E_NOHUB", async () => {
    const r = makeRoot();
    assert.match(await run(r, "a", "sub", "1"), /^open -7 no hub running/);
  });

  test("at most hub_clients_max clients", async () => {
    const r = makeRoot();
    const h = await startHub(r);
    const max = 16;
    const cs = Array.from({ length: max }, (_, i) => client(r, `c${i}`, "topic", "5"));
    // `topic` clients exit at once; hold the slots with clients that stay
    for (const c of cs) await exited(c.p);
    const holds = Array.from({ length: max }, (_, i) => client(r, `h${i}`, "hold"));
    await until(() => holds.every((c) => /subscribe 0/.test(c.out())), 6000, "all subscribed");
    assert.match(await run(r, "extra", "sub", "1"), /^open -4 too many hub clients/);
    for (const c of holds) c.p.kill("SIGKILL");
    await until(() => mcu(r) === "off", 3000, "MCU off");
    assert.deepEqual([starts(r), stops(r)], [1, 1]);
    await stopHub(h);
  });

  test("only one hub at a time", async () => {
    const r = makeRoot();
    const h = await startHub(r);
    const p = spawnSync(HUB, [], { env: r.env, timeout: 5000 });
    assert.equal(p.status, 1);
    assert.match(log(r), /another hub is running/);
    await stopHub(h);
  });
});

describe("hub: -Z (recovery stopper)", () => {
  test("leaves a running hub's stream alone unless forced; sends the stop when no hub runs", async () => {
    const r = makeRoot();
    const h = await startHub(r);
    const a = client(r, "a", "hold");
    await until(() => held(a) >= 50, 6000, "streaming");
    let p = spawnSync(HUB, ["-Z"], { env: r.env, encoding: "utf8" });
    assert.equal(p.status, 0);
    assert.match(p.stderr, /MCU attitude stream belongs to the running hub \(pid \d+\)/);
    assert.equal(mcu(r), "on");
    p = spawnSync(HUB, ["-Z", "-f"], { env: r.env, encoding: "utf8" });
    assert.equal(p.status, 0);
    assert.match(p.stderr, /MCU attitude stop -> imu:2: acknowledged/);
    assert.equal(mcu(r), "off");
    a.p.kill("SIGKILL");
    await stopHub(h);
    p = spawnSync(HUB, ["-Z"], { env: r.env, encoding: "utf8" });
    assert.equal(p.status, 0);
    assert.match(p.stderr, /acknowledged/);
  });
});

describe("hub under tgd", () => {
  /** an install with the real (host) hub, committed by the real (host) tgd */
  function install(): Root {
    const dir = tmpDir("hub-tgd-");
    makeFakeRoot(dir);
    const st = join(dir, "data/vendor/tinkerglass/stage");
    const files: [string, Buffer, string, string][] = [
      ["bin/tgd", Buffer.from("tgd"), "0755", "exec"],
      ["lib/loader.so", Buffer.from("loader"), "0644", "lib"],
      ["core/display.so", Buffer.from("display"), "0644", "lib"],
      ["core/bin/tinkerglass_hub", readFileSync(HUB), "0755", "exec"],
    ];
    const sha = (b: Buffer) => createHash("sha256").update(b).digest("hex");
    const lines = ["tinkerglass-index 1", "version 0.1.0", "id 0123abcd", "sdk 1"];
    for (const [path, data, mode, label] of files) {
      mkdirSync(dirname(join(st, "files", path)), { recursive: true });
      writeFileSync(join(st, "files", path), data);
      lines.push(`file ${path} ${mode} ${label} ${sha(data)} ${data.length}`);
    }
    lines.push("preload lib/loader.so", "preload core/display.so", "mod core.display 1.0.0 core", "mod core.hub 1.0.0 core",
      "dir display", "dir hub");
    writeFileSync(join(st, "index"), lines.join("\n") + "\n");
    const env = { ...fakeEnv(dir), TG_RUN_ROOT: join(dir, "data/vendor/tinkerglass/run") };
    const c = spawnSync(TGD, ["commit", "/data/vendor/tinkerglass/stage"], { env, encoding: "utf8" });
    assert.match(c.stdout, /"ok":true/, c.stdout + c.stderr);
    return { dir, env };
  }

  test("tgd starts the hub with the session; a client streams; a hub crash restarts it; tgd stop stops the MCU", async () => {
    const r = install();
    const s = spawn(TGD, ["start"], { env: r.env, stdio: "ignore" });
    procs.push(s);
    await until(() => existsSync(join(r.dir, "data/vendor/tinkerglass/run/hub/hub.sock")), 6000, "hub socket");
    const a = client(r, "a", "hold");
    await until(() => held(a) >= 50, 6000, "streaming");
    const hubPid = Number(read(r, "data/vendor/tinkerglass/run/hub/hub.lock").trim());
    process.kill(hubPid, "SIGKILL");                            // a hub crash
    await until(() => mcu(r) === "off", 3000, "the helper stopped the MCU");
    assert.equal(await exited(a.p), 1);
    await until(() => /hub killed by signal 9/.test(log(r)) && /hub started/.test(log(r).split("hub killed")[1] ?? ""),
      6000, "restart");
    await until(() => existsSync(join(r.dir, "data/vendor/tinkerglass/run/hub/hub.sock")), 6000, "socket again");
    const b = client(r, "b", "hold");
    await until(() => held(b) >= 50, 6000, "streaming from the new hub");
    assert.equal(mcu(r), "on");
    assert.match(spawnSync(TGD, ["stop"], { env: r.env, encoding: "utf8" }).stdout, /"ok":true/);
    await exited(s);
    assert.equal(mcu(r), "off", "the session's end stopped the stream");
    assert.deepEqual([starts(r), stops(r)], [2, 2]);
    assert.ok(!marker(r));
    assert.equal(await exited(b.p), 1);
  });
});
