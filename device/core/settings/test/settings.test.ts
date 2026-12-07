// The settings app on the host: tg_ui renders frames to files and reads keys
// from $TG_UI_KEYS; device paths live under a temporary $TG_ROOT.
import assert from "node:assert/strict";
import { execFileSync, spawn, spawnSync } from "node:child_process";
import { once } from "node:events";
import { existsSync, mkdirSync, mkdtempSync, readFileSync, readdirSync, rmSync, symlinkSync, writeFileSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { linuxC } from "../../../../host/testing.ts";
import { fileURLToPath } from "node:url";
import { menuText, settingsText } from "../../../../host/core/src/plan.ts";
import { validateManifest, type Manifest } from "../../../../host/core/src/manifest.ts";
import type { BundleMod } from "../../../../host/core/src/bundle.ts";
import { tmpDir } from "../../../../host/leftovers.ts";

const { after, before, test } = linuxC;

const REPO = resolve(dirname(fileURLToPath(import.meta.url)), "../../../..");
const TMP = tmpDir("settings-");
const BIN = join(TMP, "tinkerglass_settings");

before(() => {
  execFileSync("cc", [
    "-DTG_HOST", "-O1", "-Wall", "-Wextra", "-Wno-unused-parameter", "-Wno-format-truncation", "-std=gnu11",
    "-I", join(REPO, "device/sdk"), "-I", join(REPO, "device/runtime/common"), "-I", join(REPO, "device/lib/ui"),
    "-o", BIN, join(REPO, "device/core/settings/settings.c"), join(REPO, "device/lib/ui/ui.c"),
    join(REPO, "device/lib/ui/draw.c"), join(REPO, "device/runtime/common/tgc.c"), "-lm", "-lpthread",
  ], { stdio: "inherit" });
});
after(() => rmSync(TMP, { recursive: true, force: true }));

const realBackground = validateManifest(JSON.parse(readFileSync(join(REPO, "mods/background/mod.json"), "utf8")));
// a mod with a normal setting (needs a reload) and a live one: background 3.x's two choices
const background = validateManifest({
  schema: 2, id: "background", name: "Background", version: "3", summary: "s", build: { preload: { src: ["b.c"] } },
  config: {
    picture: { type: "enum", label: "Background", default: "tinkerglass", options: ["tinkerglass", "Aurora", "Stars", "Contours", "My picture", "DJI picture"] },
    screensaver: { type: "enum", label: "Screensaver", default: "DJI pictures", options: ["DJI pictures", "Background", "My picture"], live: true },
  },
});
// a mod whose setting is live (it notices changes itself)
const tones = validateManifest({
  schema: 2, id: "tones", name: "Tones", version: "1", summary: "s", build: { preload: { src: ["t.c"] } },
  config: { tone: { type: "enum", label: "Tone", default: "Soft", options: ["Soft", "Bright", "Off"], live: true } },
});
const level = validateManifest({
  schema: 2, id: "level", name: "Level", version: "1", summary: "s", build: { preload: { src: ["l.c"] } },
  config: { volume: { type: "int", label: "Volume", default: 100, min: 10, max: 200, step: 10, unit: "%", live: true } },
});
const bundle = (...ms: Manifest[]) => ms.map((manifest) => ({ manifest, files: [] }) as BundleMod);

function root(conf?: string, mods = bundle(background)) {
  const r = mkdtempSync(join(TMP, "root-"));
  const ver = join(r, "vendor/tinkerglass/v1");
  mkdirSync(ver, { recursive: true });
  symlinkSync("v1", join(r, "vendor/tinkerglass/current"));
  writeFileSync(join(ver, "settings"), settingsText(mods));
  for (const d of ["config", "run/display", "log"]) mkdirSync(join(r, "data/vendor/tinkerglass", d), { recursive: true });
  if (conf) writeFileSync(join(r, "data/vendor/tinkerglass/config/background.conf"), conf);
  return r;
}

const remember = (r: string) => join(r, "data/vendor/tinkerglass/run/settings.remember");
function run(r: string, keys: string, dump?: string, keepFocus = false, text?: string) {
  if (!keepFocus) rmSync(remember(r), { force: true });
  const p = spawnSync(BIN, [], {
    env: { ...process.env, TG_ROOT: r, TG_UI_KEYS: keys, TG_UI_FONTS: join(REPO, "device/lib/ui/font"),
      ...(dump ? { TG_UI_DUMP: dump } : {}), ...(text ? { TG_UI_TEXT: text } : {}) },
    encoding: "utf8", timeout: 20000,
  });
  assert.equal(p.status, 0, p.stderr);
}

const conf = (r: string, id = "background") => readFileSync(join(r, `data/vendor/tinkerglass/config/${id}.conf`), "utf8");
const reload = (r: string) => existsSync(join(r, "data/vendor/tinkerglass/run/reload.req"));
// Up from a category's first row enters the rail; Down picks a category, OK opens its content.
const RAIL = "UP,DOWN,DOWN,OK";        // Home -> Mod settings
const SYSTEM = "UP,DOWN,DOWN,DOWN,DOWN,OK"; // Home -> System

test("schema lines come from mod.json config (strings too, for the readers; the screen skips them)", () => {
  const named = validateManifest({
    schema: 2, id: "named", name: "Named", version: "1", summary: "s", build: { preload: { src: ["n.c"] } },
    config: { name: { type: "string", label: "Your name", default: "goggles" } },
  });
  assert.equal(settingsText(bundle(named)), "tinkerglass-settings\t1\nmod\tnamed\tNamed\nstring\tnamed\tname\tgoggles\tYour name\n");
  assert.equal(settingsText([{ manifest: realBackground, files: [] } as BundleMod]),
    "tinkerglass-settings\t1\nmod\tbackground\tBackground\nhome\tbackground\t500\tpicture\tstatus\tBackground\t\t\n" +
    "enum\tbackground\tpicture\ttinkerglass\tBackground\ttinkerglass|Aurora|Stars|Contours|My picture|DJI picture\n" +
    "live\tbackground\tpicture\n");
  assert.equal(settingsText([{ manifest: background, files: [] } as BundleMod]),
    "tinkerglass-settings\t1\nmod\tbackground\tBackground\n" +
    "enum\tbackground\tpicture\ttinkerglass\tBackground\ttinkerglass|Aurora|Stars|Contours|My picture|DJI picture\n" +
    "enum\tbackground\tscreensaver\tDJI pictures\tScreensaver\tDJI pictures|Background|My picture\n" +
    "live\tbackground\tscreensaver\n");
});

test("Left/Right stage choices, Back applies in one press, other lines kept, reload requested", () => {
  const r = root("enabled=1\nlegacy=x\n");
  const dir = mkdtempSync(join(TMP, "frames-"));
  // Background: picture=Aurora, screensaver=Background, Back applies and leaves
  run(r, `${RAIL},OK,RIGHT,DOWN,RIGHT,BACK,BACK`, join(dir, "f-%02d.ppm"));
  assert.equal(conf(r), "enabled=1\nlegacy=x\npicture=Aurora\nscreensaver=Background\n");
  assert.ok(reload(r));
  assert.ok(readdirSync(dir).length >= 6, "a frame per screen");
});

// accent pixels (tg_ui's C_ACCENT) at the right end of the pane's title line, where the note chip sits
function notePixels(ppm: string) {
  const b = readFileSync(ppm);
  const off = b.length - 1920 * 1080 * 3;
  let n = 0;
  for (let y = 136; y < 206; y++)
    for (let x = 1300; x < 1554; x++) {
      const i = off + (y * 1920 + x) * 3;
      if (b[i] === 0x5f && b[i + 1] === 0xd4 && b[i + 2] === 0xc4) n++;
    }
  return n;
}

test("Apply shows Applied on the title line until the next key", () => {
  const r = root();
  const dir = mkdtempSync(join(TMP, "frames-"));
  run(r, `${RAIL},OK,RIGHT,DOWN,DOWN,OK,BACK,BACK`, join(dir, "f-%02d.ppm"));
  assert.equal(conf(r), "picture=Aurora\n");
  assert.equal(notePixels(join(dir, "f-09.ppm")), 0, "nothing before Apply");
  assert.ok(notePixels(join(dir, "f-10.ppm")) > 1000, "the note after Apply");
  assert.equal(notePixels(join(dir, "f-11.ppm")), 0, "gone at the next key");
});

// a frame's pixel at x, y as [r, g, b]
function pixels(ppm: string) {
  const b = readFileSync(ppm);
  const off = b.length - 1920 * 1080 * 3;
  return (x: number, y: number) => [...b.subarray(off + (y * 1920 + x) * 3, off + (y * 1920 + x) * 3 + 3)];
}

test("the note goes when its time is up, without a key; page, selection and value stay", () => {
  const r = root();
  const dir = mkdtempSync(join(TMP, "frames-"));
  run(r, `${RAIL},OK,RIGHT,DOWN,DOWN,OK,TIMEOUT,BACK,BACK`, join(dir, "f-%02d.ppm"));
  assert.equal(conf(r), "picture=Aurora\n");
  assert.ok(notePixels(join(dir, "f-10.ppm")) > 1000, "the note after Apply");
  assert.equal(notePixels(join(dir, "f-11.ppm")), 0, "gone after the timeout");
  const before = readFileSync(join(dir, "f-10.ppm")), after = readFileSync(join(dir, "f-11.ppm"));
  const off = before.length - 1920 * 1080 * 3, row = 1920 * 3;
  assert.ok(before.subarray(off + 230 * row).equals(after.subarray(off + 230 * row)), "the same page below the title line");
});

test("a long title ends before the note and inside the pane", () => {
  const long = validateManifest({ ...tones, name: "M".repeat(60) });
  const r = root(undefined, bundle(long));
  const dir = mkdtempSync(join(TMP, "frames-"));
  run(r, `${RAIL},OK,RIGHT,DOWN,OK,TIMEOUT,BACK,BACK`, join(dir, "f-%02d.ppm"));
  const bright = ([red, green, blue]: number[]) => red >= 0xc0 && green >= 0xc0 && blue >= 0xc0;
  const noted = pixels(join(dir, "f-09.ppm"));
  let pill = 1554;
  for (let x = 900; x < 1554; x++) if (noted(x, 168).join() === "95,212,196") { pill = x; break; }
  assert.ok(pill < 1500, "the note is there");
  for (let y = 128; y < 206; y++)
    for (let x = pill - 20; x < pill; x++) assert.ok(!bright(noted(x, y)), `title at ${x},${y}, the note starts at ${pill}`);
  const plain = pixels(join(dir, "f-10.ppm"));
  for (let y = 128; y < 206; y++)
    for (let x = 1554; x < 1920; x++) assert.ok(!bright(plain(x, y)), `title at ${x},${y}, past the pane`);
});

test("leaving without a change writes nothing and requests no reload", () => {
  const r = root();
  run(r, `${RAIL},OK,BACK,BACK`);
  assert.ok(!existsSync(join(r, "data/vendor/tinkerglass/config/background.conf")));
  assert.ok(!reload(r));
});

const many = validateManifest({
  schema: 2, id: "many", name: "Many", version: "1", summary: "s", build: { preload: { src: ["m.c"] } },
  config: { pick: { type: "enum", label: "Pick", default: "one", options: ["one", "two", "three", "four", "five", "six", "seven", "eight"], live: true } },
});

test("more than six options keep a dropdown; its list wraps and Back cancels", () => {
  const r = root(undefined, bundle(many));
  // open the first field's list at "one", Down to "two", OK picks, Back applies
  run(r, `${RAIL},OK,OK,DOWN,OK,BACK,BACK`);
  assert.equal(conf(r, "many"), "pick=two\n");
  const r2 = root(undefined, bundle(many));
  run(r2, `${RAIL},OK,OK,BACK,BACK,BACK`);
  assert.ok(!existsSync(join(r2, "data/vendor/tinkerglass/config/many.conf")), "Back leaves it unsaved");
});

test("the popup goes to core.display, which also answers screenshots", () => {
  const r = root();
  writeFileSync(join(r, "data/vendor/tinkerglass/run/display/screencap.req"), "4\n");
  run(r, `${RAIL},OK,BACK,BACK,EXIT`);
  assert.ok(existsSync(join(r, "data/vendor/tinkerglass/run/display/screencap.req")), "left for core.display");
  const pop = join(r, "data/vendor/tinkerglass/run/display/popup");
  assert.ok(!existsSync(pop), "removed when the app closed");
});

test("a live setting is marked in the schema and saved without a reload", () => {
  assert.equal(settingsText(bundle(tones)),
    "tinkerglass-settings\t1\nmod\ttones\tTones\nenum\ttones\ttone\tSoft\tTone\tSoft|Bright|Off\nlive\ttones\ttone\n");
  const r = root(undefined, bundle(background, tones));
  // Background is first in the list; Down reaches Tones, Right steps the tone twice
  run(r, `${RAIL},DOWN,OK,RIGHT,RIGHT,BACK,BACK`);
  assert.equal(conf(r, "tones"), "tone=Off\n");
  assert.ok(!reload(r), "the mod applies it by itself");
});

test("changing only a live setting needs no reload", () => {
  const r = root();
  run(r, `${RAIL},OK,DOWN,RIGHT,BACK,BACK`);
  assert.equal(conf(r), "screensaver=Background\n");
  assert.ok(!reload(r));
});

test("a live and a normal change together still reload on leaving", () => {
  const r = root(undefined, bundle(background, tones));
  run(r, `${RAIL},OK,RIGHT,BACK,DOWN,OK,RIGHT,BACK,BACK`);
  assert.equal(conf(r, "tones"), "tone=Bright\n");
  assert.equal(conf(r), "picture=Aurora\n");
  assert.ok(reload(r));
});

test("a number is a slider: unit in the schema, left/right change it in place, stops at the ends", () => {
  assert.equal(settingsText(bundle(level)),
    "tinkerglass-settings\t1\nmod\tlevel\tLevel\nint\tlevel\tvolume\t100\tVolume\t10|200|10|%\nlive\tlevel\tvolume\n");
  const r = root(undefined, bundle(level));
  run(r, `${RAIL},OK,RIGHT,RIGHT,RIGHT,BACK,BACK`);
  assert.equal(conf(r, "level"), "volume=130\n");
  const r2 = root(undefined, bundle(level));
  run(r2, `${RAIL},OK,${Array(30).fill("LEFT").join(",")},BACK,BACK`);
  assert.equal(conf(r2, "level"), "volume=10\n");
  assert.ok(!reload(r2));
});

test("Back applies an unsaved change in one press", () => {
  const r = root();
  run(r, `${RAIL},OK,RIGHT,BACK,BACK`);
  assert.equal(conf(r), "picture=Aurora\n");
  assert.ok(reload(r));
});

test("the Home switch asks core.menu to run the toggle; the menu list still follows it", () => {
  const r = root();
  writeFileSync(join(r, "vendor/tinkerglass/v1/menu"),
    "core.settings.0\t100\tTinkerglass\t\t\tbin/s\t\nscreencast.0\t250\tScreen Cast\tStream\t\tbin/b\ttoggle\ttoggle\tscreencast/bridge.pid\n");
  mkdirSync(join(r, "data/vendor/tinkerglass/run/menu"));
  run(r, "OK");
  assert.equal(readFileSync(join(r, "data/vendor/tinkerglass/run/menu/launch.req"), "utf8"), "screencast.0\n");
});

const duo = validateManifest({
  schema: 2, id: "duo", name: "Duo", version: "1", summary: "s", build: { preload: { src: ["d.c"] } },
  config: { side: { type: "enum", label: "Side", default: "Left", options: ["Left", "Right"], live: true } },
});

test("two options are a choice: left/right steps it, OK also steps forward", () => {
  const r = root(undefined, bundle(duo));
  run(r, `${RAIL},OK,RIGHT,BACK,BACK`);
  assert.equal(conf(r, "duo"), "side=Right\n");
  const r2 = root(undefined, bundle(duo));
  run(r2, `${RAIL},OK,OK,BACK,BACK`);
  assert.equal(conf(r2, "duo"), "side=Right\n");
});

test("Stop mods asks first: Back keeps them running, OK stops them", () => {
  const stop = (r: string) => existsSync(join(r, "data/vendor/tinkerglass/run/stop.req"));
  const r = root();
  run(r, `${SYSTEM},DOWN,OK,BACK,BACK`);
  assert.ok(!stop(r));
  const r2 = root();
  run(r2, `${SYSTEM},DOWN,OK,OK`);
  assert.ok(stop(r2));
});

// the network, Screen Cast and PC Display as their mod.json declare them (mods/*/mod.json home)
const netMod = validateManifest({
  schema: 2, id: "network", name: "Network", version: "1", summary: "s", build: { bins: { network: { src: ["n.c"] } } },
  menu: [{ label: "Wi-Fi", subtitle: "On/off", run: "network", args: ["page"], priority: 260 },
    { label: "Apply the Wi-Fi mode", run: "network", args: ["apply"], priority: 261, kind: "hidden" }],
  config: { mode: { type: "enum", label: "Mode", default: "off", options: ["off", "ap", "join"], live: true } },
  home: { order: 10, glyph: "signal", idle: "Off", card: true, footer: "Wi-Fi", pills: ["signal", "person"],
    cycle: { key: "mode", entry: 1 }, logs: [{ label: "Network", file: "network.log" }] },
});
const castMod = validateManifest({
  schema: 2, id: "screencast", name: "Screen Cast", version: "1", summary: "s",
  build: { bins: { screencast_bridge: { src: ["b.c"] } } },
  menu: [{ label: "Screen Cast", subtitle: "Stream", run: "screencast_bridge", args: ["toggle"], priority: 250, kind: "toggle", state: "screencast/bridge.pid" },
    { label: "Stop Screen Cast", run: "screencast_bridge", args: ["stop"], priority: 251, kind: "hidden" }],
  config: { enc_mbit: { type: "int", label: "Encoder bitrate", default: 4, min: 2, max: 20, step: 1, unit: "Mbit/s", live: true } },
  home: { order: 20, glyph: "cast", idle: "Off", hint: "Switch it on to share the view", card: true, footer: "Cast",
    pills: ["cast"], logs: [{ label: "Bridge", file: "bridge.log" }] },
});
const pcMod = validateManifest({
  schema: 2, id: "pcdisplay", name: "PC Display", version: "1", summary: "s", build: { bins: { pcdisplay_bridge: { src: ["p.c"] } } },
  menu: [{ label: "PC Display", subtitle: "The goggles as a PC screen", run: "pcdisplay_bridge", args: ["-b"], priority: 200 }],
  home: { order: 30, glyph: "display", idle: "Idle", hint: "connect over USB" },
});
// a mod that has neither menu entries nor settings: only its home declaration puts it on Home
const radar = validateManifest({
  schema: 2, id: "radar", name: "Radar", version: "1", summary: "s", build: { bins: { radar: { src: ["r.c"] } } },
  home: { order: 5, glyph: "devices", idle: "Asleep", hint: "no drones seen", card: true, footer: "Radar",
    logs: [{ label: "Radar", file: "radar.log" }] },
});
const FLIGHT = [netMod, castMod, pcMod, background];

function withMenu(...mods: Manifest[]) {
  const ms = bundle(...(mods.length ? mods : FLIGHT));
  const r = root(undefined, ms);
  writeFileSync(join(r, "vendor/tinkerglass/v1/menu"), menuText(ms));
  mkdirSync(join(r, "data/vendor/tinkerglass/run/menu"));
  return r;
}
const launched = (r: string) => readFileSync(join(r, "data/vendor/tinkerglass/run/menu/launch.req"), "utf8");
const runDir = (r: string, id: string) => {
  const d = join(r, "data/vendor/tinkerglass/run", id);
  mkdirSync(d, { recursive: true });
  return d;
};
const status = (r: string, id: string, ...lines: string[]) => writeFileSync(join(runDir(r, id), "status"), lines.join("\n") + "\n");

// what each frame said (TG_UI_TEXT, device/lib/ui/draw.c)
const K = { TEXT: 3, HEADER: 6, HERO: 10, LIVE: 11, ROW: 12, ALERT: 13, NOTE: 14, SEGMENT: 15, FILTER: 16, LOG: 18 } as const;
interface Item { kind: number; label: string; value: string; detail: string; tag: string; sw: number; dot: string; level: number; keys: string; sel: boolean }
interface Screen { title: string; note: string; live: { label: string; value: string; dot: string }[]; items: Item[] }
function screens(r: string, keys: string): Screen[] {
  const file = join(mkdtempSync(join(TMP, "text-")), "screens.txt");
  run(r, keys, undefined, false, file);
  const out: Screen[] = [];
  for (const line of readFileSync(file, "utf8").split("\n")) {
    const f = line.split("\t");
    if (f[0] === "screen") out.push({ title: f[1], note: f[2], live: [], items: [] });
    else if (f[0] === "live") out.at(-1)!.live.push({ label: f[1], value: f[2], dot: f[3] });
    else if (f[0] === "item")
      out.at(-1)!.items.push({ kind: +f[1], label: f[2], value: f[3], detail: f[4], tag: f[5], sw: +f[6], dot: f[7],
        level: +f[9], keys: f[10], sel: f[11] === "*" });
  }
  return out;
}
const last = (r: string, keys: string) => screens(r, keys).at(-1)!;
const of = (s: Screen, kind: number) => s.items.filter((i) => i.kind === kind);
const DOT = { GREY: "ff6b7b7e", GREEN: "ff3ec46d", AMBER: "ffffb020", RED: "ffe5484d", BLUE: "ff3b8cf6" };

test("home lines come from mod.json home: cards, footer, pills, cycle, logs", () => {
  assert.equal(settingsText(bundle(radar)),
    "tinkerglass-settings\t1\nmod\tradar\tRadar\nhome\tradar\t5\tdevices\tstatus\tRadar\tAsleep\tno drones seen\n" +
    "card\tradar\nfooter\tradar\tRadar\nlog\tradar\tRadar\tradar.log\n");
  assert.match(settingsText(bundle(netMod)), /^home\tnetwork\t10\tsignal\tstatus\tWi-Fi\tOff\t$/m, "the label is the first visible entry's");
  assert.match(settingsText(bundle(netMod)), /^pills\tnetwork\tsignal\|person$/m);
  assert.match(settingsText(bundle(netMod)), /^cycle\tnetwork\tmode\tnetwork\.1$/m);
  const bad = (home: object) => () => validateManifest({ ...radar, home });
  assert.throws(bad({ glyph: "rocket" }), /glyph "rocket" is not one of/);
  assert.throws(bad({ pills: ["cast", "cast", "cast"] }), /1 to 2 pills/);
  assert.throws(bad({ cycle: { key: "mode" } }), /not an enum setting/);
  assert.throws(bad({ status: "../x" }), /bad status file name/);
  assert.throws(bad({ idle: "a\tb" }), /bad idle/);
  assert.throws(() => validateManifest({ ...netMod, home: { cycle: { key: "mode", entry: 5 } } }), /not a menu entry/);
});

test("Home is what the mods declare: cards, rows in their order, the LIVE footer, idle readings", () => {
  const s = last(withMenu(), "BACK");
  assert.deepEqual(of(s, K.HERO).map((i) => [i.label, i.value, i.detail]),
    [["Wi-Fi", "Off", ""], ["Screen Cast", "Off", "Switch it on to share the view"]]);
  assert.deepEqual(of(s, K.LIVE).map((i) => [i.label, i.value]), [
    ["Wi-Fi", "Off"], ["Screen Cast", "Off  ·  Switch it on to share the view"], ["PC Display", "Idle  ·  connect over USB"],
    ["Background", "tinkerglass  ·  DJI pictures"]]);
  assert.deepEqual(s.live.map((l) => [l.label, l.value, l.dot]), [["Wi-Fi", "Off", DOT.GREY], ["Cast", "Off", DOT.GREY]]);
  const wifi = of(s, K.LIVE)[0];
  assert.ok(wifi.sel, "the first mod row has the keys");
  assert.equal(wifi.keys, "OK  open   ·   ‹ ›  Mode", "its hint names the cycle");
  assert.deepEqual(of(s, K.LIVE).map((i) => i.sw), [-1, 0, -1, -1], "Screen Cast's toggle is a switch");
});

test("a live status fills the card, the row, the footer and the devices; a dead writer is idle again", () => {
  const r = withMenu();
  status(r, "network", `pid=${process.pid}`, "tone=green", "value=Joined home", "detail=192.168.1.5  ·  -40 dBm", "short=Joined",
    "tag=JOIN", "glyph=signal", "level=3", "device=192.168.1.20\tphone");
  status(r, "screencast", `pid=${process.pid}`, "tone=green", "value=2 watching", "short=2 watching",
    "viewer=192.168.1.20\t50 fps", "viewer=192.168.1.30\t50 fps");
  const s = last(r, "BACK");
  const [wifi, cast] = of(s, K.HERO);
  assert.deepEqual([wifi.value, wifi.detail, wifi.tag, wifi.dot, wifi.level], ["Joined home", "192.168.1.5  ·  -40 dBm", "JOIN", DOT.GREEN, 3]);
  assert.deepEqual([cast.value, cast.dot], ["2 watching", DOT.GREEN]);
  assert.equal(of(s, K.LIVE)[0].value, "Joined home  ·  192.168.1.5  ·  -40 dBm");
  assert.deepEqual(s.live.map((l) => [l.value, l.dot]), [["Joined", DOT.GREEN], ["2 watching", DOT.GREEN]]);
  assert.ok(of(s, K.HEADER).some((h) => h.label === "DEVICES & VIEWERS  ·  1 device  ·  2 watching"), "one address, merged");
  assert.deepEqual(of(s, K.ROW).map((i) => [i.label, i.value, i.tag, i.dot]),
    [["192.168.1.20", "phone", "50 fps", DOT.GREEN], ["192.168.1.30", "a PC or phone", "50 fps", DOT.GREEN]]);
  status(r, "network", "pid=999999999", "tone=green", "value=Joined home");
  const gone = last(r, "BACK");
  assert.deepEqual([of(gone, K.HERO)[0].value, of(gone, K.HERO)[0].dot], ["Off", DOT.GREY]);
  assert.deepEqual(gone.live[0], { label: "Wi-Fi", value: "Off", dot: DOT.GREY });
});

test("a mod gets a row, a card, a footer line, devices and a Logs source only by declaring them", () => {
  const r = withMenu(radar, netMod, castMod, background);
  const idle = last(r, "BACK");
  assert.equal(of(idle, K.HERO)[0].label, "Radar", "its order puts its card first");
  assert.equal(of(idle, K.HERO).length, 2, "two cards at most (contract home.cards)");
  assert.deepEqual([of(idle, K.LIVE)[0].label, of(idle, K.LIVE)[0].value, of(idle, K.LIVE)[0].dot],
    ["Radar", "Asleep  ·  no drones seen", DOT.GREY]);
  assert.equal(idle.live[0].label, "Radar");
  status(r, "radar", "tone=blue", "value=3 drones", "detail=nearest 120 m", "short=3 seen", "device=10.0.0.7\tmavic");
  writeFileSync(join(runDir(r, "radar"), "radar.log"), "1700000000 cannot reach the receiver\n1700000001 sweep done\n");
  const s = last(r, "BACK");
  assert.deepEqual([of(s, K.HERO)[0].value, of(s, K.HERO)[0].dot], ["3 drones", DOT.BLUE]);
  assert.deepEqual(s.live[0], { label: "Radar", value: "3 seen", dot: DOT.BLUE });
  assert.deepEqual(of(s, K.ROW).map((i) => [i.label, i.value]), [["10.0.0.7", "mavic"]]);
  assert.deepEqual(of(s, K.ALERT).map((i) => i.label), ["cannot reach the receiver"], "its log feeds RECENT ERRORS");
  const logs = last(r, "UP,DOWN,DOWN,DOWN,OK,RIGHT");
  assert.deepEqual(of(logs, K.SEGMENT).map((i) => [i.label, i.value]),
    [["Tinkerglass", "0"], ["Radar", "1"], ["Network", "0"], ["Bridge", "0"]]);
  assert.deepEqual(of(logs, K.LOG).map((i) => [i.label, i.value]), [["sweep done", ""], ["cannot reach the receiver", ""]],
    "newest first, its number prefix dropped");
  run(r, "OK,BACK");
  assert.ok(!existsSync(join(r, "data/vendor/tinkerglass/run/menu/launch.req")), "OK on a row with nothing to open does nothing");
});

test("Home keeps four mod rows and points the rest to Settings", () => {
  const s = last(withMenu(...FLIGHT, tones, level), "BACK");
  assert.equal(of(s, K.LIVE).length, 4);
  assert.equal(of(s, K.NOTE)[0].label, "2 more mods in Settings");
  const r = withMenu(...FLIGHT, tones, level);
  run(r, "DOWN,DOWN,DOWN,DOWN,OK");
  assert.equal(launched(r), "network.0\n", "the fifth Down wraps to the Wi-Fi row");
});

test("a toggle row is a switch: OK, Left and Right ask core.menu to run it", () => {
  for (const key of ["OK", "RIGHT", "LEFT"]) {
    const r = withMenu();
    const s = last(r, `DOWN,${key},BACK`);
    assert.equal(launched(r), "screencast.0\n");
    assert.deepEqual([of(s, K.LIVE)[1].value, of(s, K.LIVE)[1].dot], ["Starting…", DOT.AMBER], "until the state file answers");
  }
});

test("the switch shows on while the program in its state file lives, off otherwise", () => {
  const r = withMenu();
  const row = () => of(last(r, "BACK"), K.LIVE)[1];
  assert.equal(row().sw, 0);
  writeFileSync(join(runDir(r, "screencast"), "bridge.pid"), `${process.pid}\n`);
  assert.deepEqual([row().sw, row().value], [1, "On"], "on, before its status");
  writeFileSync(join(runDir(r, "screencast"), "bridge.pid"), "999999999\n");
  assert.equal(row().sw, 0, "a dead pid is off");
});

test("OK on a row opens the mod's screen and closes the menu; a hidden entry is not listed", () => {
  const r = withMenu();
  run(r, "OK");
  assert.equal(launched(r), "network.0\n");
  run(r, "DOWN,DOWN,OK");
  assert.equal(launched(r), "pcdisplay.0\n");
  const apps = last(withMenu(), "UP,DOWN,OK");
  assert.deepEqual(apps.items.filter((i) => i.kind !== K.HEADER).map((i) => i.label), ["PC Display", "Screen Cast", "Wi-Fi"]);
});

test("Left/Right on a row with a cycle step the setting at once, in place, and run its entry", () => {
  const r = withMenu();
  const cfg = () => readFileSync(join(r, "data/vendor/tinkerglass/config/network.conf"), "utf8");
  writeFileSync(join(r, "data/vendor/tinkerglass/config/network.conf"), "mode=join\nssid=home\n");
  const s = last(r, "RIGHT,BACK");
  assert.match(cfg(), /^mode=off$/m, "join wraps to off");
  assert.match(cfg(), /^ssid=home$/m);
  assert.equal(launched(r), "network.1\n", "the hidden entry that applies it");
  assert.deepEqual([s.title, s.note], ["Home", "Mode  off"], "no page, no dropdown");
  run(r, "LEFT,LEFT,BACK");
  assert.match(cfg(), /^mode=ap$/m);
});

test("the bitrate is on the Screen Cast page, not on a Home slider", () => {
  const settingsOnly = validateManifest({ ...castMod, menu: undefined, home: undefined, build: { preload: { src: ["c.c"] } } });
  const r = root(undefined, bundle(settingsOnly));
  run(r, "RIGHT,BACK");
  assert.ok(!existsSync(join(r, "data/vendor/tinkerglass/config/screencast.conf")), "Home writes nothing");
  // Settings, Screen Cast, Right on the bitrate, Back applies
  run(r, "UP,DOWN,DOWN,OK,OK,RIGHT,BACK,BACK");
  assert.equal(readFileSync(join(r, "data/vendor/tinkerglass/config/screencast.conf"), "utf8"), "enc_mbit=5\n");
  assert.ok(!reload(r), "live: no UI reload");
});

test("keys: Up from the first row enters the rail, Up/Down preview categories, Right or OK enters, Left leaves a row", () => {
  const r = withMenu();
  assert.deepEqual(screens(r, "UP,DOWN,DOWN,DOWN,BACK").map((s) => s.title).slice(1), ["Home", "Apps", "Mod settings", "Logs"]);
  assert.equal(last(r, "UP,UP,RIGHT").title, "System", "the rail wraps");
  assert.equal(last(r, "DOWN,DOWN,LEFT,DOWN,OK").title, "Apps", "Left on a row with nothing to step goes to the rail");
  assert.equal(last(r, "UP,DOWN,OK,BACK,OK").title, "Apps", "Back from the content closes: the OK after it is never read");
});

// tg_ui's colours in a box of a dumped frame
function count(ppm: string, x0: number, y0: number, x1: number, y1: number, rgb: number[]) {
  const at = pixels(ppm);
  let n = 0;
  for (let y = y0; y < y1; y++) for (let x = x0; x < x1; x++) if (at(x, y).join() === rgb.join()) n++;
  return n;
}
const lastFrame = (dir: string, prefix: string) => {
  const names = readdirSync(dir).filter((f) => f.startsWith(prefix)).sort();
  return join(dir, names[names.length - 1]);
};

test("the rail previews a category while it has the keys, and Right opens it", () => {
  const r = withMenu();
  const dir = mkdtempSync(join(TMP, "frames-"));
  run(r, "UP,DOWN,DOWN,BACK", join(dir, "f-%02d.ppm"));
  // f-2 is the rail on Home, f-3 the rail on Apps: the title follows the rail
  const TITLE = [0xe8, 0xf1, 0xf1];
  const home = count(join(dir, "f-02.ppm"), 690, 130, 1300, 205, TITLE);
  const apps = count(join(dir, "f-03.ppm"), 690, 130, 1300, 205, TITLE);
  assert.notEqual(home, apps, "the title follows the rail");
  assert.ok(home > 100 && apps > 100);
});

const LOGS = "UP,DOWN,DOWN,DOWN,OK";
const APP_LOG =
  "2026-12-06T05:30:00.000Z I network[12] first line\n" +
  "2026-12-06T05:30:01.000Z W network[12] second line\n" +
  "2026-12-06T05:30:02.000Z E menu[9] third line\n";

test("Logs: source pills and filter chips; Right filters the level; the rail marks errors", () => {
  const r = withMenu();
  writeFileSync(join(r, "data/vendor/tinkerglass/log/tinkerglass.log"), APP_LOG);
  const dir = mkdtempSync(join(TMP, "frames-"));
  // Logs, then Down to the level chip and Right: Warnings + errors
  run(r, `${LOGS},DOWN,DOWN,DOWN,RIGHT,BACK`, join(dir, "logs-%02d.ppm"));
  const frame = lastFrame(dir, "logs-");
  const RED = [0xff, 0x6b, 0x6b], AMBER = [0xff, 0xb0, 0x20];
  assert.ok(count(frame, 700, 350, 1560, 700, RED) > 50, "the error line is red");
  assert.ok(count(frame, 700, 350, 1560, 700, AMBER) > 50, "the warning line is amber");
});

test("Logs filters: level steps, the mod filter lists the components, sources switch", () => {
  const r = withMenu();
  writeFileSync(join(r, "data/vendor/tinkerglass/log/tinkerglass.log"), APP_LOG);
  writeFileSync(join(runDir(r, "network"), "network.log"), "1700000000 up wifi join on wlan0\n");
  const all = last(r, LOGS);
  assert.deepEqual(of(all, K.SEGMENT).map((i) => i.label), ["Tinkerglass", "Network", "Bridge"]);
  assert.deepEqual(of(all, K.FILTER).map((i) => i.label), ["All levels", "All mods"]);
  assert.deepEqual(of(all, K.LOG).filter((i) => i.value.startsWith("05:30")).map((i) => [i.label, i.value]),
    [["third line", "05:30:02"], ["second line", "05:30:01"], ["first line", "05:30:00"]], "newest first, after the app's own");
  // the level chip: Right twice is Errors only
  assert.deepEqual(of(last(r, `${LOGS},DOWN,DOWN,DOWN,RIGHT,RIGHT`), K.LOG).map((i) => i.label), ["third line"]);
  // the mod chip: Right picks the first component seen, network
  const mod = last(r, `${LOGS},DOWN,DOWN,DOWN,DOWN,RIGHT`);
  assert.equal(of(mod, K.FILTER)[1].label, "network");
  assert.deepEqual(of(mod, K.LOG).map((i) => i.label), ["second line", "first line"]);
  // Right on the source pill: the network's own log, its time prefix dropped
  const net = last(r, `${LOGS},RIGHT`);
  assert.deepEqual(of(net, K.SEGMENT).map((i) => i.value), ["0", "1", "0"]);
  assert.deepEqual(of(net, K.FILTER).map((i) => i.label), ["All levels"], "no mod filter on a mod's own log");
  assert.deepEqual(of(net, K.LOG).map((i) => i.label), ["up wifi join on wlan0"]);
});

test("recent errors: the two newest across sources; OK opens Logs at that error", () => {
  const r = withMenu();
  writeFileSync(join(r, "data/vendor/tinkerglass/log/tinkerglass.log"),
    "2026-12-06T05:30:02.000Z E menu[9] first error\n" +
    "2026-12-06T05:30:05.000Z E settings[9] newest error\n");
  writeFileSync(join(runDir(r, "network"), "network.log"), "2026-12-06T05:30:04.000Z E network[9] middle error\n");
  const home = last(r, "BACK");
  assert.deepEqual(of(home, K.ALERT).map((i) => [i.label, i.value]),
    [["settings  ·  newest error", "05:30:05"], ["network  ·  middle error", "05:30:04"]]);
  // four mod rows after the focused Wi-Fi row, then the first recent error
  const jump = last(r, "DOWN,DOWN,DOWN,DOWN,OK");
  assert.equal(jump.title, "Logs");
  assert.equal(of(jump, K.FILTER)[0].label, "Errors");
  assert.deepEqual(of(jump, K.LOG).map((i) => i.label), ["newest error", "first error"]);
  const second = last(r, "DOWN,DOWN,DOWN,DOWN,DOWN,OK");
  assert.deepEqual(of(second, K.SEGMENT).map((i) => i.value), ["0", "1", "0"], "the network's error opens its source");
});

test("the last category and its row come back on the next open", () => {
  const r = withMenu();
  run(r, `${RAIL},DOWN,BACK`);
  assert.match(readFileSync(remember(r), "utf8"), /^2 1 /, "Settings, content focus");
  const fresh = mkdtempSync(join(TMP, "frames-"));
  run(r, "BACK", join(fresh, "again-%02d.ppm"), true);
  const at = pixels(lastFrame(fresh, "again-"));
  const home = mkdtempSync(join(TMP, "frames-"));
  run(r, "BACK", join(home, "home-%02d.ppm"));
  const away = pixels(lastFrame(home, "home-"));
  assert.notDeepEqual(at(700, 150), away(700, 150), "the title is the remembered category, not Home");
});

test("a newer popup asks the one in front to close, and takes the lock", async () => {
  const r = root();
  const env = { ...process.env, TG_ROOT: r, TG_UI_FONTS: join(REPO, "device/lib/ui/font") };
  const first = spawn(BIN, [], { env: { ...env, TG_UI_KEYS: "TIMEOUT,".repeat(10000) } });
  const exited = once(first, "exit");
  const lock = join(r, "data/vendor/tinkerglass/run/display/popup.lock");
  for (let i = 0; i < 100 && !(existsSync(lock) && readFileSync(lock, "utf8").trim() === String(first.pid)); i++)
    await new Promise((ok) => setTimeout(ok, 50));
  assert.equal(readFileSync(lock, "utf8").trim(), String(first.pid));
  const second = spawnSync(BIN, [], { env: { ...env, TG_UI_KEYS: "BACK" }, encoding: "utf8", timeout: 20000 });
  assert.equal(second.status, 0, second.stderr);
  assert.match(readFileSync(join(r, "data/vendor/tinkerglass/log/tinkerglass.log"), "utf8"), /popup: asking \d+ to close/);
  assert.doesNotMatch(readFileSync(join(r, "data/vendor/tinkerglass/log/tinkerglass.log"), "utf8"), /another app has one open/);
  const [code] = await exited;
  assert.equal(code, 0, "the first one left on its own");
});
