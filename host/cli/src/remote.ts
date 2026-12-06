import { hostname } from "node:os";
import { device } from "../../core/src/contract.ts";
import type { Device } from "../../core/src/device.ts";
import { adbTcpCheck, pairLabel, remoteOff, remoteOn, remotePair, remoteRevoke, remoteStatus } from "../../core/src/remotectl.ts";
import { forgetPairing, loadPairings, pairingsFile } from "../../core/src/remotekeys.ts";
import { connect, targetOf, wireless } from "./connect.ts";
import { register, type Args, type Out } from "./registry.ts";

const SUBS = ["status", "on", "off", "pair", "revoke", "forget", "list"];

export function addresses(ipOut: string): string[] {
  const found: string[] = [];
  for (const m of ipOut.matchAll(/^\d+:\s+(\S+)\s+inet\s+(\d{1,3}(?:\.\d{1,3}){3})\//gm))
    if (m[1] !== "lo") found.push(`${m[2]} (${m[1]})`);
  return found;
}

async function overUsb(a: Args, what: string): Promise<Device> {
  if (wireless(a)) throw new Error(`${what} is done over USB, not over the network (leave out --host / TG_HOST)`);
  return connect(targetOf(a));
}

async function status(a: Args, out: Out): Promise<number> {
  const dev = await connect(targetOf(a));
  const s = await remoteStatus(dev);
  const mine = loadPairings();
  const tcp = adbTcpCheck(s.adb_tcp);
  const lines = [
    s.running ? `listener: running (pid ${s.pid}, TCP ${s.port})` : "listener: off (./tg remote on, over USB)",
    `paired on the goggles: ${s.hosts.length ? s.hosts.map((h) => `${h.label} (${h.kid})`).join(", ") : "none (./tg remote pair)"}`,
    `paired on this computer: ${mine.length ? mine.map((p) => `${p.name} (${p.kid})`).join(", ") : "none"}`,
    `adbd on TCP: ${tcp.ok ? "ok" : "WARNING"}: ${tcp.detail}`,
  ];
  out(lines.join("\n"), { ok: true, remote: s, local: mine.map((p) => ({ name: p.name, kid: p.kid, host: p.host })), adb_tcp_ok: tcp.ok });
  return 0;
}

async function on(a: Args, out: Out): Promise<number> {
  const dev = await overUsb(a, "starting the listener");
  const l = await remoteOn(dev);
  const ip = await dev.sh("ip -o -4 addr show 2>/dev/null");
  const where = addresses(ip.out);
  out(
    `${l.already ? "already running" : "listening"}: pid ${l.pid}, TCP ${l.port}\n` +
      (where.length ? `goggles' addresses: ${where.join(", ")}\n` : "no network interface is up on the goggles yet: the listener answers once one is\n") +
      "then: ./tg --host=<address> status   (or TG_HOST=<address>)",
    { ok: true, ...l, addresses: where },
  );
  return 0;
}

async function off(a: Args, out: Out): Promise<number> {
  const dev = await overUsb(a, "stopping the listener");
  const was = await remoteOff(dev);
  out(was ? "listener stopped" : "the listener was not running", { ok: true, was_running: was });
  return 0;
}

async function pair(a: Args, out: Out): Promise<number> {
  const dev = await overUsb(a, "pairing");
  const name = a.pos[1] ?? "goggles";
  if (!/^[A-Za-z0-9._+-]{1,47}$/.test(name)) throw new Error("the name may use letters, digits and . _ + - (up to 47)");
  const p = await remotePair(dev, pairLabel(hostname()), name);
  out(
    `paired as ${name} (${p.kid}); the key is in ${pairingsFile()} (mode 0600) and on the goggles under ${device.paths.state}\n` +
      "next: ./tg remote on",
    { ok: true, name, kid: p.kid, file: pairingsFile() },
  );
  return 0;
}

async function revoke(a: Args, out: Out): Promise<number> {
  const which = a.pos[1];
  if (!which) throw new Error("usage: tg remote revoke <name|kid|all>");
  const dev = await overUsb(a, "revoking");
  const mine = loadPairings();
  const kid = which === "all" ? "all" : mine.find((p) => p.name === which)?.kid ?? which;
  const r = await remoteRevoke(dev, kid);
  for (const p of mine) if (kid === "all" || p.kid === kid) forgetPairing(p.kid);
  out(`revoked ${r.removed}; ${r.left} still paired on the goggles`, { ok: true, ...r });
  return 0;
}

function forget(a: Args, out: Out): number {
  const which = a.pos[1];
  if (!which) throw new Error("usage: tg remote forget <name|kid>");
  const gone = forgetPairing(which);
  if (!gone) throw new Error(`no pairing named ${which} on this computer`);
  out(`forgot ${gone.name} on this computer (the goggles still accept its key until ./tg remote revoke ${gone.kid} over USB)`, { ok: true, kid: gone.kid });
  return 0;
}

register("remote", {
  summary: "control the goggles over a local IP network: pair once and start the listener over USB, then add --host=<address> (or TG_HOST) to any command; status shows both sides, list and forget are local",
  usage: "tg remote [status|on|off|pair [name]|revoke <name|kid|all>|forget <name>|list]",
  run: async (a, out) => {
    const sub = a.pos[0] ?? "status";
    if (!SUBS.includes(sub)) throw new Error(`usage: tg remote [${SUBS.join("|")}]`);
    if (sub === "status") return status(a, out);
    if (sub === "on") return on(a, out);
    if (sub === "off") return off(a, out);
    if (sub === "pair") return pair(a, out);
    if (sub === "revoke") return revoke(a, out);
    if (sub === "forget") return forget(a, out);
    const mine = loadPairings();
    out(mine.length ? mine.map((p) => `${p.name}  ${p.kid}${p.host ? `  last ${p.host}` : ""}`).join("\n") : "nothing is paired with this computer (./tg remote pair, over USB)", {
      ok: true, pairings: mine.map((p) => ({ name: p.name, kid: p.kid, host: p.host })),
    });
    return 0;
  },
});
