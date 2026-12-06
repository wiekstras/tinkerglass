// osd_fonts' atlas code for the goggles' own text (ofa.h) as the mod runs it, built for this
// machine (driver.c; with TG_ASAN=1 under ASan, see host/testing.ts): the bundled atlases are
// valid, an atlas from the app's converter (web/ofa.ts) reads back glyph for glyph, and damaged
// files are refused.
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { existsSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { validateManifest } from "../../../host/core/src/manifest.ts";
import { ccSanitized, hostC } from "../../../host/testing.ts";
import { buildOfa, CHARS, FACES, ofaGlyphs, type Face } from "../web/ofa.ts";
import { tmpDir } from "../../../host/leftovers.ts";

const { after, before, test } = hostC;

const HERE = dirname(fileURLToPath(import.meta.url));
const ASSETS = resolve(HERE, "../assets");
const TMP = tmpDir("osd_fonts-ofa-");
const BIN = join(TMP, "ofa");
before(() => ccSanitized(BIN, resolve(HERE, "driver.c"), ["-O1", "-g", "-Wall", "-Wextra", "-Werror", "-std=gnu11"]));
after(() => rmSync(TMP, { recursive: true, force: true }));

function run(...cmds: string[][]): string[] {
  const out = execFileSync(BIN, { input: cmds.map((c) => c.join("\t")).join("\n") + "\n" }).toString();
  return out.split("--\n").slice(0, -1).map((b) => b.trim());
}
const file = (name: string, bytes: Uint8Array) => {
  const p = join(TMP, name);
  writeFileSync(p, bytes);
  return p;
};

test("the bundled atlases are valid, sorted and cover what their settings promise", () => {
  const [atkinson, inav] = run(["check", join(ASSETS, "goggles-atkinson.ofa")], ["check", join(ASSETS, "goggles-inav.ofa")]);
  assert.equal(atkinson, "ok 108 108 108 108");
  assert.equal(inav, "ok 89 89 89 89");
  // Atkinson's extras past ASCII are found (they were unreachable while the records were unsorted)
  const extras = ["°", "±", "…", "ß", "é"].map((ch) => ["glyph", join(ASSETS, "goggles-atkinson.ofa"), "2", String(ch.charCodeAt(0))]);
  for (const a of run(...extras)) assert.notEqual(a, "none");
  // INAV's set is uppercase only: lowercase is served with the uppercase shape
  const [upper, lower] = run(["glyph", join(ASSETS, "goggles-inav.ofa"), "3", "0x41"], ["glyph", join(ASSETS, "goggles-inav.ofa"), "3", "0x61"]);
  assert.equal(lower, upper);
});

test("every bundled goggles_font choice has its atlas, and the manifest is valid", () => {
  const m = validateManifest(JSON.parse(readFileSync(resolve(HERE, "../mod.json"), "utf8")));
  assert.ok(!m.experimental);
  const choices = m.config?.goggles_font?.options ?? [];
  assert.deepEqual(choices, ["dji", "inav", "atkinson", "uploaded"]);
  for (const c of choices.filter((c) => c !== "dji" && c !== "uploaded")) assert.ok(existsSync(join(ASSETS, `goggles-${c}.ofa`)), c);
  const src = readFileSync(resolve(HERE, "../goggles_font.c"), "utf8");
  for (const f of ['"%s/assets/goggles-%s.ofa"', '"%s/osd_fonts.ofa"']) assert.ok(src.includes(f), f);
  assert.equal(m.data?.goggles_pack?.file, "osd_fonts.ofa");
});

test("an atlas from the app's converter reads back glyph for glyph, in any input order", () => {
  const glyph = (code: number, w: number, h: number) => ({
    code, ox: (code % 5) - 2, oy: -h, w, h, advance: w + 2,
    coverage: Uint8Array.from({ length: w * h }, (_, i) => (i * 37 + code) & 0xff),
  });
  const codes = [...CHARS].reverse().map((c) => c.charCodeAt(0));      // deliberately unsorted
  const faces: Face[] = FACES.map((f, i) => ({ ascent: f.ascent, descent: f.ascent - 6, glyphs: codes.map((c) => glyph(c, 3 + i + (c % 7), f.cap)) }));
  const bytes = buildOfa(faces);
  assert.deepEqual(ofaGlyphs(bytes), FACES.map(() => CHARS.length));
  const p = file("converted.ofa", bytes);
  assert.equal(run(["check", p])[0], `ok ${CHARS.length} ${CHARS.length} ${CHARS.length} ${CHARS.length}`);
  const probes = faces.flatMap((f, k) => f.glyphs.filter((_, i) => i % 9 === 0).map((g) => ({ k, g })));
  const answers = run(...probes.map(({ k, g }) => ["glyph", p, String(k), String(g.code)]));
  probes.forEach(({ g }, i) => {
    const sum = g.coverage.reduce((s, v) => s + v, 0);
    assert.equal(answers[i], `${g.ox} ${g.oy} ${g.w} ${g.h} ${g.advance} ${sum}`, `code ${g.code}`);
  });
  assert.equal(run(["glyph", p, "0", String(0x3000)])[0], "none");
});

test("damaged atlases are refused", () => {
  const good = new Uint8Array(readFileSync(join(ASSETS, "goggles-atkinson.ofa")));
  const dv = (b: Uint8Array) => new DataView(b.buffer, b.byteOffset, b.byteLength);
  const recOff = dv(good).getUint32(8 + 8, true);
  const edit = (f: (b: Uint8Array) => void) => { const b = good.slice(); f(b); return b; };
  const cases: [string, Uint8Array][] = [
    ["truncated", good.subarray(0, good.length - 100)],
    ["header only", good.subarray(0, 72)],
    ["magic", edit((b) => { b[3] = 0x32; })],
    ["three faces", edit((b) => dv(b).setUint16(6, 3, true))],
    ["records past the end", edit((b) => dv(b).setUint32(8 + 8, b.length - 8, true))],
    ["glyph past the end", edit((b) => dv(b).setUint32(recOff + 16 * 5 + 12, b.length, true))],
    ["glyph larger than the file", edit((b) => { b[recOff + 6] = 255; b[recOff + 7] = 255; dv(b).setUint32(recOff + 12, b.length - 1000, true); })],
    ["unsorted", edit((b) => { const a = b.slice(recOff, recOff + 16); b.copyWithin(recOff, recOff + 16, recOff + 32); b.set(a, recOff + 16); })],
    ["duplicate code", edit((b) => b.copyWithin(recOff + 16, recOff, recOff + 2))],
  ];
  const answers = run(...cases.map(([name, b]) => ["check", file(`${name.replace(/\W+/g, "_")}.ofa`, b)]));
  cases.forEach(([name], i) => assert.equal(answers[i], "bad", name));
});
