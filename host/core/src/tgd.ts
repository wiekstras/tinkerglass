// Client for the on-device tgd binary (all commands print one JSON object).
import { TGD, device } from "./contract.ts";
import { shq, type Device } from "./device.ts";

export interface TgdStatus {
  ok: true;
  tgd: string;
  installed: boolean;
  version?: string;
  dir?: string;
  index_error?: string;
  mods?: { id: string; version: string; kind: "core" | "mod" }[];
  other_versions: string[];
  /** versions moved aside by an install, finalize or rollback that a program may still run
   * from; tgd deletes them once nothing does, at the next install, finalize, rollback or
   * uninstall (never at boot). Absent from older tgd versions. */
  trash?: number;
  boot_start_installed: boolean;
  /** the /cache trigger is planted for the next boot */
  boot_trigger: boolean;
  armed: boolean;
  disabled: boolean;
  attempts: number;
  attempts_max: number;
  build: { current: string; installed: string | null };
  last_boot: string | null;
  last_crash: string | null;
  session: { running: boolean; info: string | null; health: string | null };
  stock_ui: string;
  vendor_ro: boolean | null;
  /** RAM try mounted over the vendor root */
  ram: boolean;
  /** first problem in the directory tree (read-only check), null when fine */
  tree: string | null;
  /** tinkerglass USB mode (own control 0, control 1 and video interfaces; ADB without DUML):
   * enabled = the setting, applied at boot start; active = the goggles are in it now; daemon =
   * tg-usbd runs (an uninstall stops it, the mode stays bound). Absent from older tgd versions
   * (daemon: from tgd versions with the trash). */
  usb?: { enabled: boolean; active: boolean; daemon?: boolean };
  /** the goggles' own battery, from the pack's MCU report (the log line dji_sys keeps);
   * null while no report was read, absent from older tgd versions. `temp_c10`: tenths of °C */
  battery?: { soc: number; charging: boolean; temp_c10: number } | null;
}

/** transport: no answer or no JSON (a dropped connection): worth another try, unlike a refusal. */
export type TgdResult = { ok: true; [k: string]: unknown } | { ok: false; error: string; transport?: true };

/** tgd answered and refused: retrying the same command cannot change the answer. */
export class TgdRefused extends Error {}

export async function tgd(dev: Device, args: string, bin = TGD): Promise<TgdResult> {
  const r = await dev.sh(`${bin} ${args} 2>&1`);
  const line = r.out.trim().split("\n").filter((l) => l.startsWith("{")).pop();
  if (!line) return { ok: false, transport: true, error: `tgd ${args.split(" ")[0]}: no answer (${r.out.trim().slice(-200) || `exit ${r.code}`})` };
  try {
    return JSON.parse(line) as TgdResult;
  } catch {
    return { ok: false, transport: true, error: `tgd ${args.split(" ")[0]}: bad answer ${line.slice(0, 200)}` };
  }
}

export async function tgdOk(dev: Device, args: string, bin = TGD): Promise<Record<string, unknown>> {
  const r = await tgd(dev, args, bin);
  if (!r.ok) throw r.transport ? new Error(r.error) : new TgdRefused(r.error);
  return r;
}

/** null when tinkerglass is not installed (no tgd on the goggles). */
export async function status(dev: Device): Promise<TgdStatus | null> {
  // one round trip: whether tgd is there, and its status
  const r = await dev.sh(`if [ -x ${shq(TGD)} ]; then ${TGD} status 2>&1; else echo ${NO_TGD}; fi`);
  if (r.out.includes(NO_TGD)) return null;
  const line = r.out.trim().split("\n").filter((l) => l.startsWith("{")).pop();
  if (!line) throw new Error(`tgd status: no answer (${r.out.trim().slice(-200) || `exit ${r.code}`})`);
  const j = JSON.parse(line) as TgdResult;
  if (!j.ok) throw new Error(j.error);
  return j as unknown as TgdStatus;
}
const NO_TGD = "TG_NO_TGD";

export const isHealthy = (s: TgdStatus | null) => !!s?.session.running && /healthy=1/.test(s.session.info ?? "");

/** The module the last crash points at, from "…; suspect=<id>; …" */
export function suspect(s: TgdStatus | null): string | null {
  const m = s?.last_crash?.match(/suspect=([A-Za-z0-9._-]+)/);
  return m && m[1] !== "unknown" ? m[1] : null;
}

export async function log(dev: Device, lines = 300): Promise<string> {
  const r = await tgd(dev, `log -n ${lines}`);
  return r.ok ? String(r.log ?? "") : "";
}

export async function journal(dev: Device, text: string): Promise<void> {
  await tgd(dev, `journal ${shq(text.replace(/[\r\n]/g, " ").slice(0, 300))}`);
}

/** Start a session now, the way boot does: `tgd` (and with it the modded UI, the mods and
 * the apps) in the stock UI's domain (`su` may `runcon` into it only while permissive). init only
 * knows our service after the boot trigger made it parse the rc, and `setprop` reports success
 * either way, so `ctl.start` is no path here. */
export async function start(dev: Device): Promise<void> {
  await tgdOk(dev, "start --detach", `runcon ${device.init.session_domain} ${TGD}`);
}

/** Put the goggles into the tinkerglass USB mode now, without a power-on start (the mode a boot
 * start enters by itself). `tgd usb switch` runs in the session's domain like `start` (init's
 * property service only lets that domain change the USB config), answers first and switches
 * about three seconds later, which ends this ADB connection: the goggles come back as the same
 * USB device with the control interfaces, and stay in the mode until the next power-cycle. */
export async function switchUsb(dev: Device): Promise<{ switching: boolean }> {
  const r = await tgd(dev, "usb switch", `runcon ${device.init.session_domain} ${TGD}`);
  if (!r.ok) throw new Error(r.error);
  return { switching: r.switching === true };
}
