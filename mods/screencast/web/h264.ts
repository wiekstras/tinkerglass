// H.264 Annex-B access units of the liveview source (bridge/bridge.h, pixfmt H264): what the PC
// needs from them to start a decoder. Pure functions; the WebCodecs player is player.ts.

export interface Nal { type: number; /** payload start, after the start code */ start: number; end: number }

/** The NAL units of an Annex-B buffer (3- or 4-byte start codes). */
export function splitAnnexB(data: Uint8Array): Nal[] {
  const out: Nal[] = [];
  let prev = -1;
  for (let i = 0; i + 2 < data.length; ) {
    if (data[i + 2] > 1) { i += 3; continue; }
    if (data[i] === 0 && data[i + 1] === 0 && data[i + 2] === 1) {
      if (prev >= 0) out[out.length - 1].end = i;
      prev = i + 3;
      if (prev < data.length) out.push({ type: data[prev] & 31, start: prev, end: data.length });
      i += 3;
    } else i++;
  }
  // a 4-byte start code leaves a zero byte at the end of the NAL before it
  for (const n of out) while (n.end > n.start + 1 && data[n.end - 1] === 0 && n.end < data.length) n.end--;
  return out;
}

export interface AccessUnit {
  /** holds an IDR slice: a decoder can start here if it has the SPS and PPS */
  key: boolean;
  sps?: Uint8Array;
  pps?: Uint8Array;
  /** the WebCodecs codec string of the SPS, "avc1.PPCCLL" */
  codec?: string;
}

export function codecOf(sps: Uint8Array): string {
  // sps[0] is the NAL header; profile_idc, constraint flags, level_idc follow
  const h = (b: number) => b.toString(16).padStart(2, "0");
  return `avc1.${h(sps[1])}${h(sps[2])}${h(sps[3])}`;
}

export function accessUnit(data: Uint8Array): AccessUnit {
  const au: AccessUnit = { key: false };
  for (const n of splitAnnexB(data)) {
    if (n.type === 5) au.key = true;
    else if (n.type === 7 && n.end - n.start >= 4 && !au.sps) {
      au.sps = data.subarray(n.start, n.end);
      au.codec = codecOf(au.sps);
    } else if (n.type === 8 && !au.pps) au.pps = data.subarray(n.start, n.end);
  }
  return au;
}
