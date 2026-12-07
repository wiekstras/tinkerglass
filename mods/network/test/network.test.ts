import assert from "node:assert/strict";
import { execFileSync, spawn, spawnSync } from "node:child_process";
import { once } from "node:events";
import { existsSync, mkdirSync, mkdtempSync, readdirSync, readFileSync, rmSync, statSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { setTimeout as sleep } from "node:timers/promises";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { linuxC } from "../../../host/testing.ts";
import manifest from "../mod.json" with { type: "json" };

const { after, before, test } = linuxC;

const HERE = dirname(fileURLToPath(import.meta.url));
const SRC = resolve(HERE, "../src");
const SDK = resolve(HERE, "../../../device/sdk");
const TMP = mkdtempSync(join(tmpdir(), "network-"));
const BIN = join(TMP, "wifi_driver");
// the holder is found by its comm, the program's name
const CLI = join(TMP, "network");
const PAGE = join(TMP, "page", "network");
const REPO = resolve(HERE, "../../..");

before(() => {
  const flags = ["-O1", "-Wall", "-Wextra", "-Werror", "-std=gnu11", "-DTG_WIFI_HOST_TEST", "-I", SDK, "-I", SRC];
  const units = readdirSync(SRC).filter((f) => f.endsWith(".c")).map((f) => join(SRC, f));
  execFileSync("cc", [...flags, "-o", BIN, ...units.filter((f) => !f.endsWith("net_main.c")), join(HERE, "wifi_driver.c")]);
  execFileSync("cc", [...flags, "-o", CLI, ...units]);
  mkdirSync(dirname(PAGE));
  execFileSync("cc", [...flags, "-DTG_HOST", "-Wno-unused-parameter", "-Wno-format-truncation", "-I", join(REPO, "device/runtime/common"), "-I", join(REPO, "device/lib/ui"),
    "-o", PAGE, ...units, resolve(HERE, "../page/net_page.c"), ...["ui.c", "draw.c"].map((f) => join(REPO, "device/lib/ui", f)), join(REPO, "device/runtime/common/tgc.c"),
    "-lm", "-lpthread"]);
});
after(() => rmSync(TMP, { recursive: true, force: true }));

/** a process of ours in the fake /proc: its name, start time (field 22 of stat) and config on the command line */
interface Proc { comm: string; start: number; conf?: boolean }

interface Env { root: string; run: string; log: string; conf: string }

let seq = 0;
function fakeRoot(opts: { iface?: boolean; conf?: string; procs?: Record<string, string | Proc>; pidfiles?: Record<string, string>; boardIni?: boolean } = {}): Env {
  const root = join(TMP, `r${seq++}`);
  const run = join(root, "run");
  mkdirSync(run, { recursive: true });
  if (opts.iface !== false) mkdirSync(join(root, "sys/class/net/wlan0/phy80211"), { recursive: true });
  mkdirSync(join(root, "sys/class/net/rndis0"), { recursive: true });
  mkdirSync(join(root, "vendor/firmware"), { recursive: true });
  mkdirSync(join(root, "dry"), { recursive: true });
  writeFileSync(join(root, "dry/hostapd_cli"), "state=ENABLED\n");
  writeFileSync(join(root, "dry/wpa_cli"), "wpa_state=COMPLETED\n");
  writeFileSync(join(root, "vendor/firmware/wifi_board_ww.ini"), "world\n");
  if (opts.boardIni) {
    mkdirSync(join(root, "data/misc/wifi"), { recursive: true });
    writeFileSync(join(root, "data/misc/wifi/wifi_board_config.ini"), "dji\n");
  }
  for (const [pid, p] of Object.entries(opts.procs ?? {})) {
    const proc: Proc = typeof p === "string" ? { comm: p, start: 4242 } : p;
    mkdirSync(join(root, "proc", pid), { recursive: true });
    writeFileSync(join(root, "proc", pid, "comm"), proc.comm + "\n");
    // comm in parentheses may hold spaces and parentheses: fields after the last ")" count
    const rest = Array.from({ length: 18 }, (_, i) => (i === 17 ? String(proc.start) : "0")).join(" ");
    writeFileSync(join(root, "proc", pid, "stat"), `${pid} (${proc.comm} (x) y) S 1 ${rest}\n`);
    const args = proc.conf ? ["-B", join(run, `${proc.comm}.conf`)] : ["-B", "/data/misc/wifi/other.conf"];
    writeFileSync(join(root, "proc", pid, "cmdline"), [`/system/bin/${proc.comm}`, ...args].join("\0") + "\0");
  }
  for (const [name, pid] of Object.entries(opts.pidfiles ?? {})) writeFileSync(join(run, name), pid + "\n");
  const conf = join(root, "network.conf");
  if (opts.conf !== undefined) writeFileSync(conf, opts.conf);
  return { root, run, log: join(root, "commands.log"), conf };
}

const envOf = (e: Env) => ({ PATH: process.env.PATH, TG_WIFI_ROOT: e.root, TG_RUN_DIR: e.run, TG_WIFI_DRY_RUN: e.log, TG_CONFIG_FILE: e.conf });

function drive(e: Env, ...args: string[]): string[] {
  return driveEnv(e, {}, ...args);
}

function driveEnv(e: Env, env: Record<string, string>, ...args: string[]): string[] {
  const r = spawnSync(BIN, args, { env: { ...envOf(e), ...env }, timeout: 20000 });
  assert.equal(r.status, 0, r.stderr.toString());
  return r.stdout.toString().trim().split("\n");
}

const statModeOf = (p: string) => statSync(p).mode & 0o777;
const commands = (e: Env) => (existsSync(e.log) ? readFileSync(e.log, "utf8").replaceAll(e.root, "<root>").trim().split("\n") : []);
const file = (e: Env, name: string) => readFileSync(join(e.run, name), "utf8");

test("config: defaults (mod.json's) without a file; valid values; bad ones fall back; first duplicate wins", () => {
  const d = Object.fromEntries(Object.entries(manifest.config).map(([k, f]) => [k, f.default]));
  const defaults = `mode=0 ssid=${d.ssid} psk=${d.psk} channel=${d.channel} band=${d.band} country=${d.country}`;
  assert.deepEqual([d.mode, d.channel, d.channel_5g, d.band, d.country], ["off", 6, "off", "auto", ""]);
  assert.deepEqual(drive(fakeRoot(), "config"), [defaults]);
  const e = fakeRoot({ conf: "mode=join\nssid=My Home\npsk=\nchannel=20\nssid=other\nband=5low\ncountry=DE\n" });
  assert.deepEqual(drive(e, "config"), ["mode=2 ssid=My Home psk= channel=13 band=5low country=DE"]);
  const f = fakeRoot({ conf: "mode=bogus\nchannel=x\nmode=ap\r\nband=5.8\ncountry=de\n" });
  assert.deepEqual(drive(f, "config"), [defaults]);
});

test("config: channel_5g 36 to 48 replaces channel; off or anything else keeps it", () => {
  const conf = (c5: string) => drive(fakeRoot({ conf: `channel=11\nchannel_5g=${c5}\n` }), "config")[0];
  for (const c5 of ["36", "40", "44", "48"]) assert.match(conf(c5), new RegExp(` channel=${c5} `), c5);
  for (const c5 of ["off", "52", "149", "6", "x", ""]) assert.match(conf(c5), / channel=11 /, c5);
});

test("config: the program takes exactly mod.json's hotspot channels and bands", () => {
  const e = fakeRoot();
  const { channel, channel_5g, band } = manifest.config;
  for (let ch = channel.min; ch <= channel.max; ch++) assert.match(drive(e, "cfg", "1", "net", "secret123", String(ch), "auto", "US")[0], /^rc=0 /, String(ch));
  for (const ch of channel_5g.options.filter((o) => o !== "off")) assert.match(drive(e, "cfg", "1", "net", "secret123", ch, "auto", "US")[0], /^rc=0 /, ch);
  for (const b of band.options) assert.match(drive(fakeRoot({ conf: `band=${b}\n` }), "config")[0], new RegExp(` band=${b} `));
});

test("AP: hostapd and dnsmasq configs, and the commands in order", () => {
  const e = fakeRoot({ conf: "mode=ap\nap_ssid=Goggles 5\nap_psk=secret123\nssid=home\npsk=joinpass1\nchannel=11\n" });
  assert.deepEqual(drive(e, "up"), ["rc=0 wlan0", "ip=192.168.4.1"]);
  assert.equal(file(e, "hostapd.conf"),
    `interface=wlan0\ndriver=nl80211\nctrl_interface=${e.run}/sockets\nssid=Goggles 5\nhw_mode=g\nchannel=11\n` +
    "ieee80211n=1\nwmm_enabled=1\nauth_algs=1\nwpa=2\nwpa_key_mgmt=WPA-PSK\nrsn_pairwise=CCMP\nwpa_passphrase=secret123\n");
  assert.ok(existsSync(join(e.run, "sockets")) && !existsSync(join(e.root, "data/misc/wifi/sockets")), "DJI's socket directory is left alone");
  assert.equal(file(e, "dnsmasq.conf"),
    "interface=wlan0\nbind-interfaces\nport=0\nuser=root\ndhcp-authoritative\nno-resolv\nno-hosts\n" +
    "dhcp-range=192.168.4.50,192.168.4.150,255.255.255.0,12h\ndhcp-option=3\ndhcp-option=6\n" +
    `dhcp-leasefile=${e.run}/dnsmasq.leases\npid-file=${e.run}/dnsmasq.pid\n`);
  assert.equal(statModeOf(join(e.run, "hostapd.conf")), 0o600);
  assert.deepEqual(commands(e), [
    "/system/bin/ip addr flush dev wlan0",
    `/system/bin/hostapd -B <root>/run/hostapd.conf`,
    "/system/bin/hostapd_cli -p <root>/run/sockets -s <root>/run/sockets -i wlan0 status",
    "/system/bin/ip addr flush dev wlan0",
    "/system/bin/ip addr add 192.168.4.1/24 dev wlan0",
    "/system/bin/ip link set wlan0 up",
    `/system/bin/dnsmasq -C <root>/run/dnsmasq.conf`,
  ]);
});

test("AP: an empty psk is an open network", () => {
  const e = fakeRoot({ conf: "mode=ap\nap_psk=\n" });
  assert.deepEqual(drive(e, "up"), ["rc=0 wlan0", "ip=192.168.4.1"]);
  assert.ok(!file(e, "hostapd.conf").includes("wpa"));
});

test("AP on 5 GHz: hw_mode=a with the country; 2.4 GHz needs none; no country refuses before anything runs", () => {
  const e = fakeRoot({ conf: "mode=ap\npsk=secret123\nchannel_5g=36\ncountry=US\n" });
  assert.deepEqual(drive(e, "up"), ["rc=0 wlan0", "ip=192.168.4.1"]);
  assert.match(file(e, "hostapd.conf"), /\nhw_mode=a\nchannel=36\ncountry_code=US\nieee80211d=1\nieee80211n=1\n/);
  const de = fakeRoot({ conf: "mode=ap\nchannel=6\nchannel_5g=44\ncountry=DE\n" });
  drive(de, "up");
  assert.match(file(de, "hostapd.conf"), /\nhw_mode=a\nchannel=44\ncountry_code=DE\n/);
  const g = fakeRoot({ conf: "mode=ap\nchannel=6\nchannel_5g=off\ncountry=DE\n" });
  drive(g, "up");
  assert.match(file(g, "hostapd.conf"), /\nhw_mode=g\nchannel=6\nieee80211n=1\n/);
  assert.ok(!file(g, "hostapd.conf").includes("country"));
  const none = fakeRoot({ conf: "mode=ap\nchannel_5g=40\n" });
  assert.match(drive(none, "up")[0], /^rc=-1 a 5 GHz hotspot \(channel 40\) needs country/);
  assert.deepEqual(commands(none), []);
});

test("AP: a hotspot channel that contradicts band is refused before anything runs, naming the setting to change", () => {
  const e = fakeRoot({ conf: "mode=ap\nchannel=6\nband=5low\n" });
  assert.match(drive(e, "up")[0],
    /^rc=-1 the hotspot's channel 6 \(2437 MHz\) is outside band=5low \(5 GHz channels 36 to 48.*: set channel_5g to 36, 40, 44 or 48, or band to auto or 24$/);
  assert.deepEqual(commands(e), []);
  const f = fakeRoot({ conf: "mode=ap\nchannel_5g=36\ncountry=US\nband=24\n" });
  assert.match(drive(f, "up")[0], /^rc=-1 the hotspot's channel 36 \(5180 MHz\) is outside band=24 .*: set channel_5g to off, or band to auto, 5low or 5$/);
  assert.deepEqual(commands(f), []);
  assert.match(drive(fakeRoot({ conf: "mode=ap\nchannel_5g=44\nband=5low\ncountry=US\n" }), "up")[0], /^rc=0 /);
  assert.match(drive(fakeRoot({ conf: "mode=ap\nchannel_5g=48\nband=5\ncountry=US\n" }), "up")[0], /^rc=0 /);
  assert.match(drive(fakeRoot({ conf: "mode=ap\nchannel=11\nband=24\n" }), "up")[0], /^rc=0 /);
});

test("JOIN: wpa_supplicant config, udhcpc with this program as its script, commands; open network uses key_mgmt=NONE", () => {
  const e = fakeRoot({ conf: "mode=join\nssid=Home Net\npsk=hunter2hunter2\n" });
  assert.deepEqual(drive(e, "up"), ["rc=0 wlan0", "ip=192.168.1.50"]);
  assert.equal(file(e, "wpa_supplicant.conf"),
    `ctrl_interface=${e.run}/sockets\nupdate_config=0\np2p_disabled=1\nap_scan=1\nnetwork={\nssid="Home Net"\nscan_ssid=1\nbgscan=""\nkey_mgmt=WPA-PSK\npsk="hunter2hunter2"\n}\n`);
  assert.deepEqual(commands(e).slice(0, 4), [
    "/system/bin/ip addr flush dev wlan0",
    "/system/bin/ip link set wlan0 up",
    "/system/bin/wpa_supplicant -B -Dnl80211 -i wlan0 -c <root>/run/wpa_supplicant.conf",
    "/system/bin/wpa_cli -p <root>/run/sockets -s <root>/run/sockets -i wlan0 status",
  ]);
  assert.equal(commands(e)[4], `/system/xbin/busybox udhcpc -n -q -t 4 -T 3 -i wlan0 -s ${BIN}`);
  assert.equal(commands(e).length, 5);
  const o = fakeRoot({ conf: "mode=join\nssid=Cafe\npsk=\n" });
  drive(o, "up");
  assert.ok(file(o, "wpa_supplicant.conf").endsWith("scan_ssid=1\nbgscan=\"\"\nkey_mgmt=NONE\n}\n"));
});

test("JOIN with a band: wpa_supplicant scans and joins only there", () => {
  const e = fakeRoot({ conf: "mode=join\nssid=Home\npsk=hunter2hunter2\nband=5low\n" });
  writeFileSync(join(e.root, "dry/wpa_cli"), "wpa_state=COMPLETED\nfreq=5240\n");
  assert.deepEqual(drive(e, "up"), ["rc=0 wlan0", "ip=192.168.1.50"]);
  const list = "5180 5200 5220 5240";
  assert.equal(file(e, "wpa_supplicant.conf"),
    `ctrl_interface=${e.run}/sockets\nupdate_config=0\np2p_disabled=1\nap_scan=1\nfreq_list=${list}\nnetwork={\nssid="Home"\nscan_ssid=1\n` +
    `scan_freq=${list}\nfreq_list=${list}\nbgscan=""\nkey_mgmt=WPA-PSK\npsk="hunter2hunter2"\n}\n`);
  const five = fakeRoot({ conf: "mode=join\nssid=Home\nband=5\n" });
  drive(five, "up");
  const f = file(five, "wpa_supplicant.conf").match(/^freq_list=(.*)$/m)![1].split(" ").map(Number);
  assert.equal(f.length, 19);
  assert.ok(f.every((x) => x >= 5180 && x + 10 <= 5725), f.join(" "));
  const g = fakeRoot({ conf: "mode=join\nssid=Home\nband=24\n" });
  drive(g, "up");
  assert.match(file(g, "wpa_supplicant.conf"), /^freq_list=2412 2417 .* 2472$/m);
});

test("JOIN with a band: associated outside it (the driver chose) is a failure, everything undone", () => {
  const e = fakeRoot({ conf: "mode=join\nssid=Home\npsk=hunter2hunter2\nband=5low\n" });
  writeFileSync(join(e.root, "dry/wpa_cli"), "wpa_state=COMPLETED\nfreq=5745\n");
  assert.match(drive(e, "up")[0], /^rc=-1 connected to "Home" on channel 149 \(5745 MHz\), outside band=5low/);
  assert.ok(!existsSync(join(e.run, "wpa_supplicant.conf")));
  const auto = fakeRoot({ conf: "mode=join\nssid=Home\npsk=hunter2hunter2\n" });
  writeFileSync(join(auto.root, "dry/wpa_cli"), "wpa_state=COMPLETED\nfreq=5745\n");
  assert.match(drive(auto, "up")[0], /^rc=0 /);
});

test("JOIN with a band: a wide channel around an allowed primary that reaches the O3 video band is outside it", () => {
  const poll = (width: number, center: number) => `wpa_state=COMPLETED\nfreq=5700\nRSSI=-50\nFREQUENCY=5700\nWIDTH=${width} MHz\nCENTER_FRQ1=${center}\n`;
  const e = fakeRoot({ conf: "mode=join\nssid=Home\npsk=hunter2hunter2\nband=5\n" });
  setDry(e, "wpa_cli", poll(80, 5690));
  assert.match(drive(e, "up")[0], /^rc=-1 connected to "Home" on channel 140 \(5700 MHz, 80 MHz wide: 5650 to 5730 MHz\), outside band=5 /);
  const narrow = fakeRoot({ conf: "mode=join\nssid=Home\npsk=hunter2hunter2\nband=5\n" });
  setDry(narrow, "wpa_cli", poll(40, 5690));
  assert.match(drive(narrow, "up")[0], /^rc=0 /);
  // band auto: allowed, and signal warns about the occupied channel, not only the primary
  const auto = fakeRoot({ conf: "mode=join\nssid=Home\npsk=hunter2hunter2\n" });
  setDry(auto, "wpa_cli", poll(80, 5690));
  cli(auto, "up");
  assert.match(signalOf(auto).band_warning, /^5\.8 GHz: inside the O3 video band/);
  cli(auto, "down");
});

test("band: the network seen only outside the band is named with its channel; seen inside or nowhere is no verdict", () => {
  const e = fakeRoot();
  const res = (rows: string[]) => {
    const p = join(e.root, `scan${seq++}`);
    writeFileSync(p, `bssid / frequency / signal level / flags / ssid\n${rows.join("\n")}\n`);
    return p;
  };
  const only58 = res(["aa:bb:cc:dd:ee:01\t5745\t-60\t[WPA2-PSK-CCMP][ESS]\tHome", "aa:bb:cc:dd:ee:02\t2437\t-70\t[ESS]\tHome", "aa:bb:cc:dd:ee:03\t5180\t-50\t[ESS]\tOther"]);
  assert.deepEqual(drive(e, "seen", "5low", "Home", only58),
    ["rc=-1 \"Home\" is only on channels 149 (5745 MHz), 6 (2437 MHz), which band=5low does not allow (5 GHz channels 36 to 48 (5180 to 5240 MHz)): set band to auto, or move the router to one of those channels"]);
  assert.match(drive(e, "seen", "24", "Home", res(["aa:bb:cc:dd:ee:01\t5745\t-60\t[ESS]\tHome"]))[0], /only on channel 149 \(5745 MHz\), which band=24/);
  assert.deepEqual(drive(e, "seen", "5low", "Home", res(["aa:bb:cc:dd:ee:01\t5745\t-60\t[ESS]\tHome", "aa:bb:cc:dd:ee:04\t5240\t-66\t[ESS]\tHome"])), ["rc=0"]);
  assert.deepEqual(drive(e, "seen", "5low", "Home", res(["aa:bb:cc:dd:ee:01\t5745\t-60\t[ESS]\tHome 2"])), ["rc=0"]);
  assert.deepEqual(drive(e, "seen", "5low", "Home", res([])), ["rc=0"]);
});

test("band: warnings for the O3's bands only", () => {
  const e = fakeRoot();
  assert.match(drive(e, "warn", "2437")[0], /^2\.4 GHz: the O3 uplink band/);
  for (const f of ["5720", "5745", "5825", "5845"]) assert.match(drive(e, "warn", f)[0], /^5\.8 GHz: inside the O3 video band/, f);
  for (const f of ["5180", "5240", "5700", "5955"]) assert.deepEqual(drive(e, "warn", f), ["none"], f);
  // 80 MHz around channel 140: its primary is fine, the channel reaches 5730 MHz
  assert.match(drive(e, "warn", "5650", "5730")[0], /^5\.8 GHz: inside the O3 video band/);
  assert.deepEqual(drive(e, "warn", "5670", "5710"), ["none"]);
});

test("a running hostapd or wpa_supplicant is never touched: refused with its pid", () => {
  for (const comm of ["hostapd", "wpa_supplicant"]) {
    const e = fakeRoot({ conf: "mode=ap\n", procs: { 321: comm, 322: "dji_network" } });
    const [line] = drive(e, "up");
    assert.match(line, new RegExp(`^rc=-1 ${comm} is already running \\(pid 321\\).*nothing was touched`));
    assert.deepEqual(commands(e), []);
  }
});

test("bad ssid, psk and channel are refused before anything runs", () => {
  const e = fakeRoot();
  const bad: [string[], RegExp][] = [
    [["1", "x".repeat(33), "secret123", "6"], /ssid must be 1 to 32 bytes/],
    [["1", "", "secret123", "6"], /ssid must be 1 to 32 bytes/],
    [["1", "a\"b", "secret123", "6"], /ssid cannot contain/],
    [["2", "a\\b", "secret123", "6"], /ssid cannot contain/],
    [["1", "a\nb", "secret123", "6"], /ssid cannot contain/],
    [["1", "net", "short", "6"], /psk must be empty/],
    [["1", "net", "x".repeat(64), "6"], /psk must be empty/],
    [["2", "net", "pass\"word1", "6"], /psk cannot contain/],
    [["1", "net", "secret123", "14"], /channel must be 1 to 13 \(2\.4 GHz\) or 36, 40, 44 or 48 \(5 GHz\)/],
    [["1", "net", "secret123", "0"], /channel must be 1 to 13/],
    [["1", "net", "secret123", "52"], /channel must be 1 to 13/],
    [["1", "net", "secret123", "149"], /channel must be 1 to 13/],
  ];
  for (const [args, re] of bad) assert.match(drive(e, "cfg", ...args)[0], re);
  assert.equal(drive(e, "cfg", "2", "net", "secret123", "99")[0].slice(0, 5), "rc=0 ");
  assert.deepEqual(commands(e).filter((l) => l.includes("hostapd")), []);
});

test("without an interface: the board ini is created once, never over DJI's, then the module is loaded", () => {
  const e = fakeRoot({ iface: false, conf: "mode=ap\n" });
  assert.deepEqual(drive(e, "up"), ["rc=0 wlan0", "ip=192.168.4.1"]);
  assert.equal(readFileSync(join(e.root, "data/misc/wifi/wifi_board_config.ini"), "utf8"), "world\n");
  assert.deepEqual(commands(e).slice(0, 2), [
    "/system/bin/insmod /system/lib/modules/cfg80211.ko",
    "/system/bin/insmod /system/lib/modules/sprdwl_ng.ko",
  ]);
  const d = fakeRoot({ iface: false, boardIni: true, conf: "mode=ap\n" });
  drive(d, "up");
  assert.equal(readFileSync(join(d.root, "data/misc/wifi/wifi_board_config.ini"), "utf8"), "dji\n");
  const loaded = fakeRoot({ iface: false, conf: "mode=ap\n" });
  mkdirSync(join(loaded.root, "sys/module/sprdwl_ng"), { recursive: true });
  mkdirSync(join(loaded.root, "sys/module/cfg80211"), { recursive: true });
  drive(loaded, "up");
  assert.ok(!commands(loaded).some((l) => l.includes("insmod")));
});

test("stale daemons of ours are stopped by pidfile first; a foreign process of the same name is not", () => {
  const ours = (comm: string): Proc => ({ comm, start: 777, conf: true });
  const e = fakeRoot({ conf: "mode=ap\n", procs: { 555: ours("hostapd"), 556: ours("dnsmasq"), 600: "sh" }, pidfiles: { "hostapd.pid": "555 777", "dnsmasq.pid": "556 777", "wpa_supplicant.pid": "600 777" } });
  assert.deepEqual(drive(e, "up"), ["rc=0 wlan0", "ip=192.168.4.1"]);
  assert.deepEqual(commands(e).slice(0, 2), ["kill hostapd 555", "kill dnsmasq 556"]);
  assert.ok(!commands(e).some((l) => l.includes("kill") && l.includes("600")));
});

test("a pidfile does not prove ownership: a reused pid (other start time), DJI's config or no start time is never signalled", () => {
  const cases: [string, Proc | string, string][] = [
    ["start time differs", { comm: "hostapd", start: 999, conf: true }, "555 777"],
    ["not our config", { comm: "hostapd", start: 777 }, "555 777"],
    ["no start time recorded", { comm: "hostapd", start: 777, conf: true }, "555"],
  ];
  for (const [why, proc, pidfile] of cases) {
    const e = fakeRoot({ conf: "mode=ap\n", procs: { 555: proc }, pidfiles: { "hostapd.pid": pidfile } });
    const [line] = drive(e, "up");
    assert.match(line, /^rc=-1 hostapd is already running \(pid 555\)/, why);
    assert.deepEqual(commands(e), [], why);
    assert.ok(!existsSync(join(e.run, "hostapd.pid")), why);
  }
});

test("down is idempotent; it touches the interface only when we brought it up; configs with the psk are removed", () => {
  const idle = fakeRoot({ conf: "mode=ap\n" });
  assert.deepEqual(drive(idle, "down"), ["down"]);
  assert.deepEqual(commands(idle), []);
  const e = fakeRoot({ conf: "mode=ap\n" });
  drive(e, "updown");
  const cmds = commands(e);
  assert.deepEqual(cmds.slice(-2), ["/system/bin/ip addr flush dev wlan0", "/system/bin/ip link set wlan0 down"]);
  assert.equal(cmds.filter((l) => l.endsWith("link set wlan0 down")).length, 1);
  for (const f of ["hostapd.conf", "dnsmasq.conf", "wpa_supplicant.conf"]) assert.ok(!existsSync(join(e.run, f)));
  const stale = fakeRoot({ procs: { 555: { comm: "hostapd", start: 777, conf: true } }, pidfiles: { "hostapd.pid": "555 777" } });
  drive(stale, "down");
  assert.deepEqual(commands(stale), ["kill hostapd 555", "/system/bin/ip addr flush dev wlan0", "/system/bin/ip link set wlan0 down"]);
  assert.ok(!existsSync(join(stale.run, "hostapd.pid")));
});

test("down with stale pidfiles leaves the interface alone, and so does a foreign hostapd (DJI's Wi-Fi)", () => {
  const gone = fakeRoot({ pidfiles: { "hostapd.pid": "555 777", "wpa_supplicant.pid": "556 777" } });
  drive(gone, "down");
  assert.deepEqual(commands(gone), []);
  assert.ok(!existsSync(join(gone.run, "hostapd.pid")));
  const reused = fakeRoot({ procs: { 555: { comm: "hostapd", start: 999 } }, pidfiles: { "hostapd.pid": "555 777" } });
  drive(reused, "down");
  assert.deepEqual(commands(reused), []);
  const both = fakeRoot({ procs: { 555: { comm: "hostapd", start: 777, conf: true }, 600: "wpa_supplicant" }, pidfiles: { "hostapd.pid": "555 777" } });
  drive(both, "down");
  assert.deepEqual(commands(both), ["kill hostapd 555"]);
});

test("udhcpc's script: bound and renew set the leased address, deconfig clears it, the rest changes nothing", () => {
  const e = fakeRoot();
  const lease = { interface: "wlan0", ip: "192.168.1.50" };
  assert.deepEqual(driveEnv(e, { ...lease, mask: "16" }, "dhcp", "bound"), ["rc=0"]);
  assert.deepEqual(driveEnv(e, { ...lease, mask: "x" }, "dhcp", "renew"), ["rc=0"]);
  assert.deepEqual(driveEnv(e, lease, "dhcp", "deconfig"), ["rc=0"]);
  assert.deepEqual(commands(e), [
    "/system/bin/ip addr flush dev wlan0", "/system/bin/ip addr add 192.168.1.50/16 dev wlan0",
    "/system/bin/ip addr flush dev wlan0", "/system/bin/ip addr add 192.168.1.50/24 dev wlan0",
    "/system/bin/ip addr flush dev wlan0",
  ]);
  const q = fakeRoot();
  for (const ev of ["leasefail", "nak"]) assert.deepEqual(driveEnv(q, lease, "dhcp", ev), ["rc=0"]);
  assert.deepEqual(driveEnv(q, { ip: "1.2.3.4" }, "dhcp", "bound"), ["rc=1"]);
  assert.deepEqual(driveEnv(q, {}, "dhcp", "toggle"), ["rc=-1"]);
  assert.deepEqual(commands(q), []);
});

test("the lease: the script records it, the holder renews the same address at half time, a renewal keeps the address", () => {
  const e = fakeRoot();
  driveEnv(e, { interface: "wlan0", ip: "192.168.1.50", lease: "3600" }, "dhcp", "bound");
  const [ifname, ip, secs] = file(e, "dhcp.lease").trim().split(" ");
  assert.deepEqual([ifname, ip, secs], ["wlan0", "192.168.1.50", "3600"]);
  // not yet half way: nothing runs
  assert.deepEqual(drive(e, "keep"), ["rc=1"]);
  assert.equal(commands(e).filter((l) => l.includes("udhcpc")).length, 0);
  // obtained at boot with a 1 s lease: past half time
  writeFileSync(join(e.run, "dhcp.lease"), "wlan0 192.168.1.50 1 0\n");
  assert.deepEqual(drive(e, "keep"), ["rc=1"]);
  assert.equal(commands(e).at(-1), `/system/xbin/busybox udhcpc -n -q -t 4 -T 3 -r 192.168.1.50 -i wlan0 -s ${BIN}`);
  const before = commands(e).length;
  assert.deepEqual(driveEnv(e, { interface: "wlan0", TG_DHCP_RENEWING: "1" }, "dhcp", "deconfig"), ["rc=0"]);
  assert.equal(commands(e).length, before);
  // no lease recorded (or no end): nothing to renew
  const none = fakeRoot();
  assert.deepEqual(drive(none, "keep"), ["rc=1"]);
  assert.deepEqual(commands(none), []);
});

test("a daemon whose pidfile cannot be written is stopped and the bring-up fails: teardown finds only what is recorded", () => {
  const e = fakeRoot({ conf: "mode=ap\n", procs: { 556: { comm: "dnsmasq", start: 777, conf: true } } });
  mkdirSync(join(e.run, "dnsmasq.pid"));
  const [line] = drive(e, "up");
  assert.match(line, /^rc=-1 cannot record dnsmasq \(pid 556\)/);
  assert.ok(commands(e).includes("kill dnsmasq 556"));
});

/** alive and not a zombie: kill(pid, 0) succeeds for a zombie that nobody reaps */
const running = (pid: number) => {
  try {
    return !/^[ZXx]$/.test(readFileSync(`/proc/${pid}/stat`, "utf8").replace(/^.*\) /, "").split(" ")[0]);
  } catch {
    return false;
  }
};

// the real runner: TG_WIFI_DRY_RUN unset
function runner(e: Env, ...args: string[]) {
  const t0 = Date.now();
  const lines = driveEnv(e, { TG_WIFI_DRY_RUN: "" }, "run", ...args);
  return { lines, ms: Date.now() - t0 };
}

test("a command's exit status and output (stdout and stderr, first line in the message)", () => {
  const e = fakeRoot();
  assert.deepEqual(runner(e, "2000", "0", "0", "1", "/bin/sh", "-c", "echo out; echo err >&2; exit 3").lines,
    ["rc=3", "out=out", "err", "err=the command failed (exit 3): out"]);
  assert.deepEqual(runner(e, "2000", "0", "0", "1", join(e.root, "missing")).lines.slice(0, 1), ["rc=127"]);
});

test("a command past its timeout is killed with its process group", () => {
  const e = fakeRoot();
  const pidfile = join(e.root, "bg.pid");
  const r = runner(e, "300", "0", "0", "0", "/bin/sh", "-c", `sleep 30 & echo $! > ${pidfile}; wait`);
  assert.deepEqual(r.lines, ["rc=-2", "err=the command failed (timed out after 300 ms)"]);
  assert.ok(r.ms < 5000, `took ${r.ms} ms`);
  const bg = Number(readFileSync(pidfile, "utf8"));
  assert.ok(!running(bg), "the timed-out command's background child still runs");
});

test("a stop kills a stoppable command only; captures leave no file behind", () => {
  const e = fakeRoot();
  const stopped = runner(e, "10000", "1", "1", "0", "/bin/sh", "-c", "sleep 30");
  assert.deepEqual(stopped.lines, ["rc=-4", "err=the command failed (interrupted)"]);
  assert.ok(stopped.ms < 5000, `took ${stopped.ms} ms`);
  assert.deepEqual(runner(e, "10000", "0", "1", "0", "/bin/sh", "-c", "echo noise; sleep 0.2; exit 0").lines, ["rc=0"]);
  assert.deepEqual(runner(e, "10000", "0", "0", "1", "/bin/sh", "-c", "echo kept").lines, ["rc=0", "out=kept"]);
  assert.deepEqual(readdirSync(e.run), []);
});

test("two programs capturing at once (the holder and `network signal`) each read their own command's output", async () => {
  const e = fakeRoot();
  // Promise.withResolvers is not in the TypeScript lib this repo targets
  const run = (script: string) => new Promise<string>((ok) => {
    const c = spawn(BIN, ["run", "5000", "0", "0", "1", "/bin/sh", "-c", script], { env: { ...envOf(e), TG_WIFI_DRY_RUN: "" } });
    let out = "";
    c.stdout.on("data", (d) => (out += d));
    c.on("close", () => ok(out.trim()));
  });
  const started = join(e.root, "started"), done = join(e.root, "done");
  // the slow command writes its output only after the fast one has finished, both captures open
  const slow = run(`touch ${started}; while [ ! -e ${done} ]; do sleep 0.02; done; echo a`);
  await until("slow command started", () => existsSync(started));
  const fast = await run("echo bbbbbbbbbbbbbbbb");
  writeFileSync(done, "");
  assert.deepEqual([await slow, fast], ["rc=0\nout=a", "rc=0\nout=bbbbbbbbbbbbbbbb"]);
});

function cli(e: Env, ...args: string[]) {
  const r = spawnSync(CLI, args, { env: envOf(e), timeout: 20000 });
  return { code: r.status, out: r.stdout.toString(), err: r.stderr.toString() };
}

const fields = (text: string) => Object.fromEntries(text.trim().split("\n").map((l) => [l.slice(0, l.indexOf("=")), l.slice(l.indexOf("=") + 1)]));
async function until(what: string, ok: () => boolean) {
  for (let i = 0; i < 100 && !ok(); i++) await new Promise((r) => setTimeout(r, 50));
  assert.ok(ok(), what);
}
const startTime = (pid: number) => Number(readFileSync(`/proc/${pid}/stat`, "utf8").replace(/^.*\) /, "").split(" ")[19]);
const stateFile = (e: Env) => join(e.run, "network.state");
const withoutChanged = (s: Record<string, string>) => Object.fromEntries(Object.entries(s).filter(([k]) => k !== "changed"));

test("CLI: up ap prints the state, leaves a holder process and the state file; up again changes nothing; down ends it", () => {
  const e = fakeRoot({ conf: "mode=ap\nap_ssid=Goggles 5\nap_psk=secret123\n" });
  const up = cli(e, "up");
  assert.equal(up.code, 0, up.err);
  const s = fields(up.out);
  assert.deepEqual({ ...s, pid: "", start: "", since: "" },
    { state: "up", link: "wifi", mode: "ap", pid: "", start: "", interface: "wlan0", address: "192.168.4.1", ssid: "Goggles 5", since: "", band: "auto", changed: "1" });
  const pid = Number(s.pid);
  assert.ok(running(pid));
  assert.equal(readFileSync(`/proc/${pid}/comm`, "utf8").trim(), "network");
  const stored = fields(readFileSync(stateFile(e), "utf8"));
  assert.match(s.start, /^[1-9]\d*$/);
  assert.equal(s.start, String(startTime(pid)));
  assert.deepEqual(stored, withoutChanged(s));
  assert.ok(!readFileSync(stateFile(e), "utf8").includes("secret123"));
  assert.equal(statModeOf(stateFile(e)), 0o644);
  const before = commands(e).length;

  const again = cli(e, "up");
  assert.equal(again.code, 0);
  assert.deepEqual(fields(again.out), { ...s, changed: "0" });
  assert.equal(cli(e, "up", "ap").code, 0);
  const other = cli(e, "up", "join");
  assert.equal(other.code, 1);
  assert.match(other.err, /already up as ap: run `network down` before `network up join`/);
  assert.equal(commands(e).length, before);

  assert.deepEqual(fields(cli(e, "status").out), { ...withoutChanged(s), configured: "ap" });
  const json = JSON.parse(cli(e, "status", "--json").out);
  assert.deepEqual(json, {
    state: "up", link: "wifi", mode: "ap", pid, interface: "wlan0", address: "192.168.4.1", ssid: "Goggles 5", since: Number(s.since),
    band_setting: "auto", allowed_mhz: null, band: "2.4", channel: 6, freq_mhz: 2437, band_warning: json.band_warning, problem: null, last_error: null, clients: [], screencast: false, configured: "ap",
  });
  assert.match(json.band_warning, /^2\.4 GHz: the O3 uplink band/);

  const down = cli(e, "down");
  assert.equal(down.out.trim(), "down");
  assert.ok(!running(pid));
  assert.ok(!existsSync(stateFile(e)));
  assert.deepEqual(commands(e).slice(-2), ["/system/bin/ip addr flush dev wlan0", "/system/bin/ip link set wlan0 down"]);
  assert.equal(commands(e).filter((l) => l.endsWith("link set wlan0 down")).length, 1);
  assert.equal(cli(e, "down").out.trim(), "already down");
  assert.equal(fields(cli(e, "status").out).state, "down");
  assert.deepEqual(JSON.parse(cli(e, "status", "--json").out),
    {
      state: "down", link: null, mode: null, pid: null, interface: null, address: null, ssid: null, since: null,
      band_setting: "auto", allowed_mhz: null, band: null, channel: null, freq_mhz: null, band_warning: null, problem: null, last_error: null, clients: [], screencast: false,
      configured: "ap",
    });
});

test("CLI: up join takes the configured network; an explicit mode overrides the configured one", () => {
  const e = fakeRoot({ conf: "mode=join\nssid=Home Net\npsk=hunter2hunter2\n" });
  const up = fields(cli(e, "up").out);
  assert.equal(up.mode, "join");
  assert.equal(up.address, "192.168.1.50");
  assert.equal(cli(e, "down").out.trim(), "down");
  const ap = fields(cli(e, "up", "ap").out);
  assert.equal(ap.mode, "ap");
  assert.equal(ap.ssid, "tinkerglass", "the hotspot has its own name, not the joined network's");
  cli(e, "down");
});

test("CLI: mode off does nothing (exit 3); bad usage is exit 2", () => {
  const e = fakeRoot();
  const r = cli(e, "up");
  assert.equal(r.code, 3);
  assert.match(r.err, /mode is off/);
  assert.deepEqual(commands(e), []);
  assert.ok(!existsSync(stateFile(e)));
  assert.equal(cli(e).code, 2);
  assert.equal(cli(e, "up", "both").code, 2);
  assert.equal(cli(e, "status", "--yaml").code, 2);
  assert.equal(fields(cli(e, "status").out).configured, "off");
});

test("status --json: why the last up failed until a link comes up; a join with no network set", () => {
  const e = fakeRoot();
  assert.equal(cli(e, "up").code, 3);
  assert.match(JSON.parse(cli(e, "status", "--json").out).last_error, /^mode is off/);
  assert.equal(cli(e, "up", "ap").code, 0);
  cli(e, "down");
  assert.equal(JSON.parse(cli(e, "status", "--json").out).last_error, null);

  const j = fakeRoot({ conf: "mode=join\npsk=password1\n" });
  assert.match(JSON.parse(cli(j, "status", "--json").out).problem, /set the network to join/);
});

test("CLI: DJI's Wi-Fi running refuses with exit 1 and leaves no state", () => {
  const e = fakeRoot({ conf: "mode=ap\n", procs: { 321: "hostapd" } });
  const r = cli(e, "up");
  assert.equal(r.code, 1);
  assert.match(r.err, /hostapd is already running \(pid 321\).*nothing was touched/);
  assert.ok(!existsSync(stateFile(e)));
  assert.deepEqual(commands(e), []);
});

test("CLI: a failed bring-up leaves no state; a bad name is refused before anything runs", () => {
  const e = fakeRoot({ conf: "mode=join\nssid=a\"b\n" });
  const r = cli(e, "up");
  assert.equal(r.code, 1);
  assert.match(r.err, /ssid cannot contain/);
  assert.ok(!existsSync(stateFile(e)));
  assert.deepEqual(commands(e), []);
});

test("CLI: a link that fails while it comes up is undone and leaves no state", () => {
  const e = fakeRoot({ conf: "mode=join\nssid=Home Net\npsk=hunter2hunter2\n" });
  writeFileSync(join(e.root, "dry/wpa_cli"), "wpa_state=SCANNING\n");
  const r = cli(e, "up");
  assert.equal(r.code, 1);
  assert.match(r.err, /wpa_supplicant exited right after starting/);
  assert.ok(!existsSync(stateFile(e)));
  assert.ok(!existsSync(join(e.run, "wpa_supplicant.conf")));
  assert.equal(commands(e).at(-1), "/system/bin/ip link set wlan0 down");
});

test("CLI: SIGTERM to the holder takes the link down; a holder whose state names another process leaves it alone", async () => {
  const e = fakeRoot({ conf: "mode=ap\n" });
  const pid = Number(fields(cli(e, "up").out).pid);
  process.kill(pid, "SIGTERM");
  await until("holder exited", () => !running(pid));
  assert.ok(!existsSync(stateFile(e)));
  assert.deepEqual(commands(e).slice(-2), ["/system/bin/ip addr flush dev wlan0", "/system/bin/ip link set wlan0 down"]);

  const f = fakeRoot({ conf: "mode=ap\n" });
  const second = Number(fields(cli(f, "up").out).pid);
  const text = readFileSync(stateFile(f), "utf8").replace(`pid=${second}`, "pid=1");
  writeFileSync(stateFile(f), text);
  await until("holder exited", () => !running(second));
  assert.ok(existsSync(stateFile(f)));
  assert.ok(!commands(f).some((l) => l.endsWith("link set wlan0 down")));
});

test("CLI: a stale state file (its process gone) reads as down and is replaced by up", () => {
  const e = fakeRoot({ conf: "mode=ap\n" });
  writeFileSync(stateFile(e), "state=up\nlink=wifi\nmode=join\npid=999999\ninterface=wlan0\naddress=1.2.3.4\nssid=x\nsince=1\n");
  assert.equal(fields(cli(e, "status").out).state, "down");
  const up = fields(cli(e, "up").out);
  assert.equal(up.mode, "ap");
  assert.equal(up.changed, "1");
  cli(e, "down");
});

test("CLI: toggle starts, then stops", () => {
  const e = fakeRoot({ conf: "mode=ap\n" });
  assert.equal(cli(e, "toggle").code, 0);
  assert.equal(fields(cli(e, "status").out).state, "up");
  assert.equal(cli(e, "toggle").out.trim(), "down");
  assert.equal(fields(cli(e, "status").out).state, "down");
});

// the status file Home, its footer and the pills read (mod.json home, device/sdk/tg_status.h)
const homeStatus = (e: Env) => fields(file(e, "status").replace(/^(pill|device)=.*\n/gm, ""));
const lines = (e: Env, key: string) => file(e, "status").split("\n").filter((l) => l.startsWith(`${key}=`));

test("status: up, the hotspot's devices, down, apply and a failure each say what Home shows", async () => {
  const e = fakeRoot({ conf: "mode=ap\nap_ssid=Goggles 5\n" });
  const s = fields(cli(e, "up").out);
  assert.deepEqual(homeStatus(e), { pid: s.pid, start: s.start, tone: "green", value: "Goggles 5", detail: "192.168.4.1  ·  0 devices",
    short: "Hotspot", tag: "AP", glyph: "router" });
  assert.deepEqual(lines(e, "pill"), ["pill=router green -", "pill=person grey 0"]);
  mkdirSync(join(e.root, "proc/net"), { recursive: true });
  writeFileSync(join(e.root, "proc/net/arp"), [
    "IP address       HW type     Flags       HW address            Mask     Device",
    "192.168.4.60     0x1         0x2         aa:bb:cc:dd:ee:01     *        wlan0",
    "192.168.4.61     0x1         0x0         00:00:00:00:00:00     *        wlan0",
    "10.0.0.1         0x1         0x2         aa:bb:cc:dd:ee:03     *        eth0", ""].join("\n"));
  writeFileSync(join(e.run, "dnsmasq.leases"), "1900000000 aa:bb:cc:dd:ee:01 192.168.4.60 pixel *\n");
  for (let i = 0; i < 50 && !lines(e, "device").length; i++) await sleep(100);
  assert.deepEqual(lines(e, "device"), ["device=192.168.4.60\tpixel"], "complete ARP rows on its interface, named by the lease");
  assert.deepEqual(lines(e, "pill"), ["pill=router green -", "pill=person green 1"], "the holder republishes on its poll");
  cli(e, "down");
  assert.deepEqual(homeStatus(e), { tone: "grey", value: "Off", detail: "Mode is hotspot", short: "Off", glyph: "router", level: "1" });

  writeFileSync(e.conf, "mode=off\n");
  assert.equal(cli(e, "apply").code, 0);
  assert.equal(homeStatus(e).detail, "Mode is off", "mode off: apply leaves it down");
  writeFileSync(e.conf, "mode=join\nssid=Home Net\npsk=hunter2hunter2\n");
  assert.equal(cli(e, "apply").code, 0);
  assert.deepEqual([homeStatus(e).value, homeStatus(e).tag, homeStatus(e).short], ["Joined Home Net", "JOIN", "Joined"]);
  cli(e, "down");

  const dji = fakeRoot({ conf: "mode=join\nssid=Home Net\n", procs: { 777: "wpa_supplicant" } });
  assert.equal(cli(dji, "up").code, 1);
  assert.deepEqual([homeStatus(dji).tone, homeStatus(dji).value, homeStatus(dji).glyph], ["red", "Failed", "fault"]);
  assert.match(homeStatus(dji).detail, /777/);
});

function signalOf(e: Env, ...args: string[]) {
  const r = cli(e, "signal", ...args);
  assert.equal(r.code, 0, r.err);
  return JSON.parse(r.out);
}

function setDry(e: Env, program: string, text: string) {
  writeFileSync(join(e.root, "dry", program), text);
}

test("signal: join reads wpa_cli signal_poll (AVG_RSSI first) and gives band and channel", () => {
  const e = fakeRoot({ conf: "mode=join\nssid=home\npsk=password1\n" });
  cli(e, "up");
  setDry(e, "wpa_cli", "RSSI=-60\nLINKSPEED=72\nNOISE=9999\nFREQUENCY=5180\nAVG_RSSI=-53\n");
  assert.deepEqual(signalOf(e), {
    link: "wifi", mode: "join", band_setting: "auto", allowed_mhz: null, band: "5", channel: 36, freq_mhz: 5180, band_warning: null,
    rssi_dbm: -53, link_mbps: 72, signal_error: null,
  });
  setDry(e, "wpa_cli", "RSSI=-71\nFREQUENCY=2437\n");
  const g = signalOf(e, "--json");
  assert.deepEqual([g.band, g.channel, g.rssi_dbm, g.link_mbps, g.freq_mhz], ["2.4", 6, -71, null, 2437]);
  assert.match(g.band_warning, /^2\.4 GHz: the O3 uplink band/);
  setDry(e, "wpa_cli", "RSSI=-40\nFREQUENCY=5955\n");
  assert.deepEqual([signalOf(e).band, signalOf(e).channel], ["6", 1]);
  cli(e, "down");
});

test("signal: FAIL from signal_poll falls back to /proc/net/wireless (dotted dBm, unsigned encoding)", () => {
  const e = fakeRoot({ conf: "mode=join\nssid=home\npsk=password1\n" });
  cli(e, "up");
  setDry(e, "wpa_cli", "FAIL\n");
  mkdirSync(join(e.root, "proc/net"), { recursive: true });
  const head = "Inter-| sta-|   Quality        |   Discarded packets\n face | tus | link level noise |  nwid\n";
  writeFileSync(join(e.root, "proc/net/wireless"), `${head} wlan0: 0000   70.  -52.  -256        0\n`);
  let g = signalOf(e);
  assert.deepEqual([g.rssi_dbm, g.band, g.signal_error], [-52, null, null]);
  writeFileSync(join(e.root, "proc/net/wireless"), `${head} wlan0: 0000   70   204  0        0\n`);
  assert.equal(signalOf(e).rssi_dbm, -52);
  writeFileSync(join(e.root, "proc/net/wireless"), `${head} wlan1: 0000   70.  -52.  -256        0\n`);
  g = signalOf(e);
  assert.deepEqual([g.rssi_dbm, g.signal_error], [null, "no signal reading"]);
  cli(e, "down");
});

test("signal: ap picks the viewing client's station through the ARP table, else the weakest, never an average", () => {
  const e = fakeRoot({ conf: "mode=ap\nchannel=11\n" });
  cli(e, "up");
  setDry(e, "hostapd_cli", "freq=2437\nchannel=6\naa:bb:cc:dd:ee:01\nflags=[AUTH]\nsignal=-48\naa:bb:cc:dd:ee:02\nflags=[AUTH]\nsignal=-67\n");
  mkdirSync(join(e.root, "proc/net"), { recursive: true });
  writeFileSync(join(e.root, "proc/net/arp"), "IP address       HW type     Flags       HW address            Mask     Device\n192.168.4.50     0x1         0x2         AA:BB:CC:DD:EE:02     *        wlan0\n192.168.4.51     0x1         0x2         aa:bb:cc:dd:ee:01     *        wlan0\n");
  assert.deepEqual([signalOf(e, "--peer", "192.168.4.50").rssi_dbm, signalOf(e, "--peer", "192.168.4.51").rssi_dbm], [-67, -48]);
  const g = signalOf(e, "--peer", "192.168.4.99");
  assert.deepEqual([g.link, g.mode, g.rssi_dbm, g.channel, g.band], ["wifi", "ap", -67, 6, "2.4"]);
  assert.equal(signalOf(e).rssi_dbm, -67);
  setDry(e, "hostapd_cli", "");
  const h = signalOf(e);
  assert.deepEqual([h.rssi_dbm, h.channel, h.signal_error], [null, 11, "no signal reading"]);
  assert.equal(cli(e, "signal", "--peer", "x;y").code, 2);
  assert.equal(cli(e, "signal", "--peer").code, 2);
  assert.equal(cli(e, "signal", "--peer", "192.168.4.50", "--json").code, 0);
  assert.equal(cli(e, "signal", "--json", "--json").code, 2);
  cli(e, "down");
});

test("signal: the link down is an answer with a reason, not a failure; the configured band shows", () => {
  const e = fakeRoot({ conf: "mode=ap\nband=5low\n" });
  const g = signalOf(e, "--json");
  assert.deepEqual([g.link, g.mode, g.rssi_dbm, g.signal_error, g.band_setting, g.allowed_mhz],
    [null, null, null, "the link is down", "5low", [5180, 5200, 5220, 5240]]);
});

test("status --json: band setting, allowed list, where the radio is and the O3 warning", () => {
  const e = fakeRoot({ conf: "mode=join\nssid=home\npsk=password1\nband=5low\n" });
  setDry(e, "wpa_cli", "wpa_state=COMPLETED\nfreq=5240\n");
  const up = fields(cli(e, "up").out);
  assert.equal(up.band, "5low");
  const s = JSON.parse(cli(e, "status", "--json").out);
  assert.deepEqual({ ...s, pid: 0, since: 0 }, {
    state: "up", link: "wifi", mode: "join", pid: 0, interface: "wlan0", address: "192.168.1.50", ssid: "home", since: 0,
    band_setting: "5low", allowed_mhz: [5180, 5200, 5220, 5240], band: "5", channel: 48, freq_mhz: 5240, band_warning: null,
    problem: null, last_error: null, clients: [], screencast: false, configured: "join",
  });
  assert.equal(s.pid, Number(up.pid));
  cli(e, "down");
  const d = JSON.parse(cli(e, "status", "--json").out);
  assert.deepEqual([d.state, d.pid, d.band_setting, d.freq_mhz, d.band_warning], ["down", null, "5low", null, null]);
});

test("CLI: a join that moves outside its band (firmware roaming) is taken down by the holder", async () => {
  const e = fakeRoot({ conf: "mode=join\nssid=home\npsk=password1\nband=5low\n" });
  setDry(e, "wpa_cli", "wpa_state=COMPLETED\nfreq=5240\n");
  const pid = Number(fields(cli(e, "up").out).pid);
  setDry(e, "wpa_cli", "wpa_state=COMPLETED\nfreq=5765\n");
  await until("holder exited", () => !running(pid));
  assert.ok(!existsSync(stateFile(e)));
  assert.match(readFileSync(join(e.run, "network.log"), "utf8"), /wifi join: moved to channel 153 \(5765 MHz\), outside band=5low, taking it down/);
  assert.deepEqual(commands(e).slice(-2), ["/system/bin/ip addr flush dev wlan0", "/system/bin/ip link set wlan0 down"]);
});

test("CLI: a state whose pid now belongs to another process (other start time) reads as down and is never signalled", async () => {
  const e = fakeRoot({ conf: "mode=ap\n" });
  const pid = Number(fields(cli(e, "up").out).pid);
  const real = readFileSync(stateFile(e), "utf8");
  writeFileSync(stateFile(e), real.replace(/^start=.*$/m, "start=1"));
  assert.equal(fields(cli(e, "status").out).state, "down");
  assert.equal(cli(e, "down").out.trim(), "already down");
  assert.ok(running(pid), "down did not signal a process it cannot prove is the holder");
  // no start time at all (a state of an older build) is not a holder either
  writeFileSync(stateFile(e), real.replace(/^start=.*\n/m, ""));
  assert.equal(fields(cli(e, "status").out).state, "down");
  process.kill(pid, "SIGTERM");
  await until("holder exited", () => !running(pid));
});

test("CLI: two up at once on a stale state bring the link up once", async () => {
  const e = fakeRoot({ conf: "mode=ap\n" });
  writeFileSync(stateFile(e), "state=starting\nlink=wifi\nmode=ap\npid=999999\nstart=1\ninterface=\naddress=\nssid=\nsince=1\n");
  const run = () => new Promise<{ code: number | null; out: string }>((ok) => {
    const c = spawn(CLI, ["up"], { env: envOf(e) });
    let out = "";
    c.stdout.on("data", (d) => (out += d));
    c.on("close", (code) => ok({ code, out }));
  });
  const all = await Promise.all([run(), run(), run(), run()]);
  assert.deepEqual(all.map((r) => r.code), [0, 0, 0, 0]);
  assert.equal(all.filter((r) => /changed=1/.test(r.out)).length, 1);
  assert.equal(commands(e).filter((l) => l.includes("hostapd") && !l.includes("hostapd_cli")).length, 1);
  cli(e, "down");
});

test("CLI: SIGTERM to up at any point leaves either an up link or nothing, never a holder behind a failed up", async () => {
  for (let i = 0; i < 20; i++) {
    const e = fakeRoot({ conf: "mode=ap\n" });
    const c = spawn(CLI, ["up"], { env: envOf(e) });
    const done = new Promise<number | null>((ok) => c.on("close", (code) => ok(code)));
    await new Promise((ok) => setTimeout(ok, i * 3));
    c.kill("SIGTERM");
    const code = await done;
    await new Promise((ok) => setTimeout(ok, 400));
    if (code === 0) {
      assert.equal(fields(cli(e, "status").out).state, "up", `run ${i}`);
      cli(e, "down");
    } else {
      assert.ok(!existsSync(stateFile(e)), `run ${i}: exit ${code} left a state`);
    }
  }
});

const RESET = ["/system/bin/ip addr flush dev wlan0", "/system/bin/ip link set wlan0 down"];

test("CLI: down --holder releases only the holder up reported; a replacement link is left up, untouched", () => {
  const e = fakeRoot({ conf: "mode=ap\n" });
  const first = fields(cli(e, "up").out);
  assert.equal(first.changed, "1");
  const holder = `--holder=${first.pid}:${first.start}`;
  // the user replaces the link meanwhile
  assert.equal(cli(e, "down").out.trim(), "down");
  const second = fields(cli(e, "up").out);
  const state = readFileSync(stateFile(e), "utf8");
  const before = commands(e).length;
  for (const stale of [holder, `--holder=${second.pid}:1`]) {
    const r = cli(e, "down", stale);
    assert.equal(r.code, 0);
    assert.equal(r.out, "changed=0\n");
    assert.match(r.err, /^network: the link is held by \d+:\d+ now, not \d+:\d+: left up$/m);
    assert.ok(running(Number(second.pid)));
    assert.equal(readFileSync(stateFile(e), "utf8"), state);
    assert.equal(commands(e).length, before);
  }
  const mine = cli(e, "down", `--holder=${second.pid}:${second.start}`);
  assert.equal(mine.code, 0);
  assert.equal(mine.out, "changed=1\n");
  assert.ok(!running(Number(second.pid)));
  assert.ok(!existsSync(stateFile(e)));
  assert.deepEqual(commands(e).slice(-2), RESET);
  const none = cli(e, "down", holder);
  assert.equal(none.out, "changed=0\n");
  assert.match(none.err, /no link is up/);
  for (const bad of ["--holder=", "--holder=12", "--holder=12:", "--holder=x:1", "--holder=1:5", "--holder=12:0", "--holder=12:3x", "--holder=-2:3"])
    assert.equal(cli(e, "down", bad).code, 2, bad);
});

test("CLI: a holder that exited but is not reaped (a zombie) is no holder", async () => {
  const e = fakeRoot({ conf: "mode=ap\n" });
  // `network` without arguments exits at once; the shell becomes sleep, which never reaps it
  const sh = spawn("/bin/sh", ["-c", `"${CLI}" 2>/dev/null & echo $!; exec sleep 10`]);
  try {
    const zombie = Number(await new Promise<string>((ok) => sh.stdout.once("data", (d) => ok(String(d)))));
    await until("zombie", () => existsSync(`/proc/${zombie}`) && !running(zombie));
    assert.equal(readFileSync(`/proc/${zombie}/comm`, "utf8").trim(), "network");
    writeFileSync(stateFile(e), `state=up\nlink=wifi\nmode=ap\npid=${zombie}\nstart=${startTime(zombie)}\ninterface=wlan0\naddress=192.168.4.1\nssid=x\nsince=1\n`);
    assert.equal(fields(cli(e, "status").out).state, "down");
    const up = fields(cli(e, "up").out);
    assert.equal(up.changed, "1");
    cli(e, "down");
  } finally {
    sh.kill("SIGKILL");
  }
});

test("CLI: down after a holder died without its teardown resets the interface its state recorded, never under DJI's Wi-Fi", () => {
  const dead = (iface: string) => `state=up\nlink=wifi\nmode=ap\npid=999999\nstart=1\ninterface=${iface}\naddress=192.168.4.1\nssid=x\nsince=1\n`;
  const e = fakeRoot({ conf: "mode=ap\n" });
  writeFileSync(stateFile(e), dead("wlan0"));
  assert.equal(cli(e, "down").out.trim(), "already down");
  assert.deepEqual(commands(e), RESET);
  assert.ok(!existsSync(stateFile(e)));
  const dji = fakeRoot({ conf: "mode=ap\n", procs: { 321: "hostapd" } });
  writeFileSync(stateFile(dji), dead("wlan0"));
  cli(dji, "down");
  assert.deepEqual(commands(dji), []);
  const usb = fakeRoot({ conf: "mode=ap\n" });
  writeFileSync(stateFile(usb), dead("rndis0"));
  cli(usb, "down");
  assert.deepEqual(commands(usb), []);
});

test("CLI: a holder whose state an older down removed exits without touching the link", async () => {
  const e = fakeRoot({ conf: "mode=ap\n" });
  const pid = Number(fields(cli(e, "up").out).pid);
  const before = commands(e).length;
  rmSync(stateFile(e));
  await until("holder exited", () => !running(pid));
  assert.equal(commands(e).length, before);
});

test("CLI: up waits while the holder tears the link down instead of reporting it up", async () => {
  const e = fakeRoot({ conf: "mode=ap\n" });
  const first = fields(cli(e, "up").out);
  // what the holder writes before its teardown
  writeFileSync(stateFile(e), readFileSync(stateFile(e), "utf8").replace("state=up", "state=stopping"));
  const c = spawn(CLI, ["up"], { env: envOf(e) });
  let out = "";
  c.stdout.on("data", (d) => (out += d));
  const done = new Promise<number | null>((ok) => c.on("close", (code) => ok(code)));
  await new Promise((ok) => setTimeout(ok, 500));
  assert.equal(out, "", "up returned while the link was stopping");
  process.kill(Number(first.pid), "SIGTERM");
  assert.equal(await done, 0);
  const second = fields(out);
  assert.equal(second.changed, "1");
  assert.notEqual(second.pid, first.pid);
  cli(e, "down");
});

const stateNow = (e: Env) => (existsSync(stateFile(e)) ? fields(readFileSync(stateFile(e), "utf8")) : {});

test("CLI: a mode change while up applies at once: a new holder brings the link up in the new mode; off leaves it down", async () => {
  const e = fakeRoot({ conf: "mode=ap\nssid=Home Net\npsk=hunter2hunter2\n" });
  const ap = fields(cli(e, "up").out);
  assert.equal(ap.mode, "ap");
  writeFileSync(e.conf, "mode=join\nssid=Home Net\npsk=hunter2hunter2\n");
  await until("up as join", () => stateNow(e).state === "up" && stateNow(e).mode === "join");
  const joined = stateNow(e);
  assert.ok(!running(Number(ap.pid)));
  assert.notEqual(joined.pid, ap.pid);
  assert.deepEqual([joined.address, joined.ssid], ["192.168.1.50", "Home Net"]);
  assert.ok(!existsSync(join(e.run, "hostapd.conf")));
  assert.ok(!existsSync(join(e.run, "dnsmasq.conf")));
  const c = commands(e);
  const hostapd = c.findIndex((l) => l.includes("hostapd")), reset = c.findIndex((l, i) => i > hostapd && l.endsWith("link set wlan0 down"));
  const wpa = c.findIndex((l) => l.includes("wpa_supplicant"));
  assert.ok(hostapd >= 0 && reset > hostapd && wpa > reset, c.join("\n"));
  assert.match(readFileSync(join(e.run, "network.log.1"), "utf8"), /wifi ap: the settings changed \(mode join\), taking it down to bring it up with them/);

  writeFileSync(e.conf, "mode=off\nssid=Home Net\npsk=hunter2hunter2\n");
  await until("join holder gone", () => !running(Number(joined.pid)));
  await sleep(1500);
  assert.ok(!existsSync(stateFile(e)));
  assert.equal(fields(cli(e, "status").out).state, "down");
  assert.equal(commands(e).at(-1), "/system/bin/ip link set wlan0 down");
});

test("CLI: a mode named on up is no change; the other mode's settings are none either; the link's own are", async () => {
  const e = fakeRoot({ conf: "mode=join\nssid=Home Net\npsk=hunter2hunter2\n" });
  const ap = fields(cli(e, "up", "ap").out);
  writeFileSync(e.conf, "mode=join\nssid=Home Net\npsk=hunter2hunter2\nchannel=11\nap_ssid=Elsewhere\n");
  await sleep(2500);
  assert.equal(stateNow(e).pid, ap.pid);
  cli(e, "down");

  const f = fakeRoot({ conf: "mode=ap\nssid=Home Net\n" });
  const first = fields(cli(f, "up").out);
  writeFileSync(f.conf, "mode=ap\nssid=Other Net\nband=auto\n");
  await sleep(2500);
  assert.equal(stateNow(f).pid, first.pid);
  writeFileSync(f.conf, "mode=ap\nssid=Other Net\nchannel=11\n");
  await until("a new hotspot", () => stateNow(f).state === "up" && stateNow(f).pid !== first.pid);
  assert.match(readFileSync(join(f.run, "hostapd.conf"), "utf8"), /^channel=11$/m);
  cli(f, "down");
});

test("page: one at a time; a second page ends the first and takes over", async () => {
  const e = fakeRoot({ conf: "mode=ap\n" });
  const env = { ...envOf(e), TG_ROOT: join(e.root, "tg"), TG_UI_FONTS: join(REPO, "device/lib/ui/font") };
  const first = spawn(PAGE, ["page"], { env: { ...env, TG_UI_KEYS: "TIMEOUT,".repeat(15000) } });
  const exited = once(first, "exit");
  const lock = join(e.run, "page.lock");
  await until("the first page holds the lock", () => existsSync(lock) && readFileSync(lock, "utf8").trim() === String(first.pid));
  assert.ok(running(first.pid!));
  const second = spawnSync(PAGE, ["page"], { env: { ...env, TG_UI_KEYS: "DOWN" }, timeout: 20000 });
  assert.equal(second.status, 0, second.stderr.toString());
  await exited;
  assert.equal(readFileSync(lock, "utf8").trim(), String(second.pid));
});

// the page's own settings: the schema tgc_cfg_set checks against, and the config file the program reads
function pageRoot(conf: string) {
  const e = fakeRoot({ conf });
  const tg = join(e.root, "tg");
  const ver = join(tg, "vendor/tinkerglass/v1");
  mkdirSync(ver, { recursive: true });
  execFileSync("ln", ["-s", "v1", join(tg, "vendor/tinkerglass/current")]);
  writeFileSync(join(ver, "settings"), "tinkerglass-settings\t1\nmod\tnetwork\tNetwork\nenum\tnetwork\tmode\toff\tMode\toff|ap|join\nlive\tnetwork\tmode\n");
  const cfgDir = join(tg, "data/vendor/tinkerglass/config");
  mkdirSync(cfgDir, { recursive: true });
  const confFile = join(cfgDir, "network.conf");
  writeFileSync(confFile, conf);
  return { e: { ...e, conf: confFile }, tg };
}
const pageRun = (p: ReturnType<typeof pageRoot>, keys: string) =>
  spawnSync(PAGE, ["page"], { env: { ...envOf(p.e), TG_ROOT: p.tg, TG_UI_FONTS: join(REPO, "device/lib/ui/font"), TG_UI_KEYS: keys }, timeout: 30000 });

test("page: Left/Right change the Mode in place and apply it; Back alone changes nothing", () => {
  const p = pageRoot("mode=off\n");
  // with mode off the switch is read-only, so Mode is the first row the keys reach
  assert.equal(pageRun(p, "RIGHT,BACK").status, 0);
  assert.match(readFileSync(p.e.conf, "utf8"), /^mode=ap$/m);
  const q = pageRoot("mode=off\n");
  assert.equal(pageRun(q, "LEFT,BACK").status, 0);
  assert.match(readFileSync(q.e.conf, "utf8"), /^mode=join$/m);
  const r = pageRoot("mode=off\n");
  assert.equal(pageRun(r, "BACK").status, 0);
  assert.equal(readFileSync(r.e.conf, "utf8"), "mode=off\n");
});

test("page: OK on the Wi-Fi switch brings the link up, again takes it down", async () => {
  const p = pageRoot("mode=ap\n");
  assert.equal(pageRun(p, "OK,BACK").status, 0);
  await until("up", () => stateNow(p.e).state === "up");
  assert.equal(pageRun(p, "OK,BACK").status, 0);
  await until("down", () => !existsSync(stateFile(p.e)) || stateNow(p.e).state !== "up");
});
