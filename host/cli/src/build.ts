// tg dev build — compile the runtime, core modules and mods with the Android NDK
// and write the bundle (out/tinkerglass-<version>.zip). Every ELF is checked for
// allowed dependencies; the total code size is checked against the budget.
import { execFileSync } from "node:child_process";
import { copyFileSync, existsSync, globSync, mkdirSync, readdirSync, readFileSync, rmSync, statSync, writeFileSync } from "node:fs";
import { homedir } from "node:os";
import { basename, dirname, join, relative } from "node:path";
import { sha256Hex, writeBundle, type BundleMeta, type BundleMod, type FileEntry, type Label } from "../../core/src/bundle.ts";
import { dirName, isCore, modRoot, preloadPath, validateManifest, type BuildUnit, type Manifest } from "../../core/src/manifest.ts";
import device from "../../../contract/device.json" with { type: "json" };
import { gen } from "./gen.ts";
import { protoStatus } from "./genproto.ts";

const API = 28;
const ALLOWED_NEEDED = new Set(["libc.so", "libdl.so", "libm.so", "liblog.so"]);
// code and assets on /vendor per version; tgd keeps the previous one too. fw 01.00.1600 has about
// 84 MB free there, the bundled OSD font atlases are about 0.7 MB of this
const BUDGET_BYTES = 3 * 1024 * 1024;

export interface BuildResult {
  version: string;
  zip: string;
  bytes: number;
  files: FileEntry[];
  mods: string[];
  warnings: string[];
}

/** boot.rc repeats the contract's USB mode values (an rc file cannot include); fail the build on drift. */
export function checkBootRc(rc: string): void {
  const u = device.usb;
  const want = [
    ...Object.values(u.functions).flatMap((f) => [`functions/ffs.${f} `, `mount functionfs ${f} /dev/usb-ffs/${f} `]),
    `on property:sys.usb.config=${u.config_mode}`, `bcdDevice ${u.mode_bcd}`, `${device.paths.current}/${device.files.usbd}`,
  ];
  const missing = want.filter((w) => !rc.includes(w));
  if (missing.length) throw new Error(`device/runtime/boot/boot.rc does not match contract usb.*: missing ${missing.map((m) => JSON.stringify(m.trim())).join(", ")}`);
}

/** What to do without an NDK, for tg dev build and tg doctor. */
export function ndkMissing(): string {
  const where = process.platform === "win32" ? String.raw`%LOCALAPPDATA%\Android\Sdk\ndk\<version>` : process.platform === "darwin" ? "~/Library/Android/sdk/ndk/<version>" : "~/Android/Sdk/ndk/<version>";
  return "the Android NDK (r25 or newer) is not installed; it is only needed to compile the code that runs on the goggles. " +
    "Install it with Android Studio (SDK Manager → NDK) or sdkmanager 'ndk;27.1.12297006', or download it from " +
    "https://developer.android.com/ndk/downloads and unpack it to " + where + " (or set ANDROID_NDK_HOME). " +
    "Without it: tg web and tg dev push --pr=<n> use the bundle CI built (needs gh).";
}

export function findNdk(): string | null {
  const cands = [process.env.ANDROID_NDK_HOME, process.env.ANDROID_NDK_LATEST_HOME, process.env.ANDROID_NDK_ROOT];
  for (const c of cands) if (c && existsSync(c)) return c;
  const bases = [join(homedir(), "Android/Sdk/ndk"), join(homedir(), "Library/Android/sdk/ndk")];
  if (process.env.LOCALAPPDATA) bases.push(join(process.env.LOCALAPPDATA, "Android/Sdk/ndk"));   // Windows
  for (const base of bases) {
    if (!existsSync(base)) continue;
    const vs = readdirSync(base).filter((v) => /^\d+\./.test(v)).sort((a, b) =>
      a.localeCompare(b, undefined, { numeric: true }));
    for (let i = vs.length - 1; i >= 0; i--) if (Number.parseInt(vs[i], 10) >= 25) return join(base, vs[i]);
  }
  return null;
}

/** The NDK's clang with an explicit target (what its aarch64-linux-android<API>-clang wrapper does;
 * the wrapper is a .cmd on Windows, which Node won't run without a shell). */
