// The video interface is one pipe's per page: WebUSB lets the same USBDevice claim an interface
// twice without a claim of its own, so a second mod's failed start would release the first's.
import assert from "node:assert/strict";
import { test } from "node:test";
import { openInterface, USB_CLASS, USB_PROTOCOL, USB_SUBCLASS } from "../src/link.ts";

function fakeDevice() {
  const released: number[] = [];
  const iface = (n: number, protocol: number) => ({
    interfaceNumber: n,
    alternates: [{
      interfaceClass: USB_CLASS, interfaceSubclass: USB_SUBCLASS, interfaceProtocol: protocol,
      endpoints: [{ direction: "in", type: "bulk", endpointNumber: 1, packetSize: 512 }, { direction: "out", type: "bulk", endpointNumber: 2, packetSize: 512 }],
    }],
  });
  const dev = {
    opened: true,
    configuration: { interfaces: [iface(0, USB_PROTOCOL.control0), iface(9, USB_PROTOCOL.video)] },
    claimInterface: async () => {},
    releaseInterface: async (n: number) => { released.push(n); },
  } as unknown as USBDevice;
  return { dev, released };
}

test("a second video pipe in the page is refused and leaves the first one's claim alone", async () => {
  const { dev, released } = fakeDevice();
  const first = await openInterface(dev, USB_PROTOCOL.video, "video interface");
  await assert.rejects(openInterface(dev, USB_PROTOCOL.video, "video interface"), /in use in this page/);
  assert.deepEqual(released, []);
  await first.close();
  assert.deepEqual(released, [9]);
  const again = await openInterface(dev, USB_PROTOCOL.video, "video interface");
  await again.close();
});
