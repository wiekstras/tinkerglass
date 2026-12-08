// Screen Cast's wire format on the PC side (web/wire.ts): what an earlier session left in the
// USB endpoints never reaches the new session, however the bytes are split.
import assert from "node:assert/strict";
import { test } from "node:test";
import { hello, PIXFMT, Reader, VERSION, type Incoming } from "../web/wire.ts";

function rec(tag: string, body: number[] | Uint8Array): Uint8Array {
  const b = Uint8Array.from(body);
  const out = new Uint8Array(8 + b.length);
  new DataView(out.buffer).setUint32(0, 4 + b.length);
  out.set([...tag].map((c) => c.charCodeAt(0)), 4);
  out.set(b, 8);
  return out;
}
const u32 = (...v: number[]) => v.flatMap((x) => [x >>> 24, (x >>> 16) & 255, (x >>> 8) & 255, x & 255]);
const info = (nonce: number) => rec("INFO", u32(VERSION, nonce, 960, 540, 30, PIXFMT.NV12));
const frame = (seq: number, data: number[]) => rec("FRAM", [...u32(0, 1000 + seq, seq), ...data]);
const cat = (...p: Uint8Array[]) => Uint8Array.from(p.flatMap((x) => [...x]));

/** Feed in pieces of `size` bytes. */
function feed(r: Reader, bytes: Uint8Array, size: number): Incoming[] {
  const out: Incoming[] = [];
  for (let i = 0; i < bytes.length; i += size) out.push(...r.push(bytes.subarray(i, i + size)));
  return out;
}

test("HELO carries the version, the nonce and the choices; 0 leaves one to the goggles", () => {
  const h = hello(0xabcdef01, { format: "nv12", scale: 4 });
  assert.deepEqual([...h], [0, 0, 0, 24, ...[..."HELO"].map((c) => c.charCodeAt(0)), ...u32(VERSION, 0xabcdef01, PIXFMT.NV12, 4, 0)]);
});

test("stale bytes and an earlier session's INFO are skipped, at any split", () => {
  const stale = cat(frame(7, [9, 9, 9]), info(111), frame(8, [1]), Uint8Array.of(0, 0, 0));
  const now = cat(stale, info(222), frame(0, [1, 2, 3]), frame(1, [4]), rec("DONE", [..."bye"].map((c) => c.charCodeAt(0))));
  for (const size of [1, 3, 7, 16, 64, now.length]) {
    const r = new Reader(222);
    const got = feed(r, now, size);
    assert.equal(r.skipped, stale.length, `split ${size}`);
    assert.deepEqual(got.map((m) => m.type), ["info", "frame", "frame", "done"], `split ${size}`);
    const [i, f0, f1, d] = got;
    assert.ok(i.type === "info" && i.info.w === 960 && i.info.h === 540 && i.info.fps === 30 && i.info.pixfmt === PIXFMT.NV12);
    assert.ok(f0.type === "frame" && f0.seq === 0 && f0.ptsUs === 1000 && [...f0.data].join() === "1,2,3");
    assert.ok(f1.type === "frame" && f1.seq === 1 && [...f1.data].join() === "4");
    assert.ok(d.type === "done" && d.reason === "bye");
  }
});

test("nothing passes before the session's INFO", () => {
  const r = new Reader(5);
  assert.deepEqual(feed(r, cat(info(4), frame(0, [1])), 4), []);
});

test("a corrupt length after the INFO is an error, not a wait for 4 GB", () => {
  const r = new Reader(9);
  assert.throws(() => r.push(cat(info(9), Uint8Array.of(0xff, 0xff, 0xff, 0xff, 70, 82, 65, 77))), /bogus record length/);
});

test("the drone source asks for NV12 and takes a size and a rate", () => {
  const h = hello(7, { format: "nv12", scale: 2, fps: 10 });
  assert.deepEqual([...h], [0, 0, 0, 24, ...[..."HELO"].map((c) => c.charCodeAt(0)), ...u32(VERSION, 7, PIXFMT.NV12, 2, 10)]);
});

test("the liveview source asks for H.264 and leaves size and rate to the goggles", () => {
  const h = hello(7, { format: "h264" });
  assert.deepEqual([...h], [0, 0, 0, 24, ...[..."HELO"].map((c) => c.charCodeAt(0)), ...u32(VERSION, 7, PIXFMT.H264, 0, 0)]);
});

test("H.264 frames arrive whole, with their sequence, at any split", () => {
  const au = [0, 0, 0, 1, 0x67, 0x64, 0, 0x34, 0, 0, 0, 1, 0x65, 0xb8];
  const now = cat(rec("INFO", u32(VERSION, 3, 1920, 1080, 60, PIXFMT.H264)), frame(5, au), frame(6, [0, 0, 0, 1, 0x61, 1]));
  for (const size of [1, 5, 33, now.length]) {
    const got = feed(new Reader(3), now, size);
    const [i, f0, f1] = got;
    assert.ok(i.type === "info" && i.info.pixfmt === PIXFMT.H264 && i.info.w === 1920 && i.info.h === 1080, `split ${size}`);
    assert.ok(f0.type === "frame" && f0.seq === 5 && [...f0.data].join() === au.join(), `split ${size}`);
    assert.ok(f1.type === "frame" && f1.seq === 6, `split ${size}`);
    assert.equal(got.length, 3);
  }
});

test("STAT arrives with its counters, at any split, between frames", () => {
  const hi = (n: number) => [Math.floor(n / 2 ** 32), n >>> 0].flatMap((x) => u32(x));
  const stat = rec("STAT", [...hi(5_000_000_123), ...u32(1000, 45, 44, 1, 2, 90_000, 700, 275_000, 2, 350, 9_000)]);
  const now = cat(info(8), frame(0, [1]), stat, frame(1, [2]));
  for (const size of [1, 4, 9, now.length]) {
    const got = feed(new Reader(8), now, size);
    assert.deepEqual(got.map((m) => m.type), ["info", "frame", "stat", "frame"], `split ${size}`);
    const s = got[2];
    assert.ok(s.type === "stat");
    assert.deepEqual(s.stat, { deviceUs: 5_000_000_123, intervalMs: 1000, inFrames: 45, sent: 44, dropped: 1, queue: 2, bytes: 90_000,
      minFrame: 700, maxFrame: 275_000, keys: 2, lagUs: 350, writeMaxUs: 9_000 });
  }
});

test("a STAT shorter than this version's is ignored, not misread", () => {
  const got = feed(new Reader(8), cat(info(8), rec("STAT", u32(1, 2, 3)), frame(0, [1])), 8);
  assert.deepEqual(got.map((m) => m.type), ["info", "frame"]);
});

test("a DONE with no reason is a record, at any split", () => {
  const now = cat(info(5), rec("DONE", []));
  for (const size of [1, 8, 16, 32, now.length]) {
    const got = feed(new Reader(5), now, size);
    assert.deepEqual(got.map((m) => m.type), ["info", "done"], `split ${size}`);
    assert.equal((got[1] as { reason: string }).reason, "", `split ${size}`);
  }
});
