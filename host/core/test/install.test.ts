// End-to-end install flow against fake goggles (host tgd + fake dji_glasses).
import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import { existsSync, mkdirSync, mkdtempSync, readdirSync, readFileSync, readlinkSync, rmSync, statSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { linuxC } from "../../testing.ts";
import { fileURLToPath } from "node:url";
import { buildHostTgd, fakeEnv, makeFakeRoot } from "../../../device/runtime/tgd/test/hostbuild.ts";
import { readBundle, sha256Hex, writeBundle, type BundleMeta, type FileEntry } from "../src/bundle.ts";
import { firmwareInfo } from "../src/contract.ts";
import { status, tgdOk } from "../src/tgd.ts";
import { install, reloadSession, setBootMode, startSession, uninstall } from "../src/install.ts";
import { isRunning, kv, sessionView } from "../src/session.ts";
import { validateManifest } from "../src/manifest.ts";
import { FakeGoggles } from "./fake.ts";
import { connected } from "../src/selinux.ts";

const { after, before, test } = linuxC;

const REPO = resolve(dirname(fileURLToPath(import.meta.url)), "../../..");
const TMP = mkdtempSync(join(tmpdir(), "install-"));
const TGD = join(TMP, "tgd");
const roots: string[] = [];
before(() => buildHostTgd(REPO, TGD));
after(() => {
  for (const r of roots) spawnSync(TGD, ["stop"], { env: fakeEnv(r) });
  rmSync(TMP, { recursive: true, force: true });
});

const fw = firmwareInfo("01.00.1600");
const quiet = () => {};

async function bundle(version: string) {
  const files = new Map<string, Uint8Array>();
  const entry = async (path: string, data: Uint8Array, label: FileEntry["label"], mode: FileEntry["mode"] = "0644") => {
    files.set(path, data);
    return { path, sha256: await sha256Hex(data), size: data.length, mode, label } satisfies FileEntry;
  };
  const txt = (s: string) => new TextEncoder().encode(s);
  const meta: BundleMeta = {
    schema: 2, name: "tinkerglass", version, sdk: 1,
    runtime: {
      files: [
        await entry("bin/tgd", new Uint8Array(readFileSync(TGD)), "exec", "0755"),   // the host build runs "on the device"
        await entry("lib/loader.so", txt("loader"), "lib"),
        await entry("boot.rc", txt("boot rc"), "file"),
      ],
    },
    mods: [
      {
        manifest: validateManifest({ schema: 2, id: "core.display", name: "Display", version, summary: "s", build: { preload: { src: ["d.c"] } } }),
        files: [await entry("core/display.so", txt("display " + version), "lib")],
      },
      {
        manifest: validateManifest({
          schema: 2, id: "background", name: "Background", version, summary: "s", default: true,
          build: { preload: { src: ["b.c"] } }, config: { enabled: { type: "bool", label: "on", default: true } },
        }),
        files: [await entry("mods/background/background.so", txt("bg " + version), "lib")],
      },
    ],
  };
  return readBundle(writeBundle(meta, files), "official");
}

/** Stock-booted fake goggles (enforcing), not yet connected. */
function stock() {
  const root = mkdtempSync(join(TMP, "root-"));
  makeFakeRoot(root);
  roots.push(root);
  return new FakeGoggles(root);
}

/** Connected as tg and the app connect (permissive from then on). */
async function goggles() {
  const dev = stock();
  await connected(dev);
  return dev;
}

test("fresh install: staged, committed, started, healthy; no config written (the schema has the defaults)", async () => {
  const dev = await goggles();
  const res = await install(dev, await bundle("0.1.0"), { mods: ["background"], bootStart: false }, { firmware: fw, target: "vendor", log: quiet });
  assert.equal(res.ok, true, res.error);
  const s = await status(dev);
  assert.equal(s?.version, "0.1.0");
  assert.equal(s?.session.running, true);
  assert.deepEqual(s?.mods?.map((m) => m.id), ["core.display", "background"]);
  assert.ok(!existsSync(join(dev.root, "data/vendor/tinkerglass/config/background.conf")));
  assert.deepEqual(readdirSync(join(dev.root, "data/vendor/tinkerglass/uploads")), []);
  assert.ok(!dev.commands.some((c) => /\/data\/local\/tmp|natartos/.test(c)), "nothing uses /data/local/tmp, no natartos lookup");
});

test("a second uploader cannot replace the first uploader's staged files", async () => {
  const one = await goggles(), two = new FakeGoggles(one.root);
  await connected(two);
  const firstPush = one.push.bind(one), opts = { firmware: fw, target: "vendor" as const, log: quiet };
  const plan = { mods: [], bootStart: false };
  const other = await bundle("0.2.0");
  two.push = async () => { throw Error("upload interrupted"); };
  one.push = async (...args) => {
    await firstPush(...args);
    one.push = firstPush;
    await assert.rejects(() => install(two, other, plan, opts), /upload interrupted/);
  };
  const res = await install(one, await bundle("0.1.0"), plan, opts);
  assert.equal(res.ok, true, res.error);
  assert.equal(res.status?.version, "0.1.0");
});

test("a real commit without an install ID never falls back to unguarded finish commands", async () => {
  const dev = await goggles(), shell = dev.sh.bind(dev);
  dev.sh = async (cmd) => {
    const r = await shell(cmd);
    return cmd.includes(" commit ") ? { ...r, out: r.out.replace(/"install_id":"[a-f0-9]+",/, "") } : r;
  };
  const res = await install(dev, await bundle("0.1.0"), { mods: [], bootStart: true }, { firmware: fw, target: "vendor", log: quiet });
  assert.equal(res.ok, false);
  assert.match(String(res.error), /did not return an install ID/);
  assert.ok(!dev.commands.some(c => / (start|settle|finalize|arm|revert|rollback)\b/.test(c)));
});

test("an older UI starting just before commit cannot pass the update health check", async () => {
  const dev = await goggles(), opts = { firmware: fw, target: "vendor" as const, log: quiet };
  const a = await install(dev, await bundle("0.1.0"), { mods: [], bootStart: false }, opts);
  await tgdOk(dev, "stop");
  const shell = dev.sh.bind(dev);
  dev.sh = async cmd => {
    if (cmd.includes(" commit ")) {
      dev.sh = shell;
      assert.equal((await startSession(dev, opts)).ok, true);
    }
    return shell(cmd);
  };
  const res = await install(dev, await bundle("0.2.0"), { mods: [], bootStart: true }, { ...opts, healthTimeoutMs: 1500 });
  assert.equal(res.ok, false);
  assert.equal(res.rolledBack, true);
  assert.equal(res.status?.dir, a.plan.dir);
  assert.equal(res.status?.armed, false);
});

test("abandoned first upload names its own stage for cleanup without removing another upload", async () => {
  const dev = await goggles(), lines: string[] = [];
  const shell = dev.sh.bind(dev);
  let file = "";
  const payload = await bundle("0.1.0");
  dev.push = async path => { file = path; dev.sh = async () => { throw Error("disconnected"); }; throw Error("disconnected"); };
  await assert.rejects(() => install(dev, payload, { mods: [], bootStart: false }, { firmware: fw, target: "vendor", log: s => lines.push(s) }), (e: Error) =>
    e.message.includes("disconnected") && e.message.includes(file.split("/files/")[0]));
  dev.sh = shell;
  const stage = file.split("/files/")[0];
  assert.ok(lines.some(s => s.includes(stage)), lines.join("\n"));
  const other = join(dev.root, dirname(stage), "another-upload"); mkdirSync(other);
  await uninstall(dev, true, s => lines.push(s));
  assert.ok(lines.some(s => s.includes("abandoned upload")));
  assert.ok(existsSync(other));
});

test("SELinux: switched once, when the connection opens; no operation probes or switches it again", async () => {
  const dev = await goggles();
  assert.equal(dev.firmware?.version, "01.00.1600");
  assert.equal(dev.selinux, "Permissive");
  assert.equal(dev.permissive, true);
  await connected(dev);
  assert.equal(dev.permissive, true, "a tinkerglass boot or a second connection: no switch");
  const n = dev.commands.length;
  const res = await install(dev, await bundle("0.1.0"), { mods: [], bootStart: false }, { firmware: fw, target: "ram", log: quiet });
  assert.equal(res.ok, true, res.error);
  assert.equal((await startSession(dev, { log: quiet })).ok, true);
  assert.deepEqual(dev.runconModes, ["Permissive", "Permissive"], "runcon only while permissive (install, start)");
  assert.equal(dev.commands.filter((c) => /busybox devmem/.test(c)).length, 1, "one switch, never back");
  assert.ok(!dev.commands.slice(n).some((c) => /getenforce|devmem/.test(c)), "operations assume permissive");
});

test("update with the old session stopped: previous version removed after health; config kept", async () => {
  const dev = await goggles();
  await install(dev, await bundle("0.1.0"), { mods: ["background"], bootStart: false }, { firmware: fw, target: "vendor", log: quiet });
  await tgdOk(dev, "stop");
  writeFileSync(join(dev.root, "data/vendor/tinkerglass/config/background.conf"), "enabled=0\n");
  const res = await install(dev, await bundle("0.2.0"), { mods: ["background"], bootStart: false }, { firmware: fw, target: "vendor", log: quiet });
  assert.equal(res.ok, true, res.error);
  const s = await status(dev);
  assert.equal(s?.version, "0.2.0");
  assert.deepEqual(s?.other_versions, []);
  assert.equal(readFileSync(join(dev.root, "data/vendor/tinkerglass/config/background.conf"), "utf8"), "enabled=0\n");
});

test("an update switches the running session to the new version, without the stock UI in between", async () => {
  const dev = await goggles();
  const first = await install(dev, await bundle("0.1.0"), { mods: ["background"], bootStart: false }, { firmware: fw, target: "vendor", log: quiet });
  const before = sessionView(await status(dev)).ui;
  const log = () => readFileSync(join(dev.root, "data/vendor/tinkerglass/log/tinkerglass.log"), "utf8");
  const stockStarts = () => (log().match(/starting the stock UI/g) ?? []).length;
  const n = stockStarts();
  const lines: string[] = [];
  const res = await install(dev, await bundle("0.2.0"), { mods: ["background"], bootStart: false }, { firmware: fw, target: "vendor", log: (s) => lines.push(s) });
  assert.equal(res.ok, true, res.error);
  assert.ok(lines.some((l) => /switching the running session/.test(l)), lines.join("\n"));
  assert.ok(!lines.some((l) => /stopping the running session/.test(l)));
  assert.match(log(), /switching to .*0\.2\.0/);
  assert.equal(stockStarts(), n, "the stock UI did not come back");
  const s = await status(dev);
  assert.equal(s?.version, "0.2.0");
  assert.ok(sessionView(s).ui !== before, "a new UI");
  assert.ok(kv(first.status?.session.info).tgd > 0);
  assert.equal(kv(s?.session.info).tgd, kv(first.status?.session.info).tgd, "the same supervisor still runs");
  assert.equal(s?.vendor_ro, true);
});

test("an update that never gets healthy is rolled back", async () => {
  const dev = await goggles();
  const first = await install(dev, await bundle("0.1.0"), { mods: [], bootStart: false }, { firmware: fw, target: "vendor", log: quiet });
  assert.equal(first.ok, true);
  writeFileSync(join(dev.root, "ui.mode"), "silent");
  const n = dev.commands.length;
  const res = await install(dev, await bundle("0.2.0"), { mods: [], bootStart: false }, { firmware: fw, target: "vendor", log: quiet, healthTimeoutMs: 15000 });
  assert.equal(res.ok, false);
  assert.equal(res.rolledBack, true);
  assert.equal(res.rollbackError, undefined);
  assert.equal(readlinkSync(join(dev.root, "vendor/tinkerglass/current")), first.plan.dir);
  const sent = dev.commands.slice(n);
  const revert = sent.findIndex((c) => / revert /.test(c));
  assert.ok(revert > 0 && !/ stop\b/.test(sent[revert - 1]), "tgd revert stops the session itself");
  assert.match(readFileSync(join(dev.root, "data/vendor/tinkerglass/state/last_crash"), "utf8"), /not healthy/);
});

test("a healthy update whose settle leaves /vendor writable fails, and nothing after it runs", async () => {
  const dev = await goggles();
  await install(dev, await bundle("0.1.0"), { mods: [], bootStart: false }, { firmware: fw, target: "vendor", log: quiet });
  const lines: string[] = [];
  const res = await install(dev, await bundle("0.2.0"), { mods: [], bootStart: false }, {
    firmware: fw, target: "vendor", log: (s) => lines.push(s),
    running: () => writeFileSync(join(dev.root, "mounts/ro-fail"), ""),
  });
  assert.equal(res.ok, false);
  assert.match(String(res.error), /not settled: .*NOT read-only/);
  assert.equal(res.suspect, undefined);
  assert.ok(!lines.some((l) => /boot start|is running and healthy/.test(l)), lines.join("\n"));
});

for (const arm of [true, false]) test(`healthy install reports failed ${arm ? "arm" : "disarm"} without rollback`, async () => {
  const dev = await goggles(), state = join(dev.root, "data/vendor/tinkerglass/state");
  const res = await install(dev, await bundle("0.1.0"), { mods: [], bootStart: arm }, {
    firmware: fw, target: "vendor", log: quiet,
    step: s => { if (s === "finish") {
      if (arm) writeFileSync(join(state, "disabled"), "on");
      else {
        assert.equal(spawnSync(TGD, ["arm"], { env: fakeEnv(dev.root) }).status, 0);
        rmSync(join(state, "armed"));
        mkdirSync(join(state, "armed"));
      }
    } },
  });
  assert.equal(res.ok, false);
  assert.match(String(res.error), arm ? /healthy.*kill switch/ : /healthy.*armed/);
  assert.equal(res.rolledBack, false);
  assert.equal(res.status?.session.running, true);
  if (!arm) assert.equal(res.status?.boot_trigger, false, "still remove the next boot's trigger");
});

test("a successful settle reply must confirm the requested boot setting", async () => {
  const dev = await goggles(), shell = dev.sh.bind(dev);
  dev.sh = cmd => cmd.includes(" settle ") ? Promise.resolve({ out: '{"ok":true,"boot":"off"}', code: 0 }) : shell(cmd);
  const res = await install(dev, await bundle("0.1.0"), { mods: [], bootStart: true }, { firmware: fw, target: "vendor", log: quiet });
  assert.equal(res.ok, false);
  assert.match(String(res.error), /healthy.*not confirmed/);
  assert.equal(res.rolledBack, false);
});

test("uninstall keeps settings; the version that ran stays inert on /vendor until a later boot", async () => {
  const dev = await goggles();
  await install(dev, await bundle("0.1.0"), { mods: ["background"], bootStart: false }, { firmware: fw, target: "vendor", log: quiet });
  writeFileSync(join(dev.root, "data/vendor/tinkerglass/config/background.conf"), "picture=Aurora\n");
  const lines: string[] = [];
  await uninstall(dev, false, (s) => lines.push(s));
  assert.ok(readdirSync(join(dev.root, "vendor/tinkerglass")).every((e) => e.startsWith(".retired-")));
  assert.match(lines.join("\n"), /1 version\(s\) stay on \/vendor without current or boot start/);
  assert.doesNotMatch(lines.join("\n"), /deletes them/);
  assert.ok(existsSync(join(dev.root, "data/vendor/tinkerglass/config/background.conf")));
  assert.equal(await status(dev), null);
});

test("a firmware without a boot trigger installs the rc but does not arm", async () => {
  const dev = await goggles();
  const lines: string[] = [];
  const unknown = firmwareInfo(null);
  assert.equal(unknown.bootStart, false);
  const res = await install(dev, await bundle("0.1.0"), { mods: [], bootStart: true }, { firmware: unknown, target: "vendor", log: (s) => lines.push(s) });
  assert.equal(res.ok, true, res.error);
  assert.ok(lines.some((l) => /no known boot trigger/.test(l)));
  assert.equal((await status(dev))?.boot_start_installed, true, "the rc is part of the version");
  assert.equal((await status(dev))?.armed, false);
});

test("install with --boot-start arms boot start and plants the trigger", async () => {
  const dev = await goggles();
  const res = await install(dev, await bundle("0.1.0"), { mods: [], bootStart: true }, { firmware: fw, target: "vendor", log: quiet });
  assert.equal(res.ok, true, res.error);
  const s = await status(dev);
  assert.equal(s?.armed, true);
  assert.equal(s?.boot_trigger, true);
  const tag = readFileSync(join(dev.root, "cache/upgrade_test/upgrade_info"), "utf8");
  assert.match(tag, /upgrade_tag:client_saved_cmd_size/);
});

test("start at power-on turned off during the final check: the install leaves it off", async () => {
  const dev = await goggles();
  let off = false;
  const res = await install(dev, await bundle("0.1.0"), { mods: [], bootStart: true }, {
    firmware: fw, target: "vendor", log: quiet,
    running: () => { off = true; },          // the early report: the check is still to come
    bootStartWanted: () => !off,
  });
  assert.equal(res.ok, true, res.error);
  const s = await status(dev);
  assert.equal(s?.armed, false);
  assert.equal(s?.boot_trigger, false);
});

test("tg boot never|off|on: the kill switch and boot start, no step in between opening more", async () => {
  const dev = await goggles();
  const res = await install(dev, await bundle("0.1.0"), { mods: [], bootStart: true }, { firmware: fw, target: "vendor", log: quiet });
  assert.equal(res.ok, true, res.error);
  const mode = async () => {
    const s = await status(dev);
    return { never: s?.disabled, armed: s?.armed, trigger: s?.boot_trigger, running: s?.session.running };
  };

  await setBootMode(dev, "never");
  assert.deepEqual(await mode(), { never: true, armed: true, trigger: true, running: false },
    "the session stops; the trigger stays for the next boot to prove the handoff (tgd boot then removes it)");
  const byHand = await startSession(dev, { log: quiet }).catch((e: Error) => ({ ok: false, error: e.message }));
  assert.equal(byHand.ok, false, "not even started by hand");
  assert.equal((await status(dev))?.session.running, false);

  await setBootMode(dev, "off");
  assert.deepEqual(await mode(), { never: false, armed: false, trigger: false, running: false });

  await setBootMode(dev, "never");
  await setBootMode(dev, "on");
  assert.deepEqual(await mode(), { never: false, armed: true, trigger: true, running: false });

  // arming that fails leaves the kill switch as it was
  await setBootMode(dev, "off");
  await setBootMode(dev, "never");
  rmSync(join(dev.root, "vendor/tinkerglass/boot.rc"));
  await assert.rejects(setBootMode(dev, "on"), /boot start is not installed/);
  assert.deepEqual(await mode(), { never: true, armed: false, trigger: false, running: false });
});

test("RAM try: tgd mounts it, nothing persistent on /vendor; data dirs get the contract mode", async () => {
  const dev = await goggles();
  mkdirSync(join(dev.root, "vendor/tinkerglass"));
  const res = await install(dev, await bundle("0.1.0"), { mods: ["background"], bootStart: false }, { firmware: fw, target: "ram", log: quiet });
  assert.equal(res.ok, true, res.error);
  const s = await status(dev);
  assert.equal(s?.ram, true);
  assert.equal(s?.tree, null);
  assert.ok(!existsSync(join(dev.root, "mounts/remount.log")), "/vendor never remounted");
  assert.equal((statSync(join(dev.root, "data/vendor/tinkerglass")).mode & 0o777).toString(8), "771");
  assert.ok(!dev.commands.some((c) => /mount -t tmpfs|mkdir -p '?\/vendor/.test(c)), "host code mounts nothing on /vendor");
  await uninstall(dev, false, quiet);
  assert.ok(!existsSync(join(dev.root, "mounts/vendor/tinkerglass.tmpfs")));
});

test("RAM try over an installed version does not remount vendor or change boot start", async () => {
  const dev = await goggles();
  const first = await install(dev, await bundle("0.1.0"), { mods: ["background"], bootStart: true }, { firmware: fw, target: "vendor", log: quiet });
  assert.equal(first.ok, true, first.error);
  const before = await status(dev);
  const remounts = readFileSync(join(dev.root, "mounts/remount.log"), "utf8");
  const result = await install(dev, await bundle("0.2.0"), { mods: ["background"], bootStart: false }, { firmware: fw, target: "ram", log: quiet });
  assert.equal(result.ok, true, result.error);
  const after = await status(dev);
  assert.equal(after?.ram, true);
  assert.equal(after?.version, "0.2.0");
  assert.equal(after?.armed, before?.armed);
  assert.equal(after?.boot_trigger, before?.boot_trigger);
  assert.equal(readFileSync(join(dev.root, "mounts/remount.log"), "utf8"), remounts);
});

test("natartos files: a RAM try leaves them, a real install removes them", async () => {
  const dev = await goggles();
  mkdirSync(join(dev.root, "vendor/natartos"), { recursive: true });
  writeFileSync(join(dev.root, "vendor/natartos/manifest.json"), '{"natartos_version": "v0.1.0-test", "x": 1}');
  const ram = await install(dev, await bundle("0.1.0"), { mods: [], bootStart: false }, { firmware: fw, target: "ram", log: quiet, replaceNatartos: true });
  assert.equal(ram.ok, true, ram.error);
  assert.ok(existsSync(join(dev.root, "vendor/natartos")), "RAM try keeps them");
  const real = await install(dev, await bundle("0.2.0"), { mods: [], bootStart: false }, { firmware: fw, target: "vendor", log: quiet, replaceNatartos: true });
  assert.equal(real.ok, true, real.error);
  assert.ok(!existsSync(join(dev.root, "vendor/natartos")), "real install removes them");
  assert.equal((await status(dev))?.ram, false);
});

test("natartos-era leftovers in /data go with a real install, also without /vendor/natartos", async () => {
  const dev = await goggles();
  const tmp = join(dev.root, "data/local/tmp");
  mkdirSync(join(tmp, "eyepiece"), { recursive: true });
  for (const f of ["eyepiece/eyepiece_bridge", "eyepiece.lock", "eyepiece.log", "eyepiece.log.1", "fb_shared", "other.txt"])
    writeFileSync(join(tmp, f), "x");
  const ram = await install(dev, await bundle("0.1.0"), { mods: [], bootStart: false }, { firmware: fw, target: "ram", log: quiet, replaceNatartos: true });
  assert.equal(ram.ok, true, ram.error);
  assert.ok(existsSync(join(tmp, "eyepiece")), "RAM try keeps them");
  const real = await install(dev, await bundle("0.2.0"), { mods: [], bootStart: false }, { firmware: fw, target: "vendor", log: quiet, replaceNatartos: true });
  assert.equal(real.ok, true, real.error);
  for (const f of ["eyepiece", "eyepiece.lock", "eyepiece.log", "eyepiece.log.1", "fb_shared"])
    assert.ok(!existsSync(join(tmp, f)), `${f} removed`);
  assert.ok(existsSync(join(tmp, "other.txt")), "anything else stays");
});

test("without the natartos migration an install leaves natartos and its leftovers alone", async () => {
  const dev = await goggles();
  mkdirSync(join(dev.root, "vendor/natartos"), { recursive: true });
  mkdirSync(join(dev.root, "data/local/tmp/eyepiece"), { recursive: true });
  const real = await install(dev, await bundle("0.1.0"), { mods: [], bootStart: false }, { firmware: fw, target: "vendor", log: quiet });
  assert.equal(real.ok, true, real.error);
  assert.ok(existsSync(join(dev.root, "vendor/natartos")) && existsSync(join(dev.root, "data/local/tmp/eyepiece")));
  assert.ok(!dev.commands.some((c) => /natartos|\/data\/local\/tmp/.test(c)), "not even looked for");
});

test("the mods count as running at the loader's early report; finalize still waits for tgd's check", async () => {
  const dev = await goggles();
  await install(dev, await bundle("0.1.0"), { mods: [], bootStart: false }, { firmware: fw, target: "vendor", log: quiet });
  let at = -1;
  const n = dev.commands.length;
  const phases: string[] = [];
  const res = await install(dev, await bundle("0.2.0"), { mods: [], bootStart: false }, {
    firmware: fw, target: "vendor", log: quiet,
    running: (s) => { at = dev.commands.length; assert.ok(isRunning(s)); },
    session: (p) => phases.push(p.phase),
  });
  assert.equal(res.ok, true, res.error);
  assert.ok(at > 0, "running was reported");
  assert.ok(!dev.commands.slice(n, at).some((c) => / settle /.test(c)), "nothing settled before the report");
  assert.ok(dev.commands.slice(at).some((c) => / settle /.test(c)), "settled afterwards");
  assert.equal(phases.at(-1), "healthy");
});

test("a start that looks fine early but never gets healthy is still rolled back", async () => {
  const dev = await goggles();
  const first = await install(dev, await bundle("0.1.0"), { mods: [], bootStart: false }, { firmware: fw, target: "vendor", log: quiet });
  writeFileSync(join(dev.root, "ui.mode"), "late-crash");
  let early = false;
  const res = await install(dev, await bundle("0.2.0"), { mods: [], bootStart: false }, {
    firmware: fw, target: "vendor", log: quiet, healthTimeoutMs: 15000, running: () => { early = true; },
  });
  assert.equal(early, true, "the early report was seen");
  assert.equal(res.ok, false);
  assert.equal(res.rolledBack, true);
  assert.equal(readlinkSync(join(dev.root, "vendor/tinkerglass/current")), first.plan.dir);
});

test("settings: a running session reloads its UI, without the stock UI in between", async () => {
  const dev = await goggles();
  await install(dev, await bundle("0.1.0"), { mods: ["background"], bootStart: false }, { firmware: fw, target: "vendor", log: quiet });
  const before = sessionView(await status(dev)).ui;
  const stockStarts = () => (readFileSync(join(dev.root, "data/vendor/tinkerglass/log/tinkerglass.log"), "utf8").match(/starting the stock UI/g) ?? []).length;
  const n = stockStarts();
  const r = await reloadSession(dev, { log: quiet });
  assert.equal(r.ok, true);
  const after = sessionView(r.status);
  assert.ok(after.ui && after.ui !== before, "a new UI");
  assert.equal(stockStarts(), n, "the stock UI did not come back");
});

test("SELinux stays enforcing (no known address): the connection opens, status works, what needs permissive refuses", async () => {
  const dev = stock();
  dev.switchable = false;
  await connected(dev);   // polls the mode for ~6 s before giving up, as on the goggles
  assert.equal(dev.permissive, false);
  assert.equal(dev.selinux, "Enforcing");
  assert.equal(await status(dev), null, "status works: nothing installed");
  const why = /SELinux stays enforcing: firmware 01\.00\.1600 has no known selinux_state address; status, logs and the shell work, installing and starting the mods don't$/;
  await assert.rejects(install(dev, await bundle("0.1.0"), { mods: [], bootStart: false }, { firmware: fw, target: "ram", log: quiet }), why);
  await assert.rejects(startSession(dev, { log: quiet }), why);
  await assert.rejects(reloadSession(dev, { log: quiet }), why);
  await assert.rejects(setBootMode(dev, "on"), why);
  await assert.rejects(uninstall(dev, false, quiet), why);
  assert.deepEqual(dev.runconModes, [], "no runcon");
  assert.ok(!dev.commands.some((c) => /\bcommit\b|tgd (arm|disarm|safe|uninstall)/.test(c)), "no commit, no boot start change");
  // the kill switch is only a state file: tried, not refused (here tgd fails: nothing installed)
  await assert.rejects(setBootMode(dev, "never"), (e: Error) => !why.test(e.message));
  assert.ok(dev.commands.some((c) => /safe on/.test(c)));
});

test("a reconnect that did not finish leaves the SELinux mode unknown: refused as unknown", async () => {
  const dev = stock();
  dev.permissive = false;   // what a transport sets before connected() runs again
  await assert.rejects(startSession(dev, { log: quiet }), /the SELinux mode is not known/);
  assert.deepEqual(dev.runconModes, [], "no runcon");
});
