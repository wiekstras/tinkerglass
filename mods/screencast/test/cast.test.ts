// A whole session against a recorded stream (web/replay.ts instead of USB): what the panel and
// `tg screencast` see of the bridge, and the liveview refusing.
import assert from "node:assert/strict";
import { test } from "node:test";
import { seam, startCast, type Cast, type CastOptions } from "../web/cast.ts";
import { Health } from "../web/health.ts";
import { accessUnits, replayInterface } from "../web/replay.ts";
import { hello, PIXFMT } from "../web/wire.ts";

const nal = (...b: number[]) => [0, 0, 0, 1, ...b];
const stream = Uint8Array.from([
  ...nal(0x67, 0x64, 0, 0x34, 0xac), ...nal(0x68, 0xee, 0x3c), ...nal(0x65, 0xb8, 1, 2, 3),
  ...nal(0x61, 0x9a, 4), ...nal(0x61, 0x9a, 5),
]);

const control = { launch: async () => ({ pid: 1 }) } as unknown as CastOptions["control"];
const opts = (health: Health, frames: { key: boolean }[] = []): CastOptions => ({
  usb: {} as USBDevice, control, role: 3, client: "test", health, want: { format: "h264" },
  onFrame: (_d, _i, _p, au) => { frames.push({ key: !!au?.key }); },
});
const sleep = (ms: number) => new Promise((ok) => setTimeout(ok, ms));

test("access units of a recording keep SPS/PPS with their IDR slice", () => {
  const au = accessUnits(stream);
  assert.equal(au.length, 3);
  assert.deepEqual([...au[0].subarray(0, 5)], [0, 0, 0, 1, 0x67]);
  assert.equal(au[1][4], 0x61);
});

test("a session starts at the first frame, learns the clock and reports live", async () => {
  seam.video = async () => replayInterface(accessUnits(stream), { fps: 60, deviceOffsetUs: 7_000_000 });
  let cast: Cast | undefined;
  try {
    const health = new Health(false);
    const frames: { key: boolean }[] = [];
    cast = await startCast(opts(health, frames));
    await sleep(1300);
    const s = health.snapshot();
    assert.equal(s.state, "live");
    assert.equal(frames[0].key, true);
    assert.ok(frames.length > 20, `${frames.length} frames`);
    assert.ok(Math.abs(health.clock.offsetUs! - 7_000_000) < 20_000, `offset ${health.clock.offsetUs}`);
    assert.ok(s.bridge && s.bridge.sent === 60, "a STAT arrived");
    assert.ok(s.now && s.now.fps > 20);
    await cast.stop("done");
    assert.equal(health.snapshot().state, "ended");
  } finally {
    await cast?.stop("done");
    delete seam.video;
  }
});

test("a second stop waits for the shutdown already under way", async () => {
  const iface = replayInterface(accessUnits(stream), { fps: 60 });
  seam.video = async () => ({ ...iface, close: async () => { await sleep(300); await iface.close(); } });
  let cast: Cast | undefined;
  try {
    const health = new Health(false);
    cast = await startCast(opts(health));
    void cast.stop("first");
    await cast.stop("second");
    assert.equal(health.snapshot().state, "ended");
    assert.equal(await cast.ended, "first");
  } finally {
    await cast?.stop();
    delete seam.video;
  }
});

test("a refusing bridge fails the start with its reason", async () => {
  seam.video = async () => replayInterface(accessUnits(stream), { refuse: "liveview: cannot load libmdcclient.so" });
  try {
    await assert.rejects(startCast(opts(new Health(false))), /the goggles ended the cast: liveview: cannot load libmdcclient\.so/);
    seam.video = async () => replayInterface(accessUnits(stream), { refuse: "the USB video interface is in use by pcdisplay (pid 9): close it first" });
    await assert.rejects(startCast(opts(new Health(false))), /in use by pcdisplay/);
  } finally { delete seam.video; }
});

test("a drone source that announces NV12 and then refuses fails the start", async () => {
  seam.video = async () => replayInterface(accessUnits(stream), { pixfmt: PIXFMT.NV12, refuse: "drone: no video channel" });
  try {
    await assert.rejects(startCast({ ...opts(new Health(false)), want: { format: "nv12" } }), /the goggles ended the cast: drone: no video channel/);
  } finally { delete seam.video; }
});

