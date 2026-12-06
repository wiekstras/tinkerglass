// The popup frame file (device/sdk/tg_popup.h): the app publishes only what changed, core.display
// copies only that when it has the previous frame, the whole card otherwise, and never keeps a
// frame it read while the app was writing.
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { rmSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { linuxC } from "../../../../host/testing.ts";
import { fileURLToPath } from "node:url";
import { tmpDir } from "../../../../host/leftovers.ts";

const { after, before, test } = linuxC;

const HERE = dirname(fileURLToPath(import.meta.url));
const SDK = resolve(HERE, "../../../sdk");
const TMP = tmpDir("popup-");
const BIN = join(TMP, "popup");
before(() => {
  execFileSync("cc", ["-O1", "-Wall", "-Wextra", "-Werror", "-std=gnu11", "-I", SDK, "-o", BIN, resolve(HERE, "popup_driver.c")]);
});
after(() => rmSync(TMP, { recursive: true, force: true }));

/** Run commands; returns each answer (the lines before its "--"). */
function run(lines: string[]): string[] {
  const out = execFileSync(BIN, { input: lines.join("\n") + "\n" }).toString();
  return out.split("--\n").slice(0, -1).map((b) => b.trim());
}

test("the first frame is the whole card; the reader copies all of it", () => {
  assert.deepEqual(run(["write", "read", "same"]), ["published 2 0 0 10 5", "read 2 0 0 10 5 ok", "same"]);
});

test("a change publishes only its rectangle (card coordinates), and the next reader copies only that", () => {
  // canvas 5..8 x 2..4 is card 3..6 x 1..3; outside the card nothing counts
  const r = run(["write", "read", "fill 5 2 8 4 ff112233", "fill 0 0 2 8 ff445566", "write", "read", "same"]);
  assert.deepEqual(r.slice(2), ["published 4 3 1 6 3", "read 4 3 1 6 3 ok", "same"]);
});

test("a frame without changes is not published", () => {
  assert.deepEqual(run(["write", "write", "fill 0 0 1 1 ffabcdef", "write"]), ["published 2 0 0 10 5", "unchanged 2", "unchanged 2"]);
});

test("a reader that missed a frame copies the whole card", () => {
  const r = run(["write", "read", "fill 3 1 4 2 ff010203", "write", "fill 10 5 12 6 ff040506", "write", "read", "same"]);
  assert.deepEqual(r.slice(4), ["read 6 0 0 10 5 ok", "same"]);
});

test("a frame the app changed during the copy is not kept: the next read is whole again", () => {
  const r = run(["write", "read", "fill 3 2 6 3 ff00ff00", "write", "tear", "read", "same"]);
  assert.equal(r[3], "read 4 1 1 4 2 torn", "copied the dirty part of frame 4, then frame 6 arrived");
  assert.deepEqual(r.slice(4), ["read 6 0 0 10 5 ok", "same"]);
});

test("pixels are premultiplied; transparent stays transparent", () => {
  const r = run(["fill 2 1 3 2 80ff8040", "fill 3 1 4 2 00ffffff", "write", "pixel 0 0", "pixel 1 0", "pixel 2 0"]);
  assert.deepEqual(r.slice(1), ["80804020", "00000000", "ff000000"]);
});
