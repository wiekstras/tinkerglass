import assert from "node:assert/strict";
import { test } from "node:test";
import { installedNetwork, networkChanges, networkJson, networkText } from "../src/network.ts";
import { tgd } from "../../core/src/tgd.ts";
import type { Device } from "../../core/src/device.ts";
import { DEFAULTS } from "../../../mods/network/web/settings.ts";

const flags = (o: Record<string, string | true>) => new Map(Object.entries(o));

test("tg network turns flags into checked settings", () => {
  assert.deepEqual(networkChanges(flags({ mode: "join", ssid: "home net", psk: "", channel: "11", json: true })),
    { mode: "join", ssid: "home net", psk: "", channel: 11 });
  assert.throws(() => networkChanges(flags({ mode: "hotspot" })), /--mode must be off, ap or join/);
  assert.throws(() => networkChanges(flags({ psk: "short" })), /--psk must be empty .* or 8 to 63/);
  assert.throws(() => networkChanges(flags({ psk: true })), /--psk= for an open network/);
  assert.throws(() => networkChanges(flags({ ssid: "a".repeat(33) })), /--ssid must be 1 to 32 bytes/);
  assert.throws(() => networkChanges(flags({ channel: "14" })), /--channel must be 1 to 13/);
  assert.throws(() => networkChanges(flags({ channel: "36" })), /--channel must be 1 to 13/);
  assert.deepEqual(networkChanges(flags({ channel_5g: "36", band: "5low", country: "DE" })), { channel_5g: "36", band: "5low", country: "DE" });
  assert.throws(() => networkChanges(flags({ channel_5g: "52" })), /--channel_5g must be off, 36, 40, 44, 48/);
  assert.throws(() => networkChanges(flags({ band: "5.8" })), /--band must be auto, 5low, 5, 24/);
  assert.throws(() => networkChanges(flags({ country: "de" })), /--country must be a two-letter country code/);
  assert.throws(() => networkChanges(flags({ password: "secret123" })), /unknown flag --password/);
  assert.throws(() => networkChanges(flags({ port: "47800" })), /unknown flag --port/);
});

test("the password is shown only when asked for", () => {
  const n = { ...DEFAULTS, mode: "ap" as const, ap_psk: "my secret pass" };
  assert.doesNotMatch(networkText(n, false), /my secret pass/);
  assert.doesNotMatch(JSON.stringify(networkJson(n, false)), /my secret pass/);
  assert.equal(networkJson(n, false).pskState, "set");
  assert.match(networkText(n, true), /my secret pass/);
  assert.equal(networkJson(n, true).ap_psk, "my secret pass");
  assert.match(networkText({ ...n, ap_psk: DEFAULTS.ap_psk }, false), /public default: change it/);
  assert.match(networkText(n, false), /address: {3}192\.168\.4\.1/);
  assert.equal(networkJson({ ...n, mode: "join" }, false).address, null);
});

test("the band and country show, and a 5 GHz hotspot without a country or outside the band is a warning", () => {
  const n = { ...DEFAULTS, mode: "ap" as const, channel_5g: "36", band: "5low" as const };
  const text = networkText(n, false);
  assert.match(text, /channel: {3}36 \(5 GHz, --channel_5g, hotspot only\)/);
  assert.match(text, /band: {6}5low: 5 GHz channels 36 to 48 only/);
  assert.match(text, /warning: the network program refuses the stored --country: it is needed for a 5 GHz hotspot \(channel 36\)/);
  assert.doesNotMatch(networkText({ ...n, country: "US" }, false), /warning/);
  assert.match(networkText({ ...n, channel_5g: "off" }, false), /channel: {3}6 \(2\.4 GHz, hotspot only\)[^]*refuses the stored --channel: it is outside band 5low/);
  assert.match(networkText({ ...n, country: "US", band: "24" }, false), /refuses the stored --channel_5g: it is outside band 24/);
});

test("tg network refuses a stray word (`--serial S`, `--psk secret`) without repeating it, and goggles without the network mod", () => {
  assert.throws(() => networkChanges(flags({ serial: true }), ["ABC123"]), /unexpected word after the flags: they take their value with =/);
  for (const field of ["psk", "ap_psk"]) {
    assert.throws(() => networkChanges(flags({ [field]: true }), ["sentinel-passphrase"]), (e) => !String(e).includes("sentinel-passphrase"), field);
    // `--psk --sentinel-passphrase`: the password parses as a flag of its own
    assert.throws(() => networkChanges(flags({ [field]: true, "sentinel-passphrase": true })), (e) => !String(e).includes("sentinel-passphrase"), field);
  }
  assert.throws(() => installedNetwork({}), /no network mod/);
  assert.equal(installedNetwork({ mode: "ap" }).mode, "ap");
});

test("a tgd config answer that is not JSON is not echoed: it can carry the passwords", async () => {
  for (const out of ['{"ok":true,"config":{"ap_psk":"my secret pass', 'ap_psk=my secret pass\n']) {
    const dev = { label: "test", sh: async () => ({ out, code: 0 }) } as unknown as Device;
    const r = await tgd(dev, "config get network");
    assert.equal(r.ok, false);
    assert.doesNotMatch(JSON.stringify(r), /my secret pass/);
  }
});
