import assert from "node:assert/strict";
import { chmodSync, rmSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { test } from "node:test";
import { containerRuntime } from "../src/devtest.ts";
import { tmpDir } from "../../leftovers.ts";

test("container detection checks the engine version for podman", { skip: process.platform === "win32" }, () => {
  const dir = tmpDir("tg-container-test-");
  const path = process.env.PATH;
  try {
    const podman = join(dir, "podman");
    writeFileSync(podman, `#!/bin/sh
[ "$1" = version ] && [ "$2" = --format ] && [ "$3" = '{{.Server.Version}}' ] || exit 1
echo 5.8.8
`);
    chmodSync(podman, 0o755);
    process.env.PATH = dir;
    assert.equal(containerRuntime(), "podman");
    writeFileSync(podman, "#!/bin/sh\necho 'engine unavailable' >&2\nexit 1\n");
    assert.equal(containerRuntime(), null);
  } finally {
    if (path === undefined) delete process.env.PATH;
    else process.env.PATH = path;
    rmSync(dir, { recursive: true, force: true });
  }
});
