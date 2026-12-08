// The drone source's frames: NV12 (a Y plane, then interleaved U and V at half size each way),
// limited-range BT.709, to RGBA for a canvas.

export const nv12Size = (w: number, h: number) => (w * h * 3) / 2;

const clamp = (v: number) => (v < 0 ? 0 : v > 255 ? 255 : v);

/** `out` is w*h*4 bytes; w and h are even and nv12.length is nv12Size(w, h). */
export function nv12ToRgba(nv12: Uint8Array, w: number, h: number, out: Uint8ClampedArray): void {
  const uv = w * h;
  for (let y = 0; y < h; y++) {
    const row = y * w, crow = uv + (y >> 1) * w;
    for (let x = 0; x < w; x++) {
      const c = 1.164 * (nv12[row + x] - 16);
      const ci = crow + (x & ~1);
      const d = nv12[ci] - 128, e = nv12[ci + 1] - 128;
      const o = (row + x) * 4;
      out[o] = clamp(c + 1.793 * e);
      out[o + 1] = clamp(c - 0.213 * d - 0.533 * e);
      out[o + 2] = clamp(c + 2.112 * d);
      out[o + 3] = 255;
    }
  }
}
