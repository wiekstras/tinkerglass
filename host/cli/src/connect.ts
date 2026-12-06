import type { Device } from "../../core/src/device.ts";
import { NetTransport } from "../../core/src/remote.ts";
import { stayedEnforcing } from "../../core/src/selinux.ts";
import { targetFrom, type Target, type Transport } from "../../core/src/transport.ts";
import { AdbTransport } from "./adb.ts";
import type { Args } from "./registry.ts";

export const targetOf = (a: Args): Target => targetFrom(a.flags, process.env);

export const wireless = (a: Args): boolean => targetOf(a).host !== undefined;

export function transportFor(t: Target): Transport {
  return t.host ? new NetTransport(t) : new AdbTransport(t.serial);
}

/** connectDevice warns about goggles that stayed enforcing; the network transport the same way. */
export async function connect(t: Target): Promise<Device> {
  const dev = await transportFor(t).connect();
  if (t.host && dev.permissive === false) process.stderr.write(`warning: ${stayedEnforcing(dev.firmware)}\n`);
  return dev;
}
