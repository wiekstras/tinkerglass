// The video interface library (device/lib/usbvideo): the endpoint pumps, and the lock that
// keeps the interface one program's (PC Display or Screen Cast) without wedging it.
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { mkdtempSync, rmSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { linuxC } from "../../../../host/testing.ts";
import { fileURLToPath } from "node:url";

const { after, before, test } = linuxC;

const HERE = dirname(fileURLToPath(import.meta.url));
const TMP = mkdtempSync(join(tmpdir(), "usbvideo-"));
const BIN = join(TMP, "usbvideo");
before(() => {
  execFileSync("cc", ["-O1", "-Wall", "-Wextra", "-Werror", "-std=gnu11", "-pthread", "-I", resolve(HERE, ".."),
    "-I", resolve(HERE, "../../../sdk"), `-DTG_USB_FFS_DIR="${join(TMP, "ffs")}"`, "-o", BIN, resolve(HERE, "usbvideo_test.c")]);
});
after(() => rmSync(TMP, { recursive: true, force: true }));

test("bytes cross both ways, sessions end and reopen; one holder at a time, named, released by death", () => {
  assert.equal(execFileSync(BIN, { timeout: 30000 }).toString().trim(), "usb video interface ok");
});
