// Screen Cast's wire format (../bridge/bridge.h) for the web panel and `tg screencast`: records of
// a 4-byte big-endian length and a payload that starts with a 4-byte tag.
import { device } from "#core/contract.ts";

export const VERSION = 5;
export const PIXFMT = { H264: 1, NV12: 2 } as const;
export const MAX_RECORD = device.limits.screencast_record_max;
const HELO_BODY = 20;
const INFO_BODY = 24;
const STAT_BODY = 52;

/** "nv12" is the drone source: the camera picture without OSD as raw NV12 frames (Y plane, then
 *  interleaved UV; w*h*3/2 bytes); scale and fps apply.
 *  "h264" is the liveview source: the goggles' own encoded video + OSD stream, Annex-B access
 *  units; it has the size and rate the goggles encode at, so scale and fps stay unset. */
export type Format = "h264" | "nv12";
/** What the PC asks for; anything left out is the bridge's default (the liveview; for the drone 720x540, 30 fps). */
export interface Want { format?: Format; scale?: 1 | 2 | 4; fps?: number }
export interface Info { version: number; w: number; h: number; fps: number; pixfmt: number }
/** The bridge's counters for one interval (about a second), from its STAT record (bridge.h). */
export interface Stat {
  /** the bridge's clock, µs */
  deviceUs: number;
  intervalMs: number;
  /** frames the source made: MDC callbacks */
  inFrames: number;
  sent: number;
  /** frames the bridge threw away or skipped */
  dropped: number;
  /** frames waiting in the bridge when the record was made */
  queue: number;
  bytes: number;
  minFrame: number;
  maxFrame: number;
  keys: number;
  /** mean time from a frame's pts to the end of its write to the USB pump's socket, µs (the endpoint write follows by what the socket buffers) */
  lagUs: number;
  writeMaxUs: number;
}
export type Incoming =
  | { type: "info"; info: Info }
  | { type: "frame"; ptsUs: number; seq: number; data: Uint8Array }
  | { type: "pong"; pcUs: number; deviceUs: number }
  | { type: "stat"; stat: Stat }
  | { type: "done"; reason: string };

function record(tag: string, body: Uint8Array): Uint8Array {
  const out = new Uint8Array(8 + body.length);
  const dv = new DataView(out.buffer);
  dv.setUint32(0, 4 + body.length);
  for (let i = 0; i < 4; i++) out[4 + i] = tag.charCodeAt(i);
  out.set(body, 8);
  return out;
}

export function hello(nonce: number, want: Want): Uint8Array {
  const b = new Uint8Array(HELO_BODY), dv = new DataView(b.buffer);
  dv.setUint32(0, VERSION);
  dv.setUint32(4, nonce);
  dv.setUint32(8, want.format === "h264" ? PIXFMT.H264 : want.format === "nv12" ? PIXFMT.NV12 : 0);
  dv.setUint32(12, want.scale ?? 0);
  dv.setUint32(16, want.fps ?? 0);
  return record("HELO", b);
}

export function ping(pcUs: number): Uint8Array {
  const b = new Uint8Array(8);
  new DataView(b.buffer).setBigUint64(0, BigInt(Math.round(pcUs)));
  return record("PING", b);
}

export const quit = () => record("QUIT", new Uint8Array(0));

/** A random session nonce for hello(); the Reader keeps only what answers it. */
export const newNonce = () => crypto.getRandomValues(new Uint32Array(1))[0] || 1;

/** The bridge's records, starting at the INFO that answers this session's HELO. Bytes before it
 *  (left in the endpoints by an earlier session) are skipped and counted. */
export class Reader {
  skipped = 0;
  private chunks: Uint8Array[] = [];
  private size = 0;
  private synced = false;
  private readonly magic: Uint8Array;

  constructor(nonce: number) {
    // length prefix, tag, version, nonce: the first 16 bytes of the INFO we wait for
    this.magic = record("INFO", new Uint8Array(INFO_BODY)).subarray(0, 16);
    const dv = new DataView(this.magic.buffer, this.magic.byteOffset);
    dv.setUint32(8, VERSION);
    dv.setUint32(12, nonce);
  }

  private take(n: number): Uint8Array {
    if (n === 0) return new Uint8Array(0);
    const first = this.chunks[0];
    let out: Uint8Array;
    if (first.length >= n) {
      out = first.subarray(0, n);
      if (first.length === n) this.chunks.shift();
      else this.chunks[0] = first.subarray(n);
    } else {
      out = new Uint8Array(n);
      let at = 0;
      while (at < n) {
        const c = this.chunks[0], k = Math.min(c.length, n - at);
        out.set(c.subarray(0, k), at);
        at += k;
        if (k === c.length) this.chunks.shift();
        else this.chunks[0] = c.subarray(k);
      }
    }
    this.size -= n;
    return out;
  }

  private sync(): boolean {
    if (!this.size) return false;
    const all = this.take(this.size);
    const m = this.magic;
    for (let i = 0; i + m.length <= all.length; i++) {
      let j = 0;
      while (j < m.length && all[i + j] === m[j]) j++;
      if (j === m.length) {
        this.skipped += i;
        this.chunks = [all.subarray(i)];
        this.size = all.length - i;
        return true;
      }
    }
    const keep = Math.min(all.length, m.length - 1);      // a magic split across chunks
    this.skipped += all.length - keep;
    this.chunks = [all.subarray(all.length - keep)];
    this.size = keep;
    return false;
  }

  push(chunk: Uint8Array): Incoming[] {
    if (chunk.length) { this.chunks.push(chunk); this.size += chunk.length; }
    if (!this.synced && !(this.synced = this.sync())) return [];
    const out: Incoming[] = [];
    while (this.size >= 8) {
      const head = this.take(8);
      const n = new DataView(head.buffer, head.byteOffset).getUint32(0);
      if (n < 4 || n > MAX_RECORD) throw new Error(`bogus record length ${n}`);
      if (this.size < n - 4) { this.chunks.unshift(head); this.size += 8; break; }
      const tag = String.fromCharCode(head[4], head[5], head[6], head[7]);
      const body = this.take(n - 4);
      const dv = new DataView(body.buffer, body.byteOffset, body.length);
      if (tag === "INFO" && body.length >= INFO_BODY) {
        out.push({ type: "info", info: { version: dv.getUint32(0), w: dv.getUint32(8), h: dv.getUint32(12), fps: dv.getUint32(16),
          pixfmt: dv.getUint32(20) } });
      } else if (tag === "FRAM" && body.length >= 12) {
        out.push({ type: "frame", ptsUs: Number(dv.getBigUint64(0)), seq: dv.getUint32(8), data: body.subarray(12) });
      } else if (tag === "PONG" && body.length >= 16) {
        out.push({ type: "pong", pcUs: Number(dv.getBigUint64(0)), deviceUs: Number(dv.getBigUint64(8)) });
      } else if (tag === "STAT" && body.length >= STAT_BODY) {
        out.push({ type: "stat", stat: {
          deviceUs: Number(dv.getBigUint64(0)), intervalMs: dv.getUint32(8), inFrames: dv.getUint32(12), sent: dv.getUint32(16),
          dropped: dv.getUint32(20), queue: dv.getUint32(24), bytes: dv.getUint32(28), minFrame: dv.getUint32(32),
          maxFrame: dv.getUint32(36), keys: dv.getUint32(40), lagUs: dv.getUint32(44), writeMaxUs: dv.getUint32(48),
        } });
      } else if (tag === "DONE") {
        out.push({ type: "done", reason: new TextDecoder().decode(body) });
      }
    }
    return out;
  }
}
