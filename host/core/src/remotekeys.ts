import { chmodSync, existsSync, mkdirSync, readFileSync, renameSync, writeFileSync } from "node:fs";
import { homedir } from "node:os";
import { dirname, join } from "node:path";

export interface Pairing {
  name: string;
  kid: string;
  key: string;
  host?: string;
  paired: string;
}

interface Store {
  version: 1;
  pairings: Pairing[];
}

export function configDir(env: Readonly<Record<string, string | undefined>> = process.env, platform: string = process.platform, home: string = homedir()): string {
  if (env.TG_CONFIG_DIR) return env.TG_CONFIG_DIR;
  if (platform === "win32") return join(env.APPDATA || join(home, "AppData", "Roaming"), "tinkerglass");
  return join(env.XDG_CONFIG_HOME || join(home, ".config"), "tinkerglass");
}

export const pairingsFile = (dir: string = configDir()) => join(dir, "remote.json");

const HEX = /^[0-9a-f]+$/;

function valid(p: unknown): p is Pairing {
  const q = p as Partial<Pairing>;
  return !!q && typeof q.name === "string" && typeof q.kid === "string" && q.kid.length === 16 && HEX.test(q.kid) &&
    typeof q.key === "string" && q.key.length === 64 && HEX.test(q.key) && typeof q.paired === "string" &&
    (q.host === undefined || typeof q.host === "string");
}

export function loadPairings(file: string = pairingsFile()): Pairing[] {
  if (!existsSync(file)) return [];
  let raw: unknown;
  try {
    raw = JSON.parse(readFileSync(file, "utf8"));
  } catch (e) {
    throw new Error(`${file} is not readable (${e instanceof Error ? e.message : e}); fix or delete it, then pair again`);
  }
  const list = (raw as Partial<Store>)?.pairings;
  if (!Array.isArray(list)) throw new Error(`${file} has no pairings list; fix or delete it, then pair again`);
  return list.filter(valid);
}

function save(list: Pairing[], file: string): void {
  mkdirSync(dirname(file), { recursive: true, mode: 0o700 });
  const tmp = `${file}.${process.pid}.tmp`;
  const store: Store = { version: 1, pairings: list };
  writeFileSync(tmp, JSON.stringify(store, null, 2) + "\n", { mode: 0o600 });
  chmodSync(tmp, 0o600);
  renameSync(tmp, file);
}

export function savePairing(p: Pairing, file: string = pairingsFile()): void {
  const list = loadPairings(file).filter((x) => x.kid !== p.kid && x.name !== p.name);
  save([...list, p], file);
}

export function forgetPairing(nameOrKid: string, file: string = pairingsFile()): Pairing | undefined {
  const list = loadPairings(file);
  const gone = list.find((x) => x.name === nameOrKid || x.kid === nameOrKid);
  if (gone) save(list.filter((x) => x !== gone), file);
  return gone;
}

export function rememberHost(kid: string, host: string, file: string = pairingsFile()): void {
  const list = loadPairings(file);
  const p = list.find((x) => x.kid === kid);
  if (!p || p.host === host) return;
  p.host = host;
  save(list, file);
}

export function choosePairing(list: Pairing[], host: string, wanted?: string): Pairing {
  if (!list.length) throw new Error("no goggles are paired with this computer: connect them over USB and run ./tg remote pair");
  if (wanted) {
    const p = list.find((x) => x.name === wanted || x.kid === wanted);
    if (!p) throw new Error(`no pairing named ${wanted} (paired: ${list.map((x) => x.name).join(", ")})`);
    return p;
  }
  const byHost = list.filter((x) => x.host === host);
  if (byHost.length === 1) return byHost[0];
  if (list.length === 1) return list[0];
  throw new Error(`several pairings (${list.map((x) => x.name).join(", ")}) and none is known for ${host}: name one with --pairing=<name>`);
}
