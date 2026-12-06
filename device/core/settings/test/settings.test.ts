// The settings app on the host: tg_ui renders frames to files and reads keys
// from $TG_UI_KEYS; device paths live under a temporary $TG_ROOT.
import assert from "node:assert/strict";
import { execFileSync, spawnSync } from "node:child_process";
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

test("choices are saved at once, other lines kept, reload requested on leaving", () => {
  const r = root("enabled=1\nlegacy=x\n");
  const dir = mkdtempSync(join(TMP, "frames-"));
  // open Background, step the picture, go to Screensaver, step right, leave
  run(r, "OK,OK,DOWN,RIGHT,BACK,BACK", join(dir, "f-%02d.ppm"));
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

test("a change shows Saved on the title line until the next key", () => {
  const r = root();
  const dir = mkdtempSync(join(TMP, "frames-"));
  // frames: opening, the list, Background's page, after the change, after the next key
  run(r, "OK,RIGHT,DOWN,BACK,BACK", join(dir, "f-%02d.ppm"));
  assert.equal(conf(r), "picture=Aurora\n");
  assert.equal(notePixels(join(dir, "f-02.ppm")), 0, "nothing before a change");
  assert.ok(notePixels(join(dir, "f-03.ppm")) > 1000, "the note after the change");
  assert.equal(notePixels(join(dir, "f-04.ppm")), 0, "gone at the next key");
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
  // frames: opening, the list, Background's page, after the change, after the timeout
  run(r, "OK,RIGHT,TIMEOUT,BACK,BACK", join(dir, "f-%02d.ppm"));
  assert.equal(conf(r), "picture=Aurora\n");
  assert.ok(notePixels(join(dir, "f-03.ppm")) > 1000, "the note after the change");
  assert.equal(notePixels(join(dir, "f-04.ppm")), 0, "gone after the timeout");
  const before = readFileSync(join(dir, "f-03.ppm")), after = readFileSync(join(dir, "f-04.ppm"));
  const off = before.length - 1920 * 1080 * 3, row = 1920 * 3;
  assert.ok(before.subarray(off + 230 * row).equals(after.subarray(off + 230 * row)), "the same page below the title line");
});

test("a long title ends before the note and inside the panel", () => {
  const long = validateManifest({ ...tones, name: "M".repeat(60) });
  const r = root(undefined, bundle(long));
  const dir = mkdtempSync(join(TMP, "frames-"));
  run(r, "OK,RIGHT,TIMEOUT,BACK,BACK", join(dir, "f-%02d.ppm"));
  const bright = ([red, green, blue]: number[]) => red >= 0xc0 && green >= 0xc0 && blue >= 0xc0;
  const noted = pixels(join(dir, "f-03.ppm"));
  let pill = 1520;
  for (let x = 900; x < 1520; x++) if (noted(x, 182).join() === "95,212,196") { pill = x; break; }
  assert.ok(pill < 1450, "the note is there");
  for (let y = 140; y < 224; y++)
    for (let x = pill - 20; x < pill; x++) assert.ok(!bright(noted(x, y)), `title at ${x},${y}, the note starts at ${pill}`);
  const plain = pixels(join(dir, "f-04.ppm"));
  for (let y = 140; y < 224; y++)
    for (let x = 1520; x < 1920; x++) assert.ok(!bright(plain(x, y)), `title at ${x},${y}, past the panel`);
});

test("leaving without a change writes nothing and requests no reload", () => {
  const r = root();
  run(r, "OK,DOWN,BACK,BACK");
  assert.ok(!existsSync(join(r, "data/vendor/tinkerglass/config/background.conf")));
  assert.ok(!reload(r));
});

test("choices wrap around; the popup goes to core.display, which also answers screenshots", () => {
  const r = root("screensaver=My picture\n");
  writeFileSync(join(r, "data/vendor/tinkerglass/run/display/screencap.req"), "4\n");
  run(r, "OK,DOWN,RIGHT,EXIT");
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
  // second mod, step right twice, leave
  run(r, "DOWN,OK,RIGHT,RIGHT,BACK,BACK");
  assert.equal(conf(r, "tones"), "tone=Off\n");
  assert.ok(!reload(r), "the mod applies it by itself");
});

test("changing only a live setting needs no reload", () => {
  const r = root();
  run(r, "OK,DOWN,RIGHT,BACK,BACK");
  assert.equal(conf(r), "screensaver=Background\n");
  assert.ok(!reload(r));
});

test("a live and a normal change together still reload on leaving", () => {
  const r = root(undefined, bundle(background, tones));
  run(r, "DOWN,OK,RIGHT,BACK,UP,OK,OK,BACK,BACK");
  assert.equal(conf(r, "tones"), "tone=Bright\n");
  assert.equal(conf(r), "picture=Aurora\n");
  assert.ok(reload(r));
});

test("a number is a slider: unit in the schema, left/right step and stop at the ends", () => {
  assert.equal(settingsText(bundle(level)),
    "tinkerglass-settings\t1\nmod\tlevel\tLevel\nint\tlevel\tvolume\t100\tVolume\t10|200|10|%\nlive\tlevel\tvolume\n");
  const r = root(undefined, bundle(level));
  run(r, "OK,RIGHT,RIGHT,RIGHT,BACK,BACK");
  assert.equal(conf(r, "level"), "volume=130\n");
  const r2 = root(undefined, bundle(level));
  run(r2, `OK,${Array(30).fill("LEFT").join(",")},BACK,BACK`);
  assert.equal(conf(r2, "level"), "volume=10\n");
  assert.ok(!reload(r2));
});
