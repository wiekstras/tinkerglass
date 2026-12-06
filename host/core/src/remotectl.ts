import { shq, type Device } from "./device.ts";
import { savePairing, type Pairing } from "./remotekeys.ts";
import { tgdOk } from "./tgd.ts";

export interface RemoteStatus {
  running: boolean;
  pid: number;
  port: number;
  hosts: { kid: string; label: string; created: number }[];
  adb_tcp: { port: number; listening: boolean | null; all_interfaces?: boolean };
}

export interface Listener {
  pid: number;
  port: number;
  already: boolean;
}

export const pairLabel = (hostname: string): string => hostname.replace(/[^A-Za-z0-9._+-]/g, "-").slice(0, 47) || "host";

export async function remoteStatus(dev: Device): Promise<RemoteStatus> {
  return (await tgdOk(dev, "remote status")) as unknown as RemoteStatus;
}

export async function remotePair(dev: Device, label: string, name: string, file?: string): Promise<Pairing> {
  const r = await tgdOk(dev, `remote pair ${shq(label)}`);
  const p: Pairing = { name, kid: String(r.kid), key: String(r.key), paired: new Date().toISOString() };
  savePairing(p, file);
  return p;
}

export async function remoteRevoke(dev: Device, kid: string): Promise<{ removed: number; left: number }> {
  const r = await tgdOk(dev, `remote revoke ${shq(kid)}`);
  return { removed: Number(r.removed), left: Number(r.left) };
}

export async function remoteOff(dev: Device): Promise<boolean> {
  const r = await tgdOk(dev, "remote off");
  return r.was_running === true;
}

export async function remoteOn(dev: Device): Promise<Listener> {
  const st = await remoteStatus(dev);
  if (st.running) return { pid: st.pid, port: st.port, already: true };
  const r = await tgdOk(dev, "remote serve --detach");
  return { pid: Number(r.pid), port: Number(r.port), already: false };
}

export function adbTcpCheck(t: RemoteStatus["adb_tcp"]): { ok: boolean; detail: string } {
  if (!t.port) return { ok: true, detail: "not configured (service.adb.tcp.port is unset)" };
  if (t.listening === false) return { ok: true, detail: `configured for port ${t.port}, not listening` };
  if (t.listening === null)
    return { ok: false, detail: `service.adb.tcp.port=${t.port}, and whether adbd listens could not be read: if it does, ADB over TCP may accept any host on the network (docs/wireless.md)` };
  const where = t.all_interfaces ? "on every interface, Wi-Fi and USB networking included" : "on one interface";
  return { ok: false, detail: `adbd listens on TCP ${t.port} ${where}; it may accept any host on that network without a key (docs/wireless.md)` };
}