function toolchain(ndk: string) {
  const host = { darwin: "darwin-x86_64", win32: "windows-x86_64" }[process.platform as string] ?? "linux-x86_64";
  const bin = join(ndk, "toolchains/llvm/prebuilt", host, "bin");
  const exe = process.platform === "win32" ? ".exe" : "";
  return { cc: join(bin, `clang${exe}`), target: `--target=aarch64-linux-android${API}`,
    strip: join(bin, `llvm-strip${exe}`), readelf: join(bin, `llvm-readelf${exe}`) };
}

function run(cmd: string, args: string[]) {
  try {
    execFileSync(cmd, args, { stdio: ["ignore", "pipe", "pipe"] });
  } catch (e) {
    const err = e as { stderr?: Buffer; stdout?: Buffer };
    throw new Error(`${basename(cmd)} failed:\n${err.stderr?.toString() ?? ""}${err.stdout?.toString() ?? ""}`);
  }
}

function expand(base: string, globs: string[]): string[] {
  const out: string[] = [];
  for (const g of globs) {
    const hits = globSync(g, { cwd: base }).map((p) => join(base, p)).sort();
    if (!hits.length) throw new Error(`no files match ${g} in ${relative(process.cwd(), base)}`);
    out.push(...hits);
  }
  return out;
}

function gitRev(root: string): string | undefined {
  try {
    return execFileSync("git", ["-C", root, "rev-parse", "--short", "HEAD"]).toString().trim();
  } catch {
    return undefined;
  }
}

export function discoverMods(root: string): { dir: string; manifest: Manifest }[] {
  const dirs = [
    ...globSync("device/core/*/mod.json", { cwd: root }),
    ...globSync("mods/*/mod.json", { cwd: root }),
  ].sort();
  return dirs.map((p) => {
    const file = join(root, p);
    return { dir: dirname(file), manifest: validateManifest(JSON.parse(readFileSync(file, "utf8")), p) };
  });
}

/** The mods a bundle carries: experimental ones only when asked for (--experimental, or
 * --only naming the mod), and --only leaves out every optional mod it does not name. What a
 * carried mod requires comes with it, or the bundle could not be installed. */
export function modsForBuild<T extends { manifest: Manifest }>(
  mods: T[],
  opts: { only?: string[]; experimental?: boolean } = {},
): T[] {
  const byId = new Map(mods.map((m) => [m.manifest.id, m.manifest]));
  const carried = new Set(mods.filter(({ manifest }) =>
    (!manifest.experimental || !!opts.experimental || !!opts.only?.includes(manifest.id)) &&
    (!opts.only || isCore(manifest.id) || opts.only.includes(manifest.id))).map((m) => m.manifest.id));
  const add = (id: string) => {
    for (const r of byId.get(id)?.requires ?? []) if (!carried.has(r)) { carried.add(r); add(r); }
  };
  for (const id of [...carried]) add(id);
  return mods.filter((m) => carried.has(m.manifest.id));
}

/** The version a build gets: package.json's, plus TG_VERSION_SUFFIX when set (CI uses
 * `pr-<n>-<commit>` and `dev-<commit>` to distinguish builds from releases and each other). */
export function buildVersion(root: string): string {
  const base = (JSON.parse(readFileSync(join(root, "package.json"), "utf8")) as { version: string }).version;
  const suffix = process.env.TG_VERSION_SUFFIX?.trim();
  if (!suffix) return base;
  if (!/^[a-z0-9][a-z0-9.-]{0,39}$/.test(suffix)) throw new Error(`TG_VERSION_SUFFIX ${JSON.stringify(suffix)}: only a-z, 0-9, "." and "-", at most 40`);
  return `${base}-${suffix}`;
}

