// Mod manifest (mod.json, schema 2): types and validation. Used by the build,
// the install planner and the web app. See docs/mods.md.
import { device } from "./contract.ts";

export interface MenuEntry {
  label: string;
  subtitle?: string;
  icon?: string;          // file in the mod's assets (NC01 RGBA)
  run: string;            // name of one of build.bins
  args?: string[];
  priority?: number;
  kind?: "app" | "toggle" | "action" | "hidden";
  state?: string;
}

export interface ConfigField {
  type: "bool" | "string" | "enum" | "int";
  label: string;
  default: boolean | string | number;
  options?: string[];     // enum: the values, shown as they are written
  min?: number;           // int
  max?: number;
  step?: number;
  unit?: string;          // int: shown after the value, e.g. "%"
  live?: boolean;         // the mod picks up a change by itself: saving needs no UI reload
  secret?: boolean;       // string: a password; tg config and the app's form hide it
  help?: string;
}

export interface DataSlot {
  label: string;
  accept: string;         // MIME pattern for the web file picker
  file: string;           // name under data/<id>/
  max_kb: number;
  help?: string;
}

export interface BuildUnit {
  src: string[];          // globs relative to the mod directory
  libs?: string[];        // -l<lib>
  cflags?: string[];
  include?: string[];     // -I directories relative to the mod directory
  use?: ("ui" | "nanopb" | "usbvideo" | "bearssl")[];   // SDK libraries compiled in (device/lib/<name>)
}

/** What the mod shows on the goggles' Home, rail and status pills (docs/mods.md, Home). Readings
 *  come from the status file the mod writes in its run dir; without a live one, `idle` shows. */
export interface HomeDecl {
  order?: number;         // place on Home, lower first (cards, rows, pills, footer)
  glyph?: string;         // one of contract home.glyphs
  status?: string;        // file name in run/<id>/, default contract home.status
  idle?: string;          // the reading without a live status
  hint?: string;          // the line under it
  card?: boolean;         // a card at the top of Home
  footer?: string;        // a line in the rail's LIVE footer, with this label
  pills?: string[];       // pills by DJI's readouts, each a glyph while it is idle
  cycle?: { key: string; entry?: number };   // Left/Right on its Home row step this enum setting, then run menu[entry]
  logs?: { label: string; file: string }[];  // log files in run/<id>/ for the Logs screen
}

/** SDK libraries a program can use (device/lib/<name>). */
export const SDK_LIBS = ["ui", "nanopb", "usbvideo", "bearssl"] as const;

export interface Manifest {
  schema: 2;
  id: string;
  name: string;
  version: string;
  summary: string;
  description?: string;
  authors?: string[];
  license?: string;
  links?: { source?: string; homepage?: string; issues?: string; companions?: { label: string; url: string }[] };
  firmware?: string[];    // formal versions it was tested on; omitted = any
  requires?: string[];
  conflicts?: string[];
  default?: boolean;
  experimental?: boolean;
  capabilities?: string[];
  build?: { preload?: BuildUnit; bins?: Record<string, BuildUnit> };
  assets?: string[];      // globs relative to the mod directory
  menu?: MenuEntry[];
  config?: Record<string, ConfigField>;
  data?: Record<string, DataSlot>;
  home?: HomeDecl;
  web?: { panel?: string };
}

const ID = /^(core\.)?[a-z][a-z0-9_]{1,31}$/;
/** run/<id> is a mod's directory; run/versions holds the version locks. */
const RESERVED_IDS = [device.paths.versions.split("/").pop()!];
const TOKEN = /^[A-Za-z0-9._+-]{1,63}$/;
const ARG = /^[A-Za-z0-9._,:=/+-]{1,64}$/;
const KEY = /^[a-z][a-z0-9_]{0,31}$/;

