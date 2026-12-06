import { createHash } from "node:crypto";
// A fake goggle for host tests: shell commands run locally with device paths
// mapped into a temp root, tgd is the host build. Good enough to run the real
// install flow (stage, commit, start, health, finalize, rollback).
import { spawnSync } from "node:child_process";
import { chmodSync, existsSync, mkdirSync, readFileSync, writeFileSync } from "node:fs";
import { dirname } from "node:path";
import type { Device, ShellResult } from "../src/device.ts";
import { fakeEnv } from "../../../device/runtime/tgd/test/hostbuild.ts";

export class FakeGoggles implements Device {
  readonly label = "fake";
  readonly commands: string[] = [];
  /** the kernel's SELinux mode; a stock boot is enforcing, the devmem switch makes it permissive */
  selinux: "Enforcing" | "Permissive" = "Enforcing";
  /** false: a kernel without a known selinux_state address (the devmem switch changes nothing) */
  switchable = true;
  /** the mode at each `runcon` (the switch into the boot domain is denied under enforcing) */
  readonly runconModes: string[] = [];
  constructor(readonly root: string, private readonly remote?: Device) {}

  /** /vendor/x, /data/x, /system/x → <root>/vendor/x … (not /proc, /sys, /dev). */
  map(cmd: string): string {
    return cmd.replace(/(^|[\s'"=(;])\/(vendor|data|system)(?=[/\s'";)]|$)/g, `$1${this.root}/$2`);
  }

  async sh(cmd: string): Promise<ShellResult> {
    this.commands.push(cmd);
    // runcon into the boot domain: refused under enforcing; the host has no such domain, so the
    // command runs without it
    const rc = /(^|\s)runcon \S+ /.exec(cmd);
    if (rc) {
      this.runconModes.push(this.selinux);
      if (this.selinux === "Enforcing") return { out: "runcon: Permission denied\n", code: 1 };
      cmd = cmd.replace(rc[0], rc[1]);
    }
    if (/^getenforce/.test(cmd)) return { out: `${this.selinux}\n`, code: 0 };
    if (/busybox devmem/.test(cmd)) {
      if (this.switchable) this.selinux = "Permissive";
      return { out: "", code: 0 };
    }
    if (/^getprop ro\.dji\.build\.version/.test(cmd)) return { out: "10.00.67.17\n", code: 0 };
    if (/^setprop /.test(cmd)) return { out: "", code: 0 };
    // the running tgd is the host build: report what the goggles would, the installed tgd
    if (/^sha256sum \/proc\/\d+\/exe/.test(cmd)) {
      const f = `${this.root}/vendor/tinkerglass/current/bin/tgd`;
      return existsSync(f) ? { out: `${createHash("sha256").update(readFileSync(f)).digest("hex")}  /proc/x/exe\n`, code: 0 } : { out: "", code: 1 };
    }
    // /vendor remounts (natartos removal) are simulated; tgd has its own (TG_HOST)
    if (/^mount -o remount,r[ow] \/vendor$/.test(cmd)) return { out: "", code: 0 };
    if (cmd === "grep ' /vendor ' /proc/mounts") return { out: "/dev/block/x /vendor ext4 ro,seclabel 0 0\n", code: 0 };
    if (this.remote) return this.remote.sh(this.map(cmd));
    const r = spawnSync("sh", ["-c", this.map(cmd)], { env: fakeEnv(this.root), encoding: "utf8", timeout: 30000 });
    return { out: (r.stdout ?? "") + (r.stderr ?? ""), code: r.status ?? -1 };
  }

  async push(path: string, data: Uint8Array, mode = 0o644): Promise<void> {
    const p = this.root + path;
    mkdirSync(dirname(p), { recursive: true });
    if (this.remote) return this.remote.push(path, data, mode);
    writeFileSync(p, data);
    chmodSync(p, mode);
  }

  async pull(path: string): Promise<Uint8Array> {
    if (this.remote) return this.remote.pull(path);
    return new Uint8Array(readFileSync(this.root + path));
  }
}
