/// <reference types="w3c-web-usb" />
// The control link: tinkerglass' control protocol (contract/tinkerglass-control.proto) on the two
// control interfaces of the tinkerglass USB mode, served on the goggles by core.link. One client
// for any byte pipe; `openInterface` gives one over the WebUSB API (navigator.usb in the browser),
// which also opens the video interface for PC Display.
//
// The messages, their types and the enums are ts-proto's code (./gen, `./tg dev proto`), exported
// from here; the host tests run them against core.link's nanopb code (device/core/link/test).
import { device as contract } from "./contract.ts";
import {
  ClientMessage, Code, PowerAction, Protocol, ServerMessage,
  type Capability, type Config, type ConfigSet, type Event, type FileData, type Launch, type Launched,
  type ModSchema, type Request, type Response, type Role, type Setting, type Status, type Topic, type Welcome,
} from "./gen/tinkerglass-control.ts";

export * from "./gen/tinkerglass-control.ts";

export const FRAME_MAGIC = 0x54;          // 'T'
export const FRAME_VERSION = 1;
export const FRAME_HEADER = 8;
export const PAYLOAD_MAX = contract.limits.link_payload_max;
/** bytes per ReadFile/WriteFile piece (the server's limit) */
export const FILE_CHUNK = 12 * 1024;

/** USB interface protocols of the tinkerglass interfaces (class ff, subclass 54). */
export const USB_CLASS = 0xff;
export const USB_SUBCLASS = 0x54;
export const USB_PROTOCOL = contract.usb.protocols;

/** An event of a subscribed topic; `closing` also when the link is lost. */
export type LinkEvent = NonNullable<Event["body"]>;

/** Settings as a record (key → value), the way hosts use them. */
export const settings = (values: Setting[]): Record<string, string> =>
  Object.fromEntries(values.filter((v) => v.key).map((v) => [v.key, v.value]));

type Replies = { [R in NonNullable<Response["body"]> as R["$case"]]: R["value"] };

/** The body of a response, if it is the expected one. */
function reply<C extends keyof Replies>(r: Response, c: C): Replies[C] | undefined {
  const b = r.body;
  return b?.$case === c ? (b.value as Replies[C]) : undefined;
}

// ---- framing -------------------------------------------------------------------------------

export function frame(payload: Uint8Array): Uint8Array {
  if (payload.length > PAYLOAD_MAX) throw new Error(`control message of ${payload.length} bytes is too large`);
  const out = new Uint8Array(FRAME_HEADER + payload.length);
  const dv = new DataView(out.buffer);
  out[0] = FRAME_MAGIC; out[1] = FRAME_VERSION;
  dv.setUint16(2, 0, true);
  dv.setUint32(4, payload.length, true);
  out.set(payload, FRAME_HEADER);
  return out;
}

/** Joins transfers into frames; drops what is not a frame (another version, unknown flags). */
export class FrameReader {
  private buf = new Uint8Array(0);
  push(chunk: Uint8Array): Uint8Array[] {
    const joined = new Uint8Array(this.buf.length + chunk.length);
    joined.set(this.buf); joined.set(chunk, this.buf.length);
    this.buf = joined;
    const out: Uint8Array[] = [];
    for (;;) {
      if (this.buf.length >= 1 && this.buf[0] !== FRAME_MAGIC) { this.buf = new Uint8Array(0); break; }
      if (this.buf.length < FRAME_HEADER) break;
      const dv = new DataView(this.buf.buffer, this.buf.byteOffset, this.buf.byteLength);
      const n = dv.getUint32(4, true);
      if (this.buf[1] !== FRAME_VERSION || dv.getUint16(2, true) !== 0 || n > PAYLOAD_MAX) { this.buf = new Uint8Array(0); break; }
      if (this.buf.length < FRAME_HEADER + n) break;
      out.push(this.buf.slice(FRAME_HEADER, FRAME_HEADER + n));
      this.buf = this.buf.slice(FRAME_HEADER + n);
    }
    return out;
  }
}

// ---- client --------------------------------------------------------------------------------

/** One transfer out, one transfer in (`recv` resolves with whatever the next transfer brought). */
export interface Pipe {
  send(data: Uint8Array): Promise<void>;
  recv(): Promise<Uint8Array>;
  close(): Promise<void>;
}

export class LinkError extends Error {
  readonly code?: Code;
  constructor(message: string, code?: Code) { super(message); this.code = code; }
}

const withTimeout = <T>(p: Promise<T>, ms: number, what: string) =>
  new Promise<T>((ok, fail) => {
    const t = setTimeout(() => fail(new LinkError(what)), ms);
    p.then((v) => { clearTimeout(t); ok(v); }, (e) => { clearTimeout(t); fail(e); });
  });

