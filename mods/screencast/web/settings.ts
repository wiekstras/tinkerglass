// Screen Cast's network defaults (mod.json `config`), for `tg screencast --host` and `--discover`.
import manifest from "../mod.json" with { type: "json" };

const c = manifest.config;
export const DEFAULTS = { port: Number(c.port.default), discoveryPort: Number(c.discovery_port.default) };

/** The listener settings `web/Listeners.svelte` shows and checks; the mod card's form leaves them out. */
export const LISTENER_FIELDS = ["port", "discovery", "discovery_port"] as const;

/** Why a port setting is refused, or null; the bridge would use the default for it. */
export const portError = (v: string): string | null =>
  /^[1-9]\d{0,4}$/.test(v) && Number(v) <= 65535 ? null : "a port is a number from 1 to 65535";
