import assert from "node:assert/strict";
import { registerHooks } from "node:module";
import { test } from "node:test";
import { device } from "../../core/src/contract.ts";
import "../src/commands.ts";
import { commands } from "../src/registry.ts";

test("tg adb --serial opens only the matching DJI USB device, never a fallback", async () => {
  const fake = `export class WebUSB {
    async getDevices() {
      return [[${device.usb.vid}, "other"], [${device.usb.vid}, "chosen"], [0, "missing"]].map(([vendorId, serialNumber]) => ({
        vendorId, serialNumber, productName: "Goggles", async open() { throw Error("opened " + serialNumber); }
      }));
    }
  }`;
  const hook = registerHooks({ resolve(specifier, context, next) {
    return specifier === "usb" ? { url: `data:text/javascript,${encodeURIComponent(fake)}`, shortCircuit: true }
      : next(specifier, context);
  } });
  try {
    const adb = async (serial: string) => commands.adb.run({ cmd: "adb", pos: [], json: false,
      flags: new Map([["serial", serial]]) }, () => {});
    await assert.rejects(adb("chosen"), { message: "opened chosen" });
    await assert.rejects(adb("missing"), /no DJI USB device matches/);
  } finally {
    hook.deregister();
  }
});
