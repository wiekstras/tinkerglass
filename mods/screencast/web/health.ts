// What a PC knows about a running Screen Cast: rates, frame sizes, drops, latency, the state the
// stream is in. Pure (a clock is passed in); the panel draws a Snapshot, `tg screencast` prints
// healthLine() of it.
import { PIXFMT, type Info, type Stat } from "./wire.ts";

/** No frame for this long: the stream is stalled. */
export const STALL_MS = 1000;
/** Seconds of fps and Mbit/s kept for the sparkline. */
export const HISTORY = 60;

export type StreamState = "connecting" | "waiting" | "live" | "stalled" | "ended";

/** The offset between the bridge's clock and ours, from PING/PONG round trips: of the last few,
 *  the sample with the shortest round trip (the least queueing behind a big frame) wins. */
export class Clock {
  /** device µs minus PC µs; null before the first PONG */
  offsetUs: number | null = null;
  rttUs: number | null = null;
  private samples: { rtt: number; off: number }[] = [];

  sample(pcSendUs: number, deviceUs: number, pcRecvUs: number) {
    const rtt = pcRecvUs - pcSendUs;
    if (!(rtt >= 0)) return;
    this.samples.push({ rtt, off: deviceUs - (pcSendUs + rtt / 2) });
    if (this.samples.length > 8) this.samples.shift();
    const best = this.samples.reduce((a, b) => (b.rtt < a.rtt ? b : a));
    this.offsetUs = best.off;
    this.rttUs = best.rtt;
  }

  /** a bridge timestamp on our clock, µs */
  toPc(deviceUs: number): number | null {
    return this.offsetUs === null ? null : deviceUs - this.offsetUs;
  }
}

/** One closed second of the stream. */
export interface Second {
  /** frames received per second */
  fps: number;
  /** frames drawn per second (0 when this side does not draw) */
  shownFps: number;
  /** frame bytes received, Mbit/s */
  mbps: number;
  /** every byte read from the USB interface, Mbit/s */
  usbMbps: number;
  /** frame sizes in bytes; 0 with no frame */
  minBytes: number;
  avgBytes: number;
  maxBytes: number;
  keys: number;
  /** frames between key frames; null with fewer than two in this second */
  keyEvery: number | null;
  /** frames this side discarded (the decoder fell behind, no key frame yet) */
  skipped: number;
  /** bridge timestamp to receipt, ms; null without a clock offset */
  linkMs: number | null;
  /** bridge timestamp to drawn, ms; null without a clock offset or when nothing was drawn */
  shownMs: number | null;
}

export interface Snapshot {
  state: StreamState;
  /** one line for the state: what it is waiting for, or why it ended */
  detail: string;
  info: Info | null;
  /** the last closed second; null in the first second */
  now: Second | null;
  /** oldest first */
  fpsHistory: number[];
  mbpsHistory: number[];
  /** since the last frame arrived; null before the first */
  sinceFrameMs: number | null;
  /** frames waiting in the decoder */
  decodeQueue: number;
  rttMs: number | null;
  /** the bridge's last STAT; null before the first */
  bridge: Stat | null;
  frames: number;
  bytes: number;
}

interface Bucket {
  t0: number; n: number; bytes: number; usb: number; min: number; max: number; keys: number; shown: number; skipped: number;
  linkSum: number; linkN: number; shownSum: number; shownN: number; firstKey: number; lastKey: number;
}

const bucket = (t0: number): Bucket => ({
  t0, n: 0, bytes: 0, usb: 0, min: Infinity, max: 0, keys: 0, shown: 0, skipped: 0, linkSum: 0, linkN: 0, shownSum: 0, shownN: 0,
  firstKey: -1, lastKey: -1,
});

export class Health {
  readonly clock = new Clock();
  private info: Info | null = null;
  private reason: string | null = null;
  private last: number | null = null;
  private lastShown: number | null = null;
  private b: Bucket;
  private closed: Second | null = null;
  private fps: number[] = [];
  private mbps: number[] = [];
  private bridge: Stat | null = null;
  private queue = 0;
  private frames = 0;
  private drawn = 0;
  private bytes = 0;

  private readonly shows: boolean;
  private readonly ms: () => number;

  /** `shows`: this side draws the frames (the panel), so "live" needs one drawn */
  constructor(shows: boolean, ms: () => number = () => performance.now()) {
    this.shows = shows;
    this.ms = ms;
    this.b = bucket(ms());
  }

  start(info: Info) { this.info = info; }

  /** Forget the session (a new attempt on the same object). */
  reset() { Object.assign(this, new Health(this.shows, this.ms)); }

  rx(bytes: number) {
    this.roll(this.ms());
    this.b.usb += bytes;
  }

