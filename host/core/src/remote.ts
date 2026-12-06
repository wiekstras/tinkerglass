import { createCipheriv, createDecipheriv, createHmac, randomBytes, timingSafeEqual } from "node:crypto";
import { lookup as dnsLookup } from "node:dns";
import { connect, isIPv4, type Socket } from "node:net";
import { device, firmwareFromBuild, firmwareInfo, type FirmwareInfo } from "./contract.ts";
import { sleep, type Device, type ShellResult } from "./device.ts";
import { choosePairing, loadPairings, pairingsFile, rememberHost, type Pairing } from "./remotekeys.ts";
import { selinuxMode } from "./selinux.ts";
import { parseHostPort, type Target, type Transport } from "./transport.ts";

export const REMOTE_PORT = device.limits.remote_port;
export const FRAME_MAX = device.limits.remote_frame_max;
export const CHUNK = 32768;
const HANDSHAKE_MS = device.limits.remote_handshake_ms;
const IDLE_MS = 20_000;
const CONNECT_MS = 5000;
const MAGIC = Buffer.from("TGR1");

export const MSG = {
  EXEC: 0x01, PUT: 0x02, GET: 0x03, PING: 0x04, DATA: 0x10, END: 0x11,
  OUT: 0x81, EXIT: 0x82, OK: 0x83, ERR: 0x84, FILE: 0x85, FILE_END: 0x86, STDERR: 0x87,
} as const;

export interface PairedKey {
  kid: Buffer;
  key: Buffer;
}

export function isLocalAddress(ip: string): boolean {
  if (!isIPv4(ip)) return false;
  const [a, b] = ip.split(".").map(Number);
  return a === 127 || a === 10 || (a === 172 && b >= 16 && b <= 31) || (a === 192 && b === 168) || (a === 169 && b === 254);
}

function mac(k: PairedKey, label: string, nc: Buffer, ns: Buffer): Buffer {
  return createHmac("sha256", k.key).update(label).update(k.kid).update(nc).update(ns).digest();
}

function nonceFor(n: bigint): Buffer {
  const b = Buffer.alloc(12);
  b.writeBigUInt64BE(n, 4);
  return b;
}

export class Session {
  private readonly sendKey: Buffer;
  private readonly recvKey: Buffer;
  private sendN = 0n;
  private recvN = 0n;

  constructor(sendKey: Buffer, recvKey: Buffer) {
    this.sendKey = sendKey;
    this.recvKey = recvKey;
  }

  seal(type: number, body: Uint8Array = new Uint8Array(0)): Buffer {
    if (body.length + 1 > FRAME_MAX) throw new Error("frame too large");
    const head = Buffer.alloc(4);
    head.writeUInt32BE(body.length + 1 + 16);
    const c = createCipheriv("chacha20-poly1305", this.sendKey, nonceFor(this.sendN++), { authTagLength: 16 });
    c.setAAD(head);
    const ct = Buffer.concat([c.update(Buffer.concat([Buffer.from([type]), body])), c.final()]);
    return Buffer.concat([head, ct, c.getAuthTag()]);
  }

  open(head: Buffer, rest: Buffer): { type: number; body: Buffer } {
    const d = createDecipheriv("chacha20-poly1305", this.recvKey, nonceFor(this.recvN++), { authTagLength: 16 });
    d.setAAD(head);
    d.setAuthTag(rest.subarray(rest.length - 16));
    let plain: Buffer;
    try {
      plain = Buffer.concat([d.update(rest.subarray(0, rest.length - 16)), d.final()]);
    } catch {
      throw new Error("a record from the goggles failed its integrity check");
    }
    return { type: plain[0], body: plain.subarray(1) };
  }
}

export function clientSession(k: PairedKey, nc: Buffer, ns: Buffer): Session {
  return new Session(mac(k, "tgr1-c2s", nc, ns), mac(k, "tgr1-s2c", nc, ns));
}

export function serverProof(k: PairedKey, nc: Buffer, ns: Buffer): Buffer {
  return mac(k, "tgr1-server", nc, ns);
}

export function clientProof(k: PairedKey, nc: Buffer, ns: Buffer): Buffer {
  return mac(k, "tgr1-client", nc, ns);
}

class Conn {
  private chunks: Buffer[] = [];
  private have = 0;
  private failure: Error | null = null;
  private ended = false;
  private wake: (() => void) | null = null;
  readonly sock: Socket;

  constructor(sock: Socket) {
    this.sock = sock;
    sock.on("data", (d: Buffer) => { this.chunks.push(d); this.have += d.length; this.poke(); });
    sock.on("end", () => { this.ended = true; this.poke(); });
    sock.on("close", () => { this.ended = true; this.poke(); });
    sock.on("error", (e) => { this.failure = e; this.poke(); });
  }

  private poke() {
    const w = this.wake;
    this.wake = null;
    w?.();
  }

