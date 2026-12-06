// PC Display as a hub client: the host bridge (no video) against the host hub (fake MCU, see
// device/core/hub/mcu_fake.c) and a TCP client standing in for the PC.
import assert from "node:assert/strict";
import { execFileSync, spawn, spawnSync, type ChildProcess } from "node:child_process";
import { existsSync, mkdirSync, readFileSync, rmSync, symlinkSync } from "node:fs";
import { createServer, Socket } from "node:net";
import { dirname, join, resolve } from "node:path";
import { linuxC } from "../../../host/testing.ts";
import { fileURLToPath } from "node:url";
import { buildHostHub } from "../../../device/runtime/tgd/test/hostbuild.ts";
import { CONTROL, RecordReader, decode, encode } from "../web/wire.ts";
import { tmpDir } from "../../../host/leftovers.ts";

const { after, before, test } = linuxC;

const REPO = resolve(dirname(fileURLToPath(import.meta.url)), "../../..");
const BIN = tmpDir("pcd-ht-");
const HUB = join(BIN, "tinkerglass_hub");
const BRIDGE = join(BIN, "pcdisplay_bridge_host");
const procs: ChildProcess[] = [];

before(() => {
  buildHostHub(REPO, HUB);
  execFileSync(join(REPO, "mods/pcdisplay/bridge/build.sh"), [BIN], { stdio: "ignore" });
});
after(() => {
  for (const p of procs) p.kill("SIGKILL");
  rmSync(BIN, { recursive: true, force: true });
});

const sleep = (ms: number) => new Promise((r) => setTimeout(r, ms));
async function until(f: () => boolean, ms = 6000, what = "condition") {
  const end = Date.now() + ms;
  while (Date.now() < end) { if (f()) return; await sleep(25); }
  throw new Error(`timed out waiting for ${what}`);
}

function makeRoot() {
  const dir = tmpDir("pcd-");
  for (const d of ["run/hub", "run/pcdisplay", "log"]) mkdirSync(join(dir, "data/vendor/tinkerglass", d), { recursive: true });
  assert.ok(join(dir, "data/vendor/tinkerglass/run/hub/hub.sock").length < 108, "socket path fits sun_path");
  // the installed hub, where `pcdisplay_bridge -Z` looks for it
  mkdirSync(join(dir, "vendor/tinkerglass/current/core/bin"), { recursive: true });
  symlinkSync(HUB, join(dir, "vendor/tinkerglass/current/core/bin/tinkerglass_hub"));
  const env = { ...process.env, TG_ROOT: dir, TG_RUN_ROOT: join(dir, "data/vendor/tinkerglass/run"),
    TG_RUN_DIR: join(dir, "data/vendor/tinkerglass/run/pcdisplay") };
  return { dir, env };
}
type Root = ReturnType<typeof makeRoot>;
const read = (r: Root, p: string) => (existsSync(join(r.dir, p)) ? readFileSync(join(r.dir, p), "utf8") : "");
const mcu = (r: Root) => read(r, "mcu").trim();

async function freePort(): Promise<number> {
  return new Promise((ok) => {
    const s = createServer().listen(0, "127.0.0.1", () => {
      const a = s.address();
      s.close(() => ok(typeof a === "object" && a ? a.port : 0));
    });
  });
}

/** A PC: connects to the bridge, counts Pose messages, collects Log lines. */
async function pc(port: number) {
  let sock: Socket | null = null;
  for (let i = 0; i < 100 && !sock; i++) {
    sock = await new Promise<Socket | null>((ok) => {
      const c = new Socket();
      c.once("connect", () => ok(c)).once("error", () => { c.destroy(); ok(null); });
      c.connect(port, "127.0.0.1");
    });
    if (!sock) await sleep(50);
  }
  assert.ok(sock, "bridge not listening");
  const state = { poses: 0, logs: [] as string[], lastYaw: 0 };
  const records = new RecordReader();
  sock.on("data", (d: Buffer) => {
    for (const r of records.push(d)) {
      const m = decode(r);
      if (m.type === "pose") { state.poses++; state.lastYaw = m.pose.yaw; }
      if (m.type === "log") state.logs.push(m.line);
    }
  });
  const headtrack = (on: boolean) => sock!.write(encode.control(CONTROL.HEADTRACK, on));
  return { sock, state, headtrack };
}

