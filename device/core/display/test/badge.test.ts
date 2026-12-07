import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { rmSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { hostC } from "../../../../host/testing.ts";
import { fileURLToPath } from "node:url";
import { tmpDir } from "../../../../host/leftovers.ts";

const { after, before, test } = hostC;

const HERE = dirname(fileURLToPath(import.meta.url));
const TMP = tmpDir("badge-");
const BIN = join(TMP, "badge");
before(() => {
  execFileSync("cc", ["-O1", "-Wall", "-Wextra", "-Werror", "-std=gnu11", "-DTG_HOST", "-I", resolve(HERE, ".."), "-o", BIN, resolve(HERE, "badge_driver.c")]);
});
after(() => rmSync(TMP, { recursive: true, force: true }));

const run = (lines: string[]) =>
  execFileSync(BIN, { input: lines.join("\n") + "\n" }).toString().trim().split("\n");

const stat = (pid: number, comm: string, state: string, start: number) =>
  `${pid} (${comm}) ${state} ${Array.from({ length: 18 }, (_, i) => i + 1).join(" ")} ${start}`;

const OFF = "state down off 0 0 wlan0";
const JOIN = "state up join 1234 555 wlan0";
const AP = "state up ap 1234 555 wlan0";
const ROW = "wireless wlan0: 0000 70. -55. 0 0 0 0 0 0 0";
const WEAK = "wireless wlan0: 0000 70. -75. 0 0 0 0 0 0 0";
const ARP = [
  "IP address       HW type     Flags       HW address            Mask     Device",
  "192.168.4.2      0x1         0x2         aa:bb:cc:dd:ee:01     *        wlan0",
  "192.168.4.3      0x1         0x2         aa:bb:cc:dd:ee:02     *        wlan0",
  "192.168.4.9      0x1         0x0         00:00:00:00:00:00     *        wlan0",
  "10.0.0.1         0x1         0x2         aa:bb:cc:dd:ee:03     *        eth0",
].join("|");

// tones: badge.h's order
const GREY = 0, GREEN = 1, AMBER = 2, RED = 3, BLUE = 4;
// premultiplied fills, as the card holds them
const FILL = { [GREEN]: "ff3ec46d", [AMBER]: "ffffb020", [RED]: "ffe5484d", [BLUE]: "ff3b8cf6" } as Record<number, string>;
const GREY_FILL = "a00e1213";
const INK = "ff0a1012", MUTED = "ff8a979a";

function slots(lines: string[]) {
  const f = run([...lines, "slots"]).at(-1)!.split(" ");
  return { x: f.slice(1, 4).map(Number), tone: f.slice(5, 8).map(Number), count: f.slice(9, 12).map(Number) };
}
const px = (lines: string[], probes: [number, number][]) =>
  run([...lines, "render", ...probes.map(([x, y]) => `px ${x} ${y}`)]).slice(-probes.length);

test("all off: three muted pills, always there, right-aligned", () => {
  const s = slots([OFF, "viewers absent"]);
  assert.deepEqual(s.tone, [GREY, GREY, GREY]);
  assert.deepEqual(s.count, [-1, -1, -1]);
  assert.deepEqual(s.x, [76, 140, 204]);
  // fill in the middle of the pill's edge band, the edge, the first bar in muted grey
  const [fill, edge, glyph] = px([OFF], [[s.x[0] + 4, 20], [s.x[0] + 30, 0], [s.x[0] + 16, 31]]);
  assert.equal(fill, GREY_FILL);
  assert.notEqual(edge, GREY_FILL);
  assert.equal(glyph, MUTED);
  assert.deepEqual(run([OFF, "shown 0 0"]).at(-1), "shown=1");
});

test("joined: green network, the rest muted; a stale holder turns it grey", () => {
  const s = slots([JOIN, ROW]);
  assert.deepEqual(s.tone, [GREEN, GREY, GREY]);
  const [fill, glyph] = px([JOIN, ROW], [[s.x[0] + 4, 20], [s.x[0] + 40, 31]]);
  assert.equal(fill, FILL[GREEN]);
  assert.equal(glyph, INK);
  assert.deepEqual(slots([JOIN, ROW, "stat " + stat(1234, "network", "S", 1000)]).tone, [GREY, GREY, GREY]);
  assert.deepEqual(slots([JOIN, ROW, "stat " + stat(1234, "network", "S", 555)]).tone, [GREEN, GREY, GREY]);
});

test("amber below the weak threshold, while starting or stopping; red after a failure", () => {
  assert.equal(slots([JOIN, WEAK]).tone[0], AMBER);
  assert.equal(slots(["state starting join 1234 555 wlan0"]).tone[0], AMBER);
  assert.equal(slots(["state stopping ap 1234 555 wlan0"]).tone[0], AMBER);
  assert.equal(slots([OFF, "failed 1"]).tone[0], RED);
  assert.equal(slots([JOIN, ROW, "failed 1"]).tone[0], GREEN, "a link that is up wins");
});

test("the hotspot draws an antenna, a joined network four strength bars, also when off", () => {
  // the antenna's mast runs through the middle below its waves; the joined glyph has no mast there
  const mast = (lines: string[]) => { const s = slots(lines); return px(lines, [[s.x[0] + 28, 24]])[0]; };
  assert.equal(mast([AP]), INK);
  assert.notEqual(mast([JOIN, ROW]), INK);
  assert.equal(mast([OFF, "configured ap"]), MUTED);
  // the fourth bar is filled only when the link is strong; +40 is its centre
  const bar4 = (lines: string[]) => { const s = slots(lines); return px(lines, [[s.x[0] + 40, 31]])[0]; };
  assert.equal(bar4([JOIN, ROW]), INK, "-55 dBm: four bars");
  assert.notEqual(bar4([JOIN, WEAK]), INK, "-75 dBm: two bars");
});

test("hotspot clients come from the complete ARP rows on its interface", () => {
  assert.equal(run([AP, "arp " + ARP]).at(-1), "clients=2");
  const s = slots([AP, "arp " + ARP]);
  assert.deepEqual(s.tone, [GREEN, GREY, GREEN]);
  assert.deepEqual(s.count, [-1, -1, 2]);
  assert.deepEqual(slots([AP]).count, [-1, -1, 0], "a hotspot shows 0");
  assert.deepEqual(slots([AP]).tone, [GREEN, GREY, GREY]);
  assert.deepEqual(slots([JOIN, "arp " + ARP]).count, [-1, -1, -1], "joined: no device count");
});

test("Screen Cast: blue with 0 viewers, green with the count while watched", () => {
  assert.deepEqual(slots([JOIN, ROW, "viewers 0"]).tone, [GREEN, BLUE, GREY]);
  const s = slots([JOIN, ROW, "viewers 1"]);
  assert.deepEqual(s.tone, [GREEN, GREEN, GREY]);
  assert.deepEqual(s.count, [-1, 1, -1]);
  assert.equal(px([JOIN, ROW, "viewers 1"], [[s.x[1] + 4, 20]])[0], FILL[GREEN]);
  assert.equal(px([JOIN, ROW, "viewers 0"], [[slots([JOIN, ROW, "viewers 0"]).x[1] + 4, 20]])[0], FILL[BLUE]);
});

test("all on: every pill fits in the card, counts widen them leftwards", () => {
  const s = slots([AP, "arp " + ARP, "viewers 12"]);
  assert.deepEqual(s.tone, [GREEN, GREEN, GREEN]);
  assert.ok(s.x[0] >= 0, `fits: ${s.x}`);
  assert.ok(s.x[0] < s.x[1] && s.x[1] < s.x[2]);
  const one = slots([JOIN, ROW, "viewers 1"]);
  assert.ok(one.x[0] > s.x[0]);
});

test("Screen Cast needs a live bridge, and the viewer file", () => {
  const live = stat(77, "screencast_brid", "S", 900);
  assert.equal(run([JOIN, "viewers 2", "bridge " + live]).at(-1), "cast=1 viewers=2");
  assert.equal(run([JOIN, "viewers 2", "bridge " + stat(77, "screencast_brid", "Z", 900)]).at(-1), "cast=0 viewers=0");
  assert.equal(run([JOIN, "viewers 2", "bridge " + stat(77, "sh", "S", 900)]).at(-1), "cast=0 viewers=0");
  assert.equal(run([JOIN, "viewers 2", "bridge absent"]).at(-1), "cast=0 viewers=0");
  assert.equal(slots([JOIN, "viewers 2", "bridge absent"]).tone[1], GREY);
});

test("active shows only coloured pills; off shows none", () => {
  assert.deepEqual(slots(["show active", JOIN, ROW]).x, [204, -1, -1]);
  assert.deepEqual(slots(["show active", OFF]).x, [-1, -1, -1]);
  assert.deepEqual(slots(["show active", OFF, "viewers 0"]).x, [-1, 188, -1], "a count widens the pill");
  assert.deepEqual(slots(["show off", JOIN, ROW]).x, [-1, -1, -1]);
  const outside = px(["show active", JOIN, ROW], Array.from({ length: 200 }, (_, x) => [x, 20] as [number, number]));
  assert.ok(outside.every((l) => l === "00000000"));
});

test("shown when there is a pill to show, no app lease and the UI not busy", () => {
  const r = run([OFF, "shown 0 0", "show active", "shown 0 0", AP, "shown 0 0", "shown 1 0", "shown 0 1", "show off", "shown 0 0", "show bogus", "shown 0 0"]);
  assert.deepEqual(r.filter((l) => l.startsWith("shown")), ["shown=1", "shown=0", "shown=1", "shown=0", "shown=0", "shown=0", "shown=1"]);
});
