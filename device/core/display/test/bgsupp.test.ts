// core.display's background suppression (bgsupp.h): only the layer's opacity changes, never its
// visibility (DJI's UI reads that back; hiding the layer took the UI's focus and left it blank).
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { rmSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { hostC } from "../../../../host/testing.ts";
import { fileURLToPath } from "node:url";
import { tmpDir } from "../../../../host/leftovers.ts";

const { after, before, test } = hostC;

const HERE = dirname(fileURLToPath(import.meta.url));
const TMP = tmpDir("bgsupp-");
const BIN = join(TMP, "bgsupp");
before(() => {
  execFileSync("cc", ["-O1", "-Wall", "-Wextra", "-Werror", "-std=gnu11", "-o", BIN, resolve(HERE, "bgsupp_driver.c")]);
});
after(() => rmSync(TMP, { recursive: true, force: true }));

const run = (lines: string[]) =>
  execFileSync(BIN, { input: lines.join("\n") + "\n" }).toString().trim().split("\n");

test("suppress hides by opacity, restore brings the UI's opacity back; visibility never changes", () => {
  assert.deepEqual(run(["tick 1", "show", "tick 1", "tick 0", "show", "tick 0", "show"]), [
    "opacity=0 visible=1 sets=1",
    "opacity=255 visible=1 sets=2",
    "opacity=255 visible=1 sets=2",
  ]);
});

test("an opacity the UI sets while suppressed is restored afterwards, and stays hidden meanwhile", () => {
  assert.deepEqual(run(["ui 128", "tick 1", "ui 200", "tick 1", "show", "tick 0", "show"]), [
    "opacity=0 visible=1 sets=2",
    "opacity=200 visible=1 sets=3",
  ]);
});

test("nothing wanted: the layer is never touched", () => {
  assert.deepEqual(run(["tick 0", "ui 90", "tick 0", "show"]), ["opacity=90 visible=1 sets=0"]);
});