test("the bridge is not launched when the video interface cannot be claimed", async () => {
  let launched = false;
  seam.video = async () => { throw new Error("video interface is in use"); };
  try {
    const control = { launch: async () => { launched = true; return { pid: 1 }; } } as unknown as CastOptions["control"];
    const health = new Health(false);
    await assert.rejects(startCast({ ...opts(health), control }), /in use/);
    assert.equal(launched, false);
    assert.equal(health.snapshot().state, "ended");                  // not left "connecting"
    assert.match(health.snapshot().detail, /in use/);
  } finally { delete seam.video; }
});

test("the video interface is released when the launch fails", async () => {
  let closed = false;
  const iface = replayInterface(accessUnits(stream));
  seam.video = async () => ({ ...iface, close: async () => { closed = true; await iface.close(); } });
  try {
    const control = { launch: async () => { throw new Error("no such entry"); }, readWhole: async () => null } as unknown as CastOptions["control"];
    const health = new Health(false);
    await assert.rejects(startCast({ ...opts(health), control }), /no such entry/);
    assert.equal(closed, true);
    assert.equal(health.snapshot().state, "ended");
    assert.match(health.snapshot().detail, /no such entry/);
  } finally { delete seam.video; }
});

test("a USB failure after the first frame is a failed cast, a stop is not", async () => {
  const iface = replayInterface(accessUnits(stream), { fps: 60 });
  let broken = false;
  seam.video = async () => ({ ...iface, recv: async () => { if (broken) throw new Error("LIBUSB_ERROR_NO_DEVICE"); return iface.recv(); } });
  try {
    const cast = await startCast(opts(new Health(false)));
    broken = true;
    assert.match(await cast.ended, /^USB: LIBUSB_ERROR_NO_DEVICE/);
    assert.equal(cast.failed(), true);
    seam.video = async () => replayInterface(accessUnits(stream), { fps: 60 });
    const ok = await startCast(opts(new Health(false)));
    await ok.stop("stopped here");
    assert.equal(ok.failed(), false);
  } finally { delete seam.video; }
});

test("a replay bound to one device leaves other devices alone", async () => {
  const fake = {} as USBDevice;
  seam.usb = fake;
  seam.video = async () => replayInterface(accessUnits(stream), { fps: 60 });
  try {
    const cast = await startCast({ ...opts(new Health(false)), usb: fake });
    await cast.stop();
    // another device goes to WebUSB, which this fake lacks
    await assert.rejects(startCast(opts(new Health(false))));
  } finally { delete seam.video; delete seam.usb; }
});

test("a replay held up by a paused timer resumes at a key frame instead of queuing every missed frame", async () => {
  const iface = replayInterface(accessUnits(stream), { fps: 60 });
  await iface.send(hello(1, { format: "h264" }));
  await iface.recv();                                  // INFO
  const until = performance.now() + 1500;
  while (performance.now() < until) { /* the timer cannot run: a background tab */ }
  await sleep(30);
  await iface.close();                                 // what is queued stays readable
  const frames: Uint8Array[] = [];
  for (;;) {
    const r = await iface.recv().catch(() => null);
    if (!r) break;
    if (String.fromCharCode(...r.subarray(4, 8)) === "FRAM") frames.push(r.subarray(20));
  }
  assert.ok(frames.length > 0 && frames.length < 10, `${frames.length} frames queued`);
  assert.equal(frames[0][4], 0x67, "resumes at a key frame");
});

test("a bridge that goes silent after the start fails the cast and gives the interface back", async () => {
  const iface = replayInterface(accessUnits(stream), { fps: 60 });
  let silent = false, closed = false;
  seam.video = async () => ({
    ...iface,
    recv: async () => silent ? new Promise<Uint8Array>(() => {}) : iface.recv(),   // replaced: no DONE, the read never ends
    close: async () => { closed = true; await iface.close(); },
  });
  try {
    const cast = await startCast(opts(new Health(false)));
    silent = true;
    assert.match(await cast.ended, /sent nothing for 4 s/);
    assert.equal(cast.failed(), true);
    assert.equal(closed, true);
  } finally { delete seam.video; }
});

test("a failed USB write after the start fails the cast", async () => {
  const iface = replayInterface(accessUnits(stream), { fps: 60 });
  let broken = false;
  seam.video = async () => ({ ...iface, send: async (b: Uint8Array) => { if (broken) throw new Error("LIBUSB_ERROR_PIPE"); return iface.send(b); } });
  try {
    const cast = await startCast(opts(new Health(false)));
    broken = true;
    assert.match(await cast.ended, /^USB: LIBUSB_ERROR_PIPE/);
    assert.equal(cast.failed(), true);
  } finally { delete seam.video; }
});