/** Throws with a readable message when the manifest is invalid. */
export function validateManifest(m: unknown, where = "mod.json"): Manifest {
  const fail = (msg: string): never => { throw new Error(`${where}: ${msg}`); };
  if (!m || typeof m !== "object") fail("not an object");
  const x = m as Manifest;
  if (x.schema !== 2) fail("schema must be 2");
  if (typeof x.id !== "string" || !ID.test(x.id)) fail(`bad id ${JSON.stringify(x.id)}`);
  if (RESERVED_IDS.includes(x.id)) fail(`id ${x.id} is reserved (a directory of the device's run tree)`);
  if (typeof x.name !== "string" || !x.name) fail("name missing");
  if (typeof x.version !== "string" || !TOKEN.test(x.version)) fail("bad version");
  if (typeof x.summary !== "string" || !x.summary) fail("summary missing");
  const bins = Object.keys(x.build?.bins ?? {});
  for (const b of bins) if (!/^[a-z][a-z0-9_]{0,31}$/.test(b)) fail(`bad binary name ${b}`);
  // the preload is built without them: the libraries start threads, own the screen or the USB interface, all wrong inside the stock UI
  if (x.build?.preload?.use?.length) fail("build.preload cannot use SDK libraries (they are for build.bins)");
  for (const u of Object.values(x.build?.bins ?? {}))
    for (const l of u.use ?? []) if (!(SDK_LIBS as readonly string[]).includes(l)) fail(`unknown SDK library ${l}`);
  for (const e of x.menu ?? []) {
    if (!e.label) fail("menu entry without label");
    if (!bins.includes(e.run)) fail(`menu entry runs unknown binary ${e.run}`);
    for (const a of e.args ?? []) if (!ARG.test(a)) fail(`bad menu argument ${a}`);
    if (e.kind !== undefined && !["app", "toggle", "action", "hidden"].includes(e.kind)) fail(`menu entry ${e.label}: bad kind ${e.kind}`);
    if ((e.kind === "toggle") !== (e.state !== undefined)) fail(`menu entry ${e.label}: a toggle needs state, and only a toggle has one`);
    if (e.state !== undefined && (!/^[a-z0-9_]+\/[A-Za-z0-9._-]{1,63}$/.test(e.state) || e.state.includes(".."))) fail(`menu entry ${e.label}: bad state ${e.state}`);
  }
  for (const [k, f] of Object.entries(x.config ?? {})) {
    if (!KEY.test(k)) fail(`bad config key ${k}`);
    if (!["bool", "string", "enum", "int"].includes(f.type)) fail(`config ${k}: bad type`);
    // labels and values travel in the device's tab-separated settings file
    const TEXT = /^[^\t\r\n|]{1,60}$/;
    if (typeof f.label !== "string" || !TEXT.test(f.label)) fail(`config ${k}: bad label`);
    if (f.live !== undefined && typeof f.live !== "boolean") fail(`config ${k}: live must be true or false`);
    if (f.secret !== undefined && (typeof f.secret !== "boolean" || f.type !== "string")) fail(`config ${k}: secret must be true or false, on a string`);
    if (f.type === "enum") {
      if (!Array.isArray(f.options) || f.options.length < 2 || f.options.length > 12) fail(`config ${k}: 2 to 12 options`);
      for (const o of f.options!) if (!TEXT.test(o) || o !== o.trim()) fail(`config ${k}: bad option ${JSON.stringify(o)}`);
      if (!f.options!.includes(String(f.default))) fail(`config ${k}: default not in options`);
    }
    if (f.type === "int") {
      const min = f.min ?? 0, max = f.max ?? 100, step = f.step ?? 1;
      if (![min, max, step, f.default].every(Number.isInteger) || min >= max || step <= 0) fail(`config ${k}: bad int range`);
      if (Number(f.default) < min || Number(f.default) > max) fail(`config ${k}: default out of range`);
      if (f.unit !== undefined && (typeof f.unit !== "string" || !/^[^\t\r\n|]{1,8}$/.test(f.unit))) fail(`config ${k}: bad unit`);
    }
  }
  for (const [k, d] of Object.entries(x.data ?? {})) {
    if (!KEY.test(k)) fail(`bad data slot ${k}`);
    if (!/^[A-Za-z0-9._-]{1,64}$/.test(d.file)) fail(`data ${k}: bad file name`);
  }
  if (x.home !== undefined) validateHome(x, fail);
  if (!x.build?.preload && !bins.length) fail("a mod needs build.preload (code in the stock UI) or build.bins (programs)");
  return x;
}

/** Glyph names a mod's home may use; device/lib/ui and core.display draw them. */
export const HOME_GLYPHS: readonly string[] = device.home.glyphs;

