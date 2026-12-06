// The sounds mod's sets and choices (patterns.h): what each choice does with the UI's sounds,
// and that every pattern stays within what the piezo and DJI's player handle well.
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { readFileSync, rmSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { hostC } from "../../../host/testing.ts";
import { fileURLToPath } from "node:url";
import { validateManifest } from "../../../host/core/src/manifest.ts";
import { tmpDir } from "../../../host/leftovers.ts";

const { after, before, test } = hostC;

const HERE = dirname(fileURLToPath(import.meta.url));
const TMP = tmpDir("sounds-");
const BIN = join(TMP, "patterns");
before(() => {
  execFileSync("cc", ["-O1", "-Wall", "-Wextra", "-Werror", "-std=gnu11", "-o", BIN, resolve(HERE, "patterns_driver.c"), "-lm"]);
});
after(() => rmSync(TMP, { recursive: true, force: true }));

/** Run commands (tab-separated fields); returns the answer lines of each. */
function run(...cmds: string[][]): string[][] {
  const out = execFileSync(BIN, { input: cmds.map((c) => c.join("\t")).join("\n") + "\n" }).toString();
  return out.split("--\n").slice(0, -1).map((b) => b.split("\n").filter(Boolean));
}
const decide = (choice: string, wav: string, count = 0, volume = 100) =>
  run(["decide", choice, String(count), wav, String(volume)])[0][0];
const duty = (d: number, v: number) => Number(run(["duty", String(d), String(v)])[0][0]);

const manifest = validateManifest(JSON.parse(readFileSync(resolve(HERE, "../mod.json"), "utf8")));
const SETS = ["Soft click", "Chime", "Bubble", "Wood", "Tick"];
const CLICKS = {
  move: ["15-MoveFocus.wav", "3-Selector.wav", "5-SwitchSelectedBox.wav"],
  select: ["2-ButtonAndSelectBox.wav", "6-EnterMenu.wav", "17-SubMenu.wav"],
  back: ["4-Back.wav", "7-ExitMenu.wav", "16-ParentMenu.wav"],
};
const STOCK_ALWAYS = [
  "18-WarnLowPower.wav", "19-WarnBatteryOverheat.wav", "20-WarnWeakSignal.wav", "21-WarnGale.wav",
  "22-WarnADS-B.wav", "23-WarnDeepSleep.wav", "13-Connecting.wav", "11-StartRecording.wav",
  "TurnOff.wav", "virtual_buzzer_DIDIDI.wav", "something-new.wav", "(null)",
];

type Note = { hz: number; duty: number; ms: number };
const parse = (s: string): Note[] => s.trim().split(/\s+/).map((n) => {
  const [hz, duty, ms] = n.split("/").map(Number);
  return { hz, duty, ms };
});
/** every set's patterns, from the driver (built by before(), so only inside tests) */
let cached: Map<string, Note[]> | undefined;
const patterns = () => cached ??= new Map(run(["sets"])[0].map((l) => {
  const [set, kind, notes] = l.split("\t");
  return [`${set}/${kind}`, parse(notes)];
}));
const pattern = (set: string, kind: string) => patterns().get(`${set}/${kind}`)!;
/** sounding time: DJI's player adds ~6 ms of switching around each note */
const length = (p: Note[]) => p.reduce((t, n) => t + n.ms + (n.duty ? 6 : 0), 0);

test("the choices are mod.json's options, in order, Original first; Wood is the default", () => {
  const [choices] = run(["choices"]);
  const f = manifest.config!.sound;
  assert.deepEqual(choices, f.options);
  assert.deepEqual(choices, ["Original", ...SETS, "Off"]);
  assert.equal(f.default, "Wood");
  assert.equal(f.live, true, "applies without a UI reload");
});

test("Original passes every sound to DJI, and so do unknown choices", () => {
  for (const choice of ["Original", "Loud", ""])
    for (const wav of [...Object.values(CLICKS).flat(), "13-Connected.wav", ...STOCK_ALWAYS])
      assert.equal(decide(choice, wav), "pass", `${choice}: ${wav}`);
});

test("a set replaces the clicks by kind and the connected chime", () => {
  for (const set of SETS) {
    for (const [kind, wavs] of Object.entries(CLICKS))
      for (const wav of wavs) assert.deepEqual(parse(decide(set, wav).replace(/^play/, "")), pattern(set, kind), `${set}: ${wav}`);
    assert.deepEqual(parse(decide(set, "13-Connected.wav").replace(/^play/, "")), pattern(set, "done"));
  }
});

test("warnings and every other sound stay stock in every choice, Off included", () => {
  for (const choice of [...SETS, "Off"])
    for (const wav of STOCK_ALWAYS) assert.equal(decide(choice, wav), "pass", `${choice}: ${wav}`);
});

test("Off mutes the clicks only; the connected chime stays stock", () => {
  for (const wav of Object.values(CLICKS).flat()) assert.equal(decide("Off", wav), "mute", wav);
  assert.equal(decide("Off", "13-Connected.wav"), "pass");
});

test("repeating sounds (count > 0) go to DJI's player, which alone can stop them", () => {
  for (const choice of [...SETS, "Off"]) assert.equal(decide(choice, "2-ButtonAndSelectBox.wav", 3), "pass");
});

test("a WAV name with a directory is matched by its file name", () => {
  assert.deepEqual(parse(decide("Chime", "/system/etc/audio/4-Back.wav").replace(/^play/, "")), pattern("Chime", "back"));
});

test("every note suits the piezo and stays as quiet as the stock click's range", () => {
  assert.equal(patterns().size, SETS.length * 4);
  for (const [name, p] of patterns()) {
    assert.ok(p.length >= 1 && p[0].duty > 0 && p[p.length - 1].duty > 0, `${name}: starts and ends with a tone`);
    for (const n of p) {
      if (!n.duty) { assert.ok(n.ms >= 10 && n.ms <= 60, `${name}: rest ${n.ms} ms`); continue; }
      assert.ok(n.hz >= 1500 && n.hz <= 5000, `${name}: ${n.hz} Hz (faint below 1.5 kHz)`);
      assert.ok(n.duty <= 18, `${name}: duty ${n.duty} % (stock click 8 %)`);
      assert.ok(n.ms >= 4 && n.ms <= 80, `${name}: ${n.ms} ms`);
    }
  }
});

test("clicks are short and the move click is never longer than select or back", () => {
  for (const set of SETS) {
    for (const kind of ["move", "select", "back"]) assert.ok(length(pattern(set, kind)) <= 120, `${set}/${kind}: ${length(pattern(set, kind))} ms`);
    assert.ok(length(pattern(set, "done")) <= 300, `${set}/done`);
    assert.ok(length(pattern(set, "move")) <= Math.min(length(pattern(set, "select")), length(pattern(set, "back"))), set);
  }
});

test("each set sounds different, and select and back differ within a set", () => {
  const sel = SETS.map((s) => JSON.stringify(pattern(s, "select")));
  assert.equal(new Set(sel).size, SETS.length);
  for (const set of SETS) assert.notDeepEqual(pattern(set, "select"), pattern(set, "back"), set);
});

test("volume: a live slider from 10 to 200 %, 50 % by default", () => {
  const f = manifest.config!.volume;
  assert.deepEqual([f.type, f.min, f.max, f.step, f.default, f.unit, f.live], ["int", 10, 200, 10, 50, "%", true]);
});

test("volume scales loudness by the fundamental's amplitude, capped at the piezo's loudest (50 %)", () => {
  assert.equal(duty(8, 100), 8, "100 % is as designed");
  assert.equal(duty(0, 200), 0, "a rest stays a rest");
  const amp = (d: number) => Math.sin(Math.PI * d / 100);
  for (const d of [2, 4, 8, 12, 18])
    for (const v of [10, 50, 150, 200]) {
      const got = duty(d, v), want = Math.min(1, amp(d) * v / 100);
      assert.ok(got >= 1 && got <= 50, `${d} % at ${v} %: ${got}`);
      assert.ok(Math.abs(amp(got) - want) <= Math.max(0.03, amp(1)), `${d} % at ${v} %: ${got} sounds ${amp(got).toFixed(2)}, want ${want.toFixed(2)}`);
    }
  assert.ok(duty(8, 200) > 8 && duty(8, 200) <= 50 && duty(8, 50) < 8);
  assert.equal(duty(40, 200), 50);
  assert.equal(duty(8, 999), duty(8, 200), "clamped to the range");
});

test("Original at 100 % is the stock path; at another volume we play DJI's own patterns, scaled", () => {
  for (const wav of Object.values(CLICKS).flat()) {
    assert.equal(decide("Original", wav, 0, 100), "pass");
    assert.equal(decide("Original", wav, 0, 50), `play 2730/${duty(8, 50)}/50`, wav);
  }
  assert.equal(decide("Original", "13-Connected.wav", 0, 200), `play 2730/${duty(8, 200)}/50 0/0/30 2730/${duty(8, 200)}/50`);
});

test("volume never touches warnings or repeating sounds, and Off stays off", () => {
  for (const choice of ["Original", ...SETS, "Off"])
    for (const v of [10, 200]) {
      for (const wav of STOCK_ALWAYS) assert.equal(decide(choice, wav, 0, v), "pass", `${choice} ${v}: ${wav}`);
      assert.equal(decide(choice, "2-ButtonAndSelectBox.wav", 3, v), "pass");
    }
  assert.equal(decide("Off", "4-Back.wav", 0, 200), "mute");
});

test("a set's notes are scaled by the volume", () => {
  const p = pattern("Chime", "select");
  assert.equal(decide("Chime", "2-ButtonAndSelectBox.wav", 0, 150), `play ${p.map((n) => `${n.hz}/${duty(n.duty, 150)}/${n.ms}`).join(" ")}`);
});
