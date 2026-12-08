// The device contract (contract/*.json), typed for TypeScript.
import device from "../../../contract/device.json" with { type: "json" };
import firmware from "../../../contract/firmware.json" with { type: "json" };

export { device, firmware };

export type FirmwareStatus = "supported" | "untested" | "unknown";

export interface FirmwareInfo {
  version: string | null;        // formal version from the DUML handshake, e.g. "01.00.1600"
  status: FirmwareStatus;
  latest: string;
  adbCmdId: number;
  selinuxState: string[];
  selinuxEnforceOffset: number;
  /** whether init on this firmware reads our .rc (boot start possible) */
  bootStart: boolean;
  bootStartNote?: string;
}

export function firmwareInfo(version: string | null): FirmwareInfo {
  const fw = firmware.firmware as Record<string, { status: string; boot_start?: boolean; boot_start_note?: string }>;
  const e = version ? fw[version] : undefined;
  // the kernel and DUML values are one set for every firmware
  return {
    version, status: e ? (e.status === "supported" ? "supported" : "untested") : "unknown", latest: firmware.latest,
    adbCmdId: firmware.adb_cmd_id, selinuxState: firmware.selinux_state, selinuxEnforceOffset: firmware.selinux_enforce_offset,
    bootStart: e?.boot_start === true, bootStartNote: e ? e.boot_start_note : "untested firmware",
  };
}

/** Device path of a file in a contract dir. */
export const devPath = (dir: keyof typeof device.paths, name?: string) =>
  name ? `${device.paths[dir]}/${name}` : device.paths[dir];

export const TGD = `${device.paths.current}/${device.files.tgd}`;

/** The command for an interactive root shell (web terminal, `tg dev shell` without a command).
 * DJI's /system/etc/mkshrc, which every interactive mksh runs, loops on `check_secure_debug` on
 * production units ("[sec_debug_state:206] secure debug value 0x0") and waits for a debug
 * password; ENV=/dev/null gives the shell an empty rc instead, and PS1 a prompt. */
export const INTERACTIVE_SHELL = `ENV=/dev/null PS1='tg:$PWD # ' exec ${device.paths.shell} -i`;

/** Formal version from the module build (ro.dji.build.version; the control link reports it joined with
 *  ro.build.display.id as "a|b", so only the part before "|" counts), when ADB is
 *  already on and no DUML handshake told us the formal version. */
export function firmwareFromBuild(build: string): string | null {
  for (const [formal, e] of Object.entries(firmware.firmware as Record<string, { build?: string }>))
    if (e.build === build.split("|")[0].trim()) return formal;
  return null;
}
