// The PC-side health of a cast (web/health.ts): the states, the rates, the clock offset.
import assert from "node:assert/strict";
import { test } from "node:test";
import { Clock, Health, healthLine, STALL_MS } from "../web/health.ts";
import { PIXFMT, type Info } from "../web/wire.ts";

const h264: Info = { version: 5, w: 1920, h: 1080, fps: 45, pixfmt: PIXFMT.H264 };
const nv12: Info = { ...h264, w: 720, h: 540, fps: 30, pixfmt: PIXFMT.NV12 };

function rig(shows: boolean) {
  let t = 1000;
  const h = new Health(shows, () => t);
  return { h, at: (ms: number) => { t = ms; } };
}

test("the clock offset comes from the round trip with the least queueing", () => {
  const c = new Clock();
  assert.equal(c.toPc(5), null);
  // device clock = pc clock + 1000 µs; a quiet 400 µs round trip, then one that waited behind a frame
  c.sample(10_000, 11_200, 10_400);
  c.sample(20_000, 21_000 + 30_000, 80_000);
  assert.equal(c.rttUs, 400);
  assert.equal(c.offsetUs, 1000);
  assert.equal(c.toPc(11_000), 10_000);
});

test("states: connecting, waiting for a key frame, live, stalled, ended", () => {
  const { h, at } = rig(true);
  assert.equal(h.snapshot().state, "connecting");
  h.start(h264);
  assert.deepEqual([h.snapshot().state, h.snapshot().detail], ["waiting", "waiting for a key frame"]);
  h.frame(100_000, true, 0);                                  // received, not yet drawn
  assert.equal(h.snapshot().state, "waiting");
  h.shown(0);
  assert.equal(h.snapshot().state, "live");
  at(1000 + STALL_MS + 1);
  const s = h.snapshot();
  assert.equal(s.state, "stalled");
  assert.match(s.detail, /no frame for 1\.0 s/);
  h.end("the goggles ended the cast: x");
  assert.deepEqual([h.snapshot().state, h.snapshot().detail], ["ended", "the goggles ended the cast: x"]);
});

test("a panel whose player stops drawing while frames still arrive is stalled", () => {
  const { h, at } = rig(true);
  h.start(h264);
  h.frame(100_000, true, 0);
  h.shown(0);
  for (let ms = 100; ms <= STALL_MS + 200; ms += 100) { at(1000 + ms); h.frame(10_000, false, 0); }
  const s = h.snapshot();
  assert.equal(s.state, "stalled");
  assert.match(s.detail, /nothing drawn for 1\.2 s/);
});

test("a side that draws nothing is live on frames alone; the drone source waits for a frame, not a key", () => {
  const a = rig(false);
  a.h.start(nv12);
  assert.equal(a.h.snapshot().detail, "waiting for the first frame");
  a.h.frame(5000, true, 0);
  assert.equal(a.h.snapshot().state, "live");
});

test("one closed second: rates, frame sizes, key interval, link latency", () => {
  const { h, at } = rig(true);
  h.start(h264);
  h.clock.sample(0, 500_000, 2000);               // device = pc + 499 ms (rtt 2 ms)
  for (let i = 0; i < 90; i++) {
    at(1000 + i * 10);
    h.rx(3000);
    h.frame(i % 30 === 0 ? 250_000 : 1000, i % 30 === 0, (1000 + i * 10 - 5) * 1000 + 499_000 + 1000);   // arrived 4 ms after the stamp
    h.shown((1000 + i * 10 - 5) * 1000 + 499_000 + 1000);
  }
  at(2000);
  h.stat({ deviceUs: 0, intervalMs: 1000, inFrames: 100, sent: 90, dropped: 3, queue: 1, bytes: 0, minFrame: 0, maxFrame: 0, keys: 3, lagUs: 0, writeMaxUs: 0 });
  const s = h.snapshot();
  const n = s.now!;
  assert.ok(Math.abs(n.fps - 90) < 1e-9);
  assert.ok(Math.abs(n.shownFps - 90) < 1e-9);
  assert.equal(n.minBytes, 1000);
  assert.equal(n.maxBytes, 250_000);
  assert.ok(Math.abs(n.avgBytes - (3 * 250_000 + 87 * 1000) / 90) < 1e-6);
  assert.equal(n.keys, 3);
  assert.equal(n.keyEvery, 30);
  assert.ok(Math.abs(n.mbps - (3 * 250_000 + 87 * 1000) * 8 / 1e6) < 1e-9);
  assert.ok(Math.abs(n.usbMbps - 90 * 3000 * 8 / 1e6) < 1e-9);
  assert.ok(n.linkMs !== null && n.linkMs > 3 && n.linkMs < 6, `link ${n.linkMs}`);
  assert.equal(s.bridge?.dropped, 3);
  assert.deepEqual(s.fpsHistory.length, 1);
  assert.match(healthLine(s), /90\.0 fps · .* Mbit\/s · frames .* · key every 30 · link \d ms · bridge made 100 sent 90 dropped 3 queued 1/);
});

test("the history keeps the last minute", () => {
  const { h, at } = rig(false);
  h.start(h264);
  for (let i = 1; i <= 70; i++) { at(1000 + i * 1000); h.frame(10, true, 0); h.snapshot(); }
  assert.equal(h.snapshot().fpsHistory.length, 60);
});

test("reset forgets the session", () => {
  const { h } = rig(false);
  h.start(h264);
  h.end("x");
  h.reset();
  assert.equal(h.snapshot().state, "connecting");
});