const send = (m: ClientMessage) => frame(ClientMessage.encode(m).finish());

export interface WriteRequest { path: string; offset?: number; data?: Uint8Array; last?: boolean; remove?: boolean }

export class ControlLink {
  private reader = new FrameReader();
  private queue: Uint8Array[] = [];
  private nextId = 1;
  private pending = new Map<number, { ok: (r: Response) => void; fail: (e: Error) => void }>();
  private listeners = new Set<(e: LinkEvent) => void>();
  private pumping = false;
  private closed = false;
  /** set once the link failed (the goggles went away, or the session ended) */
  lost: Error | null = null;
  welcome?: Welcome;

  readonly pipe: Pipe;
  constructor(pipe: Pipe) { this.pipe = pipe; }

  /** Is this request known to the server (its Welcome lists the capability)? */
  can(capability: Capability) { return !!this.welcome?.capabilities.includes(capability); }

  /** Events of the subscribed topics, and a closing/lost notice; returns the unsubscribe. */
  onEvent(fn: (e: LinkEvent) => void): () => void {
    this.listeners.add(fn);
    return () => this.listeners.delete(fn);
  }

  /** After Hello: one reader hands answers to their requests and events to the listeners. */
  private pump() {
    if (this.pumping) return;
    this.pumping = true;
    void (async () => {
      try {
        for (;;) {
          const m = (await this.next()).body;
          if (m?.$case === "response") {
            const done = this.pending.get(m.value.id);
            if (done) { this.pending.delete(m.value.id); done.ok(m.value); }
          } else if (m?.$case === "event" && m.value.body) {
            for (const l of this.listeners) l(m.value.body);
          }
        }
      } catch (e) {
        this.lost = e instanceof Error ? e : new Error(String(e));
        // requests in flight can't be answered any more: fail them now, not at their timeout
        const gone = new LinkError(`the control link is gone: ${this.lost.message}`);
        for (const p of this.pending.values()) p.fail(gone);
        this.pending.clear();
        if (!this.closed) for (const l of this.listeners) l({ $case: "closing", value: { reason: this.lost.message } });
      }
    })();
  }

  private async next(): Promise<ServerMessage> {
    while (!this.queue.length) this.queue.push(...this.reader.push(await this.pipe.recv()));
    return ServerMessage.decode(this.queue.shift()!);
  }

  /** Hello → Welcome; afterwards a reader runs for answers and events. A goggle without a
   *  session does not answer: then this times out. The write is inside the timeout too: with the
   *  USB mode on but nothing serving the interface (mods stopped or uninstalled) the bulk write
   *  itself never completes. */
  async hello(role: Role, client: string, timeoutMs = 2000): Promise<Welcome> {
    let step = "write";
    const exchange = (async () => {
      await this.pipe.send(send({ body: { $case: "hello", value: { role, protocol: Protocol.V1, client } } }));
      step = "reply";
      for (;;) {                              // skip a reply that was queued for an earlier client
        const m = (await this.next()).body;
        if (m?.$case === "welcome") return m.value;
      }
    })();
    // say which step stalled: a write that never completes (the PC side: the driver, another
    // program touching the device) is not the same as a goggles side that does not reply
    let timer: ReturnType<typeof setTimeout> | undefined;
    const cut = new Promise<never>((_, no) => { timer = setTimeout(() => no(new LinkError(step === "write"
      ? "the USB write to the control interface never completed: the mods are not running, or the USB connection is stuck (replug the goggles)"
      : "the goggles took the hello but did not answer on the control interface: are the tinkerglass mods running?")), timeoutMs); });
    try {
      this.welcome = await Promise.race([exchange, cut]);
    } finally {
      clearTimeout(timer);
    }
    this.pump();
    return this.welcome;
  }

  private async request(body: Request["body"], timeoutMs: number): Promise<Response> {
    if (this.lost) throw new LinkError(`the control link is gone: ${this.lost.message}`);
    const id = this.nextId++;
    const wait = new Promise<Response>((ok, fail) => this.pending.set(id, { ok, fail }));
    wait.catch(() => {});
    const exchange = Promise.all([
      this.pipe.send(send({ body: { $case: "request", value: { id, body } } })),
      wait,
    ]).then(([, response]) => response);
    try {
      return await withTimeout(exchange, timeoutMs, "the goggles did not answer the request in time");
    } finally {
      this.pending.delete(id);
    }
  }

  /** A request that must succeed. */
  private async ok(body: Request["body"], what: string, timeoutMs = 5000): Promise<Response> {
    const r = await this.request(body, timeoutMs);
    if (r.code !== Code.OK) throw new LinkError(r.message || `${what} failed (code ${r.code})`, r.code);
    return r;
  }

