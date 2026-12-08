// The drone source's NV12 frames to RGBA (web/nv12.ts).
import assert from "node:assert/strict";
import { test } from "node:test";
import { nv12Size, nv12ToRgba } from "../web/nv12.ts";

function convert(y: number, u: number, v: number, w = 2, h = 2): number[] {
  const f = new Uint8Array(nv12Size(w, h));
  f.fill(y, 0, w * h);
  for (let i = w * h; i < f.length; i += 2) { f[i] = u; f[i + 1] = v; }
  const out = new Uint8ClampedArray(w * h * 4);
  nv12ToRgba(f, w, h, out);
  return [...out.slice(0, 4)];
}

test("limited-range black, white and grey", () => {
  assert.deepEqual(convert(16, 128, 128), [0, 0, 0, 255]);
  assert.deepEqual(convert(235, 128, 128), [255, 255, 255, 255]);
  const [r, g, b] = convert(126, 128, 128);
  assert.ok(r === g && g === b && r > 120 && r < 135);
});

test("V raises red, U raises blue; each 2x2 block shares one UV pair", () => {
  const [r1, , b1] = convert(126, 128, 200);
  assert.ok(r1 > 200 && b1 < 130);
  const [r2, , b2] = convert(126, 200, 128);
  assert.ok(b2 > 200 && r2 < 130);
  const out = new Uint8ClampedArray(4 * 4 * 4);
  nv12ToRgba(Uint8Array.from([...Array(16).fill(100), 90, 160, 128, 128, 128, 128, 128, 128]), 4, 4, out);
  assert.equal(out[0], out[4]);
  assert.equal(out[0], out[(4 + 1) * 4]);
  assert.notEqual(out[0], out[8]);
});

test("the size of a frame", () => {
  assert.equal(nv12Size(1440, 1080), 2332800);
});