test("the demo's liveview recording refuses the drone source instead of showing nothing", async () => {
  seam.video = async () => replayInterface(accessUnits(stream), { fps: 60 });
  try {
    await assert.rejects(startCast({ ...opts(new Health(false)), want: { format: "nv12" } }), /the drone source needs goggles/);
  } finally { delete seam.video; }
});

test("a start given up while the interface is claimed launches no bridge and gives the interface back", async () => {
  const iface = replayInterface(accessUnits(stream));
  const ctl = new AbortController();
  let closed = false, launched = false;
  seam.video = async () => { ctl.abort(); return { ...iface, close: async () => { closed = true; await iface.close(); } }; };
  try {
    const control = { launch: async () => { launched = true; return { pid: 1 }; } } as unknown as CastOptions["control"];
    await assert.rejects(startCast({ ...opts(new Health(false)), control, signal: ctl.signal }), /cancelled/);
    assert.equal(launched, false);
    assert.equal(closed, true);
  } finally { delete seam.video; }
});

test("a start given up while waiting for the bridge ends at once and gives the interface back", async () => {
  const iface = replayInterface(accessUnits(stream));
  const ctl = new AbortController();
  let closed = false;
  seam.video = async () => ({
    ...iface,
    recv: () => new Promise<Uint8Array>(() => {}),                 // a bridge that never answers
    close: async () => { closed = true; await iface.close(); },
  });
  try {
    const t0 = performance.now();
    setTimeout(() => ctl.abort(), 100);
    await assert.rejects(startCast({ ...opts(new Health(false)), signal: ctl.signal }), /cancelled/);
    assert.ok(performance.now() - t0 < 3000, `${performance.now() - t0} ms`);
    assert.equal(closed, true);
  } finally { delete seam.video; }
});

test("a start given up while the launch is pending gives the interface back at once and never says HELO", async () => {
  const iface = replayInterface(accessUnits(stream));
  const ctl = new AbortController();
  let closed = false, writes = 0, controlClosed = false;
  seam.video = async () => ({
    ...iface,
    send: async (b: Uint8Array) => { writes++; return iface.send(b); },
    close: async () => { closed = true; await iface.close(); },
  });
  let reply!: (r: { pid: number }) => void;
  const control = {
    launch: () => new Promise((ok) => { reply = ok; }),
    close: async () => { controlClosed = true; },
  } as unknown as CastOptions["control"];
  try {
    const starting = startCast({ ...opts(new Health(false)), control, signal: ctl.signal });
    await sleep(20);
    const t0 = performance.now();
    ctl.abort();
    const outcome = await Promise.race([starting.then(() => "started", (e: Error) => e.message), sleep(500).then(() => "still waiting")]);
    assert.match(outcome, /cancelled/);
    assert.ok(performance.now() - t0 < 200, `${performance.now() - t0} ms`);
    assert.equal(closed, true);
    reply({ pid: 1 });                                            // the launch answers after the cancel
    await sleep(50);
    assert.equal(writes, 0);
    assert.equal(controlClosed, false, "the shared control link stays open");
  } finally {
    reply?.({ pid: 1 });
    delete seam.video;
  }
});

test("a start with its own control link, given up while the launch is pending, frees control 0 before a retry claims it", async () => {
  // WebUSB releases an interface by number: a late release of the first link would drop the retry's claim
  let holder = 0, links = 0;
  const lost: number[] = [];
  const replies: ((r: { pid: number }) => void)[] = [];
  seam.control = async () => {
    const id = ++links;
    holder = id;
    return {
      launch: () => new Promise((ok, fail) => {
        replies.push((r) => (holder === id ? ok(r) : fail(new Error(`control 0 is no longer link ${id}'s`))));
      }),
      close: async () => { if (holder !== id && holder) lost.push(holder); holder = 0; },
    } as unknown as NonNullable<CastOptions["control"]>;
  };
  seam.video = async () => replayInterface(accessUnits(stream), { fps: 60 });
  const ctl = new AbortController();
  let retry: Cast | undefined;
  try {
    const first = startCast({ ...opts(new Health(false)), control: null, signal: ctl.signal });
    await sleep(20);
    ctl.abort();
    await assert.rejects(first, /cancelled/);
    const second = startCast({ ...opts(new Health(false)), control: null });
    while (replies.length < 2) await sleep(1);
    replies[0]({ pid: 1 });                                       // the first launch answers while the retry's is pending
    await sleep(10);
    replies[1]({ pid: 2 });
    retry = await second;
    assert.deepEqual(lost, [], "no link released another one's claim");
    assert.equal(links, 2);
  } finally {
    await retry?.stop();
    delete seam.video;
    delete seam.control;
  }
});

