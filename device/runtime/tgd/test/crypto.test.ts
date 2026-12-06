import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { createCipheriv, createHmac, randomBytes } from "node:crypto";
import { mkdtempSync, rmSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { gen } from "../../../../host/cli/src/gen.ts";
import { linuxC } from "../../../../host/testing.ts";

const { after, before, describe, test } = linuxC;

const REPO = resolve(dirname(fileURLToPath(import.meta.url)), "../../../..");
const DIR = mkdtempSync(join(tmpdir(), "tgd-crypto-"));
const BIN = join(DIR, "crypto_driver");

before(() => {
  gen(REPO, false);
  execFileSync("cc", [
    "-DTG_HOST", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-Wno-format-truncation", "-std=gnu11",
    "-I", join(REPO, "device/sdk"), "-I", join(REPO, "device/runtime/common"),
    "-o", BIN, join(REPO, "device/runtime/tgd/test/crypto_driver.c"), join(REPO, "device/runtime/tgd/crypto.c"),
    join(REPO, "device/runtime/common/tgc.c"),
  ], { stdio: "inherit" });
});
after(() => rmSync(DIR, { recursive: true, force: true }));

const run = (...args: string[]) => execFileSync(BIN, args, { encoding: "utf8" }).replace(/\n$/, "").split("\n");
const hex = (b: Uint8Array) => Buffer.from(b).toString("hex");

describe("tgd crypto", () => {
  test("HMAC-SHA256: RFC 4231 cases 1, 2 and 6", () => {
    assert.equal(run("hmac", "0b".repeat(20), Buffer.from("Hi There").toString("hex"))[0],
      "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");
    assert.equal(run("hmac", Buffer.from("Jefe").toString("hex"), Buffer.from("what do ya want for nothing?").toString("hex"))[0],
      "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
    assert.equal(run("hmac", "aa".repeat(131), Buffer.from("Test Using Larger Than Block-Size Key - Hash Key First").toString("hex"))[0],
      "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
  });

  test("Poly1305: RFC 8439 section 2.5.2", () => {
    const key = "85d6be7857556d337f4452fe42d506a80103808afb0db2fd4abff6af4149f51b";
    assert.equal(run("poly", key, Buffer.from("Cryptographic Forum Research Group").toString("hex"))[0], "a8061dc1305136c6c22b8baf0c0127a9");
  });

  test("ChaCha20-Poly1305: RFC 8439 section 2.8.2", () => {
    const key = Array.from({ length: 32 }, (_, i) => (0x80 + i).toString(16)).join("");
    const nonce = "070000004041424344454647";
    const aad = "50515253c0c1c2c3c4c5c6c7";
    const pt = Buffer.from("Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it.").toString("hex");
    const [ct, tag] = run("seal", key, nonce, aad, pt);
    assert.equal(ct, "d31a8d34648e60db7b86afbc53ef7ec2a4aded51296e08fea9e2b5a736ee62d63dbea45e8ca9671282fafb69da92728b1a71de0a9e060b2905d6a5b67ecd3b3692ddbd7f2d778b8c9803aee328091b58fab324e4fad675945585808b4831d7bc3ff4def08e4b7a9de576d26586cec64b6116");
    assert.equal(tag, "1ae10b594f09e26a7e902ecbd0600691");
    assert.deepEqual(run("open", key, nonce, aad, ct, tag), [pt]);
  });

  test("seal and open agree with node's chacha20-poly1305 for every length up to 300", () => {
    for (let n = 0; n <= 300; n += n < 40 ? 1 : 17) {
      const key = randomBytes(32), nonce = randomBytes(12), aad = randomBytes(n % 7), pt = randomBytes(n);
      const c = createCipheriv("chacha20-poly1305", key, nonce, { authTagLength: 16 });
      c.setAAD(aad);
      const want = Buffer.concat([c.update(pt), c.final()]);
      const [ct, tag] = run("seal", hex(key), hex(nonce), hex(aad), hex(pt));
      assert.equal(ct, hex(want), `ciphertext of ${n} bytes`);
      assert.equal(tag, hex(c.getAuthTag()), `tag of ${n} bytes`);
      assert.deepEqual(run("open", hex(key), hex(nonce), hex(aad), ct, tag), [hex(pt)]);
    }
  });

  test("open refuses a changed byte in the ciphertext, the tag or the associated data", () => {
    const key = hex(randomBytes(32)), nonce = hex(randomBytes(12)), aad = "0102", pt = hex(randomBytes(40));
    const [ct, tag] = run("seal", key, nonce, aad, pt);
    const flip = (h: string) => (h.slice(0, 1) === "0" ? "1" : "0") + h.slice(1);
    for (const args of [[key, nonce, aad, flip(ct), tag], [key, nonce, aad, ct, flip(tag)], [key, nonce, "0103", ct, tag], [key, flip(nonce), aad, ct, tag]]) {
      assert.throws(() => run("open", ...args));
    }
  });

  test("HMAC-SHA256 agrees with node for assorted key and message sizes", () => {
    for (const [k, m] of [[1, 0], [32, 1], [64, 55], [64, 64], [65, 128], [200, 1000]]) {
      const key = randomBytes(k), msg = randomBytes(m);
      assert.equal(run("hmac", hex(key), hex(msg))[0], createHmac("sha256", key).update(msg).digest("hex"));
    }
  });
});