async function startBridge(r: Root) {
  const port = await freePort();
  const b = spawn(BRIDGE, ["-V", "-p", String(port), "-l", "-"], { env: r.env, stdio: "ignore" });
  procs.push(b);
  return { b, port };
}

test("the bridge subscribes while the PC asks for head tracking and unsubscribes when it stops", { timeout: 60_000 }, async () => {
  const r = makeRoot();
  const hub = spawn(HUB, [], { env: r.env, stdio: "ignore" });
  procs.push(hub);
  await until(() => existsSync(join(r.dir, "data/vendor/tinkerglass/run/hub/hub.sock")), 4000, "hub");
  const { b, port } = await startBridge(r);
  const c = await pc(port);
  await sleep(300);
  assert.equal(mcu(r), "", "nothing started before the PC asks");
  c.headtrack(true);
  await until(() => c.state.poses >= 100, 6000, "poses");
  assert.equal(mcu(r), "on");
  assert.ok(c.state.logs.some((l) => /subscribed to the hub's IMU/.test(l)), c.state.logs.join(" | "));
  assert.ok(Math.abs(c.state.lastYaw) < 180);
  // a running hub owns the stream: the bridge's -Z leaves it alone
  const z = spawnSync(BRIDGE, ["-Z"], { env: r.env, encoding: "utf8" });
  assert.match(z.stderr, /MCU attitude stream belongs to the running hub/);
  assert.equal(mcu(r), "on");
  c.headtrack(false);
  await until(() => mcu(r) === "off", 3000, "MCU off after the PC turned head tracking off");
  const n = c.state.poses;
  await sleep(300);
  assert.ok(c.state.poses - n <= 2, "no more poses");
  // on again, then the PC disconnects: the bridge unsubscribes
  c.headtrack(true);
  await until(() => mcu(r) === "on", 4000, "on again");
  c.sock.destroy();
  await until(() => mcu(r) === "off", 3000, "MCU off after the PC left");
  b.kill("SIGTERM");
  hub.kill("SIGTERM");
});

test("without a hub: no head tracking, nothing sent, and -Z says why", { timeout: 60_000 }, async () => {
  const r = makeRoot();
  const { b, port } = await startBridge(r);
  const c = await pc(port);
  c.headtrack(true);
  await until(() => c.state.logs.some((l) => /no hub running/.test(l)), 4000, "log line");
  assert.equal(c.state.poses, 0);
  assert.equal(mcu(r), "");
  // a hub that starts later is picked up (the bridge retries once a second)
  const hub = spawn(HUB, [], { env: r.env, stdio: "ignore" });
  procs.push(hub);
  await until(() => c.state.poses >= 20, 8000, "poses from the late hub");
  hub.kill("SIGKILL");                                        // its helper stops the MCU
  await until(() => mcu(r) === "off", 3000, "MCU off");
  b.kill("SIGTERM");
  // no hub running: -Z sends the stop itself (through the hub binary)
  const z = spawnSync(BRIDGE, ["-Z"], { env: r.env, encoding: "utf8" });
  assert.match(z.stderr, /MCU attitude stop -> imu:2: acknowledged/);
  // no hub installed at all
  rmSync(join(r.dir, "vendor/tinkerglass/current/core/bin/tinkerglass_hub"));
  const z2 = spawnSync(BRIDGE, ["-Z"], { env: r.env, encoding: "utf8" });
  assert.equal(z2.status, 1);
  assert.match(z2.stderr, /MCU attitude: no tinkerglass hub at .*this bridge never starts the stream/);
});