test("a start given up while its own control link closes after the launch says nothing on the video interface", async () => {
  const iface = replayInterface(accessUnits(stream));
  let writes = 0, closing!: () => void;
  seam.video = async () => ({ ...iface, send: async (b: Uint8Array) => { writes++; return iface.send(b); } });
  seam.control = async () => ({
    launch: async () => ({ pid: 1 }),
    close: () => new Promise<void>((ok) => { closing = ok; }),
  }) as unknown as NonNullable<CastOptions["control"]>;
  const ctl = new AbortController();
  try {
    const starting = startCast({ ...opts(new Health(false)), control: null, signal: ctl.signal });
    while (!closing) await sleep(1);
    ctl.abort();
    closing();
    await assert.rejects(starting, /cancelled/);
    await sleep(20);
    assert.equal(writes, 0);
  } finally {
    closing?.();
    delete seam.video;
    delete seam.control;
  }
});

test("a retry is refused until an own control link whose release outlasts the cancel is released", async () => {
  const usb = {} as USBDevice;
  let links = 0, released!: () => void;
  const replies: (() => void)[] = [];
  seam.control = async () => {
    const id = ++links;
    return {
      launch: () => (id === 1 ? new Promise((ok) => { replies.push(() => ok({ pid: 1 })); }) : Promise.resolve({ pid: 2 })),
      close: () => (id === 1 ? new Promise<void>((ok) => { released = ok; }) : Promise.resolve()),
    } as unknown as NonNullable<CastOptions["control"]>;
  };
  seam.video = async () => replayInterface(accessUnits(stream), { fps: 60 });
  const ctl = new AbortController();
  let retry: Cast | undefined;
  try {
    const first = startCast({ ...opts(new Health(false)), usb, control: null, signal: ctl.signal });
    while (!replies.length) await sleep(1);
    ctl.abort();
    await assert.rejects(first, /cancelled/);                      // after the 1 s bound, control 0 not yet released
    await assert.rejects(startCast({ ...opts(new Health(false)), usb, control: null }), /still being released/);
    assert.equal(links, 1, "control 0 was not claimed again");
    released();
    await sleep(0);
    retry = await startCast({ ...opts(new Health(false)), usb, control: null });
    assert.equal(links, 2);
  } finally {
    released?.();
    await retry?.stop();
    delete seam.video;
    delete seam.control;
  }
});

test("a start given up while its own control link never finishes closing still gives the video interface back", async () => {
  const iface = replayInterface(accessUnits(stream));
  let writes = 0, closed = false, closing = false;
  seam.video = async () => ({
    ...iface,
    send: async (b: Uint8Array) => { writes++; return iface.send(b); },
    close: async () => { closed = true; await iface.close(); },
  });
  seam.control = async () => ({
    launch: async () => ({ pid: 1 }),
    close: () => { closing = true; return new Promise<void>(() => {}); },
  }) as unknown as NonNullable<CastOptions["control"]>;
  const ctl = new AbortController();
  try {
    const starting = startCast({ ...opts(new Health(false)), control: null, signal: ctl.signal });
    while (!closing) await sleep(1);
    ctl.abort();
    const outcome = await Promise.race([starting.then(() => "started", (e: Error) => e.message), sleep(500).then(() => "still waiting")]);
    assert.match(outcome, /cancelled/);
    assert.equal(closed, true);
    assert.equal(writes, 0);
  } finally {
    delete seam.video;
    delete seam.control;
  }
});

test("a network start given up while waiting for the bridge ends at once and closes the connection", async () => {
  const ctl = new AbortController();
  let closed = false;
  const pipe = { send: async () => {}, recv: () => new Promise<Uint8Array>(() => {}), close: async () => { closed = true; } };
  const t0 = performance.now();
  setTimeout(() => ctl.abort(), 100);
  await assert.rejects(startCast({ ...opts(new Health(false)), usb: undefined, pipe, signal: ctl.signal }), /cancelled/);
  assert.ok(performance.now() - t0 < 3000, `${performance.now() - t0} ms`);
  assert.equal(closed, true);
});

test("a network start given up before it began writes nothing", async () => {
  const ctl = new AbortController();
  ctl.abort();
  let writes = 0, closed = false;
  const pipe = { send: async () => { writes++; }, recv: () => new Promise<Uint8Array>(() => {}), close: async () => { closed = true; } };
  const health = new Health(false);
  await assert.rejects(startCast({ ...opts(health), usb: undefined, pipe, signal: ctl.signal }), /cancelled/);
  assert.equal(writes, 0);
  assert.equal(closed, true);
  assert.equal(health.snapshot().state, "ended");
});
