// The network mod's settings (mod.json `config`), checked as the program checks them
// (src/net_config.c). Shared by the panel and `tg network`.
import { device } from "#core/contract.ts";
import manifest from "../mod.json" with { type: "json" };

export type Mode = "off" | "ap" | "join";
export const MODES: readonly Mode[] = ["off", "ap", "join"];
/** Where the radio may scan, join and host (src/wifi_band.c). `5low` is the setting for flying a DJI O3. */
export type Band = "auto" | "5low" | "5" | "24";
export const BANDS: readonly Band[] = ["auto", "5low", "5", "24"];

/** The settings, named as their config keys. */
export const FIELDS = ["mode", "ssid", "psk", "ap_ssid", "ap_psk", "channel", "channel_5g", "band", "country"] as const;
export type Field = (typeof FIELDS)[number];

export interface Network {
  mode: Mode;
  ssid: string;
  psk: string;
  ap_ssid: string;
  ap_psk: string;
  /** The hotspot's 2.4 GHz channel, used while `channel_5g` is "off". */
  channel: number;
  /** "off" or a 5 GHz channel the hotspot uses instead of `channel`. */
  channel_5g: string;
  band: Band;
  /** A 5 GHz hotspot's regulatory country ("" when unset: the driver starts no 5 GHz hotspot without one). */
  country: string;
}

const c = manifest.config;
/** channel_5g's choices: "off" and the 5 GHz channels. */
export const CHANNELS_5G: readonly string[] = c.channel_5g.options;
export const DEFAULTS: Network = {
  mode: c.mode.default as Mode, ssid: c.ssid.default, psk: c.psk.default, ap_ssid: c.ap_ssid.default, ap_psk: c.ap_psk.default, channel: c.channel.default,
  channel_5g: c.channel_5g.default, band: c.band.default as Band, country: c.country.default,
};
/** The goggles' address on their own hotspot. */
export const AP_ADDRESS = device.wifi.ap_address;
export const LIMITS = {
  ssidMax: device.wifi.ssid_max, pskMin: device.wifi.psk_min, pskMax: device.wifi.psk_max,
  channelMin: device.wifi.channel_min, channelMax: device.wifi.channel_max,
};

/** The channel the hotspot runs on, as the program picks it. */
export const apChannel = (n: Pick<Network, "channel" | "channel_5g">): number => (n.channel_5g === "off" ? n.channel : Number(n.channel_5g));

/** The channels band allows, as the program's band_freqs (null: any). */
export function bandChannels(band: Band): number[] | null {
  const span = (a: number, b: number, step: number) => Array.from({ length: (b - a) / step + 1 }, (_, i) => a + i * step);
  switch (band) {
    case "auto": return null;
    case "5low": return span(36, 48, 4);
    case "5": return [...span(36, 64, 4), ...span(100, 140, 4)];
    case "24": return span(1, 13, 1);
  }
}

const COUNTRY = /^[A-Z]{2}$/;

const utf8 = new TextEncoder();

/** Quotes, backslashes and control characters go into hostapd's and wpa_supplicant's files
 *  unescaped, so the program refuses them; `ascii`: anything outside printable ASCII too. */
function badText(s: string, ascii: boolean): boolean {
  for (const ch of s) {
    const u = ch.codePointAt(0)!;
    if (u < 0x20 || u === 0x7f || ch === '"' || ch === "\\" || (ascii && u > 0x7e)) return true;
  }
  return false;
}