export async function build(
  root: string,
  opts: { out?: string; only?: string[]; experimental?: boolean; log?: (s: string) => void } = {},
): Promise<BuildResult> {
  const log = opts.log ?? (() => {});
  // generated code: the contract header is always rewritten (committed for editors); the PC Display
  // protocol's nanopb code needs other tools (./tg dev proto), so a stale copy stops the build
  for (const g of gen(root, false)) if (g.changed) log(`updated ${g.path}`);
  const proto = protoStatus(root);
  if (!proto.current) throw new Error(`${proto.problem}: run ./tg dev proto`);
  const ndk = findNdk();
  if (!ndk) throw new Error(ndkMissing());
  const tc = toolchain(ndk);
  const version = buildVersion(root);
  const out = opts.out ?? join(root, "out");
  const stage = join(out, "build/files");
  const objs = join(out, "build/tmp");
  rmSync(join(out, "build"), { recursive: true, force: true });
  mkdirSync(stage, { recursive: true });
  mkdirSync(objs, { recursive: true });

  const sdk = join(root, "device/sdk");
  const common = join(root, "device/runtime/common");
  const COMMON = ["-O2", "-g0", "-Wall", "-Wextra", "-Wno-unused-parameter", "-std=gnu11", "-ffunction-sections",
    "-fdata-sections", "-fstack-protector-strong", "-D_FORTIFY_SOURCE=2", `-DTG_BUILD_VERSION="${version}"`, "-I", sdk, "-I", common];
  const LD = ["-Wl,--gc-sections", "-Wl,-z,max-page-size=4096", "-Wl,--build-id=none", "-Wl,-z,relro,-z,now"];
  const warnings: string[] = [];
  const files = new Map<string, { local: string; mode: "0755" | "0644"; label: Label }>();

  const compile = (kind: "exe" | "lib", relOut: string, srcs: string[], unit: Partial<BuildUnit> = {}) => {
    const dst = join(stage, relOut);
    mkdirSync(dirname(dst), { recursive: true });
    const extra = kind === "lib"
      ? ["-shared", "-fPIC", "-fvisibility=hidden", `-Wl,-soname,${basename(relOut)}`]
      : ["-fPIE", "-pie"];
    run(tc.cc, [tc.target, ...COMMON, ...(unit.cflags ?? []), ...extra, ...LD, "-o", dst, ...srcs, ...(unit.libs ?? []).map((l) => `-l${l}`)]);
    run(tc.strip, [kind === "lib" ? "--strip-unneeded" : "--strip-all", dst]);
    const dyn = execFileSync(tc.readelf, ["-d", dst]).toString();
    for (const m of dyn.matchAll(/\(NEEDED\)\s+Shared library: \[([^\]]+)\]/g))
      if (!ALLOWED_NEEDED.has(m[1])) throw new Error(`${relOut} needs ${m[1]}, which is not allowed`);
    if (/TEXTREL/.test(dyn)) throw new Error(`${relOut} has text relocations`);
    files.set(relOut, { local: dst, mode: kind === "exe" ? "0755" : "0644", label: kind === "exe" ? "exec" : "lib" });
    log(`  ${relOut} (${statSync(dst).size} bytes)`);
  };

  // runtime
  log("runtime");
  compile("exe", device.files.tgd, [...expand(join(root, "device/runtime/tgd"), ["*.c"]), join(common, "tgc.c")], { libs: ["dl"] });
  compile("lib", device.files.loader, [join(root, "device/runtime/loader/loader.c"), join(common, "tgc.c")], { libs: ["dl"] });
  compile("exe", device.files.usbd, [join(root, "device/runtime/usbd/usbd.c"), join(common, "tgc.c")]);
  const rcRel = device.files.boot_rc;
  checkBootRc(readFileSync(join(root, "device/runtime/boot/boot.rc"), "utf8"));
  copyFileSync(join(root, "device/runtime/boot/boot.rc"), join(stage, rcRel));
  files.set(rcRel, { local: join(stage, rcRel), mode: "0644", label: "file" });
  // UI toolkit fonts (device/lib/ui, pre-rendered atlases), next to the runtime, with their licence
  for (const f of readdirSync(join(root, "device/lib/ui/font")).filter((n) => n.endsWith(".tgf") || n === "OFL.txt").sort()) {
    const rel = `${device.files.ui_fonts}/${f}`;
    mkdirSync(dirname(join(stage, rel)), { recursive: true });
    copyFileSync(join(root, "device/lib/ui/font", f), join(stage, rel));
    files.set(rel, { local: join(stage, rel), mode: "0644", label: "file" });
  }
  const runtimeFiles = [...files.keys()];
  /* SDK libraries a program or library can "use" */
  const withLibs = (unit: BuildUnit, srcs: string[], dir: string): [string[], Partial<BuildUnit>] => {
    const cflags = [...(unit.cflags ?? []), ...(unit.include ?? []).flatMap((d) => ["-I", join(dir, d)])];
    const libs = [...(unit.libs ?? [])];
    const all = [...srcs];
    if (unit.use?.includes("ui")) {
      const ui = join(root, "device/lib/ui");
      all.push(join(ui, "ui.c"), join(ui, "draw.c"), join(common, "tgc.c"));
      cflags.push("-I", ui);
      libs.push("dl", "m");
    }
    if (unit.use?.includes("nanopb")) {         // protobuf runtime (device/lib/nanopb, zlib licence)
      const pb = join(root, "device/lib/nanopb");
      all.push(join(pb, "pb_common.c"), join(pb, "pb_encode.c"), join(pb, "pb_decode.c"));
      cflags.push("-I", pb);
    }
    if (unit.use?.includes("usbvideo")) {       // the USB video interface (PC Display, Screen Cast)
      const uv = join(root, "device/lib/usbvideo");
      all.push(join(uv, "usbvideo.c"));
      cflags.push("-I", uv);
    }
    return [all, { ...unit, cflags, libs }];
  };

  // core modules and mods
  const mods = modsForBuild(discoverMods(root), opts);
  const modFiles = new Map<string, string[]>();
  for (const { dir, manifest: m } of mods) {
    log(m.id);
    const before = new Set(files.keys());
    const rootRel = modRoot(m.id);
    if (m.build?.preload) {
      compile("lib", preloadPath(m.id), expand(dir, m.build.preload.src), {
        ...m.build.preload,
        libs: ["dl", ...(m.build.preload.libs ?? [])],
      });
    }
    for (const [name, unit] of Object.entries(m.build?.bins ?? {}))
      compile("exe", `${rootRel}/bin/${name}`, ...withLibs(unit, expand(dir, unit.src), dir));
    for (const a of m.assets ? expand(dir, m.assets) : []) {
      const rel = `${rootRel}/assets/${basename(a)}`;
      mkdirSync(dirname(join(stage, rel)), { recursive: true });
      copyFileSync(a, join(stage, rel));
      files.set(rel, { local: join(stage, rel), mode: "0644", label: "file" });
    }
    modFiles.set(m.id, [...files.keys()].filter((k) => !before.has(k)));
    if (isCore(m.id) && dirName(m.id) !== basename(dir)) warnings.push(`${m.id} lives in ${basename(dir)}`);
  }

  // entries + bundle
  const data = new Map<string, Uint8Array>();
  const entry = async (p: string): Promise<FileEntry> => {
    const f = files.get(p)!;
    const bytes = new Uint8Array(readFileSync(f.local));
    data.set(p, bytes);
    return { path: p, sha256: await sha256Hex(bytes), size: bytes.length, mode: f.mode, label: f.label };
  };
  const meta: BundleMeta = {
    schema: 1,
    name: "tinkerglass",
    version,
    sdk: device.sdk,
    git: gitRev(root),
    built: new Date().toISOString(),
    runtime: { files: await Promise.all(runtimeFiles.map(entry)) },
    mods: [],
  };
  for (const { manifest } of mods) {
    const bm: BundleMod = { manifest, files: await Promise.all((modFiles.get(manifest.id) ?? []).map(entry)) };
    meta.mods.push(bm);
  }
  const total = [...data.values()].reduce((s, b) => s + b.length, 0);
  if (total > BUDGET_BYTES) warnings.push(`code size ${total} bytes exceeds the ${BUDGET_BYTES} byte budget`);
  const zip = writeBundle(meta, data);
  const zipPath = join(out, `tinkerglass-${version}.zip`);
  writeFileSync(zipPath, zip);
  writeFileSync(join(out, "bundle.json"), JSON.stringify(meta, null, 2) + "\n");
  rmSync(objs, { recursive: true, force: true });
  return {
    version,
    zip: relative(root, zipPath),
    bytes: total,
    files: [...meta.runtime.files, ...meta.mods.flatMap((m) => m.files)],
    mods: meta.mods.map((m) => m.manifest.id),
    warnings,
  };
}