  async subscribe(topics: Topic[]) {
    await this.pipe.send(send({ body: { $case: "subscribe", value: { topics } } }));
  }

  /** Every setting of a mod (or of every mod with settings), defaults filled in. */
  async getConfig(mod = ""): Promise<Config> {
    return reply(await this.ok({ $case: "getConfig", value: { mod } }, "reading the settings"), "config") ?? { mods: [] };
  }

  /** Change some settings of a mod (checked on the goggles); `apply` reloads the UI when one
   *  that is not live changed. */
  async setConfig(mod: string, values: Record<string, string>, apply: boolean): Promise<ConfigSet> {
    const list = Object.entries(values).map(([key, value]) => ({ key, value }));
    return reply(await this.ok({ $case: "setConfig", value: { mod, values: list, apply } }, "saving the settings"), "configSet")
      ?? { values: [], reloadNeeded: false, reloading: false };
  }

  /** One piece of a file (offset < 0: from the end). */
  async readFile(path: string, offset = 0, length = FILE_CHUNK): Promise<FileData> {
    return reply(await this.ok({ $case: "readFile", value: { path, offset, length } }, `reading ${path}`), "file")
      ?? { exists: false, size: 0, offset: 0, data: new Uint8Array() };
  }

  /** A whole file, piece by piece (null: there is none). /proc files report no size: read until
   *  a short piece. */
  async readWhole(path: string, max = 32 * 1024 * 1024): Promise<Uint8Array | null> {
    const parts: Uint8Array[] = [];
    let off = 0;
    for (;;) {
      const d = await this.readFile(path, off);
      if (!d.exists) return null;
      parts.push(d.data);
      off += d.data.length;
      if (!d.data.length || d.data.length < FILE_CHUNK || off >= d.size && d.size > 0 || off >= max) break;
    }
    const out = new Uint8Array(off);
    let at = 0;
    for (const p of parts) { out.set(p, at); at += p.length; }
    return out;
  }

  /** Write a whole file (next to it, renamed at the end: never half a file). */
  async writeFile(path: string, data: Uint8Array, progress?: (done: number, total: number) => void) {
    let off = 0;
    do {
      const piece = data.subarray(off, off + FILE_CHUNK);
      const last = off + piece.length >= data.length;
      await this.ok({ $case: "writeFile", value: { path, offset: off, data: piece, last, remove: false } }, `writing ${path}`);
      off += piece.length;
      progress?.(off, data.length);
    } while (off < data.length);
  }

  async removeFile(path: string) {
    await this.ok({ $case: "writeFile", value: { path, offset: 0, data: new Uint8Array(), last: false, remove: true } }, `deleting ${path}`);
  }

  /** `df -k` of the goggles */
  async diskUsage(): Promise<string> {
    return reply(await this.ok({ $case: "diskUsage", value: {} }, "reading the disk usage"), "diskUsage")?.df ?? "";
  }

  /** What a mod's settings are (types, labels, choices, ranges, defaults), from the installed schema. */
  async getSchema(mod: string): Promise<ModSchema> {
    return reply(await this.ok({ $case: "getSchema", value: { mod } }, `reading the settings of ${mod}`), "schema") ?? { mod, name: mod, fields: [] };
  }

  /** Reload the goggles' UI with the mods (as a changed setting that is not live needs). */
  async reload() {
    await this.ok({ $case: "reload", value: {} }, "the reload");
  }

  /** Reboot the goggles, or switch them off as the power button does. The session does it after
   *  this answer; the link closes on the way. */
  async power(off: boolean) {
    await this.ok({ $case: "power", value: { action: off ? PowerAction.OFF : PowerAction.REBOOT } }, off ? "the power-off" : "the reboot");
  }

  /** Start an app as a menu tap does; resolves with its pid once it reported ready. */
  async launch(l: Pick<Launch, "entry"> & Partial<Launch>): Promise<Launched & { code: Code }> {
    const value: Launch = { args: [], replace: false, readyTimeoutMs: 0, ...l };
    const r = await this.request({ $case: "launch", value }, value.readyTimeoutMs + 6000);
    if (r.code !== Code.OK && r.code !== Code.ALREADY_RUNNING) throw new LinkError(r.message || `launch failed (code ${r.code})`, r.code);
    return { pid: 0, ready: false, ...reply(r, "launch"), code: r.code };
  }

  async status(timeoutMs = 8000): Promise<Status> {
    const r = await this.request({ $case: "status", value: {} }, timeoutMs);
    const s = reply(r, "status");
    if (r.code !== Code.OK || !s) throw new LinkError(r.message || `status failed (code ${r.code})`, r.code);
    return s;
  }

