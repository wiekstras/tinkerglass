// `tg network`: the network mod's settings from the command line, checked as the goggles' program checks them
// (mods/network/web/settings.ts); the password is shown only when asked for.
import { AP_ADDRESS, apChannel, BANDS, CHANNELS_5G, FIELDS, invalid, LIMITS, MODES, problems, pskState, type Band, type Mode, type Network } from "../../../mods/network/web/settings.ts";

/** Flags the command takes besides the settings. */
const OTHER = ["show-psk", "json", "serial"];

/** The settings the flags change, checked; an unknown flag is refused rather than ignored (a
 *  mistyped password flag must not look like it worked). */
export function networkChanges(flags: Map<string, string | true>): Partial<Network> {
  for (const k of flags.keys()) if (!(FIELDS as readonly string[]).includes(k) && !OTHER.includes(k)) throw new Error(`unknown flag --${k}`);
  const out: Partial<Network> = {};
  for (const field of FIELDS) {
    const v = flags.get(field);
    if (v === undefined) continue;
    if (v === true) throw new Error(field === "psk" || field === "ap_psk" ? "--psk needs a value: --psk=PASSWORD, or --psk= for an open network" : `--${field} needs a value`);
    const why = invalid(field, v);
    if (why) throw new Error(`--${field} ${why}`);
    if (field === "mode") out.mode = v as Mode;
    else if (field === "band") out.band = v as Band;
    else if (field === "channel") out.channel = Number(v);
    else out[field] = v;
  }
  return out;
}

const MODE: Record<Mode, string> = {
  off: "off: nothing is brought up, and a link that is up goes down (Screen Cast uses USB)",
  ap: "ap: the goggles' own Wi-Fi hotspot",
  join: "join: the goggles join a Wi-Fi network",
};
const BAND: Record<Band, string> = {
  auto: "auto: any channel",
  "5low": "5low: 5 GHz channels 36 to 48 only (for flying a DJI O3)",
  "5": "5: 5 GHz below 5.725 GHz",
  "24": "24: 2.4 GHz only",
};
const PSK = { default: "the public default: change it (--psk=PASSWORD)", open: "none: an open network", set: "set (--show-psk shows it)" };

/** Human lines; the password only with `showPsk`. */
export function networkText(n: Network, showPsk: boolean): string {
  const lines = [
    `mode:      ${MODE[n.mode]}`,
    `join:      ${n.ssid || "(not set: --ssid=NAME)"}`,
    `join pass: ${showPsk ? (n.psk || "(none)") : n.psk ? "set" : "none"}`,
    `hotspot:   ${n.ap_ssid}`,
    `hot. pass: ${showPsk ? (n.ap_psk || "(none: an open network)") : PSK[pskState(n.ap_psk)]}`,
    `channel:   ${apChannel(n)} (${n.channel_5g === "off" ? "2.4 GHz" : "5 GHz, --channel_5g"}, hotspot only)`,
    `band:      ${BAND[n.band]}`,
    `country:   ${n.country || "not set (a 5 GHz hotspot needs it: --country=US, DE, JP …)"}`,
  ];
  if (n.mode === "ap") lines.push(`address:   ${AP_ADDRESS}`);
  else if (n.mode === "join") lines.push("address:   given by the network's DHCP");
  for (const [f, why] of Object.entries(problems(n))) lines.push(`warning: the network program refuses the stored --${f}: it ${why}`);
  lines.push(
    "Tinkerglass → Wi-Fi on the goggles brings it up and down; Screen Cast brings it up itself when the mode is not off. A change applies at once: a link that is up comes up again with it.",
    n.mode === "off" ? "watch:     tg screencast (USB)" : "watch:     tg screencast --discover, or --host=ADDRESS",
  );
  return lines.join("\n");
}

/** For --json: the password's state, its value only with `showPsk`. */
export function networkJson(n: Network, showPsk: boolean) {
  const { psk, ap_psk, ...rest } = n;
  return { ...rest, pskState: pskState(ap_psk), ...(showPsk ? { psk, ap_psk } : {}), address: n.mode === "ap" ? AP_ADDRESS : null, problems: problems(n) };
}

export const NETWORK_USAGE = `tg network [--mode=${MODES.join("|")}] [--ssid=JOIN_NAME] [--psk=JOIN_PASSWORD] [--ap_ssid=HOTSPOT_NAME] [--ap_psk=HOTSPOT_PASSWORD] [--channel=${LIMITS.channelMin}..${LIMITS.channelMax}] [--channel_5g=${CHANNELS_5G.join("|")}] [--band=${BANDS.join("|")}] [--country=CC] [--show-psk]`;
