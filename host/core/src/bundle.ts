// Bundle: one zip with bundle.json and files/<install path>. The official
// release, PR builds and local builds all use it. Works in Node and browsers.
import { strFromU8, strToU8, unzipSync, zipSync } from "fflate";
import { validateManifest, type Manifest } from "./manifest.ts";

export type Label = "exec" | "lib" | "file" | "config";

export interface FileEntry {
  path: string;      // install-relative, e.g. "mods/pcdisplay/bin/pcdisplay_bridge"
  sha256: string;
  size: number;
  mode: "0755" | "0644";
  label: Label;
}

export interface BundleMod {
  manifest: Manifest;
  files: FileEntry[];
}

export const BUNDLE_SCHEMA = 2;

export interface BundleMeta {
  schema: typeof BUNDLE_SCHEMA;
  name: "tinkerglass";
  version: string;
  sdk: number;
  git?: string;
  built?: string;
  runtime: { files: FileEntry[] };
  mods: BundleMod[];
}

export type Source = "official" | "preview" | "local";

export interface Bundle {
  meta: BundleMeta;
  files: Map<string, Uint8Array>;
  source: Source;
}

export async function sha256Hex(data: Uint8Array): Promise<string> {
  const d = await crypto.subtle.digest("SHA-256", data as BufferSource);
  return [...new Uint8Array(d)].map((b) => b.toString(16).padStart(2, "0")).join("");
}

export function writeBundle(meta: BundleMeta, files: Map<string, Uint8Array>): Uint8Array {
  const entries: Record<string, Uint8Array> = { "bundle.json": strToU8(JSON.stringify(meta, null, 2) + "\n") };
  for (const [p, data] of files) entries[`files/${p}`] = data;
  return zipSync(entries, { level: 6, mtime: new Date("2026-01-01T00:00:00Z") });
}

/** Parse and verify a bundle zip: manifests valid, every listed file present
 *  with the right size and sha256, nothing outside the lists. */
export async function readBundle(zip: Uint8Array, source: Source): Promise<Bundle> {
  let raw: Record<string, Uint8Array>;
  try { raw = unzipSync(zip); } catch { throw new Error("not a valid zip file"); }
  const metaBytes = raw["bundle.json"];
  if (!metaBytes) throw new Error("bundle.json missing — not a tinkerglass bundle");
  const meta = JSON.parse(strFromU8(metaBytes)) as BundleMeta;
  if (meta.schema !== BUNDLE_SCHEMA || meta.name !== "tinkerglass") throw new Error("unsupported bundle format: use the installer and bundle from the same release");
  for (const m of meta.mods) validateManifest(m.manifest, `bundle mod ${m.manifest?.id}`);

  const files = new Map<string, Uint8Array>();
  const all = [...meta.runtime.files, ...meta.mods.flatMap((m) => m.files)];
  const seen = new Set<string>();
  for (const f of all) {
    if (seen.has(f.path)) throw new Error(`duplicate file ${f.path}`);
    seen.add(f.path);
    if (!/^[A-Za-z0-9._-]+(\/[A-Za-z0-9._-]+)*$/.test(f.path) || f.path.split("/").some((s) => s === "." || s === ".."))
      throw new Error(`bad path ${f.path}`);
    const data = raw[`files/${f.path}`];
    if (!data) throw new Error(`bundle lacks ${f.path}`);
    if (data.length !== f.size || (await sha256Hex(data)) !== f.sha256) throw new Error(`hash mismatch for ${f.path}`);
    files.set(f.path, data);
  }
  for (const name of Object.keys(raw))
    if (name.startsWith("files/") && !name.endsWith("/") && !seen.has(name.slice(6))) throw new Error(`unlisted file ${name}`);
  return { meta, files, source };
}
