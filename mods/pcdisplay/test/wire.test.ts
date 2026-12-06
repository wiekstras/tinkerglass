// The web panel's protobuf codec: known bytes, and a conversation with the real bridge (host
// build, null decoder: every access unit counts as shown).
import assert from "node:assert/strict";
import { execFileSync, spawn, spawnSync, type ChildProcess } from "node:child_process";
import { rmSync } from "node:fs";
import { createServer, Socket } from "node:net";
import { dirname, join, resolve } from "node:path";
import { after, test } from "node:test";
import { fileURLToPath } from "node:url";
import { CAP, CODEC, CONFIGURE, CONTROL, EP_VERSION, RecordReader, decode, encode, type Incoming } from "../web/wire.ts";
import { tmpDir } from "../../../host/leftovers.ts";

const REPO = resolve(dirname(fileURLToPath(import.meta.url)), "../../..");
const TMP = tmpDir("wire-");
let bridge: ChildProcess | undefined;
after(() => { bridge?.kill("SIGKILL"); rmSync(TMP, { recursive: true, force: true }); });
const hasCc = spawnSync("gcc", ["--version"]).status === 0;
const hex = (b: Uint8Array) => Buffer.from(b).toString("hex");

// the expected bytes come from Google's protobuf encoder run on eyepiece-rpc.proto
test("records: 4-byte big-endian length, then the Envelope (field numbers of eyepiece-rpc.proto)", () => {
  assert.equal(hex(encode.configure("7", CODEC.HEVC)), "000000080a01378a04020801");
  assert.equal(hex(encode.ping(300)), "000000069a030308ac02");
  assert.equal(hex(encode.control(CONTROL.HEADTRACK, true)), "00000007a2030408031001");
});

test("video carries the access unit as a length-delimited field", () => {
  assert.equal(hex(encode.video(5, CODEC.H264, true, new Uint8Array([1, 2, 3]))), "0000000c920309080518012203010203");
});

test("incoming messages decode", () => {
  const dec = (h: string) => decode(Buffer.from(h, "hex"));
  const info = dec("da030c080410800f18b80820023024") as Extract<Incoming, { type: "info" }>;
  assert.equal(info.type, "info");
  assert.deepEqual(info.info, { version: 4, width: 1920, height: 1080, decoder: 2, headtrack: 0, flags: 36 });
  assert.equal(info.info.flags & CAP.PANE_BGRA, 4);
  const ack = dec("0a01319204021003") as Extract<Incoming, { type: "configure_ack" }>;
  assert.deepEqual([ack.type, ack.id, ack.status], ["configure_ack", "1", CONFIGURE.UNSUPPORTED]);
  const pose = dec("8a020b0d0000c03f206328013003") as Extract<Incoming, { type: "pose" }>;     // floats are wire type 5
  assert.deepEqual(pose.pose, { yaw: 1.5, pitch: 0, roll: 0, deviceUs: 99, active: true, source: 3 });
  assert.equal(dec("").type, "unknown");
});

test("a record reader cuts a stream anywhere and rejects nonsense lengths", () => {
  const a = encode.ping(1), b = encode.ping(2);
  const all = Uint8Array.from([...a, ...b]);
  const r = new RecordReader();
  const got: Uint8Array[] = [];
  for (let i = 0; i < all.length; i += 3) got.push(...r.push(all.subarray(i, i + 3)));
  assert.equal(got.length, 2);
  assert.throws(() => new RecordReader().push(Uint8Array.from([0, 0, 0, 0])), /bad record length/);
  assert.throws(() => new RecordReader().push(Uint8Array.from([0x7f, 0, 0, 0])), /bad record length/);
});

async function freePort(): Promise<number> {
  return new Promise((ok) => {
    const s = createServer().listen(0, "127.0.0.1", () => {
      const a = s.address();
      s.close(() => ok(typeof a === "object" && a ? a.port : 0));
    });
  });
}
const sleep = (ms: number) => new Promise((r) => setTimeout(r, ms));

test("the bridge answers the panel's codec: Info, Configure acknowledged, Video shown", { skip: !hasCc && "no gcc", timeout: 60_000 }, async () => {
  execFileSync(join(REPO, "mods/pcdisplay/bridge/build.sh"), [TMP], { stdio: "ignore" });
  const port = await freePort();
  // -N: null decoder (every access unit is "shown"), -H: no head tracking, -1: one client
  bridge = spawn(join(TMP, "pcdisplay_bridge_host"), ["-N", "-H", "-1", "-p", String(port), "-l", "-"],
    { env: { ...process.env, TG_RUN_DIR: TMP }, stdio: "ignore" });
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
  const seen: Incoming[] = [];
  const records = new RecordReader();
  sock.on("data", (d: Buffer) => { for (const r of records.push(d)) seen.push(decode(r)); });
  const until = async <T extends Incoming["type"]>(type: T) => {
    for (let i = 0; i < 200; i++) {
      const m = seen.find((x) => x.type === type);
      if (m) return m as Extract<Incoming, { type: T }>;
      await sleep(25);
    }
    throw new Error(`no ${type}`);
  };

  const info = await until("info");
  assert.equal(info.info.version, EP_VERSION);
  assert.ok(info.info.flags & CAP.PANE_BGRA, "a -1 bridge offers panes");
  assert.equal(info.info.flags & CAP.GUI_ALPHA, 0, "no display lease (null decoder), so no GUI alpha");

  sock.write(encode.configure("1", CODEC.H264));
  const ack = await until("configure_ack");
  assert.deepEqual([ack.id, ack.status], ["1", CONFIGURE.READY]);

  sock.write(encode.video(1234, CODEC.H264, true, new Uint8Array([0, 0, 0, 1, 0x65, 1, 2, 3])));
  const frame = await until("frame");
  assert.equal(frame.frame.ptsUs, 1234);

  sock.write(encode.ping(77));
  const pong = await until("pong");
  assert.equal(pong.pcUs, 77);
  sock.destroy();
  await new Promise((ok) => bridge!.once("exit", ok));        // -1: ends with its client
});
