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

function run(r: string, keys: string, dump?: string) {
  const p = spawnSync(BIN, [], {
    env: { ...process.env, TG_ROOT: r, TG_UI_KEYS: keys, TG_UI_FONTS: join(REPO, "device/lib/ui/font"), ...(dump ? { TG_UI_DUMP: dump } : {}) },
    encoding: "utf8", timeout: 20000,
  });
  assert.equal(p.status, 0, p.stderr);
}

const conf = (r: string, id = "background") => readFileSync(join(r, `data/vendor/tinkerglass/config/${id}.conf`), "utf8");
const reload = (r: string) => existsSync(join(r, "data/vendor/tinkerglass/run/reload.req"));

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

test("choices are staged and written by Apply, other lines kept, reload requested on leaving", () => {
  const r = root("enabled=1\nlegacy=x\n");
  const dir = mkdtempSync(join(TMP, "frames-"));
  // open Background, pick the second picture, pick the second screensaver, Back asks, OK applies, leave
  run(r, "OK,OK,DOWN,OK,DOWN,OK,DOWN,OK,BACK,OK,BACK", join(dir, "f-%02d.ppm"));
  assert.equal(conf(r), "enabled=1\nlegacy=x\npicture=Aurora\nscreensaver=Background\n");
  assert.ok(reload(r));
  assert.ok(readdirSync(dir).length >= 6, "a frame per screen");
});

// accent pixels (tg_ui's C_ACCENT) at the right end of the title line, where tg_ui_note draws
function notePixels(ppm: string) {
  const b = readFileSync(ppm);
  const off = b.length - 1920 * 1080 * 3;
  let n = 0;
  for (let y = 150; y < 214; y++)
    for (let x = 1300; x < 1520; x++) {
      const i = off + (y * 1920 + x) * 3;
      if (b[i] === 0x5f && b[i + 1] === 0xd4 && b[i + 2] === 0xc4) n++;
    }
  return n;
}

test("Apply shows Applied on the title line until the next key", () => {
  const r = root();
  const dir = mkdtempSync(join(TMP, "frames-"));
  // frames: opening, the list, the page, the picker, moved, after the pick, on Apply, after Apply,
  // after the next key
  run(r, "OK,OK,DOWN,OK,UP,OK,DOWN,BACK,BACK", join(dir, "f-%02d.ppm"));
  assert.equal(conf(r), "picture=Aurora\n");
  assert.equal(notePixels(join(dir, "f-05.ppm")), 0, "nothing before Apply");
  assert.ok(notePixels(join(dir, "f-07.ppm")) > 1000, "the note after Apply");
  assert.equal(notePixels(join(dir, "f-08.ppm")), 0, "gone at the next key");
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
  run(r, "OK,OK,DOWN,OK,UP,OK,TIMEOUT,BACK,BACK", join(dir, "f-%02d.ppm"));
  assert.equal(conf(r), "picture=Aurora\n");
  assert.ok(notePixels(join(dir, "f-07.ppm")) > 1000, "the note after Apply");
  assert.equal(notePixels(join(dir, "f-08.ppm")), 0, "gone after the timeout");
  const before = readFileSync(join(dir, "f-07.ppm")), after = readFileSync(join(dir, "f-08.ppm"));
  const off = before.length - 1920 * 1080 * 3, row = 1920 * 3;
  assert.ok(before.subarray(off + 230 * row).equals(after.subarray(off + 230 * row)), "the same page below the title line");
});

test("a long title ends before the note and inside the panel", () => {
  const long = validateManifest({ ...tones, name: "M".repeat(60) });
  const r = root(undefined, bundle(long));
  const dir = mkdtempSync(join(TMP, "frames-"));
  run(r, "OK,OK,DOWN,OK,DOWN,OK,TIMEOUT,BACK,BACK", join(dir, "f-%02d.ppm"));
  const bright = ([red, green, blue]: number[]) => red >= 0xc0 && green >= 0xc0 && blue >= 0xc0;
  const noted = pixels(join(dir, "f-07.ppm"));
  let pill = 1520;
  for (let x = 900; x < 1520; x++) if (noted(x, 182).join() === "95,212,196") { pill = x; break; }
  assert.ok(pill < 1450, "the note is there");
  for (let y = 140; y < 224; y++)
    for (let x = pill - 20; x < pill; x++) assert.ok(!bright(noted(x, y)), `title at ${x},${y}, the note starts at ${pill}`);
  const plain = pixels(join(dir, "f-08.ppm"));
  for (let y = 140; y < 224; y++)
    for (let x = 1520; x < 1920; x++) assert.ok(!bright(plain(x, y)), `title at ${x},${y}, past the panel`);
});