  async read(n: number, ms: number, what: string): Promise<Buffer> {
    const until = Date.now() + ms;
    while (this.have < n) {
      if (this.failure) throw this.failure;
      if (this.ended) throw new Error(`connection closed while waiting for ${what}`);
      const left = until - Date.now();
      if (left <= 0) throw new Error(`no ${what} from the goggles in ${Math.round(ms / 1000)} s`);
      await new Promise<void>((resolve) => {
        const t = setTimeout(resolve, left);
        this.wake = () => { clearTimeout(t); resolve(); };
      });
    }
    const all = this.chunks.length === 1 ? this.chunks[0] : Buffer.concat(this.chunks);
    this.chunks = all.length > n ? [all.subarray(n)] : [];
    this.have -= n;
    return all.subarray(0, n);
  }

  write(data: Uint8Array): Promise<void> {
    return new Promise((resolve, reject) => {
      if (this.failure) return reject(this.failure);
      this.sock.write(data, (e) => (e ? reject(e) : resolve()));
    });
  }

  close() {
    this.sock.destroy();
  }
}

export interface RemoteOptions {
  host: string;
  port?: number;
  key: PairedKey;
  name?: string;
  execTimeoutMs?: number;
}

class Link {
  private readonly conn: Conn;
  private readonly session: Session;

  constructor(conn: Conn, session: Session) {
    this.conn = conn;
    this.session = session;
  }

  send(type: number, body?: Uint8Array): Promise<void> {
    return this.conn.write(this.session.seal(type, body));
  }

  async recv(): Promise<{ type: number; body: Buffer }> {
    const head = await this.conn.read(4, IDLE_MS, "a record");
    const len = head.readUInt32BE();
    if (len < 17 || len > FRAME_MAX + 16) throw new Error("the goggles sent a record of an impossible size");
    const rest = await this.conn.read(len, IDLE_MS, "a record");
    return this.session.open(head, rest);
  }

  close() {
    this.conn.close();
  }
}

const decode = (b: Buffer) => b.toString("utf8");

async function resolveLocal(host: string): Promise<string> {
  const ip = await new Promise<string>((resolve, reject) => {
    if (isIPv4(host)) return resolve(host);
    dnsLookup(host, { family: 4 }, (e, address) => (e ? reject(new Error(`cannot resolve ${host}: ${e.message}`)) : resolve(address)));
  });
  if (!isLocalAddress(ip)) throw new Error(`${host} (${ip}) is not a local network address: the goggles are reached only on the local network (10.x, 172.16-31.x, 192.168.x, 169.254.x)`);
  return ip;
}

export class RemoteDevice implements Device {
  readonly label: string;
  firmware?: FirmwareInfo;
  permissive?: boolean;
  private readonly host: string;
  private readonly port: number;
  private readonly key: PairedKey;
  private readonly execTimeoutMs: number;

  constructor(o: RemoteOptions) {
    this.host = o.host;
    this.port = o.port ?? REMOTE_PORT;
    this.key = o.key;
    this.execTimeoutMs = o.execTimeoutMs ?? 600_000;
    this.label = `net ${o.name ? `${o.name} ` : ""}${o.host}:${this.port}`;
  }

  private async open(): Promise<Link> {
    const ip = await resolveLocal(this.host);
    const sock = await new Promise<Socket>((resolve, reject) => {
      const s = connect({ host: ip, port: this.port });
      const t = setTimeout(() => { s.destroy(); reject(new Error(`${this.host}:${this.port}: no connection in ${CONNECT_MS / 1000} s (goggles off, no network between them and this computer, or the remote listener not running: ./tg remote on over USB)`)); }, CONNECT_MS);
      s.once("connect", () => { clearTimeout(t); s.setNoDelay(true); resolve(s); });
      s.once("error", (e) => { clearTimeout(t); reject(new Error(`${this.host}:${this.port}: ${e.message}`)); });
    });
    const conn = new Conn(sock);
    try {
      const nc = randomBytes(32);
      await conn.write(Buffer.concat([MAGIC, this.key.kid, nc]));
      let reply: Buffer;
      try {
        reply = await conn.read(64, HANDSHAKE_MS, "the handshake");
      } catch (e) {
        throw new Error(`the goggles closed the connection during the handshake: this pairing is unknown to them (revoked, or the goggles were reinstalled) or this computer is not on a network they accept (${e instanceof Error ? e.message : e})`);
      }
      const ns = reply.subarray(0, 32);
      if (!timingSafeEqual(reply.subarray(32), serverProof(this.key, nc, ns))) throw new Error("the goggles did not prove they hold the pairing key: wrong pairing, or not the paired goggles");
      await conn.write(clientProof(this.key, nc, ns));
      return new Link(conn, clientSession(this.key, nc, ns));
    } catch (e) {
      conn.close();
      throw e;
    }
  }

  async ping(): Promise<void> {
    const l = await this.open();
    try {
      await l.send(MSG.PING);
      const r = await l.recv();
      if (r.type !== MSG.OK) throw new Error(`unexpected answer to a ping (0x${r.type.toString(16)})`);
    } finally {
      l.close();
    }
  }