/** Why the program would refuse `value` (as stored: numbers in decimal) for `field`, or null. */
export function invalid(field: Field, value: string): string | null {
  switch (field) {
    case "mode":
      return MODES.includes(value as Mode) ? null : "must be off, ap or join";
    case "ssid":
    case "ap_ssid": {
      const n = utf8.encode(value).length;
      if (field === "ssid" && n === 0) return null;
      if (n < 1 || n > LIMITS.ssidMax) return `must be 1 to ${LIMITS.ssidMax} bytes${n ? ` (this is ${n})` : ""}`;
      return badText(value, false) ? "cannot contain quotes, backslashes or control characters" : null;
    }
    case "psk":
    case "ap_psk":
      if (badText(value, true)) return "cannot contain quotes, backslashes, control or non-ASCII characters";
      return value.length && (value.length < LIMITS.pskMin || value.length > LIMITS.pskMax)
        ? `must be empty (an open network) or ${LIMITS.pskMin} to ${LIMITS.pskMax} characters (this is ${value.length})` : null;
    case "channel":
      return /^\d{1,3}$/.test(value) && Number(value) >= LIMITS.channelMin && Number(value) <= LIMITS.channelMax
        ? null : `must be ${LIMITS.channelMin} to ${LIMITS.channelMax}`;
    case "channel_5g":
      return CHANNELS_5G.includes(value) ? null : `must be ${CHANNELS_5G.join(", ")}`;
    case "band":
      return BANDS.includes(value as Band) ? null : `must be ${BANDS.join(", ")}`;
    case "country":
      return value === "" || COUNTRY.test(value) ? null : "must be a two-letter country code in capitals (US, DE, JP …), or empty";
  }
}

/** The settings as the program uses them: a missing or unusable value is its default, a channel out of range the nearest one. */
export function fromConfig(cfg: Record<string, string>): Network {
  const ch = /^\d+$/.test(cfg.channel ?? "") ? Number(cfg.channel) : DEFAULTS.channel;
  return {
    mode: MODES.includes(cfg.mode as Mode) ? (cfg.mode as Mode) : DEFAULTS.mode,
    ssid: cfg.ssid ?? DEFAULTS.ssid,
    psk: cfg.psk ?? DEFAULTS.psk,
    ap_ssid: cfg.ap_ssid ?? DEFAULTS.ap_ssid,
    ap_psk: cfg.ap_psk ?? DEFAULTS.ap_psk,
    channel: Math.min(Math.max(ch, LIMITS.channelMin), LIMITS.channelMax),
    channel_5g: CHANNELS_5G.includes(cfg.channel_5g ?? "") ? cfg.channel_5g! : DEFAULTS.channel_5g,
    band: BANDS.includes(cfg.band as Band) ? (cfg.band as Band) : DEFAULTS.band,
    country: COUNTRY.test(cfg.country ?? "") ? cfg.country! : DEFAULTS.country,
  };
}

/** Values as the goggles store them, keyed by config key. */
export function toConfig(n: Partial<Network>): Record<string, string> {
  return Object.fromEntries(Object.entries(n).map(([f, v]) => [f, String(v)]));
}

/** What the program refuses of these settings, by field; for a join an empty `ssid`; for a hotspot also its
 *  channel outside the band (on `channel_5g` when that is set, else on `channel`) and a 5 GHz channel without a
 *  country. */
export function problems(n: Partial<Network>): Partial<Record<Field, string>> {
  const out: Partial<Record<Field, string>> = {};
  for (const [f, v] of Object.entries(n) as [Field, Network[Field]][]) {
    const why = invalid(f, String(v));
    if (why) out[f] = why;
  }
  if (n.mode === "join" && n.ssid === "") out.ssid = "is needed to join a network";
  if (n.mode !== "ap" || n.channel === undefined || n.channel_5g === undefined || out.channel || out.channel_5g) return out;
  const ch = apChannel({ channel: n.channel, channel_5g: n.channel_5g });
  const which = n.channel_5g === "off" ? "channel" : "channel_5g";
  const allowed = n.band && !out.band ? bandChannels(n.band) : null;
  if (allowed && !allowed.includes(ch)) out[which] = `is outside band ${n.band}`;
  if (ch > 14 && n.country !== undefined && !COUNTRY.test(n.country) && !out.country)
    out.country = `is needed for a 5 GHz hotspot (channel ${ch})`;
  return out;
}

export type PskState = "default" | "open" | "set";
/** The password without showing it: the public default, none (an open network), or one of the user's. */
export const pskState = (psk: string): PskState => (psk === DEFAULTS.ap_psk ? "default" : psk ? "set" : "open");