function validateHome(x: Manifest, fail: (msg: string) => never) {
  const h = x.home!;
  if (!h || typeof h !== "object") fail("home: not an object");
  // they travel in the device's tab-separated settings file
  const text = (v: unknown, what: string, max: number) => {
    if (v !== undefined && (typeof v !== "string" || v.length > max || !/^[^\t\r\n|]+$/.test(v))) fail(`home: bad ${what}`);
  };
  const file = (v: unknown, what: string) => {
    if (typeof v !== "string" || !/^[A-Za-z0-9_-][A-Za-z0-9._-]{0,62}$/.test(v)) fail(`home: bad ${what} file name`);
  };
  const glyph = (g: unknown, what: string) => {
    if (typeof g !== "string" || !HOME_GLYPHS.includes(g)) fail(`home: ${what} ${JSON.stringify(g)} is not one of ${HOME_GLYPHS.join(", ")}`);
  };
  if (h.order !== undefined && (!Number.isInteger(h.order) || h.order < 0 || h.order > 9999)) fail("home: order is 0 to 9999");
  if (h.glyph !== undefined) glyph(h.glyph, "glyph");
  if (h.status !== undefined) file(h.status, "status");
  text(h.idle, "idle", 48);
  text(h.hint, "hint", 64);
  text(h.footer, "footer", 16);
  if (h.card !== undefined && typeof h.card !== "boolean") fail("home: card must be true or false");
  if (h.pills !== undefined) {
    if (!Array.isArray(h.pills) || !h.pills.length || h.pills.length > device.home.pills) fail(`home: 1 to ${device.home.pills} pills`);
    for (const g of h.pills) glyph(g, "pill");
  }
  if (h.cycle !== undefined) {
    if (x.config?.[h.cycle.key]?.type !== "enum") fail(`home: cycle.key ${h.cycle.key} is not an enum setting`);
    if (h.cycle.entry !== undefined && (!Number.isInteger(h.cycle.entry) || !x.menu?.[h.cycle.entry]))
      fail(`home: cycle.entry ${h.cycle.entry} is not a menu entry`);
  }
  if (h.logs !== undefined) {
    if (!Array.isArray(h.logs) || h.logs.length > device.home.logs) fail(`home: at most ${device.home.logs} logs`);
    for (const l of h.logs) {
      text(l.label, "log label", 16);
      if (!l.label) fail("home: a log needs a label");
      file(l.file, "log");
    }
  }
}

/** Core modules (first-party, always installed) are the ones with the core. prefix.
 *  Mods are not typed otherwise: what a mod does follows from what it contains. */
export const isCore = (id: string) => id.startsWith("core.");

/** run/ and data/ directory name of a module: core.display → display */
export function dirName(id: string): string {
  return id.startsWith("core.") ? id.slice(5) : id;
}

/** Install-relative directory of a module's files. */
export function modRoot(id: string): string {
  return id.startsWith("core.") ? "core" : `mods/${id}`;
}

/** Install-relative path of a module's preload library. */
export function preloadPath(id: string): string {
  return id.startsWith("core.") ? `core/${dirName(id)}.so` : `mods/${id}/${id}.so`;
}

/** Whether saving these keys needs a UI reload (a restart of the mods): yes unless all are live. */
export function needsReload(m: Manifest, keys: string[]): boolean {
  return keys.some((k) => !m.config?.[k]?.live);
}

/** The keys of values to hide unless the user asks for secrets. The values come from the installed
 *  version, which this manifest (the local checkout's) may not match and the goggles do not describe:
 *  only a key this manifest declares, and not as secret, is shown. */
export function hiddenSettings(m: Manifest | undefined, values: Record<string, unknown>): string[] {
  return Object.keys(values).filter((k) => {
    const f = m?.config && Object.hasOwn(m.config, k) ? m.config[k] : undefined;
    return !f || f.secret === true;
  });
}

/** Serialize config values as the device-side key=value file. */
export function configText(m: Manifest, values: Record<string, unknown>): string {
  const lines: string[] = [];
  for (const [k, f] of Object.entries(m.config ?? {})) {
    let v = k in values ? values[k] : f.default;
    if (f.type === "bool") v = v ? "1" : "0";
    const s = String(v).replace(/[\r\n]/g, " ");
    lines.push(`${k}=${s}`);
  }
  return lines.join("\n") + (lines.length ? "\n" : "");
}

/** Parse a key=value config file (as read back from the goggles). */
export function parseConfig(m: Manifest, text: string): Record<string, boolean | string | number> {
  const raw = new Map<string, string>();
  for (const line of text.split("\n")) {
    const i = line.indexOf("=");
    if (i > 0) raw.set(line.slice(0, i), line.slice(i + 1));
  }
  const out: Record<string, boolean | string | number> = {};
  for (const [k, f] of Object.entries(m.config ?? {})) {
    const v = raw.get(k);
    if (v === undefined) out[k] = f.default;
    else if (f.type === "bool") out[k] = v === "1";
    else if (f.type === "int") out[k] = Number.parseInt(v, 10) || 0;
    else out[k] = v;
  }
  return out;
}