  async sh(cmd: string, opts: { signal?: AbortSignal } = {}): Promise<ShellResult> {
    const l = await this.open();
    opts.signal?.addEventListener("abort", () => l.close(), { once: true });
    try {
      const body = Buffer.concat([Buffer.alloc(4), Buffer.from(cmd, "utf8")]);
      body.writeUInt32BE(this.execTimeoutMs);
      await l.send(MSG.EXEC, body);
      const out: Buffer[] = [], err: Buffer[] = [];
      for (;;) {
        const r = await l.recv();
        if (r.type === MSG.OUT) out.push(r.body);
        else if (r.type === MSG.STDERR) err.push(r.body);
        else if (r.type === MSG.EXIT) {
          const code = r.body.readInt32BE();
          const stdout = decode(Buffer.concat(out));
          return { out: code !== 0 && stdout === "" ? decode(Buffer.concat(err)) : stdout, code };
        } else if (r.type === MSG.ERR) throw new Error(`goggles: ${decode(r.body)}`);
        else throw new Error(`unexpected message 0x${r.type.toString(16)} during a command`);
      }
    } finally {
      l.close();
    }
  }

  async push(path: string, data: Uint8Array, mode = 0o644): Promise<void> {
    const p = Buffer.from(path, "utf8");
    if (p.length > 0xffff) throw new Error("path too long");
    const l = await this.open();
    try {
      const head = Buffer.alloc(6 + p.length);
      head.writeUInt32BE(mode & 0o777);
      head.writeUInt16BE(p.length, 4);
      p.copy(head, 6);
      await l.send(MSG.PUT, head);
      const ready = await l.recv();
      if (ready.type === MSG.ERR) throw new Error(`push ${path}: ${decode(ready.body)}`);
      if (ready.type !== MSG.OK) throw new Error(`push ${path}: unexpected answer 0x${ready.type.toString(16)}`);
      for (let off = 0; off < data.length; off += CHUNK) await l.send(MSG.DATA, data.subarray(off, off + CHUNK));
      await l.send(MSG.END);
      const done = await l.recv();
      if (done.type === MSG.ERR) throw new Error(`push ${path}: ${decode(done.body)}`);
      if (done.type !== MSG.OK) throw new Error(`push ${path}: unexpected answer 0x${done.type.toString(16)}`);
    } finally {
      l.close();
    }
  }

  async pull(path: string): Promise<Uint8Array> {
    const l = await this.open();
    try {
      await l.send(MSG.GET, Buffer.from(path, "utf8"));
      const parts: Buffer[] = [];
      let total = 0;
      for (;;) {
        const r = await l.recv();
        if (r.type === MSG.FILE) { parts.push(r.body); total += r.body.length; }
        else if (r.type === MSG.FILE_END) {
          if (r.body.readBigUInt64BE() !== BigInt(total)) throw new Error(`pull ${path}: the file arrived incomplete`);
          return new Uint8Array(Buffer.concat(parts));
        } else if (r.type === MSG.ERR) throw new Error(`pull ${path}: ${decode(r.body)}`);
        else throw new Error(`pull ${path}: unexpected message 0x${r.type.toString(16)}`);
      }
    } finally {
      l.close();
    }
  }

  async reconnect(waitMs = 20_000): Promise<void> {
    const until = Date.now() + waitMs;
    let last: unknown;
    while (Date.now() < until) {
      try {
        await this.ping();
        return;
      } catch (e) {
        last = e;
        await sleep(1000);
      }
    }
    throw last instanceof Error ? last : new Error("the goggles did not answer");
  }
}

export function keyOf(p: Pairing): PairedKey {
  return { kid: Buffer.from(p.kid, "hex"), key: Buffer.from(p.key, "hex") };
}

export class NetTransport implements Transport {
  readonly kind = "net" as const;
  readonly describe: string;
  private readonly target: Target;
  private readonly file: string;

  constructor(target: Target, file: string = pairingsFile()) {
    if (!target.host) throw new Error("a network transport needs a host");
    this.target = target;
    this.file = file;
    this.describe = `net ${target.host}`;
  }

  /** Records the firmware and the SELinux mode as an ADB connection does, without switching:
   *  the listener was started over USB, whose connection already switched (selinux.ts). */
  async connect(): Promise<RemoteDevice> {
    const { host, port } = parseHostPort(this.target.host!);
    const p = choosePairing(loadPairings(this.file), this.target.host!, this.target.pairing);
    const dev = new RemoteDevice({ host, port, key: keyOf(p), name: p.name });
    await dev.ping();
    rememberHost(p.kid, this.target.host!, this.file);
    dev.firmware = firmwareInfo(firmwareFromBuild((await dev.sh("getprop ro.dji.build.version")).out.trim()));
    dev.permissive = (await selinuxMode(dev)) !== "Enforcing";
    return dev;
  }
}
