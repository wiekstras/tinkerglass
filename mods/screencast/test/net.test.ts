import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { mkdtempSync, rmSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { linuxC } from "../../../host/testing.ts";

const { after, before, test } = linuxC;

const HERE = dirname(fileURLToPath(import.meta.url));
const TMP = mkdtempSync(join(tmpdir(), "screencast-net-"));
const BIN = join(TMP, "net_driver");

let out: string[] = [];
before(() => {
  execFileSync("cc", ["-O1", "-Wall", "-Wextra", "-Werror", "-std=gnu11", "-o", BIN,
    resolve(HERE, "net_driver.c"), resolve(HERE, "../bridge/net.c")], { stdio: "inherit" });
  out = execFileSync(BIN, { timeout: 30000 }).toString().trim().split("\n");
});
after(() => rmSync(TMP, { recursive: true, force: true }));

test("the listener accepts clients with the stream options set, reports a taken port, and is bound to its address", () => {
  assert.deepEqual(out.slice(0, 5), [
    "accept with nobody waiting: EAGAIN",
    "accepted client: nodelay keepalive sndbuf cloexec blocking, bytes cross",
    "port taken: reported",
    "address not assigned yet: EADDRNOTAVAIL, binds once it is",
    "bound to one address: not reachable on another",
  ]);
});

test("discovery answers TGD? from the local address it arrived on, only on its interface, ignores anything else, and is rate limited", () => {
  assert.deepEqual(out.slice(5), [
    "asked 127.0.0.1: reply TGD! 127.0.0.1 4242 from 127.0.0.1",
    "asked 127.0.0.2: reply TGD! 127.0.0.2 4242 from 127.0.0.2",
    "a request on another interface: no reply",
    "malformed requests: no reply",
    "flood of 100: replies bounded",
    "after the window: answers again",
    "done",
  ]);
});