test("leaving without a change writes nothing and requests no reload", () => {
  const r = root();
  run(r, "OK,DOWN,BACK,BACK");
  assert.ok(!existsSync(join(r, "data/vendor/tinkerglass/config/background.conf")));
  assert.ok(!reload(r));
});

test("a picker's list wraps around; the popup goes to core.display, which also answers screenshots", () => {
  const r = root("screensaver=My picture\n");
  writeFileSync(join(r, "data/vendor/tinkerglass/run/display/screencap.req"), "4\n");
  run(r, "OK,DOWN,OK,DOWN,OK,DOWN,OK,EXIT");
  assert.equal(conf(r), "screensaver=DJI pictures\n", "only the changed key is written");
  assert.ok(existsSync(join(r, "data/vendor/tinkerglass/run/display/screencap.req")), "left for core.display");
  // the frame file (device/sdk/tg_popup.h) is the app's while it runs
  const pop = join(r, "data/vendor/tinkerglass/run/display/popup");
  assert.ok(!existsSync(pop), "removed when the app closed");
});

test("a live setting is marked in the schema and saved without a reload", () => {
  assert.equal(settingsText(bundle(tones)),
    "tinkerglass-settings\t1\nmod\ttones\tTones\nenum\ttones\ttone\tSoft\tTone\tSoft|Bright|Off\nlive\ttones\ttone\n");
  const r = root(undefined, bundle(background, tones));
  // second mod, pick the third tone, leave
  run(r, "DOWN,OK,OK,DOWN,DOWN,OK,BACK,OK,BACK");
  assert.equal(conf(r, "tones"), "tone=Off\n");
  assert.ok(!reload(r), "the mod applies it by itself");
});

test("changing only a live setting needs no reload", () => {
  const r = root();
  run(r, "OK,DOWN,OK,DOWN,OK,BACK,OK,BACK");
  assert.equal(conf(r), "screensaver=Background\n");
  assert.ok(!reload(r));
});

test("a live and a normal change together still reload on leaving", () => {
  const r = root(undefined, bundle(background, tones));
  run(r, "DOWN,OK,OK,DOWN,OK,BACK,OK,UP,OK,OK,DOWN,OK,BACK,OK,BACK");
  assert.equal(conf(r, "tones"), "tone=Bright\n");
  assert.equal(conf(r), "picture=Aurora\n");
  assert.ok(reload(r));
});

test("a number is a slider: unit in the schema, left/right step and stop at the ends", () => {
  assert.equal(settingsText(bundle(level)),
    "tinkerglass-settings\t1\nmod\tlevel\tLevel\nint\tlevel\tvolume\t100\tVolume\t10|200|10|%\nlive\tlevel\tvolume\n");
  const r = root(undefined, bundle(level));
  run(r, "OK,RIGHT,RIGHT,RIGHT,BACK,OK,BACK");
  assert.equal(conf(r, "level"), "volume=130\n");
  const r2 = root(undefined, bundle(level));
  run(r2, `OK,${Array(30).fill("LEFT").join(",")},BACK,OK,BACK`);
  assert.equal(conf(r2, "level"), "volume=10\n");
  assert.ok(!reload(r2));
});

test("Back with unapplied changes and Back again discards them", () => {
  const r = root();
  run(r, "OK,OK,DOWN,OK,BACK,BACK,BACK");
  assert.ok(!existsSync(join(r, "data/vendor/tinkerglass/config/background.conf")));
  assert.ok(!reload(r));
});

test("the list starts with the mods' menu entries; OK closes it and asks core.menu to start one", () => {
  const r = root();
  writeFileSync(join(r, "vendor/tinkerglass/v1/menu"),
    "core.settings.0\t100\tTinkerglass\t\t\tbin/s\t\nscreencast.0\t250\tScreen Cast\tStream\t\tbin/b\ttoggle\n");
  mkdirSync(join(r, "data/vendor/tinkerglass/run/menu"));
  run(r, "OK");
  assert.equal(readFileSync(join(r, "data/vendor/tinkerglass/run/menu/launch.req"), "utf8"), "screencast.0\n");
});

const duo = validateManifest({
  schema: 2, id: "duo", name: "Duo", version: "1", summary: "s", build: { preload: { src: ["d.c"] } },
  config: { side: { type: "enum", label: "Side", default: "Left", options: ["Left", "Right"], live: true } },
});

