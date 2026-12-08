// The goggles over WebUSB: ya-webadb for ADB, implementing the host core's
// Device interface. Also exposes the raw Adb for mod panels (PTY) and the USBDevice (the
// control link and the video interface, claimed per interface next to ADB's).
import { Adb, AdbDaemonTransport } from "@yume-chan/adb";
import AdbWebCredentialStore from "@yume-chan/adb-credential-web";
import { AdbDaemonWebUsbDevice, AdbDaemonWebUsbDeviceManager } from "@yume-chan/adb-daemon-webusb";
import { ReadableStream } from "@yume-chan/stream-extra";
import { device as contract, type FirmwareInfo } from "#core/contract.ts";
import { parseRc, sleep, wrapRc, type Device, type ShellResult } from "#core/device.ts";
import { connected } from "#core/selinux.ts";

const filters = [{ vendorId: contract.usb.vid }];

function manager() {
  const m = AdbDaemonWebUsbDeviceManager.BROWSER;
  if (!m) throw new Error("WebUSB is not available in this browser (use Chrome or Edge)");
  return m;
}

export function sameUsbDevice(a: USBDevice, b: USBDevice): boolean {
  return a === b || (!!a.serialNumber && a.vendorId === b.vendorId && a.serialNumber === b.serialNumber);
}

export async function grantedAdbDevice(expected?: USBDevice): Promise<AdbDaemonWebUsbDevice | undefined> {
  const devices = await manager().getDevices({ filters });
  if (!expected) return devices[0];
  const same = devices.find((d) => d.raw === expected);
  if (same) return same;
  const matches = devices.filter((d) => sameUsbDevice(d.raw, expected));
  return matches.length === 1 ? matches[0] : undefined;
}

async function open(d: AdbDaemonWebUsbDevice): Promise<Adb> {
  let connection;
  try {
    connection = await d.connect();
  } catch (e) {
    if (e instanceof AdbDaemonWebUsbDevice.DeviceBusyError)
      throw new Error("The goggles' ADB is in use by another program; close it, then Connect again:\n" +
        "- an adb server: run adb kill-server (Android Studio and scrcpy start one)\n" +
        "- another tab or window with this app");
    throw e;
  }
  const transport = await AdbDaemonTransport.authenticate({
    serial: d.serial,
    connection,
    credentialStore: new AdbWebCredentialStore("tinkerglass"),
  });
  return new Adb(transport);
}

export class WebAdbDevice implements Device {
  label: string;
  adb: Adb;
  /** the goggles' USBDevice (ya-webadb has claimed only the ADB interface of it) */
  usb: USBDevice;
  /** set by selinux.ts `connected`; unset again while a reconnect has not finished it */
  firmware?: FirmwareInfo;
  permissive = true;

  private constructor(adb: Adb, serial: string, usb: USBDevice) {
    this.adb = adb;
    this.usb = usb;
    this.label = `USB ${serial}`;
  }

  /** Connect to a granted device, or ask the user to pick one (needs a click). */
  static async connect(pick: boolean, expected?: USBDevice): Promise<WebAdbDevice> {
    let d = await grantedAdbDevice(expected);
    if (!d && pick && !expected) d = await manager().requestDevice({ filters });
    if (!d) throw new Error(expected ? "the connected goggles are not in ADB mode" : "no goggles in ADB mode");
    const dev = new WebAdbDevice(await open(d), d.serial, d.raw);
    try { await connected(dev); } catch (e) { await dev.close(); throw e; }
    return dev;
  }

  async sh(cmd: string): Promise<ShellResult> {
    return parseRc(await this.adb.subprocess.noneProtocol.spawnWaitText(wrapRc(cmd)));
  }

  async push(path: string, data: Uint8Array, mode = 0o644): Promise<void> {
    const sync = await this.adb.sync();
    try {
      await sync.write({
        filename: path,
        file: new ReadableStream<Uint8Array>({ start(c) { c.enqueue(data); c.close(); } }),
        permission: mode,
      });
    } finally {
      await sync.dispose();
    }
  }

  async pull(path: string): Promise<Uint8Array> {
    const sync = await this.adb.sync();
    try {
      const reader = sync.read(path).getReader();
      const parts: Uint8Array[] = [];
      for (;;) {
        const { done, value } = await reader.read();
        if (done) break;
        parts.push(value);
      }
      const out = new Uint8Array(parts.reduce((s, p) => s + p.length, 0));
      let o = 0;
      for (const p of parts) { out.set(p, o); o += p.length; }
      return out;
    } finally {
      await sync.dispose();
    }
  }

  private reconnecting?: Promise<void>;

  /** After the goggles re-enumerated or rebooted: the device stays granted, so no click.
   *  One at a time: a second caller (the health poll, a refresh) waits for the running one
   *  instead of closing the transport it is setting up. */
  reconnect(): Promise<void> {
    return this.reconnecting ??= this.reopen().finally(() => { this.reconnecting = undefined; });
  }

  private async reopen(): Promise<void> {
    // a new connection's SELinux mode is not known until connected() finished
    this.permissive = false;
    this.firmware = undefined;
    try { await this.adb.close(); } catch { /* already gone */ }
    let last: unknown = new Error("the goggles did not come back over USB");
    for (let i = 0; i < 10; i++) {
      const d = await grantedAdbDevice(this.usb);
      if (d) {
        try {
          this.adb = await open(d);
          this.usb = d.raw;
        } catch (e) { last = e; await sleep(1000); continue; /* still settling */ }
        // a half-set-up connection would pass later status reads and never be set up again:
        // close it and set up a new one (adbd may still be settling)
        try { await connected(this); return; } catch (e) { last = e; await this.close(); }
      }
      await sleep(1000);
    }
    throw last;
  }

  async close(): Promise<void> {
    try { await this.adb.close(); } catch { /* ignore */ }
  }
}