  /** A frame arrived; ptsUs is the bridge's stamp for it, key whether it starts a decodable run. */
  frame(bytes: number, key: boolean, ptsUs: number) {
    const t = this.ms();
    this.roll(t);
    const b = this.b;
    this.last = t;
    this.frames++;
    this.bytes += bytes;
    b.n++;
    b.bytes += bytes;
    b.min = Math.min(b.min, bytes);
    b.max = Math.max(b.max, bytes);
    if (key) {
      b.keys++;
      if (b.firstKey < 0) b.firstKey = b.n;
      b.lastKey = b.n;
    }
    const pc = this.clock.toPc(ptsUs);
    if (pc !== null) { b.linkSum += Math.max(0, t * 1000 - pc) / 1000; b.linkN++; }
  }

  /** A frame was drawn. */
  shown(ptsUs: number) {
    const t = this.ms();
    this.roll(t);
    this.b.shown++;
    this.drawn++;
    this.lastShown = t;
    const pc = this.clock.toPc(ptsUs);
    if (pc !== null) { this.b.shownSum += Math.max(0, t * 1000 - pc) / 1000; this.b.shownN++; }
  }

  skipped(n = 1) { this.b.skipped += n; }
  decodeQueue(n: number) { this.queue = n; }
  stat(s: Stat) { this.bridge = s; }
  end(reason: string) { this.reason = reason; }

  private roll(t: number) {
    const b = this.b, dt = t - b.t0;
    if (dt < 1000) return;
    const s = dt / 1000;
    this.closed = {
      fps: b.n / s, shownFps: b.shown / s, mbps: b.bytes * 8 / 1e6 / s, usbMbps: b.usb * 8 / 1e6 / s,
      minBytes: b.n ? b.min : 0, avgBytes: b.n ? b.bytes / b.n : 0, maxBytes: b.max, keys: b.keys,
      keyEvery: b.keys >= 2 ? (b.lastKey - b.firstKey) / (b.keys - 1) : null,
      skipped: b.skipped,
      linkMs: b.linkN ? b.linkSum / b.linkN : null, shownMs: b.shownN ? b.shownSum / b.shownN : null,
    };
    this.fps.push(this.closed.fps);
    this.mbps.push(this.closed.mbps);
    if (this.fps.length > HISTORY) { this.fps.shift(); this.mbps.shift(); }
    this.b = bucket(t);
  }

  snapshot(): Snapshot {
    const t = this.ms();
    this.roll(t);
    const since = this.last === null ? null : t - this.last;
    const key = this.info?.pixfmt === PIXFMT.H264;
    let state: StreamState, detail: string;
    if (this.reason !== null) { state = "ended"; detail = this.reason; }
    else if (!this.info) { state = "connecting"; detail = "starting the bridge on the goggles"; }
    else if (since === null || (this.shows && this.drawn === 0 && since <= STALL_MS)) {
      state = "waiting";
      detail = key ? "waiting for a key frame" : "waiting for the first frame";
    } else if (since > STALL_MS) {
      state = "stalled";
      detail = `no frame for ${(since / 1000).toFixed(1)} s`;
    } else if (this.shows && this.lastShown !== null && t - this.lastShown > STALL_MS) {
      // frames still arrive but the player stopped drawing them (a decoder that failed)
      state = "stalled";
      detail = `nothing drawn for ${((t - this.lastShown) / 1000).toFixed(1)} s`;
    } else { state = "live"; detail = ""; }
    return {
      state, detail, info: this.info, now: this.closed, fpsHistory: [...this.fps], mbpsHistory: [...this.mbps],
      sinceFrameMs: since, decodeQueue: this.queue, rttMs: this.clock.rttUs === null ? null : this.clock.rttUs / 1000,
      bridge: this.bridge, frames: this.frames, bytes: this.bytes,
    };
  }
}

const kb = (n: number) => `${(n / 1024).toFixed(n < 10240 ? 1 : 0)} KB`;

/** The whole health in one line, for a terminal. */
export function healthLine(s: Snapshot): string {
  if (s.state !== "live") return s.detail ? `${s.state}: ${s.detail}` : s.state;
  const n = s.now;
  if (!n) return "live";
  const out = [`${n.fps.toFixed(1)} fps`, `${n.mbps.toFixed(1)} Mbit/s`, `frames ${kb(n.minBytes)}/${kb(n.avgBytes)}/${kb(n.maxBytes)}`];
  if (n.keyEvery !== null) out.push(`key every ${n.keyEvery.toFixed(0)}`);
  if (n.linkMs !== null) out.push(`link ${n.linkMs.toFixed(0)} ms`);
  if (s.bridge) out.push(`bridge made ${s.bridge.inFrames} sent ${s.bridge.sent} dropped ${s.bridge.dropped} queued ${s.bridge.queue}`);
  return out.join(" · ");
}
