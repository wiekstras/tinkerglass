// core.menu on the host: which menu-file entries go into the More menu, and its launch requests
// (device/sdk/tg_request.h): every request is started once, none replaces or removes another.
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { chmodSync, existsSync, mkdtempSync, readdirSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { linuxC } from "../../../../host/testing.ts";
import { fileURLToPath } from "node:url";
import { setTimeout as sleep } from "node:timers/promises";

const { after, before, test } = linuxC;

const HERE = dirname(fileURLToPath(import.meta.url));
const TMP = mkdtempSync(join(tmpdir(), "menu-launch-"));
const BIN = join(TMP, "launch");
before(() => {
  execFileSync("cc", ["-O1", "-Wall", "-Wextra", "-Wno-unused-function", "-Wno-format-truncation", "-Werror", "-std=gnu11", "-U_FORTIFY_SOURCE",
    "-DTG_HOST", "-I", resolve(HERE, "../../../sdk"), "-o", BIN, resolve(HERE, "launch_driver.c"), "-ldl", "-lpthread"]);
});
after(() => rmSync(TMP, { recursive: true, force: true }));

// The app is a detached process (core.menu double-forks it): poll for what it wrote.
async function until(ok: () => boolean, what: string) {
  for (let i = 0; i < 100 && !ok(); i++) await sleep(20);
  assert.ok(ok(), what);
}

function setup() {
  const dir = mkdtempSync(join(TMP, "run-"));
  const out = join(dir, "out"), app = join(dir, "app");
  writeFileSync(app, `#!/bin/sh\necho "$*" >> "${out}"\n`);
  chmodSync(app, 0o755);
  const drive = (...cmds: string[]) =>
    execFileSync(BIN, [join(dir, "launch-"), app], { input: ["line demo.0|1|Demo|||mods/demo/bin/app|", ...cmds].join("\n") + "\n" })
      .toString().trim().split("\n").slice(1);
  const started = () => (existsSync(out) ? readFileSync(out, "utf8").split("\n").filter(Boolean).sort() : []);
  const left = () => readdirSync(dir).filter((f) => f.includes("launch-"));
  return { dir, drive, started, left };
}

test("a request left while the worker reads another waits for its next turn", async () => {
  const { drive, started, left } = setup();
  drive("put demo.0 first", "race demo.0 second", "take");
  await until(() => started().length === 1, "the request read is started");
  assert.deepEqual(started(), ["first"]);
  assert.equal(left().length, 1, "the later one is still there, and nothing else");
  drive("take");
  await until(() => started().length === 2, "the next turn starts it");
  assert.deepEqual(left(), [], "taken requests are gone");
});

test("requests from several writers at once: each started once", async () => {
  const { drive, started, left } = setup();
  drive("put demo.0 a", "put demo.0 b", "put demo c", "take", "take");
  await until(() => started().length === 3, "all three started");
  assert.deepEqual(started(), ["a", "b", "c"]);
  assert.deepEqual(left(), []);
});

test("a new UI drops every request from before it, unread, and leaves a writer's unpublished one alone", async () => {
  const { dir, drive, started, left } = setup();
  writeFileSync(join(dir, ".launch-host-1-1"), "demo.0 aside\n");
  drive(...Array.from({ length: 20 }, (_, i) => `put demo.0 old${i}`), "stale");   // more than one batch
  assert.deepEqual(left(), [".launch-host-1-1"]);
  await sleep(100);
  assert.deepEqual(started(), [], "never started");
});

test("the More menu: core entries only, and no hidden one", () => {
  const { drive } = setup();
  assert.deepEqual(drive("line core.settings.0|100|Tinkerglass|||core/bin/s|", "line core.tool.0|110|Tool|||core/bin/t||hidden|",
    "line demo.1|200|Other|||mods/demo/bin/o||app|", "more core.settings.0", "more core.tool.0", "more demo.0", "more demo.1"),
  ["added", "added", "added", "more 1", "more 0", "more 0", "more 0"]);
});
