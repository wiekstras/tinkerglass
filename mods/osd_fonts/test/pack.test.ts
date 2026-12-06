// osd_fonts' pack code (dpf.h) as the mod runs it, built for this machine (driver.c; with
// TG_ASAN=1 under ASan, see host/testing.ts): every bundled pack parses, every text layer composes onto every
// icons layer into a full atlas, and broken files are refused without writing past a buffer.
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { mkdtempSync, readdirSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { ccSanitized, hostC } from "../../../host/testing.ts";
import { buildDpf, SHEETS } from "../web/dpf.ts";

const { after, before, test } = hostC;

const HERE = dirname(fileURLToPath(import.meta.url));
const ASSETS = resolve(HERE, "../assets");
const TMP = mkdtempSync(join(tmpdir(), "osd_fonts-"));
const BIN = join(TMP, "dpf");
before(() => ccSanitized(BIN, resolve(HERE, "driver.c"), ["-O1", "-g", "-Wall", "-Wextra", "-Werror", "-std=gnu11"]));
after(() => rmSync(TMP, { recursive: true, force: true }));

function run(...cmds: string[][]): string[] {
  const out = execFileSync(BIN, { input: cmds.map((c) => c.join("\t")).join("\n") + "\n" }).toString();
  return out.split("--\n").slice(0, -1).map((b) => b.trim());
}

const packs = readdirSync(ASSETS).filter((f) => f.endsWith(".dpf"));
const asset = (f: string) => join(ASSETS, f);
const ATLASES = {
  MxDisplayPortBFHDFont: [576, 540],
  MxDisplayPortBFAutoFont: [704, 660],
  MxDisplayPortINAVHDFont: [576, 1728],
  MxDisplayPortINAVAutoFont: [704, 2112],
} as const;

test("every bundled pack parses: text layers have two sheets, icons layers four", () => {
  const answers = run(...packs.map((f) => ["parse", asset(f)]));
  packs.forEach((f, i) => assert.equal(answers[i], `ok ${f.startsWith("text-") ? 2 : 4}`, f));
});

test("a sparse text layer is laid into the full atlas of the symbols, on every canvas", () => {
  const texts = packs.filter((f) => f.startsWith("text-"));
  const icons = packs.filter((f) => f.startsWith("icons-"));
  const cmds = texts.flatMap((t) => icons.flatMap((ic) => Object.keys(ATLASES).map((a) => ["compose", asset(t), asset(ic), a])));
  const answers = run(...cmds);
  cmds.forEach((c, i) => {
    const [w, h] = ATLASES[c[3] as keyof typeof ATLASES];
    const m = answers[i].match(/^ok (\d+) (\d+) (\d+)$/);
    assert.ok(m, `${c.slice(1).join(" ")}: ${answers[i]}`);
    assert.deepEqual([Number(m[1]), Number(m[2])], [w, h], c.join(" "));
  });
  // the typeface really changes: Betaflight's text on INAV's symbols differs in most ASCII cells
  const bf = answers[cmds.findIndex((c) => c[1].endsWith("text-betaflight.dpf") && c[2].endsWith("icons-inav.dpf") && c[3] === "MxDisplayPortBFHDFont")];
  assert.ok(Number(bf.split(" ")[3]) > 40, bf);
});

test("a text layer whose cells do not match the atlas is refused", () => {
  // a pack holding only an Auto-sized sheet under the HD name
  const src = readFileSync(asset("text-atkinson.dpf"));
  const auto = Buffer.from(src);
  auto.copy(auto, 8, 8 + 64, 8 + 64 + 64);                      // sheet 1's header into slot 0 ...
  auto.writeUInt16LE(1, 6);                                      // ... as the only sheet
  Buffer.from("MxDisplayPortBFHDFont\0\0\0\0\0\0\0\0\0\0\0").copy(auto, 8);
  const file = join(TMP, "auto-as-hd.dpf");
  writeFileSync(file, auto);
  assert.equal(run(["compose", file, asset("icons-inav.dpf"), "MxDisplayPortBFHDFont"])[0], "nofit");
});

test("damaged packs are refused", () => {
  const good = readFileSync(asset("text-inav.dpf"));
  const cases: [string, Buffer][] = [
    ["short", good.subarray(0, 60)],
    ["magic", Buffer.concat([Buffer.from("DPF2"), good.subarray(4)])],
    ["offset past the end", (() => { const b = Buffer.from(good); b.writeUInt32LE(b.length + 4, 8 + 44); return b; })()],
    ["grid that is not whole cells", (() => { const b = Buffer.from(good); b.writeUInt16LE(577, 8 + 36); return b; })()],
  ];
  const answers = run(...cases.map(([name, b]) => {
    const file = join(TMP, `${name.replace(/\W+/g, "_")}.dpf`);
    writeFileSync(file, b);
    return ["parse", file];
  }));
  cases.forEach(([name], i) => assert.equal(answers[i], "bad", name));

  // a stream cut short decodes to too few bytes
  const cut = Buffer.from(good.subarray(0, good.length - 2000));
  const file = join(TMP, "cut.dpf");
  writeFileSync(file, cut);
  assert.equal(run(["compose", file, asset("icons-inav.dpf"), "MxDisplayPortBFAutoFont"])[0], "bad");
});

test("a stream is never decoded past its buffer", () => {
  // Into a smaller buffer the decoder stops at the buffer's end (a run that would cross it is
  // refused); with TG_ASAN=1 any byte written past it aborts the driver, which fails this test.
  const exact = 576 * 540 * 4;
  const smaller = [exact - 1, exact - 3, exact / 2, 4099, 1000, 257, 2];
  const answers = run(...[exact, exact + 4, ...smaller].map((n) => ["unpack", asset("icons-betaflight.dpf"), "MxDisplayPortBFHDFont", String(n)]));
  assert.equal(answers[0], "ok");
  assert.equal(answers[1], "bad", "a stream that ends early");
  assert.ok(answers.slice(2).includes("bad"), "a run that crosses the end is refused");
  for (const a of answers.slice(2)) assert.match(a, /^(ok|bad)$/);
});

test("the encoder round-trips through the decoder", () => {
  const cmds = [["repack", asset("icons-inav.dpf"), "MxDisplayPortINAVAutoFont"], ["repack", asset("text-atkinson.dpf"), "MxDisplayPortBFHDFont"]];
  assert.deepEqual(run(...cmds), ["same", "same"]);
});

test("a text layer from the app's converter is one the mod reads and composes", () => {
  const sheets = SHEETS.map((sh) => ({
    name: sh.name, cw: sh.cw, ch: sh.ch, w: sh.cw * 16, h: sh.ch * 4, rows: 4,
    rgba: Uint8Array.from({ length: sh.cw * 16 * sh.ch * 4 * 4 }, (_, i) => (i % 4 === 3 ? (i >> 7) & 0xff : 255)),
  }));
  const file = join(TMP, "uploaded.dpf");
  writeFileSync(file, buildDpf(sheets));
  const answers = run(["parse", file], ...Object.keys(ATLASES).map((a) => ["compose", file, asset("icons-betaflight.dpf"), a]));
  assert.equal(answers[0], "ok 2");
  Object.values(ATLASES).forEach(([w, h], i) => assert.match(answers[i + 1], new RegExp(`^ok ${w} ${h} \\d+$`)));
});

test("a pack replaced at the same path is loaded again, a removed one is not served", () => {
  // What font=uploaded does when a new <data>/osd_fonts.dpf arrives: a settings change loads the
  // path again. An unchanged file is the cached entry; new bytes are a new pack, even at the same
  // size written within the same second, and a file that is gone is no pack.
  const fnv = (b: Buffer) => b.reduce((h, v) => Math.imul(h ^ v, 16777619) >>> 0, 2166136261).toString(16).padStart(8, "0");
  const a = readFileSync(asset("text-atkinson.dpf"));
  const b = readFileSync(asset("text-inav.dpf"));
  const b2 = Buffer.from(b);
  b2[b2.length - 9] ^= 0x40;                                     // same size, one stream byte apart
  const fileB2 = join(TMP, "inav-flipped.dpf");
  writeFileSync(fileB2, b2);
  const up = join(TMP, "osd_fonts.dpf");
  const as = (state: string, buf: Buffer) => `${state} ${buf.length} ${fnv(buf)}`;

  const flips = Array.from({ length: 40 }, (_, i) => (i % 2 ? fileB2 : asset("text-inav.dpf")));
  const answers = run(
    ["put", asset("text-atkinson.dpf"), up], ["load", up], ["load", up],
    ["put", asset("text-inav.dpf"), up], ["load", up],
    ["put", fileB2, up], ["load", up],
    ...flips.flatMap((f) => [["put", f, up], ["load", up]]),
    ["rm", up], ["load", up],
    ["put", asset("text-inav.dpf"), up], ["load", up],
    ["load", asset("icons-inav.dpf")], ["load", asset("icons-inav.dpf")],
  );
  const loads = answers.filter((x) => x !== "ok");
  assert.equal(loads.length, answers.length - (3 + flips.length + 2), "every put and rm succeeded");
  assert.equal(loads[0], as("loaded", a));
  assert.equal(loads[1], as("cached", a), "an unchanged file is the same entry");
  assert.equal(loads[2], as("loaded", b), "a replaced file is served with its new bytes");
  assert.equal(loads[3], as("loaded", b2), "a change that keeps the size is seen too");
  flips.forEach((f, i) => assert.equal(loads[4 + i], as("loaded", f === fileB2 ? b2 : b), `replacement ${i + 1} (past the table's 32 entries)`));
  assert.equal(loads[4 + flips.length], "none", "a removed upload is not served");
  assert.equal(loads[5 + flips.length], as("loaded", b), "and an upload after it is");
  const icons = readFileSync(asset("icons-inav.dpf"));
  assert.deepEqual(loads.slice(6 + flips.length), [as("loaded", icons), as("cached", icons)]);
});
