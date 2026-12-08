// The settings app on the host: tg_ui renders frames to files and reads keys
// from $TG_UI_KEYS; device paths live under a temporary $TG_ROOT.
import assert from "node:assert/strict";
import { execFileSync, spawn, spawnSync } from "node:child_process";
import { existsSync, mkdirSync, mkdtempSync, readFileSync, readdirSync, renameSync, rmSync, statSync, symlinkSync, utimesSync, writeFileSync } from "node:fs";
import { createInterface } from "node:readline";
import { dirname, join, resolve } from "node:path";
import { linuxC } from "../../../../host/testing.ts";
import { fileURLToPath } from "node:url";
import { menuText, settingsText } from "../../../../host/core/src/plan.ts";
import { validateManifest, type Manifest } from "../../../../host/core/src/manifest.ts";
import { device } from "../../../../host/core/src/contract.ts";
import type { BundleMod } from "../../../../host/core/src/bundle.ts";
import { tmpdir } from "node:os";

const { after, before, test } = linuxC;

const REPO = resolve(dirname(fileURLToPath(import.meta.url)), "../../../..");
const TMP = mkdtempSync(join(tmpdir(), "settings-"));
const BIN = join(TMP, "tinkerglass_settings");

before(() => {
  const common = [
    "-DTG_HOST", "-O1", "-Wall", "-Wextra", "-Wno-unused-parameter", "-Wno-format-truncation", "-std=gnu11",
    "-I", join(REPO, "device/sdk"), "-I", join(REPO, "device/runtime/common"), "-I", join(REPO, "device/lib/ui"),
  ];
  for (const [bin, src] of [[BIN, "settings.c"], [join(TMP, "refresh"), "test/refresh_driver.c"]]) {
    execFileSync("cc", [...common, "-o", bin, join(REPO, "device/core/settings", src), join(REPO, "device/lib/ui/ui.c"),
      join(REPO, "device/lib/ui/draw.c"), join(REPO, "device/runtime/common/tgc.c"), "-lm", "-lpthread"], { stdio: "inherit" });
  }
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
// The console opens on the rail at Home; Down picks a category, OK enters it.
const RAIL = "DOWN,DOWN,OK";        // Home -> Mod settings
const SYSTEM = "DOWN,DOWN,DOWN,DOWN,OK"; // Home -> System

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

test("the Settings list shows each mod's current values, not how many settings it has", () => {
  const rows = of(last(root(), RAIL), K.SUBMENU);
  assert.deepEqual(rows.map((i) => [i.label, i.value]), [["Background", ""]]);
  assert.match(rows[0].detail, /^Background /);
});

test("Left/Right stage choices, Back applies in one press, other lines kept, reload requested", () => {
  const r = root("enabled=1\nlegacy=x\n");
  const dir = mkdtempSync(join(TMP, "frames-"));
  // Background: picture=Aurora, screensaver=Background, Back applies and leaves
  run(r, `${RAIL},OK,RIGHT,DOWN,RIGHT,BACK,BACK`, join(dir, "f-%02d.ppm"));
  assert.equal(conf(r), "enabled=1\nlegacy=x\nscreensaver=Background\npicture=Aurora\n", "the live one at once, the other on Back");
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
  assert.equal(notePixels(join(dir, "f-08.ppm")), 0, "nothing before Apply");
  assert.ok(notePixels(join(dir, "f-09.ppm")) > 1000, "the note after Apply");
  assert.equal(notePixels(join(dir, "f-10.ppm")), 0, "gone at the next key");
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
  assert.ok(notePixels(join(dir, "f-09.ppm")) > 1000, "the note after Apply");
  assert.equal(notePixels(join(dir, "f-10.ppm")), 0, "gone after the timeout");
  const before = readFileSync(join(dir, "f-09.ppm")), after = readFileSync(join(dir, "f-10.ppm"));
  const off = before.length - 1920 * 1080 * 3, row = 1920 * 3;
  assert.ok(before.subarray(off + 230 * row).equals(after.subarray(off + 230 * row)), "the same page below the title line");
});

test("an Apply that cannot be saved shows Not applied in red", () => {
  const r = root();
  // a directory where the file goes: the write fails, even for root (the container tests)
  mkdirSync(join(r, "data/vendor/tinkerglass/config/background.conf"));
  const dir = mkdtempSync(join(TMP, "frames-"));
  run(r, `${RAIL},OK,RIGHT,DOWN,DOWN,OK,BACK,BACK`, join(dir, "f-%02d.ppm"));
  assert.equal(notePixels(join(dir, "f-09.ppm")), 0, "not the accent");
  const px = pixels(join(dir, "f-09.ppm"));
  let red = 0;
  for (let y = 136; y < 206; y++) for (let x = 1300; x < 1554; x++) if (px(x, y).join() === "229,83,75") red++;
  assert.ok(red > 1000, "a red pill");
});

test("a long title ends before the note and inside the pane", () => {
  const long = validateManifest({ ...background, name: "M".repeat(60) });
  const r = root(undefined, bundle(long));
  const dir = mkdtempSync(join(TMP, "frames-"));
  run(r, `${RAIL},OK,RIGHT,DOWN,DOWN,OK,TIMEOUT,BACK,BACK`, join(dir, "f-%02d.ppm"));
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

test("a long choice list stops at its ends and Back cancels", () => {
  const r = root(undefined, bundle(many));
  run(r, `${RAIL},OK,OK,UP,DOWN,OK,BACK,BACK`);
  assert.equal(conf(r, "many"), "pick=two\n");
  const r2 = root(undefined, bundle(many));
  run(r2, `${RAIL},OK,OK,BACK,BACK,BACK`);
  assert.ok(!existsSync(join(r2, "data/vendor/tinkerglass/config/many.conf")), "Back leaves it unsaved");
  const r3 = root(undefined, bundle(many));
  run(r3, `${RAIL},OK,OK,${Array(10).fill("DOWN").join(",")},OK,EXIT`);
  assert.equal(conf(r3, "many"), "pick=eight\n");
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

test("System: every action says what it does, and every row is red", () => {
  const r = root();
  assert.deepEqual(last(r, SYSTEM).items.map((i) => i.label),
    ["Reboot goggles", "Stop Tinkerglass until reboot", "Turn off Tinkerglass permanently"]);
  const dir = mkdtempSync(join(TMP, "frames-"));
  run(r, SYSTEM, join(dir, "f-%02d.ppm"));
  // row 0 has the focus; rows 1 and 2 are the ones that were not red
  for (const y of [327, 433]) assert.ok(count(lastFrame(dir, "f-"), 700, y, 1500, y + 96, [0xff, 0x6b, 0x6b]) > 50, `row at ${y}`);
});

test("Stop asks first: Back keeps the mods running, OK stops them", () => {
  const stop = (r: string) => existsSync(join(r, "data/vendor/tinkerglass/run/stop.req"));
  const r = root();
  run(r, `${SYSTEM},DOWN,OK,BACK,BACK`);
  assert.ok(!stop(r));
  const r2 = root();
  run(r2, `${SYSTEM},DOWN,OK,OK`);
  assert.ok(stop(r2));
});

test("Turn off reports what it could not do: the console stays to retry a failed stop", () => {
  const tg = (r: string, p: string) => join(r, "data/vendor/tinkerglass", p);
  const OFF = `${SYSTEM},DOWN,DOWN,OK,LEFT,OK`;   // the danger dialog's focus starts on Cancel
  const r = root();
  mkdirSync(tg(r, "state"));
  mkdirSync(tg(r, "run/stop.req"));   // a directory where the request goes: the write fails
  const s = screens(r, `${OFF},BACK,BACK`);
  assert.ok(existsSync(tg(r, "state/disabled")), "off at power-on");
  assert.deepEqual(s.map((x) => x.note).filter(Boolean), ["Off at power-on, not stopped"]);
  assert.deepEqual([s.at(-1)!.title, s.at(-1)!.content], ["System", false], "still open: the first Back went to the rail");
  rmSync(tg(r, "run/stop.req"), { recursive: true });
  const again = screens(r, `${OFF},BACK,BACK`);
  assert.ok(existsSync(tg(r, "run/stop.req")), "the retry stops the mods");
  assert.ok(again.at(-1)!.content, "and closes the console: the Backs after it are never read");

  const r2 = root();                   // no state directory: the marker cannot be written
  run(r2, `${OFF},BACK,BACK`);
  assert.ok(existsSync(tg(r2, "run/stop.req")) && !existsSync(tg(r2, "state/disabled")));
  assert.match(readFileSync(tg(r2, "log/tinkerglass.log"), "utf8"), /cannot write .*state\/disabled/);
});

// mods as their mod.json would declare them: a program with a switch and a status card, PC Display, and a
// mod that has neither menu entries nor settings, on Home only by its declaration
const streamMod = validateManifest({
  schema: 2, id: "stream", name: "Stream", version: "1", summary: "s", build: { bins: { stream_bridge: { src: ["b.c"] } } },
  menu: [{ label: "Stream", subtitle: "Share the view", run: "stream_bridge", args: ["toggle"], priority: 250, kind: "toggle", state: "stream/bridge.pid" },
    { label: "Stop Stream", run: "stream_bridge", args: ["stop"], priority: 251, kind: "hidden" }],
  config: { mbit: { type: "int", label: "Bitrate", default: 4, min: 2, max: 20, step: 1, unit: "Mbit/s", live: true } },
  home: { order: 20, glyph: "cast", idle: "Off", hint: "Switch it on in Apps", card: true, footer: "Stream",
    pills: ["cast"], logs: [{ label: "Bridge", file: "bridge.log" }] },
});
const pcMod = validateManifest({
  schema: 2, id: "pcdisplay", name: "PC Display", version: "1", summary: "s", build: { bins: { pcdisplay_bridge: { src: ["p.c"] } } },
  menu: [{ label: "PC Display", subtitle: "The goggles as a PC screen", run: "pcdisplay_bridge", args: ["-b"], priority: 200 }],
  home: { order: 30, glyph: "display", idle: "Idle", hint: "connect over USB" },
});
const radar = validateManifest({
  schema: 2, id: "radar", name: "Radar", version: "1", summary: "s", build: { bins: { radar: { src: ["r.c"] } } },
  home: { order: 5, glyph: "devices", idle: "Asleep", hint: "no drones seen", card: true, footer: "Radar",
    logs: [{ label: "Radar", file: "radar.log" }] },
});
const MODS = [streamMod, pcMod, background];

function withMenu(...mods: Manifest[]) {
  const ms = bundle(...(mods.length ? mods : MODS));
  const r = root(undefined, ms);
  writeFileSync(join(r, "vendor/tinkerglass/v1/menu"), menuText(ms));
  mkdirSync(join(r, "data/vendor/tinkerglass/run/menu"));
  return r;
}
const menuDir = (r: string) => join(r, "data/vendor/tinkerglass/run/menu");
/** core.menu's requests (device/sdk/tg_request.h), their lines in name order */
const launched = (r: string) => readdirSync(menuDir(r)).filter((f) => f.startsWith("launch-")).sort()
  .map((f) => readFileSync(join(menuDir(r), f), "utf8")).join("");
const runDir = (r: string, id: string) => {
  const d = join(r, "data/vendor/tinkerglass/run", id);
  mkdirSync(d, { recursive: true });
  return d;
};
const status = (r: string, id: string, ...lines: string[]) => writeFileSync(join(runDir(r, id), "status"), lines.join("\n") + "\n");

// what each frame said (TG_UI_TEXT, device/lib/ui/draw.c)
const K = { SUBMENU: 0, TOGGLE: 1, HEADER: 5, HERO: 7, LIVE: 8, ROW: 9, ALERT: 10, NOTE: 11, FILTER: 12, BAR: 13, LOG: 14 } as const;
interface Item { kind: number; label: string; value: string; detail: string; tag: string; dot: string; level: number; sel: boolean }
interface Screen { title: string; note: string; content: boolean; live: { label: string; value: string; dot: string }[]; items: Item[] }
function screens(r: string, keys: string, remember = false): Screen[] {
  const file = join(mkdtempSync(join(TMP, "text-")), "screens.txt");
  run(r, keys, undefined, remember, file);
  const out: Screen[] = [];
  for (const line of readFileSync(file, "utf8").split("\n")) {
    const f = line.split("\t");
    if (f[0] === "screen") out.push({ title: f[1], note: f[2], content: f[3] === "1", live: [], items: [] });
    else if (f[0] === "live") out.at(-1)!.live.push({ label: f[1], value: f[2], dot: f[3] });
    else if (f[0] === "item")
      out.at(-1)!.items.push({ kind: +f[1], label: f[2], value: f[3], detail: f[4], tag: f[5], dot: f[6], level: +f[8], sel: f[9] === "*" });
  }
  return out;
}
const last = (r: string, keys: string) => screens(r, keys).at(-1)!;
const of = (s: Screen, kind: number) => s.items.filter((i) => i.kind === kind);
const DOT = { GREY: "ff6b7b7e", GREEN: "ff3ec46d", AMBER: "ffffb020", RED: "ffe5484d", BLUE: "ff3b8cf6" };
const APPS = "DOWN,OK";

test("home lines come from mod.json home: cards, footer, pills, logs", () => {
  assert.equal(settingsText(bundle(radar)),
    "tinkerglass-settings\t1\nmod\tradar\tRadar\nhome\tradar\t5\tdevices\tstatus\tRadar\tAsleep\tno drones seen\n" +
    "card\tradar\nfooter\tradar\tRadar\nlog\tradar\tRadar\tradar.log\n");
  assert.match(settingsText(bundle(streamMod)), /^home\tstream\t20\tcast\tstatus\tStream\tOff\tSwitch it on in Apps$/m, "the label is the first visible entry's");
  assert.match(settingsText(bundle(streamMod)), /^pills\tstream\tcast$/m);
  const bad = (home: object) => () => validateManifest({ ...radar, home });
  assert.throws(bad({ glyph: "rocket" }), /glyph "rocket" is not one of/);
  assert.throws(bad({ pills: ["cast", "cast", "cast"] }), /1 to 2 pills/);
  assert.throws(bad({ status: "../x" }), /bad status file name/);
  assert.throws(bad({ idle: "a\tb" }), /bad idle/);
});

test("Home shows only what the mods declare, read-only: cards, status rows in order, the LIVE footer", () => {
  const r = withMenu();
  const s = last(r, "BACK");
  assert.deepEqual(of(s, K.HERO).map((i) => [i.label, i.value, i.detail]), [["Stream", "Off", "Switch it on in Apps"]]);
  assert.deepEqual(of(s, K.LIVE).map((i) => [i.label, i.value, i.dot]), [
    ["Stream", "Off  ·  Switch it on in Apps", DOT.GREY], ["PC Display", "Idle  ·  connect over USB", DOT.GREY]],
    "Background declares no home: no row");
  assert.deepEqual(s.live.map((l) => [l.label, l.value, l.dot]), [["Stream", "Off", DOT.GREY]]);
  assert.ok(s.items.every((i) => !i.sel), "nothing on Home takes the keys");
  run(r, "RIGHT,OK,RIGHT,LEFT,BACK,BACK");
  assert.equal(launched(r), "", "no key on Home starts anything");
});

test("a live status fills the card, the row, the footer and the devices; a dead writer is idle again", () => {
  const r = withMenu();
  status(r, "stream", `pid=${process.pid}`, "tone=green", "value=2 watching", "detail=50 fps", "short=2 watching", "tag=LAN",
    "glyph=cast", "device=192.168.1.20\tphone", "viewer=192.168.1.20\t50 fps", "viewer=192.168.1.30\t50 fps");
  const s = last(r, "BACK");
  const [card] = of(s, K.HERO);
  assert.deepEqual([card.value, card.detail, card.tag, card.dot], ["2 watching", "50 fps", "LAN", DOT.GREEN]);
  assert.equal(of(s, K.LIVE)[0].value, "2 watching  ·  50 fps");
  assert.deepEqual(s.live.map((l) => [l.value, l.dot]), [["2 watching", DOT.GREEN]]);
  assert.ok(of(s, K.HEADER).some((h) => h.label === "DEVICES & VIEWERS  ·  1 device  ·  2 watching"), "one address, merged");
  assert.deepEqual(of(s, K.ROW).map((i) => [i.label, i.value, i.tag, i.dot]),
    [["192.168.1.20", "phone", "50 fps", DOT.GREEN], ["192.168.1.30", "a PC or phone", "50 fps", DOT.GREEN]]);
  status(r, "stream", "pid=999999999", "tone=green", "value=2 watching");
  const gone = last(r, "BACK");
  assert.deepEqual([of(gone, K.HERO)[0].value, of(gone, K.HERO)[0].dot], ["Off", DOT.GREY]);
  assert.ok(!of(gone, K.HEADER).some((h) => h.label.startsWith("DEVICES")), "no devices section while nothing is connected");
});

test("a mod gets a row, a card, a footer line, devices and a Logs source only by declaring them", () => {
  const r = withMenu(radar, ...MODS);
  const idle = last(r, "BACK");
  assert.equal(of(idle, K.HERO)[0].label, "Radar", "its order puts its card first");
  assert.deepEqual([of(idle, K.LIVE)[0].label, of(idle, K.LIVE)[0].value], ["Radar", "Asleep  ·  no drones seen"]);
  status(r, "radar", "tone=blue", "value=3 drones", "detail=nearest 120 m", "short=3 seen", "device=10.0.0.7\tmavic");
  writeFileSync(join(runDir(r, "radar"), "radar.log"), "1700000000 cannot reach the receiver\n1700000001 sweep done\n");
  const s = last(r, "BACK");
  assert.deepEqual([of(s, K.HERO)[0].value, of(s, K.HERO)[0].dot], ["3 drones", DOT.BLUE]);
  assert.deepEqual(s.live[0], { label: "Radar", value: "3 seen", dot: DOT.BLUE });
  assert.deepEqual(of(s, K.ROW).map((i) => [i.label, i.value]), [["10.0.0.7", "mavic"]]);
  assert.deepEqual(of(s, K.ALERT).map((i) => i.label), ["cannot reach the receiver"], "its log feeds RECENT ERRORS");
  const logs = last(r, "DOWN,DOWN,DOWN,OK,OK,DOWN,OK,RIGHT,OK,UP,OK");
  assert.deepEqual(of(logs, K.FILTER).map((i) => i.label), ["Radar", "All levels"], "the source list holds All logs, Radar, Bridge");
  assert.deepEqual(of(logs, K.LOG).map((i) => [i.label, i.value]), [["sweep done", ""], ["cannot reach the receiver", ""]],
    "newest first, its number prefix dropped");
});

test("a FIFO where a mod's status, log or toggle state goes blocks nothing: it is not read", () => {
  const r = withMenu(radar, ...MODS);
  for (const f of [join(runDir(r, "radar"), "status"), join(runDir(r, "radar"), "radar.log"), join(runDir(r, "stream"), "bridge.pid")])
    execFileSync("mkfifo", [f]);
  const s = last(r, `${APPS},BACK,BACK`);   // the console would hang on the first open
  assert.equal(of(s, K.TOGGLE)[0].value, "0");
  assert.equal(of(last(r, "BACK"), K.LIVE)[0].value, "Asleep  ·  no drones seen");
});

test("Home keeps four status rows and counts the rest", () => {
  const extra = (id: string, order: number) => validateManifest({ ...radar, id, name: id, home: { order, glyph: "fault" } });
  const s = last(withMenu(radar, streamMod, pcMod, extra("aa", 40), extra("bb", 50)), "BACK");
  assert.equal(of(s, K.LIVE).length, 4);
  assert.equal(of(s, K.NOTE)[0].label, "1 more mod");
});

test("Apps: a toggle is a switch that asks core.menu to run it; an app opens and closes the console", () => {
  for (const key of ["OK", "RIGHT"]) {
    const r = withMenu();
    const s = last(r, `${APPS},DOWN,${key},BACK,BACK`);
    assert.equal(launched(r), "stream.0\n");
    assert.equal(s.title, "Apps");
  }
  const r = withMenu();
  const apps = last(r, `${APPS},BACK,BACK`);
  assert.deepEqual(apps.items.filter((i) => i.kind !== K.HEADER).map((i) => i.label), ["PC Display", "Stream"], "a hidden entry is not listed");
  assert.equal(of(apps, K.TOGGLE)[0].value, "0");
  writeFileSync(join(runDir(r, "stream"), "bridge.pid"), `${process.pid}\n`);
  assert.equal(of(last(r, `${APPS},BACK,BACK`), K.TOGGLE)[0].value, "1", "on while the program in its state file lives");
  run(r, `${APPS},OK`);
  assert.equal(launched(r), "pcdisplay.0\n");
});

test("Apps lists as many entries as core.menu holds: none is left without a launch path", () => {
  const n = device.limits.menu_entries;
  const many = validateManifest({
    schema: 2, id: "many", name: "Many", version: "1", summary: "s", build: { bins: { app: { src: ["a.c"] } } },
    menu: Array.from({ length: n }, (_, i) => ({ label: `App ${i}`, run: "app" })),
  });
  const r = withMenu(many);
  assert.equal(of(last(r, `${APPS},BACK,BACK`), K.SUBMENU).length, n);
  run(r, `${APPS},${Array(n - 1).fill("DOWN").join(",")},OK`);
  assert.equal(launched(r), `many.${n - 1}\n`);
});

test("requests never replace each other: two actions, two requests", () => {
  const tools = validateManifest({
    schema: 2, id: "tools", name: "Tools", version: "1", summary: "s", build: { bins: { tool: { src: ["t.c"] } } },
    menu: [{ label: "Sync", run: "tool", kind: "action" }, { label: "Clean", run: "tool", kind: "action" }],
  });
  const r = withMenu(tools);
  const s = screens(r, `${APPS},OK,DOWN,OK,BACK,BACK`);
  assert.equal(launched(r), "tools.0\ntools.1\n");
  assert.deepEqual(s.map((x) => x.note).filter(Boolean), []);
  assert.ok(readdirSync(menuDir(r)).every((f) => f.startsWith("launch-settings-")), "nothing half-written left");
});

test("an app whose request cannot be written keeps the console open, to try again", () => {
  const r = withMenu();
  rmSync(menuDir(r), { recursive: true });
  const s = screens(r, `${APPS},OK,BACK,BACK`);
  assert.deepEqual(s.map((x) => x.note).filter(Boolean), ["Not started"]);
  assert.deepEqual([s.at(-1)!.title, s.at(-1)!.content], ["Apps", false], "still open: the first Back went to the rail");
  mkdirSync(menuDir(r));
  run(r, `${APPS},OK`);
  assert.equal(launched(r), "pcdisplay.0\n", "OK again starts it");
});

// Settings, Background (after Stream), a new picture, Back applies it (the reload comes at closing), Apps
const APPLIED_APPS = "DOWN,DOWN,OK,DOWN,OK,RIGHT,BACK,BACK,UP,OK";

test("after a change that needs a reload, what Apps starts goes to the next UI, with the reload", () => {
  const r = withMenu();
  const s = screens(r, `${APPLIED_APPS},DOWN,OK,UP,OK`);   // Stream's switch, then PC Display
  assert.equal(conf(r), "picture=Aurora\n");
  assert.equal(of(s.at(-1)!, K.TOGGLE)[0].detail, "After applying", "the switch says when");
  const runRoot = join(r, "data/vendor/tinkerglass/run");
  assert.equal(readFileSync(join(runRoot, "reload.req"), "utf8"), "settings\n");
  const after = readdirSync(runRoot).filter((f) => f.startsWith("launch.after-"));
  assert.equal(after.length, 1);
  assert.equal(readFileSync(join(runRoot, after[0]), "utf8"), "stream.0\npcdisplay.0\n");
  assert.equal(launched(r), "", "nothing to the menu of the UI the reload stops");
});

test("a running toggle switched off with a reload pending is switched off at once, not handed on", () => {
  const r = withMenu();
  writeFileSync(join(runDir(r, "stream"), "bridge.pid"), `${process.pid}\n`);
  const s = screens(r, `${APPLIED_APPS},DOWN,OK`);
  assert.deepEqual([of(s.at(-1)!, K.TOGGLE)[0].value, of(s.at(-1)!, K.TOGGLE)[0].detail], ["0", "Stopping…"]);
  const runRoot = join(r, "data/vendor/tinkerglass/run");
  assert.ok(existsSync(join(runRoot, "reload.req")));
  assert.deepEqual(readdirSync(runRoot).filter((f) => f.includes("launch.after-")), [], "nothing for the next UI to switch on again");
  assert.equal(launched(r), "stream.0\n", "its program, now, to stop it");
});

test("a reload that cannot be prepared keeps the console open and hands nothing on", () => {
  const r = withMenu();
  const runRoot = join(r, "data/vendor/tinkerglass/run");
  mkdirSync(join(runRoot, ".reload.req"));   // a directory where the request is prepared: the write fails
  const s = screens(r, `${APPLIED_APPS},OK,BACK,BACK`);
  assert.deepEqual(s.map((x) => x.note).filter(Boolean), ["Applied", "Not applied", "Not applied"], "for the app, then for Back on the rail");
  assert.ok(!existsSync(join(runRoot, "reload.req")));
  assert.deepEqual(readdirSync(runRoot).filter((f) => f.includes("launch.after-")), [], "nothing for the next UI either");
});

test("a reload that cannot be requested at closing withdraws the apps handed on with it", () => {
  const r = withMenu();
  const runRoot = join(r, "data/vendor/tinkerglass/run");
  mkdirSync(join(runRoot, "reload.req", "x"), { recursive: true });   // a non-empty directory: the rename fails
  run(r, `${APPLIED_APPS},DOWN,OK`);
  assert.deepEqual(readdirSync(runRoot).filter((f) => f.includes("launch.after-") || f === ".reload.req"), [],
    "no request left for a later, unrelated reload");
});

test("keys: the rail and the content stop at their ends; Right or OK enters, Left or Back leaves, Back on the rail closes", () => {
  const r = withMenu();
  assert.deepEqual(screens(r, "UP,DOWN,DOWN,DOWN,DOWN,DOWN,BACK").map((s) => s.title),
    ["Home", "Home", "Apps", "Settings", "Logs", "System", "System"], "no wrap at either end");
  assert.equal(last(r, `${APPS},LEFT,DOWN,BACK`).title, "Settings", "Left returns to the rail");
  assert.equal(last(r, `${APPS},BACK,DOWN,BACK`).title, "Settings", "Back in the content returns to the rail");
  const s = last(r, `${APPS},UP,UP`);
  assert.equal(s.items.find((i) => i.sel)?.label, "PC Display", "Up at the first row stays there");
  const down = last(r, `${APPS},DOWN,DOWN,DOWN`);
  assert.equal(down.items.find((i) => i.sel)?.label, "Stream", "Down at the last row stays there");
  assert.equal(last(r, "BACK,OK").title, "Home", "Back on the rail closes: the OK after it is never read");
});

test("a page with nothing to select is not entered: Home without errors, an empty Apps", () => {
  const r = withMenu();
  assert.deepEqual(screens(r, "OK,RIGHT,DOWN").map((s) => [s.title, s.content]),
    [["Home", false], ["Home", false], ["Home", false], ["Apps", false]], "OK and Right do nothing on Home");
  const none = withMenu(background);
  assert.deepEqual(screens(none, "DOWN,OK").map((s) => [s.title, s.content]), [["Home", false], ["Apps", false], ["Apps", false]], "an empty Apps stays on the rail");
  const log = join(r, "data/vendor/tinkerglass/log/tinkerglass.log");
  writeFileSync(log, "2026-12-06T05:30:02.000Z E menu[9] broke\n");
  assert.deepEqual(screens(r, "OK,BACK").map((s) => [s.title, s.content]),
    [["Home", false], ["Home", true], ["Home", false]], "with an error to open Home is entered");
});

test("a live setting is saved as it changes, before the page is left", () => {
  const r = root();
  run(r, `${RAIL},OK,DOWN,RIGHT,EXIT`);
  assert.equal(conf(r), "screensaver=Background\n");
  const r2 = root();
  run(r2, `${RAIL},OK,RIGHT,EXIT`);
  assert.ok(!existsSync(join(r2, "data/vendor/tinkerglass/config/background.conf")), "a normal setting waits for Apply");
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

test("the rail's mark is the SVG's: two lenses, the front one with a dot, a teal to blue gradient, the back one faded", () => {
  const dir = mkdtempSync(join(TMP, "frames-"));
  run(root(), "", join(dir, "f-%02d.ppm"));
  const at = pixels(lastFrame(dir, "f-"));
  assert.deepEqual(at(405, 132), [0x5f, 0xd4, 0xc4], "the dot sits in the front lens's centre");
  const [, topG] = at(394, 122), [, , lowB] = at(416, 143);
  assert.ok(topG >= 0xc8, "the ring starts teal at its top left");
  assert.ok(lowB >= 0xe0, "and ends blue at its bottom right");
  const [, backG] = at(437, 132), [, frontG] = at(391, 132);
  assert.ok(backG > 0x40 && backG < frontG - 40, "the back ring is the same colour at 45 %");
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

const LOGS = "DOWN,DOWN,DOWN,OK";
const APP_LOG =
  "2026-12-06T05:30:00.000Z I stream[12] first line\n" +
  "2026-12-06T05:30:01.000Z W stream[12] second line\n" +
  "2026-12-06T05:30:02.000Z E menu[9] third line\n";

test("Logs: warnings and errors by default, each level in its own colour", () => {
  const r = withMenu();
  writeFileSync(join(r, "data/vendor/tinkerglass/log/tinkerglass.log"), APP_LOG);
  const s = last(r, LOGS);
  assert.deepEqual(of(s, K.FILTER).map((i) => i.label), ["All logs", "Warnings + errors", "All mods"]);
  assert.deepEqual(of(s, K.LOG).filter((i) => i.value.startsWith("05:30")).map((i) => i.label), ["menu: third line", "stream: second line"]);
  const dir = mkdtempSync(join(TMP, "frames-"));
  run(r, `${LOGS},BACK,BACK`, join(dir, "logs-%02d.ppm"));
  const frame = lastFrame(dir, "logs-");
  const RED = [0xff, 0x6b, 0x6b], AMBER = [0xff, 0xb0, 0x20];
  assert.ok(count(frame, 700, 300, 1560, 900, RED) > 50, "the error's badge is red");
  assert.ok(count(frame, 700, 300, 1560, 900, AMBER) > 50, "the warning's badge is amber");
});

test("Logs filters: level steps, the mod filter lists the components, sources switch", () => {
  const r = withMenu();
  writeFileSync(join(r, "data/vendor/tinkerglass/log/tinkerglass.log"), APP_LOG);
  writeFileSync(join(runDir(r, "stream"), "bridge.log"), "1700000000 listening on 47800\n");
  const all = last(r, `${LOGS},RIGHT,OK,UP,OK`);
  assert.deepEqual(of(all, K.FILTER).map((i) => i.label), ["All logs", "All levels", "All mods"]);
  assert.deepEqual(of(all, K.LOG).filter((i) => i.value.startsWith("05:30")).map((i) => [i.label, i.value]),
    [["menu: third line", "05:30:02"], ["stream: second line", "05:30:01"], ["stream: first line", "05:30:00"]], "newest first");
  assert.deepEqual(of(last(r, `${LOGS},RIGHT,OK,DOWN,OK`), K.LOG).map((i) => i.label), ["menu: third line"], "Errors only");
  // the mod dropdown lists the components seen, stream first; its lines lose the prefix
  const mod = last(r, `${LOGS},RIGHT,RIGHT,OK,DOWN,OK`);
  assert.equal(of(mod, K.FILTER)[2].label, "stream");
  assert.deepEqual(of(mod, K.LOG).map((i) => i.label), ["second line"]);
  // the source dropdown: All logs, then each mod's own log, its number prefix dropped, no mod filter
  const own = last(r, `${LOGS},OK,DOWN,OK,RIGHT,OK,UP,OK`);
  assert.deepEqual(of(own, K.FILTER).map((i) => i.label), ["Bridge", "All levels"]);
  assert.deepEqual(of(own, K.LOG).map((i) => i.label), ["listening on 47800"]);
  const away = last(r, `${LOGS},RIGHT,LEFT,LEFT,DOWN`);
  assert.deepEqual([away.title, away.content], ["System", false], "Left on the first filter returns to the rail");
});

test("Logs keys: Left and Right walk the filters, Down enters the lines, Up returns to the filter last used", () => {
  const r = withMenu();
  writeFileSync(join(r, "data/vendor/tinkerglass/log/tinkerglass.log"), APP_LOG);
  const filter = (keys: string) => last(r, `${LOGS},${keys}`).items.findIndex((i) => i.sel);
  assert.equal(filter(""), 0, "the source");
  assert.equal(filter("RIGHT"), 1, "the level: Right reaches it");
  assert.equal(filter("RIGHT,RIGHT"), 2, "the mod");
  assert.equal(filter("RIGHT,RIGHT,RIGHT"), 2, "Right stops at the last");
  assert.equal(filter("RIGHT,RIGHT,LEFT"), 1);
  assert.equal(filter("UP"), 0, "Up on a filter stays");
  const first = filter("DOWN");
  assert.ok(first > 2, "Down goes to the lines");
  assert.equal(filter("RIGHT,DOWN,UP"), 1, "Up comes back to the level");
  assert.equal(filter("RIGHT,RIGHT,DOWN,DOWN,UP,UP"), 2, "from the second line, through the first, to the mod");
  assert.equal(filter("RIGHT,DOWN,RIGHT"), first, "Right on a line does nothing");
  rmSync(join(r, "data/vendor/tinkerglass/log/tinkerglass.log"));
  assert.equal(filter("RIGHT,DOWN"), 1, "no lines: Down stays on the filter");
});

test("Logs: OK on a line shows it in full, wrapped; OK or Back closes it and the console stays in Logs", () => {
  const r = withMenu();
  const message = "alpha beta gamma delta ".repeat(20) + "x".repeat(300);
  writeFileSync(join(r, "data/vendor/tinkerglass/log/tinkerglass.log"),
    APP_LOG + `2026-12-06T05:30:09.000Z E menu[9] ${message}\n`);
  const file = join(mkdtempSync(join(TMP, "text-")), "detail.txt");
  run(r, `${LOGS},DOWN,OK,OK`, undefined, false, file);
  const rows = readFileSync(file, "utf8").split("\n");
  assert.ok(rows.includes("detail\tError  ·  2026-12-06 05:30:09  ·  menu"));
  const wrapped = rows.filter((l) => l.startsWith("wrap\t")).map((l) => l.slice(5));
  assert.ok(wrapped.length > 5, "a long line takes several rows");
  assert.ok(wrapped.every((l) => l.length > 0 && l.length < 80), "each row fits the box");
  assert.equal(wrapped.join("").replaceAll(" ", ""), message.replaceAll(" ", ""), "nothing is lost, an unbroken run is cut");
  assert.ok(wrapped.slice(0, 6).every((l) => /^(alpha|beta|gamma|delta)( .*)? (alpha|beta|gamma|delta)$/.test(l)), "it breaks at spaces");
  const after = last(r, `${LOGS},DOWN,OK,OK,DOWN`);
  assert.equal(after.items.find((i) => i.sel)?.label, "menu: third line", "the next line, so the first was only shown");
  assert.ok(last(r, `${LOGS},DOWN,OK,BACK`).content, "Back closes the line, not Logs");
  const dir = mkdtempSync(join(TMP, "frames-"));
  run(r, `${LOGS},DOWN,OK,DOWN,DOWN,OK,BACK,BACK`, join(dir, "d-%02d.ppm"));
  const names = readdirSync(dir).sort();
  assert.notDeepEqual(readFileSync(join(dir, names[7])), readFileSync(join(dir, names[8])), "Down scrolls a long line");
});

test("recent errors: the two newest across sources; OK opens Logs at that error", () => {
  const r = withMenu();
  writeFileSync(join(r, "data/vendor/tinkerglass/log/tinkerglass.log"),
    "2026-12-06T05:30:02.000Z E menu[9] first error\n" +
    "2026-12-06T05:30:05.000Z E settings[9] newest error\n");
  writeFileSync(join(runDir(r, "stream"), "bridge.log"), "2026-12-06T05:30:04.000Z E stream[9] middle error\n");
  const home = last(r, "BACK");
  assert.deepEqual(of(home, K.ALERT).map((i) => [i.label, i.value]),
    [["settings  ·  newest error", "05:30:05"], ["stream  ·  middle error", "05:30:04"]]);
  const jump = last(r, "RIGHT,OK");
  assert.equal(jump.title, "Logs");
  assert.equal(of(jump, K.FILTER)[1].label, "Warnings + errors", "the jump keeps the level");
  assert.deepEqual(of(jump, K.LOG).map((i) => i.label), ["settings: newest error", "menu: first error"]);
  assert.equal(jump.items.find((i) => i.sel)?.label, "settings: newest error");
  const second = last(r, "RIGHT,DOWN,OK");
  assert.equal(of(second, K.FILTER)[0].label, "Bridge", "the mod's error opens its source");
  assert.equal(second.items.find((i) => i.sel)?.label, "stream: middle error");
});

test("a mod log's undated error keeps a Home row next to dated ones", () => {
  const r = withMenu(radar, ...MODS);
  writeFileSync(join(r, "data/vendor/tinkerglass/log/tinkerglass.log"),
    "2026-12-06T05:30:02.000Z E menu[9] first error\n2026-12-06T05:30:05.000Z E settings[9] newest error\n");
  writeFileSync(join(runDir(r, "radar"), "radar.log"), "1700000000 cannot reach the receiver\n");
  const home = last(r, "BACK");
  assert.deepEqual(of(home, K.ALERT).map((i) => [i.label, i.value]),
    [["settings  ·  newest error", "05:30:05"], ["cannot reach the receiver", "Radar"]], "its source instead of a time");
  const jump = last(r, "RIGHT,DOWN,OK");
  assert.equal(jump.items.find((i) => i.sel)?.label, "cannot reach the receiver");
  rmSync(join(r, "data/vendor/tinkerglass/log/tinkerglass.log"));
  writeFileSync(join(runDir(r, "stream"), "bridge.log"), "1700000000 bridge failed\n");
  assert.deepEqual(of(last(r, "BACK"), K.ALERT).map((i) => i.label), ["cannot reach the receiver", "bridge failed"],
    "without dated errors, undated ones fill the rows");
});

test("OK on a Home error opens Logs at it, even behind more than a screen of newer lines", () => {
  const r = withMenu();
  const later = Array.from({ length: 70 }, (_, i) => `2026-12-06T05:00:${String(i % 60).padStart(2, "0")}.000Z E menu[9] later ${i}\n`);
  // the clock went back after the first error: it is the newest by time, 70 lines up the file
  writeFileSync(join(r, "data/vendor/tinkerglass/log/tinkerglass.log"), "2026-12-06T06:00:00.000Z E menu[9] target\n" + later.join(""));
  const home = last(r, "BACK");
  assert.equal(of(home, K.ALERT)[0].label, "menu  ·  target");
  const jump = last(r, "RIGHT,OK");
  const logs = of(jump, K.LOG);
  assert.equal(logs.length, 64, "still one screenful of lines");
  assert.equal(jump.items.find((i) => i.sel)?.label, "menu: target");
  const browse = last(r, "RIGHT,OK,LEFT,UP,DOWN,RIGHT");
  assert.equal(of(browse, K.LOG)[0].label, "menu: later 69", "back from the rail: the newest lines again");
});

test("unchanged tails are cached; appends keep the selected line and rotation clears a missing component", async () => {
  const path = join(mkdtempSync(join(TMP, "tail-")), "app.log");
  writeFileSync(path, APP_LOG);
  const p = spawn(join(TMP, "refresh"), [path]);
  const lines = createInterface({ input: p.stdout })[Symbol.asyncIterator]();
  async function step(cmd: string) {
    p.stdin.write(`${cmd}\n`);
    return (await lines.next()).value;
  }
  try {
    assert.equal(await step("poll"), "1\t*\tAll logs");
    assert.equal(await step("poll"), "0\t*\tAll logs");
    assert.equal(await step("mod"), "0\tstream\tAll logs");
    assert.equal(await step("down"), "0\tstream\tsecond line");
    writeFileSync(path, APP_LOG + "2026-12-07T00:00:00.000Z W stream[12] newer warning\n");
    const T = new Date("2026-12-07T00:00:00Z");
    utimesSync(path, T, T);
    assert.equal(await step("poll"), "1\tstream\tsecond line");
    // rotation: another file of the same size and time renamed over it; only the inode differs
    const rotated = "2026-12-07T00:00:01.000Z E menu[3] rotated\n";
    writeFileSync(`${path}.1`, "#".repeat(statSync(path).size - rotated.length - 1) + "\n" + rotated);
    utimesSync(`${path}.1`, T, T);
    renameSync(`${path}.1`, path);
    assert.equal(await step("poll"), "1\t*\tmenu: rotated");
    writeFileSync(path, "2026-12-07T00:00:02.000Z W menu[3] rewritten\n");
    assert.equal(await step("poll"), "1\t*\tmenu: rewritten", "a rewrite in place");
    rmSync(path);
    assert.equal(await step("poll"), "1\t*\tAll mods");
  } finally {
    p.stdin.end();
  }
});

test("the last category and its row come back on the next open", () => {
  const r = withMenu();
  run(r, `${RAIL},DOWN,BACK,BACK`);
  assert.match(readFileSync(remember(r), "utf8"), /^2 0 /, "Settings, on the rail");
  const again = screens(r, "OK", true);
  assert.deepEqual([again[0].title, again[0].content], ["Settings", false]);
  assert.equal(again[1].items.find((i) => i.sel)?.label, "Background");
  writeFileSync(remember(r), "2 1 0 0 99999 0 0\n");
  const legacy = screens(r, "OK,LEFT,BACK", true);
  assert.ok(!legacy[0].content, "an old saved content focus cannot capture the keys");
  assert.equal(legacy[1].items.find((i) => i.sel)?.label, "Background", "an out-of-range cursor clamps to the last row");
});

test("only pages with staged fields have an Apply bar", () => {
  assert.equal(of(last(root(undefined, bundle(tones)), `${RAIL},OK`), K.BAR).length, 0);
  assert.deepEqual(of(last(root(), `${RAIL},OK,RIGHT`), K.BAR).map((i) => [i.label, i.value]), [["Apply changes", "1"]]);
});

test("a crowded tail keeps the latest errors, across midnight and source boundaries", () => {
  const r = withMenu();
  const old = "2026-12-06T23:59:59.900Z E old[1] yesterday\n";
  writeFileSync(join(r, "data/vendor/tinkerglass/log/tinkerglass.log"), old.repeat(20));
  writeFileSync(join(runDir(r, "stream"), "bridge.log"), "ok\n".repeat(15000) +
    "2026-12-07T00:00:00.100Z E bridge[2] first today\n2026-12-07T00:00:00.900Z E bridge[2] second today\n");
  const home = last(r, "OK");
  assert.deepEqual(of(home, K.ALERT).map((i) => i.label), ["bridge  ·  second today", "bridge  ·  first today"]);
  const logs = last(r, "OK,DOWN,OK");
  assert.equal(logs.items.find((i) => i.sel)?.label, "bridge: first today", "the second error opens its own row, not just its source");
});

test("a slider can cross zero and saturate at either 32-bit bound", () => {
  const wide = validateManifest({ ...level, config: {
    volume: { ...level.config!.volume, default: 2147483640, min: -2147483648, max: 2147483647, step: 2147483647 },
  } });
  const r = root(undefined, bundle(wide));
  run(r, `${RAIL},OK,RIGHT,EXIT`);
  assert.equal(conf(r, "level"), "volume=2147483647\n");
  run(r, `${RAIL},OK,LEFT,LEFT,LEFT,EXIT`);
  assert.equal(conf(r, "level"), "volume=-2147483648\n");
});
