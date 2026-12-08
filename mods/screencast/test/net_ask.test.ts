// The bridge's side of the network mod's CLI contract (bridge/net_ask.c), against the network program
// itself built for the host with its dry run (mods/network/test).
import assert from "node:assert/strict";
import { execFileSync, spawnSync } from "node:child_process";
import { existsSync, mkdirSync, mkdtempSync, readdirSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { linuxC } from "../../../host/testing.ts";

const { after, before, test } = linuxC;

const HERE = dirname(fileURLToPath(import.meta.url));
const SDK = resolve(HERE, "../../../device/sdk");
const NET = resolve(HERE, "../../network/src");
const TMP = mkdtempSync(join(tmpdir(), "net-ask-"));
const ASK = join(TMP, "ask");
const PROGRAM = join(TMP, "network");

before(() => {
  const flags = ["-O1", "-Wall", "-Wextra", "-Werror", "-std=gnu11", "-I", SDK];
  execFileSync("cc", [...flags, "-DTG_WIFI_HOST_TEST", "-I", NET, "-o", PROGRAM, ...readdirSync(NET).filter((f) => f.endsWith(".c")).map((f) => join(NET, f))]);
  execFileSync("cc", [...flags, "-I", resolve(HERE, "../bridge"), "-Wl,--wrap=kill,--wrap=waitpid", "-o", ASK, resolve(HERE, "../bridge/net_ask.c"), join(HERE, "net_ask_driver.c")]);
});
after(() => rmSync(TMP, { recursive: true, force: true }));

let seq = 0;
function goggles(networkConf: string) {
  const root = join(TMP, `g${seq++}`);
  mkdirSync(join(root, "sys/class/net/wlan0/phy80211"), { recursive: true });
  mkdirSync(join(root, "dry"), { recursive: true });
  writeFileSync(join(root, "dry/hostapd_cli"), "state=ENABLED\n");
  mkdirSync(join(root, "run/screencast"), { recursive: true });
  mkdirSync(join(root, "config"), { recursive: true });
  writeFileSync(join(root, "config/network.conf"), networkConf);
  // the bridge's own environment, as tgd sets it for Screen Cast
  const env = {
    PATH: process.env.PATH, TG_NETWORK_BIN: PROGRAM, TG_RUN_ROOT: join(root, "run"), TG_RUN_DIR: join(root, "run/screencast"),
    TG_CONFIG_FILE: join(root, "config/screencast.conf"), TG_MOD_ID: "screencast", TG_WIFI_ROOT: root, TG_WIFI_DRY_RUN: join(root, "commands.log"),
  };
  const ask = (...what: string[]) => {
    const r = spawnSync(ASK, what, { env, timeout: 20000 });
    assert.equal(r.status, 0, r.stderr.toString());
    return r.stdout.toString().trim();
  };
  return { root, ask, env };
}

test("mode off: the bridge does not ask for the network", () => {
  const g = goggles("mode=off\n");
  assert.equal(g.ask("wanted"), "wanted=0");
  assert.equal(g.ask("up"), "rc=-1 err=mode is off: set Mode in the Network settings, or run `network up ap` or `network up join`");
});

const HOLDER = / holder=(\d+:\d+)$/;

test("the program runs with the network mod's run dir and config; up reports the link and its holder, changed only the first time", () => {
  const g = goggles("mode=ap\nap_ssid=Goggles\n");
  assert.equal(g.ask("wanted"), "wanted=1");
  const first = g.ask("up");
  assert.match(first, /^rc=0 link=wifi mode=ap if=wlan0 ip=192\.168\.4\.1 changed=1 holder=\d+:\d+$/);
  assert.ok(existsSync(join(g.root, "run/network/network.state")));
  assert.ok(existsSync(join(g.root, "run/network/hostapd.conf")));
  assert.ok(!existsSync(join(g.root, "run/screencast/hostapd.conf")));
  const again = g.ask("up");
  assert.match(again, /^rc=0 link=wifi mode=ap if=wlan0 ip=192\.168\.4\.1 changed=0 holder=\d+:\d+$/);
  assert.equal(again.match(HOLDER)![1], first.match(HOLDER)![1]);
  assert.equal(g.ask("release", first.match(HOLDER)![1]), "release=1");
  assert.ok(!existsSync(join(g.root, "run/network/network.state")));
});

test("release takes down only the link this bridge brought up, not one brought up since", () => {
  const g = goggles("mode=ap\n");
  const mine = g.ask("up").match(HOLDER)![1];
  // the link goes down and someone else brings up a replacement while the bridge runs
  assert.equal(g.ask("release", mine), "release=1");
  const theirs = g.ask("up").match(HOLDER)![1];
  assert.notEqual(theirs, mine);
  const state = readFileSync(join(g.root, "run/network/network.state"), "utf8");
  assert.equal(g.ask("release", mine), "release=0");
  assert.equal(readFileSync(join(g.root, "run/network/network.state"), "utf8"), state);
  assert.equal(g.ask("release", theirs), "release=1");
  assert.ok(!existsSync(join(g.root, "run/network/network.state")));
  assert.equal(g.ask("release", theirs), "release=0");
});

test("held: only while the holder this bridge got still has the link up", () => {
  const g = goggles("mode=ap\n");
  const mine = g.ask("up").match(HOLDER)![1];
  assert.equal(g.ask("held", mine), "held=1");
  assert.equal(g.ask("held", "1:2"), "held=0");
  assert.equal(g.ask("release", mine), "release=1");
  assert.equal(g.ask("held", mine), "held=0");
  const theirs = g.ask("up").match(HOLDER)![1];
  assert.equal(g.ask("held", mine), "held=0");
  assert.equal(g.ask("release", theirs), "release=1");
});

test("a probe that cannot be started is never signalled or waited for as pid -1", () => {
  const g = goggles("mode=ap\n");
  assert.equal(g.ask("spawnfail"), "start=-1 reaped=1 bad_calls=0");
});

test("a status that does not answer loses the grant at its bound, and its process is reaped without waiting for it", () => {
  const g = goggles("mode=ap\n");
  const hang = join(g.root, "hang");
  writeFileSync(hang, "#!/bin/sh\nexec sleep 30\n", { mode: 0o700 });
  g.env.TG_NETWORK_BIN = hang;
  assert.equal(g.ask("stuck"), "held=0 took_ok=1 pid_kept=1 reaped_while_stuck=0 reaped_after=1 bad_calls=0");
});

test("a network up that survives SIGKILL is given up on at the bound, not waited for", () => {
  const g = goggles("mode=ap\n");
  const hang = join(g.root, "hang-up");
  writeFileSync(hang, "#!/bin/sh\ntrap '' TERM\nexec sleep 30\n", { mode: 0o700 });
  g.env.TG_NETWORK_BIN = hang;
  assert.equal(g.ask("upstuck"), "rc=-1 err=cancelled took_ok=1 bad_calls=0");
});

test("a status that exits at once fails the stuck-probe test cleanly: nothing is signalled, no pid is left to clean up", () => {
  const g = goggles("mode=ap\n");
  const quick = join(g.root, "quick");
  writeFileSync(quick, "#!/bin/sh\nexit 0\n", { mode: 0o700 });
  g.env.TG_NETWORK_BIN = quick;
  assert.equal(g.ask("stuck"), "held=0 took_ok=0 pid_kept=0 reaped_while_stuck=1 reaped_after=1 bad_calls=0");
});

test("a link that is stopping does not count as wanted when the mode is off", () => {
  const g = goggles("mode=ap\n");
  const holder = g.ask("up").match(HOLDER)![1];
  const state = join(g.root, "run/network/network.state");
  writeFileSync(state, readFileSync(state, "utf8").replace("state=up", "state=stopping"));
  writeFileSync(join(g.root, "config/network.conf"), "mode=off\n");
  assert.equal(g.ask("wanted"), "wanted=0");
  assert.equal(g.ask("held", holder), "held=0");
  writeFileSync(state, readFileSync(state, "utf8").replace("state=stopping", "state=up"));
  assert.equal(g.ask("wanted"), "wanted=1");
  assert.equal(g.ask("release", holder), "release=1");
});

test("a refusal comes back as the network program's reason", () => {
  const g = goggles("mode=join\nssid=a\"b\n");
  assert.equal(g.ask("up"), "rc=-1 err=ssid cannot contain quotes, backslashes or control characters");
});

test("cancellation never starts a fresh up, and releases only a link acquired as up returned", () => {
  const g = goggles("mode=ap\n");
  const bin = join(g.root, "network-script"), log = join(g.root, "calls");
  writeFileSync(bin, `#!/bin/sh
echo "$*" >> "$LOG"
if [ "$1" = up ]; then
  trap '' TERM
  printf 'interface=wlan0\\naddress=127.0.0.1\\npid=22\\nstart=33\\nchanged=%s\\n' "$CHANGED"
  kill -TERM "$PPID"
else echo changed=1; fi
`, { mode: 0o700 });
  const ask = (changed: string, ...args: string[]) => execFileSync(ASK, ["up", ...args], {
    env: { ...g.env, TG_NETWORK_BIN: bin, LOG: log, CHANGED: changed }, encoding: "utf8", timeout: 5000,
  }).trim();
  assert.equal(ask("1", "cancelled"), "rc=-1 err=cancelled");
  assert.ok(!existsSync(log));
  assert.equal(ask("1"), "rc=-1 err=cancelled");
  assert.equal(ask("0"), "rc=-1 err=cancelled");
  assert.equal(readFileSync(log, "utf8"), "up\ndown --holder=22:33\nup\n");
});
