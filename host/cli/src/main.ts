// tg — tinkerglass CLI. Every command supports --json; exit code 0 = success.
// Commands live here (build, proto: build.ts, gen.ts, genproto.ts), commands.ts (device), web.ts
// (web) and devtest.ts (tests). Those for developing tinkerglass itself are `tg dev <command>`
// (registered as "dev <command>"); the old top-level names of the moved ones still work, unlisted.
import { build } from "./build.ts";
import "./commands.ts";
import "./devtest.ts";
import "./remote.ts";
import { generateProto, generateProtoTs } from "./genproto.ts";
import { alias, commands, DEV, register, ROOT, twoWord, type Args, type Out } from "./registry.ts";
import "./web.ts";

export function parseArgs(argv: string[]): Args {
  const flags = new Map<string, string | true>();
  const pos: string[] = [];
  for (let i = 0; i < argv.length; i++) {
    const a = argv[i];
    if (a === "--") { pos.push(...argv.slice(i + 1)); break; }
    if (a.startsWith("--")) {
      const eq = a.indexOf("=");
      if (eq > 0) flags.set(a.slice(2, eq), a.slice(eq + 1));
      else flags.set(a.slice(2), true);
    } else if (a === "-f") flags.set("follow", true);
    else pos.push(a);
  }
  let cmd = pos.shift() ?? "help";
  if (cmd === "dev") cmd = pos.length ? `${DEV}${pos.shift()}` : "help";
  else if (twoWord(cmd, pos)) cmd = `${cmd} ${pos.shift()}`;
  return { cmd, pos, flags, json: flags.has("json") };
}

register(`${DEV}build`, {
  summary: "regenerate generated code, compile runtime, core and mods with the NDK; write out/tinkerglass-<version>.zip",
  usage: "tg dev build [--only=<id,...>] [--experimental]",
  run: async (a, out) => {
    const only = typeof a.flags.get("only") === "string" ? String(a.flags.get("only")).split(",") : undefined;
    const r = await build(ROOT, { only, experimental: a.flags.has("experimental"), log: a.json ? undefined : (s) => out(s) });
    for (const w of r.warnings) out(`warning: ${w}`);
    out(`${r.zip}: ${r.mods.length} module(s), ${r.files.length} files, ${(r.bytes / 1024).toFixed(0)} KB code`, { ok: true, ...r });
    return 0;
  },
});

register(`${DEV}proto`, {
  summary: "regenerate the protobuf code; --ts-only generates only the host TypeScript, --from=<eyepiece-pc checkout> takes that repository's bridge schema first",
  usage: "tg dev proto [--ts-only | --from=dir]",
  run: async (a, out) => {
    const from = a.flags.get("from");
    if (from === true) { out("--from needs a directory: --from=../eyepiece-pc", { ok: false }); return 2; }
    if (a.flags.has("ts-only") && from !== undefined) { out("--ts-only cannot be combined with --from", { ok: false }); return 2; }
    const changed = a.flags.has("ts-only") ? generateProtoTs(ROOT) : generateProto(ROOT, from);
    out(changed.length ? changed.map((c) => `updated ${c}`).join("\n") : "up to date", { ok: true, changed });
    return 0;
  },
});

// moved under `tg dev`; the old names keep working (scripts, notes, habits) but are not listed
for (const c of ["build", "proto", "push", "shell", "open", "snap", "key"]) alias(c, `${DEV}${c}`);

const WIDTH = Math.min(Math.max(process.stdout.columns || 100, 60), 100);

/** Break text at spaces into lines of at most `width` characters. */
function wrap(text: string, width: number): string[] {
  const lines: string[] = [];
  let line = "";
  for (const word of text.split(" ")) {
    if (line && line.length + 1 + word.length > width) { lines.push(line); line = word; }
    else line = line ? `${line} ${word}` : word;
  }
  if (line) lines.push(line);
  return lines;
}

function help(out: Out) {
  const lines = [
    "tg — tinkerglass CLI (Node >= 24). Add --json to any command for machine output.",
    "Device commands use the system adb (--serial=S picks a device), or the network with --host=<address[:port]> (or TG_HOST) after tg remote pair.",
    "",
  ];
  const listed = Object.entries(commands).filter(([, c]) => !c.hidden);
  const list = (dev: boolean) => {
    // the usage on a line of its own, its description below it, wrapped (never at the terminal's edge)
    for (const [n, c] of listed) if (n.startsWith(DEV) === dev) lines.push(`  ${c.usage}`, ...wrap(c.summary, WIDTH - 6).map((l) => `      ${l}`));
  };
  list(false);
  lines.push("", "Developing tinkerglass (build this tree, try it in RAM, drive the goggles, test):");
  list(true);
  out(lines.join("\n"), { ok: true, commands: Object.fromEntries(listed.map(([n, c]) => [n, c.usage])) });
}

export async function main(argv: string[]): Promise<number> {
  const a = parseArgs(argv);
  const out: Out = (human, data) => {
    if (a.json) process.stdout.write(JSON.stringify(data ?? { ok: true, message: human }) + "\n");
    else if (human) process.stdout.write(human + "\n");
  };
  if (a.cmd === "help" || a.flags.has("help")) { help(out); return 0; }
  const c = commands[a.cmd];
  if (!c) {
    out(`unknown command: ${a.cmd} (see ./tg help)`, { ok: false, error: `unknown command ${a.cmd}` });
    return 2;
  }
  try {
    return await c.run(a, out);
  } catch (e) {
    const msg = e instanceof Error ? e.message : String(e);
    out(`error: ${msg}`, { ok: false, error: msg });
    return 1;
  }
}

main(process.argv.slice(2)).then((code) => process.exit(code));
