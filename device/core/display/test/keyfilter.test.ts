// core.display's key filter (keyfilter.h): what the stock UI still gets from its input reads
// while an app is in front.
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { rmSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { linuxC } from "../../../../host/testing.ts";
import { fileURLToPath } from "node:url";
import { tmpDir } from "../../../../host/leftovers.ts";

const { after, before, test } = linuxC;

const HERE = dirname(fileURLToPath(import.meta.url));
const TMP = tmpDir("keyfilter-");
const BIN = join(TMP, "keyfilter");
before(() => {
  execFileSync("cc", ["-O1", "-Wall", "-Wextra", "-Werror", "-std=gnu11", "-o", BIN, resolve(HERE, "keyfilter_driver.c")]);
});
after(() => rmSync(TMP, { recursive: true, force: true }));

const EV_SYN = 0, EV_KEY = 1, EV_MSC = 4;
const OK = 28, BACK = 158, UP = 108, POWER = 116;
const SYN = `ev ${EV_SYN} 0 0`;
const key = (code: number, value: number) => `ev ${EV_KEY} ${code} ${value}`;

/** Run a script; returns the kept events of each "read" as "type code value" lines. */
function run(lines: string[]): string[][] {
  const out = execFileSync(BIN, { input: lines.join("\n") + "\n" }).toString();
  return out.split("--\n").slice(0, -1).map((b) => b.split("\n").filter(Boolean));
}

test("no app in front: everything passes", () => {
  const [r] = run([key(OK, 1), SYN, key(OK, 0), SYN, "read"]);
  assert.deepEqual(r, [`1 ${OK} 1`, "0 0 0", `1 ${OK} 0`, "0 0 0"]);
});

test("app in front: presses, repeats and their releases of the buttons are dropped", () => {
  const [r] = run(["hidden 1", key(BACK, 1), SYN, key(BACK, 2), key(UP, 1), key(UP, 0), key(BACK, 0), SYN, "read"]);
  assert.deepEqual(r, ["0 0 0", "0 0 0"], "only the sync markers are left");
});

test("a press the UI already got keeps its release (the OK that launched the app)", () => {
  const [before, during] = run([key(OK, 1), SYN, "read", "hidden 1", key(OK, 0), SYN, key(OK, 1), SYN, "read"]);
  assert.deepEqual(before, [`1 ${OK} 1`, "0 0 0"]);
  assert.deepEqual(during, [`1 ${OK} 0`, "0 0 0", "0 0 0"], "release passes, the next press does not");
});

test("after the app: a release whose press was dropped stays dropped, new presses pass", () => {
  const [, after] = run(["hidden 1", key(BACK, 1), "read", "hidden 0", key(BACK, 0), key(UP, 1), "read"]);
  assert.deepEqual(after, [`1 ${UP} 1`]);
});

test("other keys and other event types are never touched", () => {
  const [r] = run(["hidden 1", `ev ${EV_MSC} 4 458792`, key(POWER, 1), key(POWER, 0), "read"]);
  assert.deepEqual(r, [`${EV_MSC} 4 458792`, `1 ${POWER} 1`, `1 ${POWER} 0`]);
});

test("a read of only filtered keys keeps nothing (the reader then waits or gets EAGAIN)", () => {
  const [r] = run(["hidden 1", key(OK, 1), key(OK, 0), "read"]);
  assert.deepEqual(r, []);
});

test("UI shown with claimed keys: only those are kept from the UI, the others pass", () => {
  const [shown, none] = run([
    `claim ${OK} ${BACK}`, key(OK, 1), key(OK, 0), key(UP, 1), key(UP, 0), key(BACK, 1), key(BACK, 0), SYN, "read",
    "claim", key(OK, 1), key(OK, 0), "read",
  ]);
  assert.deepEqual(shown, [`1 ${UP} 1`, `1 ${UP} 0`, "0 0 0"], "OK and Back are the app's");
  assert.deepEqual(none, [`1 ${OK} 1`, `1 ${OK} 0`], "a UI menu is open: nothing is claimed");
});
