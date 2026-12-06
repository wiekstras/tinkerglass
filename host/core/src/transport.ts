import type { Device } from "./device.ts";

export interface Target {
  serial?: string;
  host?: string;
  pairing?: string;
}

export interface Transport {
  readonly kind: "adb" | "net";
  readonly describe: string;
  connect(): Promise<Device>;
}

export interface HostPort {
  host: string;
  port?: number;
}

export function parseHostPort(spec: string): HostPort {
  const m = /^([^:\s/@]+)(?::(\d{1,5}))?$/.exec(spec.trim());
  if (!m) throw new Error(`--host: expected an address or name, optionally with :port, got ${JSON.stringify(spec)}`);
  if (m[2] === undefined) return { host: m[1] };
  const port = Number(m[2]);
  if (port < 1 || port > 65535) throw new Error(`--host: port ${m[2]} is out of range`);
  return { host: m[1], port };
}

type Flags = ReadonlyMap<string, string | true>;
type Env = Readonly<Record<string, string | undefined>>;

function pick(flags: Flags, name: string, env: Env, envName: string): string | undefined {
  const v = flags.get(name);
  if (v === true) throw new Error(`--${name} needs a value`);
  if (v !== undefined) return v;
  return env[envName]?.trim() || undefined;
}

export function targetFrom(flags: Flags, env: Env): Target {
  const serial = pick(flags, "serial", env, "ANDROID_SERIAL");
  const host = pick(flags, "host", env, "TG_HOST");
  const pairing = pick(flags, "pairing", env, "TG_PAIRING");
  if (host !== undefined) {
    parseHostPort(host);
    if (flags.has("serial")) throw new Error("--host and --serial name different transports: use one");
    return { host, pairing };
  }
  return { serial };
}
