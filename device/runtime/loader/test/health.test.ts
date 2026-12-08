// The loader's health reports (run/health) on a fake clock: tgd reads the scheduled ones, hosts
// and tgd's hand-over of an app after a reload wait for a report with a frame drawn.
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { mkdirSync, mkdtempSync, rmSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { linuxC } from "../../../../host/testing.ts";
import { fileURLToPath } from "node:url";
import { device } from "../../../../host/core/src/contract.ts";

const { after, before, test } = linuxC;

const HERE = dirname(fileURLToPath(import.meta.url));
const TMP = mkdtempSync(join(tmpdir(), "loader-health-"));
const BIN = join(TMP, "health");
before(() => {
  execFileSync("cc", ["-DTG_HOST", "-O1", "-Wall", "-Wextra", "-Werror", "-Wno-format-truncation", "-std=gnu11",
    "-I", resolve(HERE, "../../../sdk"), "-I", resolve(HERE, "../../common"), "-o", BIN, resolve(HERE, "health_driver.c"),
    resolve(HERE, "../../common/tgc.c"), "-ldl", "-lpthread"]);
});
after(() => rmSync(TMP, { recursive: true, force: true }));

/** The reports as [second, frames], and the second the health thread ended at. */
function reports(drawnAt: number) {
  const root = mkdtempSync(join(TMP, "root-"));
  for (const d of ["run", "log"]) mkdirSync(join(root, "data/vendor/tinkerglass", d), { recursive: true });
  const out = execFileSync(BIN, [String(drawnAt)], { env: { ...process.env, TG_ROOT: root } }).toString().trim().split("\n");
  const end = out.pop()!;
  return { seen: out.map((l) => [+l.split(" ")[0], +/frames=(-?\d+)/.exec(l)![1]]), end };
}

const SCHEDULE = device.limits.health_reports_s;

test("a UI that draws early: one report when it does, then the scheduled ones; nothing written in between", () => {
  const { seen, end } = reports(3);
  assert.deepEqual(seen, [[3, 5], ...SCHEDULE.map((s) => [s, 5])]);
  assert.equal(end, `done ${SCHEDULE.at(-1)}`);
});

test("a UI that draws its first frame after the last scheduled report is still reported running, once", () => {
  const { seen, end } = reports(42);
  assert.deepEqual(seen, [...SCHEDULE.map((s) => [s, 0]), [42, 5]]);
  assert.equal(end, "done 42");
});

test("a UI that never draws: the scheduled reports only, however long it runs", () => {
  assert.deepEqual(reports(1000), { seen: SCHEDULE.map((s) => [s, 0]), end: "gone on" });
});
