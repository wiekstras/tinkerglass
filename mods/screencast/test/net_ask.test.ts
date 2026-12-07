// The bridge's side of the network mod's CLI contract (bridge/net_ask.c), against the network program
// itself built for the host with its dry run (mods/network/test).
import assert from "node:assert/strict";
import { execFileSync, spawnSync } from "node:child_process";
import { existsSync, mkdirSync, mkdtempSync, readdirSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { setTimeout as sleep } from "node:timers/promises";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { linuxC } from "../../../host/testing.ts";
import manifest from "../mod.json" with { type: "json" };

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
  execFileSync("cc", [...flags, "-I", resolve(HERE, "../bridge"), "-o", ASK, resolve(HERE, "../bridge/net_ask.c"), resolve(HERE, "../bridge/cast_config.c"),
    join(HERE, "net_ask_driver.c")]);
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
  return { root, ask, conf: (text: string) => writeFileSync(env.TG_CONFIG_FILE, text) };
}

test("mode off: the bridge does not ask for the network", () => {
  const g = goggles("mode=off\n");
  assert.equal(g.ask("wanted"), "wanted=0");
  assert.equal(g.ask("up"), "rc=-1 err=mode is off: set Mode in the Network settings, or run `network up ap` or `network up join`");
});

const HOLDER = / holder=(\d+:\d+)$/;

test("the program runs with the network mod's run dir and config; up reports the link and its holder, changed only the first time", () => {
  const g = goggles("mode=ap\nssid=Goggles\n");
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

test("a refusal comes back as the network program's reason", () => {
  const g = goggles("mode=join\nssid=a\"b\n");
  assert.equal(g.ask("up"), "rc=-1 err=ssid cannot contain quotes, backslashes or control characters");
});

test("Screen Cast's own settings: #52's keys with mod.json's defaults; bad values fall back", () => {
  const g = goggles("mode=off\n");
  const d = manifest.config;
  assert.equal(g.ask("config"), `port=${d.port.default} discovery=${Number(d.discovery.default)} dport=${d.discovery_port.default} leave=0`);
  g.conf("port=7878\r\ndiscovery=0\ndiscovery_port=70000\nleave_up=off\n");
  assert.equal(g.ask("config"), "port=7878 discovery=0 dport=47801 leave=2");
  g.conf("leave_up=on\nleave_up=off\n");
  assert.match(g.ask("config"), /leave=1$/);
  assert.equal(d.leave_up.default, "auto");
});

test("signal: the link's JSON from `network signal`, the viewer's address as --peer; an error while the link is down", () => {
  const g = goggles("mode=ap\nssid=Goggles\n");
  const down = JSON.parse(g.ask("signal").replace(/^rc=0 /, ""));
  assert.equal(down.signal_error, "the link is down");
  g.ask("up");
  const up = JSON.parse(g.ask("signal", "192.168.4.50").replace(/^rc=0 /, ""));
  assert.deepEqual([up.link, up.mode], ["wifi", "ap"]);
  g.ask("down");
});

test("the link now, from the state file: the one up reported; after a mode change the new holder and address; none while down", async () => {
  const g = goggles("mode=ap\nssid=Home Net\npsk=hunter2hunter2\n");
  writeFileSync(join(g.root, "dry/wpa_cli"), "wpa_state=COMPLETED\n");
  assert.equal(g.ask("now"), "now=0");
  const up = g.ask("up");
  const holder = up.match(HOLDER)![1];
  assert.equal(g.ask("now"), `now=1 link=wifi mode=ap if=wlan0 ip=192.168.4.1 changed=0 holder=${holder}`);
  writeFileSync(join(g.root, "config/network.conf"), "mode=join\nssid=Home Net\npsk=hunter2hunter2\n");
  let now = "";
  for (let i = 0; i < 100 && !/mode=join/.test(now); i++) {
    await sleep(50);
    now = g.ask("now");
  }
  assert.match(now, /^now=1 link=wifi mode=join if=wlan0 ip=192\.168\.1\.50 changed=0 holder=\d+:\d+$/);
  assert.notEqual(now.match(HOLDER)![1], holder);
  g.ask("down");
  assert.equal(g.ask("now"), "now=0");
});

test("a state file whose holder is gone is no link", () => {
  const g = goggles("mode=ap\n");
  mkdirSync(join(g.root, "run/network"), { recursive: true });
  writeFileSync(join(g.root, "run/network/network.state"), "state=up\nlink=wifi\nmode=ap\npid=999999\nstart=5\ninterface=wlan0\naddress=192.168.4.1\n");
  assert.equal(g.ask("now"), "now=0");
  writeFileSync(join(g.root, "run/network/network.state"), `state=up\nlink=wifi\nmode=ap\npid=${process.pid}\nstart=5\ninterface=wlan0\naddress=192.168.4.1\n`);
  assert.equal(g.ask("now"), "now=0");
});
