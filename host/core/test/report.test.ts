// The support report: every log, whole, whatever the page shows.
import assert from "node:assert/strict";
import { mkdirSync, mkdtempSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { linuxC } from "../../testing.ts";
import { fileURLToPath } from "node:url";
import { buildHostTgd, makeFakeRoot } from "../../../device/runtime/tgd/test/hostbuild.ts";
import { collectReport } from "../src/report.ts";
import { FakeGoggles } from "./fake.ts";

const { after, before, test } = linuxC;

const REPO = resolve(dirname(fileURLToPath(import.meta.url)), "../../..");
const TMP = mkdtempSync(join(tmpdir(), "report-"));
before(() => {
  const root = join(TMP, "root");
  makeFakeRoot(root);
  mkdirSync(join(root, "vendor/tinkerglass/current/bin"), { recursive: true });
  buildHostTgd(REPO, join(root, "vendor/tinkerglass/current/bin/tgd"));
});
after(() => rmSync(TMP, { recursive: true, force: true }));

test("every log line of every level, both rotations, and the bridge's logs", async () => {
  const root = join(TMP, "root");
  const log = join(root, "data/vendor/tinkerglass/log");
  mkdirSync(log, { recursive: true });
  writeFileSync(join(log, "tinkerglass.log.1"), "2026-11-23T00:00:00.000Z D old[1] oldest line\n");
  const lines = Array.from({ length: 900 }, (_, i) => `2026-11-23T00:00:01.000Z ${"DIWE"[i % 4]} m[2] line ${i}\n`);
  writeFileSync(join(log, "tinkerglass.log"), lines.join(""));
  mkdirSync(join(root, "data/vendor/tinkerglass/run/pcdisplay"), { recursive: true });
  writeFileSync(join(root, "data/vendor/tinkerglass/run/pcdisplay/bridge.log"), "1 bridge now\n");
  writeFileSync(join(root, "data/vendor/tinkerglass/run/pcdisplay/bridge.log.1"), "1 bridge before\n");
  mkdirSync(join(root, "data/vendor/tinkerglass/run/screencast"), { recursive: true });
  writeFileSync(join(root, "data/vendor/tinkerglass/run/screencast/bridge.log"), "1 casting\n");
  const host = ["connected (goggles)", "control link: no answer; retrying while the page is open"];
  const r = await collectReport(new FakeGoggles(root), { client: "test", firmware: "01.00.1600", status: null, host });
  const e = r.logs["tinkerglass.log"];
  assert.match(e, /oldest line/);
  assert.match(e, /line 899\n?$/);
  assert.equal(e.split("\n").filter(Boolean).length, 901, "nothing cut, no level filtered");
  assert.equal(r.logs["pcdisplay/bridge.log"], "1 bridge now\n");
  assert.equal(r.logs["pcdisplay/bridge.log.1"], "1 bridge before\n");
  assert.equal(r.logs["screencast/bridge.log"], "1 casting\n");
  assert.deepEqual(r.host, host, "the browser's own log travels with the report, whole");
});