  /** Let go of the interface; the reader's pending read ends without a "closing" event. */
  close() {
    this.closed = true;
    return this.pipe.close();
  }
}

// ---- WebUSB --------------------------------------------------------------------------------

export interface UsbInterface extends Pipe {
  readonly interfaceNumber: number;
  readonly packetSize: number;
}

/** Devices whose video interface a pipe of this page holds. A second claimInterface() of the
 *  same USBDevice succeeds without a claim of its own, so one mod's failed start would release
 *  another's interface (PC Display and Screen Cast share it). */
const videoHeld = new WeakSet<USBDevice>();

/** Claim one tinkerglass interface (by class/subclass/protocol, never by number) of an open or
 *  closed device and make a pipe of its bulk pair. Other interfaces stay untouched (Chrome
 *  claims per interface, so the web app's ADB and another program's interfaces keep working). */
export async function openInterface(dev: USBDevice, protocol: number, what = "interface"): Promise<UsbInterface> {
  const video = protocol === USB_PROTOCOL.video;
  if (video && videoHeld.has(dev)) throw new LinkError(`The goggles' ${what} is in use in this page (PC Display or Screen Cast): stop that first`);
  if (video) videoHeld.add(dev);           // before the first await: two starts at once must not both pass
  try {
    return await claim(dev, protocol, what, () => { if (video) videoHeld.delete(dev); });
  } catch (e) {
    if (video) videoHeld.delete(dev);
    throw e;
  }
}

async function claim(dev: USBDevice, protocol: number, what: string, released: () => void): Promise<UsbInterface> {
  if (!dev.opened) await dev.open();
  if (!dev.configuration) await dev.selectConfiguration(1);
  const iface = dev.configuration!.interfaces.find((i) => {
    const a = i.alternates[0];
    return a && a.interfaceClass === USB_CLASS && a.interfaceSubclass === USB_SUBCLASS && a.interfaceProtocol === protocol;
  });
  if (!iface) throw new LinkError(`the goggles have no tinkerglass ${what}: they are not in the tinkerglass USB mode (start the mods at power-on)`);
  const alt = iface.alternates[0];
  const epIn = alt.endpoints.find((e) => e.direction === "in" && e.type === "bulk");
  const epOut = alt.endpoints.find((e) => e.direction === "out" && e.type === "bulk");
  if (!epIn || !epOut) throw new LinkError(`the tinkerglass ${what} has no bulk endpoint pair`);
  try {
    await dev.claimInterface(iface.interfaceNumber);
  } catch (e) {
    // ADB (an adb server) never holds it: Chrome and adb claim per interface
    throw new LinkError(`The goggles' ${what} is in use by another program; stop it, then try again:\n` +
      "- eyepiece-pc streaming to the goggles\n" +
      "- another tab or window with this app\n" +
      "- none of these: replug the goggles");
  }
  const packetSize = epOut.packetSize || 512;
  let closed = false;
  return {
    interfaceNumber: iface.interfaceNumber,
    packetSize,
    async send(data: Uint8Array) {
      const r = await dev.transferOut(epOut.endpointNumber, data as Uint8Array<ArrayBuffer>);
      if (r.status !== "ok") throw new LinkError(`USB write: ${r.status}`);
      if (data.length % packetSize === 0) await dev.transferOut(epOut.endpointNumber, new Uint8Array(0));
    },
    async recv() {
      const r = await dev.transferIn(epIn.endpointNumber, 64 * 1024);
      if (r.status !== "ok") throw new LinkError(`USB read: ${r.status}`);
      return r.data ? new Uint8Array(r.data.buffer, r.data.byteOffset, r.data.byteLength) : new Uint8Array(0);
    },
    async close() {
      if (closed) return;
      closed = true;
      try { await dev.releaseInterface(iface.interfaceNumber); } catch { /* already gone */ }
      released();
    },
  };
}

/** The control link on control 0 (the web app's) or 1, after Hello. */
export async function connectControl(dev: USBDevice, which: 0 | 1, role: Role, client: string): Promise<ControlLink> {
  const pipe = await openInterface(dev, which === 0 ? USB_PROTOCOL.control0 : USB_PROTOCOL.control1, `control ${which} interface`);
  const link = new ControlLink(pipe);
  try {
    await link.hello(role, client);
  } catch (e) {
    // a transfer that never completes can hold the close as well: do not wait for it
    await Promise.race([pipe.close().catch(() => {}), new Promise((r) => setTimeout(r, 1500))]);
    throw e;
  }
  return link;
}
