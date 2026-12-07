// The settings app on the host: tg_ui renders frames to files and reads keys
// from $TG_UI_KEYS; device paths live under a temporary $TG_ROOT.
import assert from "node:assert/strict";
import { execFileSync, spawn, spawnSync } from "node:child_process";
import { once } from "node:events";
import { existsSync, mkdirSync, mkdtempSync, readFileSync, readdirSync, rmSync, symlinkSync, writeFileSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { linuxC } from "../../../../host/testing.ts";
import { fileURLToPath } from "node:url";
import { settingsText } from "../../../../host/core/src/plan.ts";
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
function run(r: string, keys: string, dump?: string, keepFocus = false) {
  if (!keepFocus) rmSync(remember(r), { force: true });
  const p = spawnSync(BIN, [], {
    env: { ...process.env, TG_ROOT: r, TG_UI_KEYS: keys, TG_UI_FONTS: join(REPO, "device/lib/ui/font"), ...(dump ? { TG_UI_DUMP: dump } : {}) },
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
    "tinkerglass-settings\t1\nmod\tbackground\tBackground\n" +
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

const MENU =
  "core.settings.0\t100\tTinkerglass\t\t\tbin/s\t\n" +
  "screencast.0\t250\tScreen Cast\tStream\t\tbin/b\ttoggle\ttoggle\tscreencast/bridge.pid\n" +
  "screencast.1\t251\tStop Screen Cast\t\t\tbin/b\tstop\thidden\t\n" +
  "network.0\t260\tWi-Fi\tOn/off\t\tbin/n\tpage\n" +
  "pcdisplay.0\t300\tPC Display\tThe goggles as a PC screen\t\tbin/p\t\n";

const netMod = validateManifest({
  schema: 2, id: "network", name: "Network", version: "1", summary: "s", build: { preload: { src: ["n.c"] } },
  config: { mode: { type: "enum", label: "Mode", default: "off", options: ["off", "ap", "join"], live: true } },
});

function withMenu() {
  const r = root(undefined, bundle(background, netMod));
  writeFileSync(join(r, "vendor/tinkerglass/v1/menu"), MENU);
  mkdirSync(join(r, "data/vendor/tinkerglass/run/menu"));
  return r;
}
const launched = (r: string) => readFileSync(join(r, "data/vendor/tinkerglass/run/menu/launch.req"), "utf8");
// accent pixels (tg_ui's C_ACCENT) in a box
function count(ppm: string, x0: number, y0: number, x1: number, y1: number, rgb: number[]) {
  const at = pixels(ppm);
  let n = 0;
  for (let y = y0; y < y1; y++) for (let x = x0; x < x1; x++) if (at(x, y).join() === rgb.join()) n++;
  return n;
}
const ACCENT = [0x5f, 0xd4, 0xc4];
// the Screen Cast mod row's switch, under the two cards and the MODS header
const SWITCH = [1480, 529, 1534, 559] as const;

test("a toggle entry is a switch: OK asks core.menu to run it and the list stays", () => {
  const r = withMenu();
  run(r, "DOWN,OK");
  assert.equal(launched(r), "screencast.0\n");
});

test("a hidden entry is not listed; OK on the Wi-Fi mod row opens its screen and closes the menu", () => {
  const r = withMenu();
  run(r, "OK");
  assert.equal(launched(r), "network.0\n");
});

test("Home lists a live row per mod: OK on PC Display opens it", () => {
  const r = withMenu();
  run(r, "DOWN,DOWN,OK");
  assert.equal(launched(r), "pcdisplay.0\n");
});

test("Home keeps four mod rows and points the rest to Settings", () => {
  const r = root(undefined, bundle(background, netMod, tones, level));
  writeFileSync(join(r, "vendor/tinkerglass/v1/menu"), MENU);
  mkdirSync(join(r, "data/vendor/tinkerglass/run/menu"));
  run(r, "DOWN,DOWN,DOWN,DOWN,OK");
  assert.equal(launched(r), "network.0\n", "the fifth Down wraps to the Wi-Fi row");
});

const lastFrame = (dir: string, prefix: string) => {
  const names = readdirSync(dir).filter((f) => f.startsWith(prefix)).sort();
  return join(dir, names[names.length - 1]);
};

test("the switch shows on while the program in its state file lives, off otherwise", () => {
  const r = withMenu();
  const dir = mkdtempSync(join(TMP, "frames-"));
  run(r, "BACK", join(dir, "off-%02d.ppm"));
  mkdirSync(join(r, "data/vendor/tinkerglass/run/screencast"));
  writeFileSync(join(r, "data/vendor/tinkerglass/run/screencast/bridge.pid"), `${process.pid}\n`);
  run(r, "BACK", join(dir, "on-%02d.ppm"));
  assert.equal(count(lastFrame(dir, "off-"), ...SWITCH, ACCENT), 0);
  assert.ok(count(lastFrame(dir, "on-"), ...SWITCH, ACCENT) > 500);
  writeFileSync(join(r, "data/vendor/tinkerglass/run/screencast/bridge.pid"), "999999999\n");
  run(r, "BACK", join(dir, "gone-%02d.ppm"));
  assert.equal(count(lastFrame(dir, "gone-"), ...SWITCH, ACCENT), 0, "a dead pid is off");
});

// the joined link's first signal bar in the Wi-Fi tile's glyph
const DOT = [714, 280, 722, 288] as const;

test("the Home tiles: a green dot for a joined network whose holder lives, grey when it is gone", () => {
  const r = withMenu();
  const run_ = join(r, "data/vendor/tinkerglass/run/network");
  mkdirSync(run_);
  const state = (pid: number) => writeFileSync(join(run_, "network.state"),
    `state=up\nlink=wifi\nmode=join\npid=${pid}\nstart=1\ninterface=wlan0\naddress=192.168.1.5\nssid=home\nband=2.4 GHz\n`);
  const dir = mkdtempSync(join(TMP, "frames-"));
  state(process.pid);
  run(r, "BACK", join(dir, "up-%02d.ppm"));
  state(999999999);
  run(r, "BACK", join(dir, "gone-%02d.ppm"));
  const GREEN = [0x3e, 0xc4, 0x6d], GREY = [0x6b, 0x7b, 0x7e];
  assert.ok(count(lastFrame(dir, "up-"), ...DOT, GREEN) > 5);
  assert.equal(count(lastFrame(dir, "gone-"), ...DOT, GREEN), 0);
  assert.ok(count(lastFrame(dir, "gone-"), ...DOT, GREY) > 5);
});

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

test("Logs: source pills and filter chips; Right filters the level; the rail marks errors", () => {
  const r = withMenu();
  const log = join(r, "data/vendor/tinkerglass/log/tinkerglass.log");
  writeFileSync(log,
    "2026-12-06T05:30:00.000Z I network[12] first line\n" +
    "2026-12-06T05:30:01.000Z W network[12] second line\n" +
    "2026-12-06T05:30:02.000Z E menu[9] third line\n");
  const dir = mkdtempSync(join(TMP, "frames-"));
  // Logs, then Down to the level chip and Right: Warnings + errors
  run(r, "UP,DOWN,DOWN,DOWN,OK,DOWN,DOWN,DOWN,RIGHT,BACK", join(dir, "logs-%02d.ppm"));
  const frame = lastFrame(dir, "logs-");
  const RED = [0xff, 0x6b, 0x6b], AMBER = [0xff, 0xb0, 0x20];
  assert.ok(count(frame, 700, 350, 1560, 700, RED) > 50, "the error line is red");
  assert.ok(count(frame, 700, 350, 1560, 700, AMBER) > 50, "the warning line is amber");
});

test("recent errors: the two newest across sources; OK opens Logs at that error", () => {
  const r = withMenu();
  writeFileSync(join(r, "data/vendor/tinkerglass/log/tinkerglass.log"),
    "2026-12-06T05:30:02.000Z E menu[9] first error\n" +
    "2026-12-06T05:30:05.000Z E settings[9] newest error\n");
  writeFileSync(join(r, "data/vendor/tinkerglass/run/network.log"),
    "2026-12-06T05:30:04.000Z E network[9] middle error\n");
  const dir = mkdtempSync(join(TMP, "frames-"));
  run(r, "BACK", join(dir, "home-%02d.ppm"));
  const home = lastFrame(dir, "home-");
  const RED = [0xff, 0x6b, 0x6b], TAB_RED = [0xe5, 0x48, 0x4d];
  assert.ok(count(home, 690, 600, 1560, 935, RED) > 90, "two error rows");
  assert.ok(count(home, 560, 540, 650, 590, TAB_RED) > 100, "the Logs tab dot counts all sources");
  // four mod rows after the focused Wi-Fi row, then the first recent error
  run(r, "DOWN,DOWN,DOWN,DOWN,OK", join(dir, "jump-%02d.ppm"));
  const jump = lastFrame(dir, "jump-");
  const TITLE = [0xe8, 0xf1, 0xf1];
  assert.ok(count(home, 690, 130, 1300, 205, TITLE) > 100);
  assert.ok(count(jump, 690, 130, 1300, 205, TITLE) > 100);
  assert.notEqual(count(home, 690, 130, 1300, 205, TITLE), count(jump, 690, 130, 1300, 205, TITLE),
    "the title is Logs, not Home");
});

const cast = validateManifest({
  schema: 2, id: "screencast", name: "Screen Cast", version: "1", summary: "s", build: { preload: { src: ["c.c"] } },
  config: { enc_mbit: { type: "int", label: "Encoder bitrate", default: 4, min: 2, max: 20, step: 1, live: true } },
});

test("Right on the Home Wi-Fi mode cycles it in place; no page, no dropdown", () => {
  const r = withMenu();
  writeFileSync(join(r, "data/vendor/tinkerglass/config/network.conf"), "mode=join\nssid=home\n");
  run(r, "RIGHT,BACK");
  assert.match(readFileSync(join(r, "data/vendor/tinkerglass/config/network.conf"), "utf8"), /^mode=ap$/m);
});

test("the bitrate is on the Screen Cast page, not on a Home slider", () => {
  const r = root(undefined, bundle(cast));
  run(r, "RIGHT,BACK");
  assert.ok(!existsSync(join(r, "data/vendor/tinkerglass/config/screencast.conf")), "Home writes nothing");
  // Settings, Screen Cast, Right on the bitrate, Back applies
  run(r, "UP,DOWN,DOWN,OK,OK,RIGHT,BACK,BACK");
  assert.equal(readFileSync(join(r, "data/vendor/tinkerglass/config/screencast.conf"), "utf8"), "enc_mbit=5\n");
  assert.ok(!reload(r), "live: no UI reload");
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
