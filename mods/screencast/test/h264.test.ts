// What the PC reads out of the liveview source's Annex-B access units (web/h264.ts): where a
// decoder can start, and which codec string it is told.
import assert from "node:assert/strict";
import { test } from "node:test";
import { accessUnit, codecOf, splitAnnexB } from "../web/h264.ts";

const SC4 = [0, 0, 0, 1], SC3 = [0, 0, 1];
// the SPS of the goggles' stream: High profile, level 5.2 (as seen on hardware)
const SPS = [0x67, 0x64, 0x00, 0x34, 0xac, 0x4d, 0x00, 0xf0, 0x04, 0x4f, 0xcb];
const PPS = [0x68, 0xee, 0x3c, 0x80];
const IDR = [0x65, 0xb8, 0x00, 0x00, 0x03, 0x01, 0x10];
const P = [0x61, 0xe1, 0x23, 0x45];
const AUD = [0x09, 0x10];
const bytes = (...p: number[][]) => Uint8Array.from(p.flat());

test("an IDR access unit with SPS and PPS gives the codec and is a key frame", () => {
  const data = bytes(SC4, AUD, SC4, SPS, SC4, PPS, SC4, IDR);
  const au = accessUnit(data);
  assert.equal(au.key, true);
  assert.equal(au.codec, "avc1.640034");
  assert.deepEqual([...au.sps!], SPS);
  assert.deepEqual([...au.pps!], PPS);
});

test("a P frame is neither a key frame nor carries a codec", () => {
  const au = accessUnit(bytes(SC4, P));
  assert.equal(au.key, false);
  assert.equal(au.codec, undefined);
});

test("3- and 4-byte start codes both split; a zero before a 4-byte start code is not part of the NAL before it", () => {
  const data = bytes(SC3, SPS, SC4, PPS, SC3, IDR);
  const nals = splitAnnexB(data);
  assert.deepEqual(nals.map((n) => n.type), [7, 8, 5]);
  assert.deepEqual([...data.subarray(nals[0].start, nals[0].end)], SPS);
  assert.deepEqual([...data.subarray(nals[1].start, nals[1].end)], PPS);
  assert.deepEqual([...data.subarray(nals[2].start, nals[2].end)], IDR);
});

test("emulation prevention bytes (00 00 03) inside a NAL do not split it", () => {
  const nals = splitAnnexB(bytes(SC4, IDR, SC4, P));
  assert.deepEqual(nals.map((n) => n.type), [5, 1]);
  assert.equal(nals[0].end - nals[0].start, IDR.length);
});

test("garbage without a start code has no NAL units", () => {
  assert.deepEqual(splitAnnexB(Uint8Array.of(1, 2, 3, 4, 5)), []);
  assert.deepEqual(splitAnnexB(new Uint8Array(0)), []);
  assert.equal(accessUnit(Uint8Array.of(0, 0, 1)).key, false);
});

test("codecOf spells profile, constraint flags and level as WebCodecs wants them", () => {
  assert.equal(codecOf(Uint8Array.of(0x67, 0x42, 0xc0, 0x1f)), "avc1.42c01f");
  assert.equal(codecOf(Uint8Array.of(0x67, 0x4d, 0x00, 0x0a)), "avc1.4d000a");
});
