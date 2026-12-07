// core.menu's launch requests (run/menu/launch.req) on the host: the worker claims the request
// it reads and leaves one written meanwhile for its next turn.
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { chmodSync, existsSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from "node:fs";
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
  execFileSync("cc", ["-O1", "-Wall", "-Wextra", "-Wno-unused-function", "-Werror", "-std=gnu11", "-U_FORTIFY_SOURCE",
    "-DTG_HOST", "-I", resolve(HERE, "../../../sdk"), "-o", BIN, resolve(HERE, "launch_driver.c"), "-ldl", "-lpthread"]);
});
after(() => rmSync(TMP, { recursive: true, force: true }));

// The app is a detached process (core.menu double-forks it): poll for what it wrote.
async function until(ok: () => boolean, what: string) {
  for (let i = 0; i < 100 && !ok(); i++) await sleep(20);
  assert.ok(ok(), what);
}

test("a request written while the worker reads another waits for the next turn", async () => {
  const dir = mkdtempSync(join(TMP, "run-"));
  const req = join(dir, "launch.req"), out = join(dir, "out"), app = join(dir, "app");
  writeFileSync(app, `#!/bin/sh\necho "$*" >> "${out}"\n`);
  chmodSync(app, 0o755);
  const take = (...cmds: string[]) => execFileSync(BIN, [req, app], { input: cmds.join("\n") + "\n" }).toString();
  const started = () => (existsSync(out) ? readFileSync(out, "utf8") : "");

  writeFileSync(req, "demo.0 first\n");
  assert.equal(take("race demo.0 second", "take"), "taken\n");
  await until(() => started() === "first\n", "the request read is started");
  assert.equal(readFileSync(req, "utf8"), "demo.0 second\n", "the later request is still there");
  assert.ok(!existsSync(`${req}.taken`), "the claimed request is removed");
  take("take");
  await until(() => started() === "first\nsecond\n", "the next turn starts the later one");
  assert.ok(!existsSync(req));
  take("take");
  assert.equal(started(), "first\nsecond\n", "nothing pending: nothing started");
});
