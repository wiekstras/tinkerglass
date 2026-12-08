// Finding a Screen Cast bridge on the PC's networks: a UDP `TGD?` to each interface's directed
// broadcast and to the hotspot's address; a bridge answers `TGD! <ipv4> <port>\n`. The goggles'
// Wi-Fi chip (sprdwl) sleeps between frames addressed to it and misses broadcasts while it does,
// so when no answer comes the request goes to each address of the PC's networks in turn (a frame
// to its own address wakes it).
import { createSocket } from "node:dgram";
import { isIPv4 } from "node:net";
import { networkInterfaces, type NetworkInterfaceInfo } from "node:os";
import { AP_ADDRESS } from "../../../mods/network/web/settings.ts";
import { DEFAULTS } from "../../../mods/screencast/web/settings.ts";

export const DISCOVERY_PORT = DEFAULTS.discoveryPort;
const REQUEST = Buffer.from("TGD?");
/** The broadcast goes out every RESEND_MS; after BROADCAST_MS without an answer the sweep starts. */
const RESEND_MS = 250;
const BROADCAST_MS = 1000;
/** Networks of at most this many addresses are swept, SWEEP_BATCH addresses every SWEEP_EVERY_MS
 *  (unanswered ARP entries stay below the kernel's default neighbour-table limits). */
const SWEEP_MAX = 1024;
const SWEEP_BATCH = 32;
const SWEEP_EVERY_MS = 200;
/** Answers are awaited this long after the last request. */
const TAIL_MS = 1500;

export interface Endpoint { host: string; port: number }

type Nets = Record<string, NetworkInterfaceInfo[] | undefined>;

/** The endpoint a reply advertises, or null. With `from` (the reply's source address), only an endpoint on the
 *  responder itself: a reply naming another host could send the PC's stream connection anywhere. */
export function parseReply(msg: Uint8Array, from?: string): Endpoint | null {
  const m = /^TGD! (\d{1,3}(?:\.\d{1,3}){3}) (\d{1,5})\n$/.exec(Buffer.from(msg).toString("latin1"));
  if (!m || !isIPv4(m[1]) || (from !== undefined && m[1] !== from)) return null;
  const port = Number(m[2]);
  return port >= 1 && port <= 65535 ? { host: m[1], port } : null;
}

const toInt = (a: string) => a.split(".").reduce((n, p) => n * 256 + Number(p), 0);
const toDotted = (n: number) => [24, 16, 8, 0].map((s) => (n >>> s) & 255).join(".");

const external = (nets: Nets) => Object.values(nets).flat().filter((a): a is NetworkInterfaceInfo => !!a && a.family === "IPv4" && !a.internal);

/** The directed broadcast address of every external IPv4 interface. */
export function broadcastAddresses(nets: Nets = networkInterfaces()): string[] {
  const out = new Set<string>();
  for (const a of external(nets)) {
    const mask = toInt(a.netmask);
    if (mask) out.add(toDotted((toInt(a.address) | ~mask) >>> 0));
  }
  return [...out];
}

/** Every other host address of each external IPv4 network of at most SWEEP_MAX addresses, nearest
 *  to the PC's own address first (a DHCP pool is one range). */
export function sweepAddresses(nets: Nets = networkInterfaces()): string[] {
  const out = new Set<string>();
  for (const a of external(nets)) {
    const size = 2 ** 32 - toInt(a.netmask);
    if (size < 4 || size > SWEEP_MAX) continue;
    const own = toInt(a.address);
    const first = own - (own % size) + 1, last = own - (own % size) + size - 2;
    for (let d = 1; d < size; d++)
      for (const n of [own + d, own - d]) if (n >= first && n <= last) out.add(toDotted(n));
  }
  return [...out];
}

/** The first bridge that answers, or null; rejects when this PC's socket fails (not a missing bridge). */
export async function discover(log: (s: string) => void = () => {}, port: number = DISCOVERY_PORT): Promise<Endpoint | null> {
  const broadcast = [...broadcastAddresses(), AP_ADDRESS];
  const sweep = sweepAddresses();
  const sock = createSocket("udp4");
  return new Promise<Endpoint | null>((done, failed) => {
    const timers: ReturnType<typeof setTimeout>[] = [];
    let over = false;
    const finish = (e: Endpoint | null | Error) => {
      if (over) return;
      over = true;
      for (const t of timers) clearTimeout(t);
      try { sock.close(); } catch {}
      if (e instanceof Error) failed(new Error(`discovery: ${e.message}`));
      else done(e);
    };
    // a request that could not go anywhere (no route, no interface) is this PC's failure, not a missing bridge
    let sent = 0, unsent: Error | null = null;
    const ask = (hosts: string[]) => {
      for (const h of hosts) sock.send(REQUEST, port, h, (e) => { if (e) unsent = e; else sent++; });
    };
    sock.on("error", (e) => finish(e));
    let foreign = false;
    sock.on("message", (msg, rinfo) => {
      const e = parseReply(msg, rinfo.address);
      if (e) return finish(e);
      if (!foreign && parseReply(msg)) {
        foreign = true;
        log(`ignored a discovery reply from ${rinfo.address} that names another address`);
      }
    });
    sock.bind(0, () => {
      try { sock.setBroadcast(true); } catch (e) { return finish(e as Error); }
      ask(broadcast);
      timers.push(setInterval(() => ask(broadcast), RESEND_MS));
      const batches = Math.ceil(sweep.length / SWEEP_BATCH);
      if (batches) timers.push(setTimeout(() => log(`no answer to the broadcast: asking each of ${sweep.length} addresses`), BROADCAST_MS));
      for (let i = 0; i < batches; i++)
        timers.push(setTimeout(() => ask(sweep.slice(i * SWEEP_BATCH, (i + 1) * SWEEP_BATCH)), BROADCAST_MS + i * SWEEP_EVERY_MS));
      timers.push(setTimeout(() => finish(!sent && unsent ? unsent : null), BROADCAST_MS + batches * SWEEP_EVERY_MS + TAIL_MS));
    });
  });
}