test("two options are a choice: left/right step it, OK does not open a list", () => {
  const r = root(undefined, bundle(duo));
  run(r, "OK,OK,RIGHT,DOWN,OK,BACK,BACK");
  assert.equal(conf(r, "duo"), "side=Right\n");
});

test("more options are a picker: Back in its list changes nothing", () => {
  const r = root();
  run(r, "OK,OK,DOWN,DOWN,BACK,BACK,BACK");
  assert.ok(!existsSync(join(r, "data/vendor/tinkerglass/config/background.conf")));
});

test("Stop mods asks first: Back keeps them running, OK stops them", () => {
  const stop = (r: string) => existsSync(join(r, "data/vendor/tinkerglass/run/stop.req"));
  const r = root();
  run(r, "UP,UP,OK,BACK,BACK");
  assert.ok(!stop(r));
  const r2 = root();
  run(r2, "UP,UP,OK,OK");
  assert.ok(stop(r2));
});

const MENU =
  "core.settings.0\t100\tTinkerglass\t\t\tbin/s\t\n" +
  "screencast.0\t250\tScreen Cast\tStream\t\tbin/b\ttoggle\ttoggle\tscreencast/bridge.pid\n" +
  "screencast.1\t251\tStop Screen Cast\t\t\tbin/b\tstop\thidden\t\n" +
  "network.0\t260\tWi-Fi\tOn/off\t\tbin/n\tpage\n";

function withMenu() {
  const r = root();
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
// the first control's switch, under the status rows (Wi-Fi with a detail, Screen Cast without)
const SWITCH = [1392, 590, 1484, 638] as const;

test("a toggle entry is a switch: OK asks core.menu to run it and the list stays", () => {
  const r = withMenu();
  // the switch, then down past Wi-Fi to Background: a change there is saved, so the list stayed
  run(r, "OK,DOWN,DOWN,OK,OK,DOWN,OK,BACK,OK,BACK");
  assert.equal(launched(r), "screencast.0\n");
  assert.equal(conf(r), "picture=Aurora\n");
});

test("a hidden entry is not listed; an app entry opens its screen and closes the list", () => {
  const r = withMenu();
  run(r, "DOWN,OK");
  assert.equal(launched(r), "network.0\n");
});

test("the switch shows on while the program in its state file lives, off otherwise", () => {
  const r = withMenu();
  const dir = mkdtempSync(join(TMP, "frames-"));
  run(r, "BACK", join(dir, "off-%02d.ppm"));
  mkdirSync(join(r, "data/vendor/tinkerglass/run/screencast"));
  writeFileSync(join(r, "data/vendor/tinkerglass/run/screencast/bridge.pid"), `${process.pid}\n`);
  run(r, "BACK", join(dir, "on-%02d.ppm"));
  assert.equal(count(join(dir, "off-01.ppm"), ...SWITCH, ACCENT), 0);
  assert.ok(count(join(dir, "on-01.ppm"), ...SWITCH, ACCENT) > 2000);
  writeFileSync(join(r, "data/vendor/tinkerglass/run/screencast/bridge.pid"), "999999999\n");
  run(r, "BACK", join(dir, "gone-%02d.ppm"));
  assert.equal(count(join(dir, "gone-01.ppm"), ...SWITCH, ACCENT), 0, "a dead pid is off");
});

test("the status rows: a green dot for a joined network whose holder lives, grey when it is gone", () => {
  const r = withMenu();
  const run_ = join(r, "data/vendor/tinkerglass/run/network");
  mkdirSync(run_);
  const state = (pid: number) => writeFileSync(join(run_, "network.state"),
    `state=up\nlink=wifi\nmode=join\npid=${pid}\nstart=1\ninterface=wlan0\naddress=192.168.1.5\nssid=home\n`);
  const dir = mkdtempSync(join(TMP, "frames-"));
  state(process.pid);
  run(r, "BACK", join(dir, "up-%02d.ppm"));
  state(999999999);
  run(r, "BACK", join(dir, "gone-%02d.ppm"));
  const GREEN = [0x3e, 0xc4, 0x6d], GREY = [0x6b, 0x7b, 0x7e];
  assert.ok(count(join(dir, "up-01.ppm"), 420, 334, 450, 420, GREEN) > 100);
  assert.equal(count(join(dir, "gone-01.ppm"), 420, 334, 450, 420, GREEN), 0);
  assert.ok(count(join(dir, "gone-01.ppm"), 420, 334, 450, 420, GREY) > 100);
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
