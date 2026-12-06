import assert from "node:assert/strict";
import { spawn, spawnSync, type ChildProcess } from "node:child_process";
import { createHash, randomBytes } from "node:crypto";
import { copyFileSync, existsSync, mkdirSync, mkdtempSync, readdirSync, readFileSync, rmSync, statSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { connect, createServer, type AddressInfo, type Socket } from "node:net";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { buildHostTgd, fakeEnv, makeFakeRoot } from "../../../device/runtime/tgd/test/hostbuild.ts";
import { linuxC } from "../../testing.ts";
import { readBundle, sha256Hex, writeBundle, type BundleMeta, type FileEntry } from "../src/bundle.ts";
import { firmwareInfo } from "../src/contract.ts";
import { install } from "../src/install.ts";
import { validateManifest } from "../src/manifest.ts";
import { RemoteDevice, clientProof, clientSession, keyOf, serverProof, type RemoteOptions, type Session } from "../src/remote.ts";
import { savePairing, type Pairing } from "../src/remotekeys.ts";
import { adbTcpCheck, remoteStatus } from "../src/remotectl.ts";
import { status } from "../src/tgd.ts";
import { FakeGoggles } from "./fake.ts";

const { after, afterEach, before, describe, test } = linuxC;

const REPO = resolve(dirname(fileURLToPath(import.meta.url)), "../../..");
const TMP = mkdtempSync(join(tmpdir(), "tg-remote-"));
const TGD = join(TMP, "tgd");

before(() => buildHostTgd(REPO, TGD));
after(() => rmSync(TMP, { recursive: true, force: true }));

interface Rig {
  dir: string;
  env: NodeJS.ProcessEnv;
  cfg: string;
}

const rigs: Rig[] = [];
const servers: ChildProcess[] = [];
const closers: (() => void)[] = [];

const sleep = (ms: number) => new Promise((r) => setTimeout(r, ms));

afterEach(async () => {
  for (const close of closers.splice(0)) close();
  for (const s of servers.splice(0)) {
    if (s.exitCode !== null || s.signalCode !== null) continue;
    s.kill("SIGTERM");
    const gone = await Promise.race([new Promise((r) => s.once("exit", r)).then(() => true), sleep(5000).then(() => false)]);
    if (!gone) s.kill("SIGKILL");
  }
  // a listener a test started detached, and the session of an install, end with the test
  for (const r of rigs.splice(0)) {
    const off = tgdJson(r, "remote", "off");
    assert.equal(off.ok, true, `the listener of ${r.dir} did not stop: ${off.error}`);
    spawnSync(TGD, ["stop"], { env: r.env, timeout: 10000 });
  }
});

function rig(): Rig {
  const dir = mkdtempSync(join(TMP, "root-"));
  makeFakeRoot(dir);
  const r = { dir, env: { ...fakeEnv(dir), TG_TEST_REMOTE_HANDSHAKE_MS: "700", TG_TEST_REMOTE_REQUEST_MS: "1500" }, cfg: join(dir, "cfg") };
  rigs.push(r);
  return r;
}

interface Reply {
  ok: boolean;
  error?: string;
  [k: string]: unknown;
}

interface Status {
  running: boolean;
  pid: number;
  hosts: { kid: string; label: string }[];
  adb_tcp: Parameters<typeof adbTcpCheck>[0];
}

function tgdJson<T = Reply>(r: Rig, ...args: string[]): T {
  const out = spawnSync(TGD, args, { env: r.env, encoding: "utf8" }).stdout.trim().split("\n").pop() ?? "";
  return JSON.parse(out) as T;
}

interface Paired {
  kid: string;
  key: string;
}

function pair(r: Rig, label = "host"): Paired {
  const j = tgdJson<Reply & Paired>(r, "remote", "pair", label);
  assert.equal(j.ok, true, j.error);
  return { kid: j.kid, key: j.key };
}

const asPairing = (p: Paired, name = "goggles"): Pairing => ({ name, kid: p.kid, key: p.key, paired: "now" });

async function serve(r: Rig, port = 0): Promise<number> {
  const s = spawn(TGD, ["remote", "serve", "--port", String(port)], { env: r.env, stdio: ["ignore", "pipe", "ignore"] });
  servers.push(s);
  const line: string = await new Promise((res, rej) => {
    s.stdout!.once("data", (d) => res(String(d)));
    s.once("exit", () => rej(new Error("the listener exited")));
  });
  return JSON.parse(line).port;
}

function client(port: number, p: Paired, o: Partial<RemoteOptions> = {}): RemoteDevice {
  return new RemoteDevice({ host: "127.0.0.1", port, key: keyOf(asPairing(p)), ...o });
}

function open(port: number): Promise<Socket> {
  return new Promise((res, rej) => {
    const s = connect({ host: "127.0.0.1", port });
    s.once("connect", () => res(s));
    s.once("error", rej);
  });
}

function closedWithin(s: Socket, ms: number): Promise<boolean> {
  if (s.destroyed) return Promise.resolve(true);
  return new Promise((res) => {
    const t = setTimeout(() => res(false), ms);
    s.once("close", () => { clearTimeout(t); res(true); });
    s.on("error", () => {});
  });
}

function listenOn(port: number): Promise<number> {
  return new Promise((res) => {
    const probe = createServer().listen(port, "127.0.0.1", () => {
      const taken = (probe.address() as AddressInfo).port;
      probe.close(() => res(taken));
    });
  });
}

function relay(port: number, tap: (dir: "up" | "down", chunk: Buffer) => Buffer): Promise<number> {
  return new Promise((res) => {
    const srv = createServer((c) => {
      const s = connect({ host: "127.0.0.1", port });
      c.on("data", (d: Buffer) => s.write(tap("up", d)));
      s.on("data", (d: Buffer) => c.write(tap("down", d)));
      for (const x of [c, s]) {
        x.on("error", () => {});
        x.on("close", () => { c.destroy(); s.destroy(); });
      }
    }).listen(0, "127.0.0.1", () => res((srv.address() as AddressInfo).port));
    closers.push(() => srv.close());
  });
}

interface Raw {
  sock: Socket;
  session: Session;
  recv(): Promise<{ type: number; body: Buffer }>;
  send(type: number, body?: Uint8Array): void;
}

async function handshaken(port: number, p: Paired): Promise<Raw> {
  const key = keyOf(asPairing(p));
  const sock = await open(port);
  const chunks: Buffer[] = [];
  let have = 0;
  let wake: (() => void) | null = null;
  sock.on("data", (d: Buffer) => { chunks.push(d); have += d.length; wake?.(); });
  sock.on("close", () => wake?.());
  sock.on("error", () => {});
  const read = async (n: number): Promise<Buffer> => {
    while (have < n) {
      if (sock.destroyed) throw new Error("closed");
      await new Promise<void>((r) => { wake = r; setTimeout(r, 2000); });
    }
    const all = Buffer.concat(chunks);
    chunks.length = 0;
    if (all.length > n) chunks.push(all.subarray(n));
    have = all.length - n;
    return all.subarray(0, n);
  };
  const nc = randomBytes(32);
  sock.write(Buffer.concat([Buffer.from("TGR1"), key.kid, nc]));
  const reply = await read(64);
  const ns = reply.subarray(0, 32);
  assert.ok(reply.subarray(32).equals(serverProof(key, nc, ns)));
  sock.write(clientProof(key, nc, ns));
  const session = clientSession(key, nc, ns);
  return {
    sock,
    session,
    send: (type, body) => { sock.write(session.seal(type, body)); },
    recv: async () => {
      const head = await read(4);
      return session.open(head, await read(head.readUInt32BE()));
    },
  };
}

async function until(cond: () => boolean, ms: number): Promise<boolean> {
  const end = Date.now() + ms;
  while (Date.now() < end) {
    if (cond()) return true;
    await sleep(25);
  }
  return cond();
}

const alive = (pid: number) => { try { process.kill(pid, 0); return true; } catch { return false; } };
const sha = (b: Uint8Array) => createHash("sha256").update(b).digest("hex");

describe("tgd remote: keys and the listener", () => {
  test("nobody paired: the listener will not start; status says so", () => {
    const r = rig();
    const j = tgdJson(r, "remote", "serve", "--port", "0");
    assert.equal(j.ok, false);
    assert.match(j.error ?? "", /no host is paired/);
    const s = tgdJson<Status>(r, "remote", "status");
    assert.deepEqual([s.running, s.hosts], [false, []]);
  });

  test("pair: a key file for root only; the key is printed once and never listed or logged", () => {
    const r = rig();
    const p = pair(r, "laptop");
    assert.match(p.kid, /^[0-9a-f]{16}$/);
    assert.match(p.key, /^[0-9a-f]{64}$/);
    const f = join(r.dir, "data/vendor/tinkerglass/state/remote.keys");
    assert.equal(statSync(f).mode & 0o777, 0o600);
    assert.match(readFileSync(f, "utf8"), new RegExp(`^${p.kid} ${p.key} \\d+ laptop\n$`));
    const listed = spawnSync(TGD, ["remote", "status"], { env: r.env, encoding: "utf8" }).stdout;
    assert.ok(!listed.includes(p.key));
    assert.match(listed, new RegExp(`"kid":"${p.kid}","label":"laptop"`));
    const log = spawnSync(TGD, ["log", "-n", "200"], { env: r.env, encoding: "utf8" }).stdout;
    assert.ok(!log.includes(p.key));
    assert.notEqual(pair(r).key, p.key, "every pairing has a key of its own");
  });

  test("pair: bad labels are refused, and at most 16 hosts", () => {
    const r = rig();
    for (const bad of ["a b", "x;y", "", "é", "a".repeat(48)]) assert.equal(tgdJson(r, "remote", "pair", bad).ok, false, JSON.stringify(bad));
    for (let i = 0; i < 16; i++) pair(r, `h${i}`);
    const j = tgdJson(r, "remote", "pair", "one-more");
    assert.equal(j.ok, false);
    assert.match(j.error ?? "", /revoke one first/);
  });

  test("revoke by key id or all; an unknown id is an error", () => {
    const r = rig();
    const a = pair(r, "a"), b = pair(r, "b");
    pair(r, "c");
    assert.equal(tgdJson(r, "remote", "revoke", "0000000000000000").ok, false);
    assert.deepEqual(tgdJson(r, "remote", "revoke", a.kid), { ok: true, removed: 1, left: 2 });
    const s = tgdJson<Status>(r, "remote", "status");
    assert.ok(!s.hosts.some((h) => h.kid === a.kid) && s.hosts.some((h) => h.kid === b.kid));
    assert.deepEqual(tgdJson(r, "remote", "revoke", "all"), { ok: true, removed: 2, left: 0 });
  });

  test("one listener at a time; status sees it; off stops it and frees the lock", async () => {
    const r = rig();
    pair(r);
    const port = await serve(r);
    const s = tgdJson<Status>(r, "remote", "status");
    assert.equal(s.running, true);
    assert.ok(alive(s.pid));
    const second = tgdJson(r, "remote", "serve", "--port", "0");
    assert.equal(second.ok, false);
    assert.match(second.error ?? "", /already running/);
    assert.deepEqual(tgdJson(r, "remote", "off"), { ok: true, was_running: true });
    assert.equal(await until(() => !alive(s.pid), 3000), true);
    assert.equal(tgdJson<Status>(r, "remote", "status").running, false);
    assert.deepEqual(tgdJson(r, "remote", "off"), { ok: true, was_running: false });
    await assert.rejects(open(port));
  });

  test("a detached listener answers on its port, then off stops it", async () => {
    const r = rig();
    const p = pair(r);
    const j = tgdJson<Reply & { pid: number; port: number }>(r, "remote", "serve", "--detach", "--port", "0");
    assert.equal(j.ok, true);
    await client(j.port, p).ping();
    assert.deepEqual(tgdJson(r, "remote", "off"), { ok: true, was_running: true });
    assert.equal(await until(() => !alive(j.pid), 3000), true);
  });

  test("uninstall stops the listener and removes its keys with the rest of the state", async () => {
    const r = rig();
    const p = pair(r);
    const port = await serve(r);
    await client(port, p).ping();
    const u = tgdJson(r, "uninstall");
    assert.equal(u.ok, true, u.error);
    const s = tgdJson<Status>(r, "remote", "status");
    assert.deepEqual([s.running, s.hosts], [false, []]);
    assert.equal(existsSync(join(r.dir, "data/vendor/tinkerglass/state/remote.keys")), false);
    await assert.rejects(open(port));
  });

  test("adbd's TCP port is reported: not set, set and listening on every interface, set and unreadable", () => {
    const r = rig();
    const adbTcp = () => tgdJson<Status>(r, "remote", "status").adb_tcp;
    assert.deepEqual(adbTcp(), { port: 0, listening: false });
    writeFileSync(join(r.dir, "props/service.adb.tcp.port"), "5555");
    assert.deepEqual(adbTcp(), { port: 5555, listening: null });
    mkdirSync(join(r.dir, "proc/net"), { recursive: true });
    const head = "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n";
    writeFileSync(join(r.dir, "proc/net/tcp"), head + "   0: 00000000:15B3 00000000:0000 0A 00000000:00000000 00:00000000 00000000     0        0 1\n");
    assert.deepEqual(adbTcp(), { port: 5555, listening: true, all_interfaces: true });
    writeFileSync(join(r.dir, "proc/net/tcp"), head + "   0: 0100007F:15B3 00000000:0000 0A 00000000:00000000 00:00000000 00000000     0        0 1\n");
    assert.deepEqual(adbTcp(), { port: 5555, listening: true, all_interfaces: false });
    writeFileSync(join(r.dir, "proc/net/tcp"), head + "   0: 00000000:1F90 00000000:0000 0A 00000000:00000000 00:00000000 00000000     0        0 1\n");
    assert.deepEqual(adbTcp(), { port: 5555, listening: false, all_interfaces: false });
  });

  test("the doctor's reading of adbd's TCP port warns whenever it may be open", () => {
    assert.equal(adbTcpCheck({ port: 0, listening: false }).ok, true);
    assert.equal(adbTcpCheck({ port: 5555, listening: false }).ok, true);
    assert.equal(adbTcpCheck({ port: 5555, listening: true, all_interfaces: true }).ok, false);
    assert.equal(adbTcpCheck({ port: 5555, listening: null }).ok, false);
  });

  test("which peers are local: loopback, or a private address on a network the goggles are on", () => {
    const r = rig();
    const ok = (peer: string, ...ifs: string[]) => tgdJson<Reply & { allowed: boolean }>(r, "remote", "peer-ok", peer, ...ifs).allowed;
    assert.equal(ok("127.0.0.1"), true);
    assert.equal(ok("192.168.4.50", "192.168.4.1/24"), true);
    assert.equal(ok("192.168.5.50", "192.168.4.1/24"), false, "private, but another network");
    assert.equal(ok("192.168.4.50"), false, "no network up");
    assert.equal(ok("10.1.2.3", "10.0.0.5/8"), true);
    assert.equal(ok("172.16.9.9", "172.16.0.2/12"), true);
    assert.equal(ok("172.32.0.9", "172.32.0.2/16"), false, "172.32 is public space");
    assert.equal(ok("169.254.7.7", "169.254.1.1/16"), true);
    assert.equal(ok("8.8.8.8", "8.8.8.1/24"), false, "on-link but a public address");
    assert.equal(ok("203.0.113.9", "0.0.0.0/0"), false);
    assert.equal(ok("192.168.60.1", "192.168.4.1/24", "192.168.60.2/24"), true, "the USB networking subnet");
  });
});

describe("tgd remote: commands", () => {
  test("stdout and the exit code come back; stderr stays apart unless it is all there is", async () => {
    const r = rig();
    const p = pair(r);
    const dev = client(await serve(r), p);
    assert.deepEqual(await dev.sh("echo out; echo err >&2; exit 3"), { out: "out\n", code: 3 });
    assert.deepEqual(await dev.sh("echo only-err >&2; exit 1"), { out: "only-err\n", code: 1 });
    assert.deepEqual(await dev.sh("true"), { out: "", code: 0 });
    assert.deepEqual(await dev.sh("kill -9 $$"), { out: "", code: 137 });
    assert.equal((await dev.sh("nonexistent-command-xyz")).code, 127);
    assert.deepEqual(await dev.sh("echo ü ✓"), { out: "ü ✓\n", code: 0 });
  });

  test("the shell sees stdin closed, the test's environment and none of the listener's descriptors", async () => {
    const r = rig();
    const p = pair(r);
    const dev = client(await serve(r), p);
    assert.deepEqual(await dev.sh("cat; echo done"), { out: "done\n", code: 0 });
    assert.equal((await dev.sh('echo "$TG_ROOT"')).out.trim(), r.dir);
    const fds = (await dev.sh("ls /proc/self/fd")).out.split("\n").filter(Boolean).filter((x) => Number(x) > 2);
    assert.ok(fds.length <= 1, `open descriptors beyond stdio: ${fds}`);
  });

  test("output of several megabytes arrives whole", async () => {
    const r = rig();
    const p = pair(r);
    const dev = client(await serve(r), p);
    const res = await dev.sh("head -c 3000001 /dev/zero | tr '\\0' x; head -c 70000 /dev/zero | tr '\\0' y >&2");
    assert.equal(res.out.length, 3000001);
    assert.ok(/^x+$/.test(res.out));
  });

  test("a command that outlives its time limit is killed with everything it started", async () => {
    const r = rig();
    const p = pair(r);
    const dev = client(await serve(r), p, { execTimeoutMs: 400 });
    const res = await dev.sh('sleep 30 & echo $! > "$TG_ROOT/bg"; wait');
    assert.equal(res.code, 124);
    assert.match(res.out, /timed out/);
    const bg = Number(readFileSync(join(r.dir, "bg"), "utf8"));
    assert.equal(await until(() => !alive(bg), 3000), true, "the background sleep is gone");
  });

  test("a client that goes away takes its command with it", async () => {
    const r = rig();
    const p = pair(r);
    const dev = client(await serve(r), p);
    const ac = new AbortController();
    const running = dev.sh('echo $$ > "$TG_ROOT/shpid"; exec sleep 30', { signal: ac.signal });
    const pidFile = join(r.dir, "shpid");
    assert.equal(await until(() => existsSync(pidFile) && readFileSync(pidFile, "utf8").endsWith("\n"), 3000), true);
    const pid = Number(readFileSync(pidFile, "utf8"));
    ac.abort();
    await assert.rejects(running);
    assert.equal(await until(() => !alive(pid), 3000), true);
  });

  test("a command may leave a background process behind (a detached session) and still return", async () => {
    const r = rig();
    const p = pair(r);
    const dev = client(await serve(r), p);
    const res = await dev.sh('(sleep 1; echo late > "$TG_ROOT/late") >/dev/null 2>&1 & echo started');
    assert.deepEqual(res, { out: "started\n", code: 0 });
    assert.equal(await until(() => existsSync(join(r.dir, "late")), 4000), true, "the background process outlived the command");
  });

  test("push and pull round-trip every size around the chunk size, with the mode asked for", async () => {
    const r = rig();
    const p = pair(r);
    const dev = client(await serve(r), p);
    for (const n of [0, 1, 32767, 32768, 32769, 65536, 70000, 3_000_000]) {
      const data = randomBytes(n);
      await dev.push("/data/blob", data, 0o755);
      const f = join(r.dir, "data/blob");
      assert.equal(sha(readFileSync(f)), sha(data), `${n} bytes stored`);
      assert.equal(statSync(f).mode & 0o777, 0o755);
      assert.equal(sha(await dev.pull("/data/blob")), sha(data), `${n} bytes read back`);
    }
    assert.deepEqual(readdirSync(join(r.dir, "data")).filter((x) => x.includes(".tgr.")), [], "no temporary file is left");
  });

  test("a push replaces the file in one step and never follows a link at the destination", async () => {
    const r = rig();
    const p = pair(r);
    const dev = client(await serve(r), p);
    writeFileSync(join(r.dir, "data/victim"), "keep");
    spawnSync("ln", ["-s", join(r.dir, "data/victim"), join(r.dir, "data/link")]);
    await dev.push("/data/link", Buffer.from("new"));
    assert.equal(readFileSync(join(r.dir, "data/victim"), "utf8"), "keep");
    assert.equal(readFileSync(join(r.dir, "data/link"), "utf8"), "new");
  });

  test("a push never writes /system or /vendor, a relative path, a path with .. or into a missing directory", async () => {
    const r = rig();
    const p = pair(r);
    const dev = client(await serve(r), p);
    for (const [path, why] of [
      ["/system/bin/x", /\/system is never written/],
      ["/vendor/tinkerglass/x", /\/vendor is never written/],
      ["/vendor", /\/vendor is never written/],
      ["relative", /bad path/],
      ["/data/../vendor/x", /path has \.\./],
      ["/data/..", /path has \.\./],
      ["/data/missing-dir/x", /cannot create/],
      ["", /bad path/],
    ] as const)
      await assert.rejects(dev.push(path, Buffer.from("x")), why, path);
    assert.ok(!existsSync(join(r.dir, "vendor/tinkerglass")));
    assert.ok(!existsSync(join(r.dir, "system/bin/x")));
  });

  test("a pull names what went wrong: a missing file, a directory", async () => {
    const r = rig();
    const p = pair(r);
    const dev = client(await serve(r), p);
    await assert.rejects(dev.pull("/data/nope"), /cannot open \/data\/nope/);
    await assert.rejects(dev.pull("/data/vendor"), /not a regular file/);
  });
});

describe("tgd remote: who is let in", () => {
  test("a key the goggles do not know, a revoked key and a wrong key are all refused", async () => {
    const r = rig();
    const p = pair(r);
    const port = await serve(r);
    await client(port, p).ping();

    const stranger = { kid: randomBytes(8).toString("hex"), key: randomBytes(32).toString("hex") };
    await assert.rejects(client(port, stranger).ping(), /unknown to them|closed/);

    const wrong = { kid: p.kid, key: randomBytes(32).toString("hex") };
    await assert.rejects(client(port, wrong).ping(), /did not prove they hold the pairing key/);

    assert.equal(tgdJson(r, "remote", "revoke", p.kid).ok, true);
    await assert.rejects(client(port, p).ping(), /unknown to them|closed/);
  });

  test("a second host paired later is let in without restarting the listener", async () => {
    const r = rig();
    const a = pair(r, "a");
    const port = await serve(r);
    const b = pair(r, "b");
    await client(port, a).ping();
    await client(port, b).ping();
  });

  test("a record changed on the way, in either direction, ends the conversation", async () => {
    const r = rig();
    const p = pair(r);
    const port = await serve(r);
    const flipAt = (dir: "up" | "down", at: number) => {
      const seen = { up: 0, down: 0 };
      return (d: "up" | "down", chunk: Buffer): Buffer => {
        const start = seen[d];
        seen[d] += chunk.length;
        if (d !== dir || at < start || at >= start + chunk.length) return chunk;
        const out = Buffer.from(chunk);
        out[at - start] ^= 1;
        return out;
      };
    };
    await assert.rejects(client(await relay(port, flipAt("down", 70)), p).sh("echo hi"), /integrity check/);
    await assert.rejects(client(await relay(port, flipAt("up", 44 + 32 + 6)), p).sh("echo hi"));
    await assert.rejects(client(await relay(port, flipAt("down", 40)), p).ping(), /did not prove/);
  });

  test("a recorded session replayed to the listener gets no answer", async () => {
    const r = rig();
    const p = pair(r);
    const port = await serve(r);
    const recorded: Buffer[] = [];
    const tap = await relay(port, (dir, chunk) => { if (dir === "up") recorded.push(Buffer.from(chunk)); return chunk; });
    assert.deepEqual(await client(tap, p).sh("echo secret-ish"), { out: "secret-ish\n", code: 0 });
    const replay = await open(port);
    const got: Buffer[] = [];
    replay.on("data", (d) => got.push(d));
    for (const chunk of recorded) replay.write(chunk);
    assert.equal(await closedWithin(replay, 3000), true);
    assert.equal(Buffer.concat(got).length, 64, "only the handshake reply, nothing of the command's output");
  });

  test("garbage, a wrong greeting and a silent connection are dropped and the listener carries on", async () => {
    const r = rig();
    const p = pair(r);
    const port = await serve(r);
    const noise = await open(port);
    noise.write(randomBytes(300));
    assert.equal(await closedWithin(noise, 2000), true);
    const http = await open(port);
    http.write("GET / HTTP/1.1\r\nHost: x\r\n\r\nxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx");
    assert.equal(await closedWithin(http, 2000), true);
    const mute = await open(port);
    assert.equal(await closedWithin(mute, 3000), true, "no hello within the handshake time");
    const half = await open(port);
    half.write(Buffer.concat([Buffer.from("TGR1"), Buffer.from(p.kid, "hex"), randomBytes(10)]));
    assert.equal(await closedWithin(half, 3000), true, "a hello that never completes");
    await client(port, p).ping();
  });

  test("a client that authenticates and then says nothing is dropped after the request time", async () => {
    const r = rig();
    const p = pair(r);
    const port = await serve(r);
    const raw = await handshaken(port, p);
    assert.equal(await closedWithin(raw.sock, 4000), true);
    await client(port, p).ping();
  });

  test("requests that make no sense get an error or a closed connection, never a hang", async () => {
    const r = rig();
    const p = pair(r);
    const port = await serve(r);
    const unknown = await handshaken(port, p);
    unknown.send(0x7f);
    assert.match((await unknown.recv()).body.toString(), /unknown request/);
    const shortExec = await handshaken(port, p);
    shortExec.send(0x01, Buffer.from([0, 0]));
    assert.match((await shortExec.recv()).body.toString(), /short exec/);
    const nul = await handshaken(port, p);
    nul.send(0x01, Buffer.from([0, 0, 0, 0, 0x65, 0, 0x66]));
    assert.match((await nul.recv()).body.toString(), /NUL/);
    const shortPut = await handshaken(port, p);
    shortPut.send(0x02, Buffer.from([0, 0]));
    assert.match((await shortPut.recv()).body.toString(), /short put/);
    const lyingPut = await handshaken(port, p);
    lyingPut.send(0x02, Buffer.from([0, 0, 1, 0xa4, 0xff, 0xff, 0x2f]));
    assert.match((await lyingPut.recv()).body.toString(), /bad put/);
    const oversize = await handshaken(port, p);
    oversize.sock.write(Buffer.from([0x7f, 0xff, 0xff, 0xff]));
    assert.equal(await closedWithin(oversize.sock, 3000), true);
    const wrongOrder = await handshaken(port, p);
    wrongOrder.session.seal(0x04);
    wrongOrder.send(0x04);
    assert.equal(await closedWithin(wrongOrder.sock, 3000), true, "a record out of sequence fails its check");
    const dataFirst = await handshaken(port, p);
    dataFirst.send(0x10, Buffer.from("x"));
    assert.match((await dataFirst.recv()).body.toString(), /unknown request 0x10/);
    await client(port, p).ping();
  });

  test("only four conversations at once; the fifth is turned away, and service resumes when they end", async () => {
    const r = rig();
    const p = pair(r);
    const port = await serve(r);
    const idle: Socket[] = [];
    for (let i = 0; i < 4; i++) idle.push(await open(port));
    await sleep(100);
    const fifth = await open(port);
    assert.equal(await closedWithin(fifth, 1000), true);
    for (const s of idle) assert.equal(await closedWithin(s, 3000), true);
    await client(port, p).ping();
  });

  test("the listener keeps serving while an earlier command is still running", async () => {
    const r = rig();
    const p = pair(r);
    const port = await serve(r);
    const slow = client(port, p).sh("sleep 1; echo slow");
    await sleep(150);
    assert.deepEqual(await client(port, p).sh("echo fast"), { out: "fast\n", code: 0 });
    assert.deepEqual(await slow, { out: "slow\n", code: 0 });
  });

  test("stopping the listener while a command runs lets that command finish", async () => {
    const r = rig();
    const p = pair(r);
    const port = await serve(r);
    const done = join(r.dir, "done");
    const running = client(port, p).sh(`sleep 1; echo finished > ${done}`).catch(() => null);
    await sleep(200);
    assert.deepEqual(tgdJson(r, "remote", "off"), { ok: true, was_running: true });
    await running;
    assert.equal(await until(() => existsSync(done), 4000), true);
  });
});

describe("the client", () => {
  test("a public address is refused before anything is sent", async () => {
    const dev = new RemoteDevice({ host: "8.8.8.8", key: { kid: randomBytes(8), key: randomBytes(32) } });
    await assert.rejects(dev.ping(), /not a local network address/);
    await assert.rejects(new RemoteDevice({ host: "1.1.1.1", port: 80, key: { kid: randomBytes(8), key: randomBytes(32) } }).sh("id"), /not a local network address/);
  });

  test("a name is resolved, then checked like an address", async () => {
    const r = rig();
    const p = pair(r);
    const port = await serve(r);
    await new RemoteDevice({ host: "localhost", port, key: keyOf(asPairing(p)) }).ping();
  });

  test("nothing listening: a clear error, and reconnect gives up after its wait", async () => {
    const dead = await listenOn(0);
    const dev = new RemoteDevice({ host: "127.0.0.1", port: dead, key: { kid: randomBytes(8), key: randomBytes(32) } });
    await assert.rejects(dev.ping(), /ECONNREFUSED/);
    const t = Date.now();
    await assert.rejects(dev.reconnect(1500));
    assert.ok(Date.now() - t < 5000);
  });

  test("reconnect returns once the listener is back on its port", async () => {
    const r = rig();
    const p = pair(r);
    const port = await listenOn(0);
    await serve(r, port);
    const dev = client(port, p);
    tgdJson(r, "remote", "off");
    assert.equal(await until(() => !tgdJson<Status>(r, "remote", "status").running, 3000), true);
    await assert.rejects(dev.ping());
    const back = dev.reconnect(10_000);
    await sleep(1200);
    await serve(r, port);
    await back;
    assert.deepEqual(await dev.sh("echo again"), { out: "again\n", code: 0 });
  });
});

async function bundle(version: string) {
  const files = new Map<string, Uint8Array>();
  const entry = async (path: string, data: Uint8Array, label: FileEntry["label"], mode: FileEntry["mode"] = "0644") => {
    files.set(path, data);
    return { path, sha256: await sha256Hex(data), size: data.length, mode, label } satisfies FileEntry;
  };
  const txt = (s: string) => new TextEncoder().encode(s);
  const meta: BundleMeta = {
    schema: 1, name: "tinkerglass", version, sdk: 1,
    runtime: {
      files: [
        await entry("bin/tgd", new Uint8Array(readFileSync(TGD)), "exec", "0755"),
        await entry("lib/loader.so", txt("loader"), "lib"),
        await entry("boot.rc", txt("boot rc"), "file"),
      ],
    },
    mods: [
      {
        manifest: validateManifest({ schema: 2, id: "core.display", name: "Display", version, summary: "s", build: { preload: { src: ["d.c"] } } }),
        files: [await entry("core/display.so", txt("display " + version), "lib")],
      },
    ],
  };
  return readBundle(writeBundle(meta, files), "official");
}

describe("the host's install flow over the network transport", () => {
  test("a fresh install, a status and an update run through the listener and end healthy", async () => {
    const r = rig();
    const p = pair(r);
    const port = await serve(r);
    const remote = client(port, p);
    const dev = new FakeGoggles(r.dir, remote);
    dev.selinux = "Permissive";   // the USB connection that started the listener switched it
    const fw = firmwareInfo("01.00.1600");
    const res = await install(dev, await bundle("0.1.0"), { mods: [], bootStart: false }, { firmware: fw, target: "vendor", log: () => {} });
    assert.equal(res.ok, true, res.error);
    const s = await status(dev);
    assert.equal(s?.version, "0.1.0");
    assert.equal(s?.session.running, true);
    const up = await install(dev, await bundle("0.2.0"), { mods: [], bootStart: false }, { firmware: fw, target: "vendor", log: () => {} });
    assert.equal(up.ok, true, up.error);
    assert.equal((await status(dev))?.version, "0.2.0");
    assert.ok(dev.commands.length > 10, "the install ran its commands through the transport");
  });
});

describe("tg --host", () => {
  const MAIN = join(REPO, "host/cli/src/main.ts");

  function tg(r: Rig, host: string | undefined, ...args: string[]) {
    const env: NodeJS.ProcessEnv = { ...process.env, TG_CONFIG_DIR: r.cfg, TG_ROOT: r.dir };
    delete env.TG_HOST;
    delete env.ANDROID_SERIAL;
    if (host) env.TG_HOST = host;
    const run = spawnSync(process.execPath, [MAIN, ...args], { env, encoding: "utf8", timeout: 60000 });
    return { code: run.status, out: run.stdout, err: run.stderr };
  }

  async function wired() {
    const r = rig();
    const p = pair(r);
    const port = await serve(r);
    savePairing(asPairing(p), join(r.cfg, "remote.json"));
    return { r, p, port, host: `127.0.0.1:${port}` };
  }

  test("any command takes TG_HOST or --host: dev shell runs on the goggles and says its exit code", async () => {
    const { r, host } = await wired();
    const viaEnv = tg(r, host, "dev", "shell", "echo", "hello");
    assert.deepEqual([viaEnv.code, viaEnv.out.trim()], [0, "hello"]);
    const viaFlag = tg(r, undefined, "dev", "shell", "echo", "again", `--host=${host}`);
    assert.deepEqual([viaFlag.code, viaFlag.out.trim()], [0, "again"]);
    const failing = tg(r, host, "dev", "shell", "echo bad; exit 3");
    assert.equal(failing.code, 1);
    assert.match(failing.out, /bad\n\(exit 3\)/);
    const json = JSON.parse(tg(r, host, "dev", "shell", "echo j", "--json").out);
    assert.deepEqual([json.ok, json.code, json.out], [true, 0, "j\n"]);
  });

  test("the address that worked is remembered with the pairing; remote status reads the goggles over the network", async () => {
    const { r, p, port, host } = await wired();
    assert.equal(tg(r, host, "dev", "shell", "true").code, 0);
    assert.match(tg(r, undefined, "remote", "list").out, new RegExp(`goggles  ${p.kid}  last ${host.replaceAll(".", "\\.")}`));
    mkdirSync(join(r.dir, "vendor/tinkerglass/current/bin"), { recursive: true });
    copyFileSync(TGD, join(r.dir, "vendor/tinkerglass/current/bin/tgd"));
    const dev = new FakeGoggles(r.dir, client(port, p));
    const s = await remoteStatus(dev);
    assert.equal(s.running, true);
    assert.deepEqual(s.hosts.map((h) => h.kid), [p.kid]);
    assert.deepEqual(adbTcpCheck(s.adb_tcp), { ok: true, detail: "not configured (service.adb.tcp.port is unset)" });
  });

  test("a public address is refused without a connection, and --host with --serial is ambiguous", async () => {
    const { r } = await wired();
    const pub = tg(r, "8.8.8.8", "dev", "shell", "id");
    assert.equal(pub.code, 1);
    assert.match(pub.out, /not a local network address/);
    const both = tg(r, undefined, "status", "--host=192.168.4.1", "--serial=x");
    assert.equal(both.code, 1);
    assert.match(both.out, /different transports/);
    const bad = tg(r, undefined, "status", "--host=a/b");
    assert.match(bad.out, /expected an address or name/);
  });

  test("commands that are about USB say so instead of reaching for the network", async () => {
    const { r, host } = await wired();
    for (const [args, why] of [
      [["adb"], /over USB/],
      [["remote", "pair"], /over USB/],
      [["remote", "off"], /over USB/],
      [["remote", "on"], /over USB/],
      [["uninstall"], /over USB/],
      [["remote", "revoke", "x"], /over USB/],
      [["dev", "usb", "switch"], /over USB/],
      [["dev", "shell"], /needs USB/],
    ] as const) {
      const res = tg(r, host, ...args);
      assert.equal(res.code, 1, args.join(" "));
      assert.match(res.out, why, args.join(" "));
    }
  });

  test("without a pairing the error says how to get one; list and forget work without the goggles", () => {
    const r = rig();
    const none = tg(r, "127.0.0.1:1", "dev", "shell", "id");
    assert.equal(none.code, 1);
    assert.match(none.out, /no goggles are paired with this computer/);
    const p: Paired = { kid: randomBytes(8).toString("hex"), key: randomBytes(32).toString("hex") };
    savePairing(asPairing(p, "bench"), join(r.cfg, "remote.json"));
    assert.match(tg(r, undefined, "remote", "list").out, new RegExp(`bench  ${p.kid}`));
    assert.match(tg(r, undefined, "remote", "forget", "bench").out, /forgot bench/);
    assert.match(tg(r, undefined, "remote", "list").out, /nothing is paired/);
    assert.equal(tg(r, undefined, "remote", "forget", "bench").code, 1);
    assert.equal(statSync(join(r.cfg, "remote.json")).mode & 0o777, 0o600);
  });
});
