// stream.ts — PC Display from the browser: a low-latency stream to the goggles over USB.
//
//   getDisplayMedia → (MediaStreamTrackProcessor) VideoFrame → [GPU canvas: 16:9 + black bars]
//   → WebCodecs VideoEncoder (H.264/H.265, realtime; ./encoder.ts picks the configuration)
//   → Annex-B → bridge protocol (./wire.ts) on the goggles' USB video interface
//   → pcdisplay_bridge → VC8000D hardware decode → zero-copy scan-out on the display's VIDEO0 plane.
//
// No ADB: the bridge is started through the control link (control 0, the web app's interface:
// a Launch that core.link turns into the menu's launch request, so the bridge runs as from the
// goggles' menu), then the stream uses the video interface (WebUSB claims per interface, so the
// web app's ADB connection is not touched).
//
// The protocol is eyepiece-pc's (protobuf, version 4): the bridge sends Info, the panel answers
// with one Configure (codec, mono layout) and starts sending video once that is acknowledged.
import { connectControl, openInterface, Role, USB_PROTOCOL, type ControlLink } from "#core/link.ts";
import { describe, pairName, refusal, select, type AccelPref, type Candidate, type CodecPref, type Probe, type Selection, type Want } from "./encoder.ts";
import { CODEC, CONFIGURE, CONTROL, EP_VERSION, RecordReader, decode, encode, type Incoming } from "./wire.ts";

// always the panel size: the goggles have no scaler (a smaller stream would be a small picture
// in the middle); the capture is scaled to fit on the PC (canvas below)
export const W = 1920, H = 1080;

export interface StreamOptions {
  usb: USBDevice;           // the goggles (the web app's granted device)
  control?: ControlLink | null;  // the web app's control link, when it holds control 0
  fps: number;              // 60 / 100 (panel runs at 100 Hz)
  bitrate: number;          // bit/s
  codec: CodecPref;         // an explicit codec is honoured or refused; only "auto" falls back
  accel: AccelPref;         // hardware / software encoder, same rule
  gopSeconds?: number;      // keyframe interval (default 2 s)
  headTracking?: boolean;   // MCU head orientation (Pose → onPose); off by default, setHeadTracking() later
  onPose?: (p: Pose) => void;
  onStatus?: (s: StreamStats) => void;
  onEncoder?: (e: ActualEncoder) => void;   // once the encoder runs
  onLog?: (line: string) => void;
  onStop?: (reason: string) => void;
}

/** The encoder that runs: the configuration it accepted and what its output says. */
export interface ActualEncoder {
  candidate: Candidate;
  summary: string;          // one line for the panel (./encoder.ts describe)
  codecString: string;      // from the encoder's first output (decoderConfig), else the configured one
  width: number; height: number;   // coded size from that output, else the configured one
}

export interface StreamStats {
  fps: number;                                      // encoded and sent, per second
  captureFps: number;                               // frames the screen capture delivered, per second
  trackFps: number | null;                          // the capture track's frame-rate setting
  source: string;                                   // captured size ("2560x1440"), before scaling
  mbps: number;
  sendToShownP50: number; sendToShownP95: number;   // ms, PC send → goggles display push
  captureToSendP50: number | null;                  // ms, capture → encoded+sent (if timestamps usable)
  encodeP50: number;                                // ms, frame into encoder → chunk out
  decodeP50: number;                                // ms, on the goggles
  dropped: number;                                  // on the goggles (cumulative)
  encDropped: number;                               // not encoded because the encoder was busy, this interval
  encoder: string;
}

// Pose: degrees, +yaw = right, +pitch = up, +roll = right ear down; yaw is relative to
// the direction at start / last recenter (pitch and roll are gravity-referenced).
export interface Pose { yaw: number; pitch: number; roll: number; tDevUs: number; }

export interface StreamHandle {
  readonly active: boolean;
  stop(reason?: string): Promise<void>;
  setHeadTracking(on: boolean): void;   // starts/stops the goggles' IMU stream
  recenter(): void;
}

const pct = (v: number[], q: number) => {
  if (!v.length) return NaN;
  const s = [...v].sort((a, b) => a - b);
  return s[Math.min(s.length - 1, Math.floor(s.length * q))];
};
const nowUs = () => Math.round(performance.now() * 1000);

/** VideoEncoder.isConfigSupported; false where WebCodecs is missing. */
export const browserProbe: Probe = async (config) =>
  typeof VideoEncoder !== "undefined" && !!(await VideoEncoder.isConfigSupported(config)).supported;

/** What the browser confirms for these choices at the panel size (no encoder is opened). */
export function probeEncoders(fps: number, bitrate: number, codec: CodecPref, accel: AccelPref): Promise<Selection> {
  return select({ codec, accel, fps, bitrate, width: W, height: H }, browserProbe);
}

/** This page's display refresh rate (requestAnimationFrame over ~0.5 s), or null if hidden. */
export function measureRefresh(ms = 500): Promise<number | null> {
  return new Promise((ok) => {
    if (typeof requestAnimationFrame === "undefined" || document.hidden) return ok(null);
    let n = 0, t0 = 0;
    const tick = (t: number) => {
      if (!t0) t0 = t;
      else n++;
      if (t - t0 < ms) requestAnimationFrame(tick);
      else ok(n > 5 ? Math.round(n / ((t - t0) / 1000)) : null);
    };
    requestAnimationFrame(tick);
  });
}

type Route = { chunk?: (ch: EncodedVideoChunk) => void; error?: (e: Error) => void };

/** Configure an encoder and check it with one black frame (catches what the probe can't). */
async function openEncoder(c: Candidate, route: Route):
    Promise<{ enc: VideoEncoder; actual: Pick<ActualEncoder, "codecString" | "width" | "height"> }> {
  let first: ((m: EncodedVideoChunkMetadata | undefined) => void) | undefined;
  let failed: ((e: Error) => void) | undefined;
  const enc = new VideoEncoder({
    output: (ch, meta) => { if (first) { first(meta); first = undefined; } else route.chunk?.(ch); },
    error: (e) => { if (failed) failed(e); else route.error?.(e); },
  });
  try {
    const meta = await new Promise<EncodedVideoChunkMetadata | undefined>((ok, fail) => {
      first = ok; failed = fail;
      setTimeout(() => fail(new Error("no output within 3 s")), 3000);
      enc.configure(c.config);
      const canvas = new OffscreenCanvas(W, H);
      const ctx = canvas.getContext("2d")!;
      ctx.fillStyle = "#000"; ctx.fillRect(0, 0, W, H);
      const f = new VideoFrame(canvas, { timestamp: 0 });
      enc.encode(f, { keyFrame: true });
      f.close();
    });
    failed = undefined;
    const d = meta?.decoderConfig;
    return { enc, actual: { codecString: d?.codec ?? c.config.codec, width: d?.codedWidth ?? W, height: d?.codedHeight ?? H } };
  } catch (e) {
    failed = undefined; first = undefined;
    try { enc.close(); } catch { /* ignore */ }
    throw e;
  }
}

export async function startStream(o: StreamOptions): Promise<StreamHandle> {
  const fps = o.fps;
  const gop = Math.max(1, Math.round((o.gopSeconds ?? 2) * fps));
  const say = (s: string) => o.onLog?.(s);

  if (!("VideoEncoder" in window)) throw new Error("WebCodecs VideoEncoder not available (use Chrome/Chromium)");

  // ---- encoder: the explicit codec and encoder, or Auto's first that works ----
  // (before the screen picker: a refusal should not cost the user a share dialog)
  const want: Want = { codec: o.codec, accel: o.accel, fps, bitrate: o.bitrate, width: W, height: H };
  const sel = await select(want, browserProbe);
  for (const [c, a] of sel.refused) say(`encoder: ${pairName(c, a)} not confirmed by the browser`);
  if (!sel.candidates.length) throw new Error(refusal(want, sel.refused));
  const route: Route = {};
  let opened: { enc: VideoEncoder; actual: ActualEncoder } | undefined;
  const failures: string[] = [];
  for (const c of sel.candidates) {
    try {
      const r = await openEncoder(c, route);
      opened = { enc: r.enc, actual: { candidate: c, summary: describe(c, want), ...r.actual } };
      break;
    } catch (e) {
      // confirmed but not working: Auto tries its next choice; an explicit choice has only this one
      const msg = `${pairName(c.codec, c.accel)} (${c.config.codec}) did not start: ${(e as Error).message}`;
      failures.push(msg);
      say("encoder: " + msg);
    }
  }
  if (!opened)
    throw new Error(failures.join("; ") + (want.codec === "auto" && want.accel === "auto" ? "; use eyepiece-pc" : "; choose Auto or another codec/encoder"));
  const { enc: encoder, actual } = opened;
  const cand = actual.candidate;
  const encName = pairName(cand.codec, cand.accel);
  say(`encoder: ${actual.summary}; first output ${actual.codecString} ${actual.width}x${actual.height}`);
  o.onEncoder?.(actual);

  // ---- capture (user picks screen/window) ----
  let media: MediaStream;
  try {
    media = await navigator.mediaDevices.getDisplayMedia({
      video: { frameRate: { ideal: fps, max: fps }, width: { ideal: W }, height: { ideal: H } } as MediaTrackConstraints,
      audio: false,
    });
  } catch (e) {
    try { encoder.close(); } catch { /* ignore */ }
    throw e;
  }
  const track = media.getVideoTracks()[0];
  try { (track as MediaStreamTrack & { contentHint: string }).contentHint = "motion"; } catch { /* ignore */ }
  const trackFps = () => track.getSettings().frameRate ?? null;
  // Chromium sends a captured frame only when the screen changed, so the capture rate is at most
  // the shared screen's refresh rate (a 60 Hz monitor gives 60 fps in the 100 fps mode)
  say(`capture: track frame rate ${trackFps() ?? "?"} (asked for ${fps})`);

  // ---- bridge on the goggles ----
  // A session bridge (-1: exits with this stream) through the control link; a running bridge
  // hands over through its lock. The answer comes once it serves the video interface.
  let video: Awaited<ReturnType<typeof openInterface>>;
  try {
    const own = !o.control;
    const control = o.control ?? await connectControl(o.usb, 0, Role.WEB_APP, "tinkerglass web app");
    try {
      const r = await control.launch({ entry: "pcdisplay", args: ["-1"], replace: true, readyTimeoutMs: 10000 });
      say(`tinkerglass: bridge started (pid ${r.pid})`);
    } finally {
      if (own) await control.close();            // control 0 is free again for the rest of the app
    }
    video = await openInterface(o.usb, USB_PROTOCOL.video, "video interface");
  } catch (e) {
    media.getTracks().forEach(t => t.stop());
    try { encoder.close(); } catch { /* ignore */ }
    throw e;
  }
  say(`tinkerglass: connected to PC Display's bridge over USB, encoder ${encName}, ${W}x${H}@${fps}, ${(o.bitrate / 1e6).toFixed(0)} Mbit/s`);
  // one transfer at a time, in order: records must not interleave
  let tail: Promise<void> = Promise.resolve();
  const writer = {
    write: (b: Uint8Array) => (tail = tail.then(() => video.send(b))),
    // a bridge that stopped reading holds the queued writes: the interface goes back regardless
    // (this page refuses another video pipe until it does)
    close: async () => { await Promise.race([tail.catch(() => {}), new Promise((ok) => setTimeout(ok, 1000))]); await video.close(); },
  };

  let running = true;
  let offsetUs: number | null = null, bestRtt = Infinity;
  const st = { sent: 0, bytes: 0, captured: 0, lat: [] as number[], cap: [] as number[], enc: [] as number[], dec: [] as number[],
               dropped: 0, encDropped: 0, source: "" };
  const capTs = new Map<number, number>();     // frame timestamp → performance.now() µs at encode()

  const send = (b: Uint8Array) => writer.write(b).catch(e => { if (running) stop("USB: " + (e as Error).message); });

  // ---- receive: Pong (clock sync), Frame (timings), Log, Info, acknowledgements ----
  const waiting = new Map<string, (status: number) => void>();       // request id → acknowledgement
  const onMessage = (m: Incoming) => {
    switch (m.type) {
      case "pose":
        o.onPose?.({ tDevUs: m.pose.deviceUs, yaw: m.pose.yaw, pitch: m.pose.pitch, roll: m.pose.roll });
        break;
      case "pong": {
        const rtt = nowUs() - m.pcUs;
        if (rtt < bestRtt) { bestRtt = rtt; offsetUs = m.deviceUs - (m.pcUs + rtt / 2); }
        break;
      }
      case "frame":
        st.dec.push(m.frame.decodeUs / 1000);
        st.dropped = m.frame.dropped;
        if (offsetUs !== null) st.lat.push((m.frame.shownUs - offsetUs - m.frame.ptsUs) / 1000);
        break;
      case "log": say("goggles: " + m.line); break;
      case "info":
        say(`tinkerglass: bridge v${m.info.version}, decoder=${["none", "software", "hardware"][m.info.decoder] ?? m.info.decoder}`);
        infoSeen?.(m.info.version);
        break;
      case "configure_ack": waiting.get(m.id)?.(m.status); waiting.delete(m.id); break;
    }
  };
  let infoSeen: ((version: number) => void) | undefined;
  const info = new Promise<number>((ok) => { infoSeen = ok; });
  (async () => {
    const records = new RecordReader();
    try {
      for (;;) {
        const value = await video.recv();
        for (const r of records.push(value)) onMessage(decode(r));
      }
    } catch { /* released, or a record that is not ours */ }
    if (running) stop("the bridge's USB connection ended");
  })();

  const ping = setInterval(() => void send(encode.ping(nowUs())), 1000);
  void send(encode.ping(nowUs()));

  // the one message that describes the stream (the decoder allocates its buffers from it); video
  // starts after the acknowledgement. The bridge refuses it (3) if a menu-started bridge already
  // decodes something else.
  const codecId = cand.codec === "hevc" ? CODEC.HEVC : CODEC.H264;
  const answer = new Promise<number>((ok) => waiting.set("1", ok));
  const abandon = async (why: string) => {            // before the stats exist
    running = false;
    clearInterval(ping);
    media.getTracks().forEach(t => t.stop());
    try { encoder.close(); } catch { /* ignore */ }
    try { await writer.close(); } catch { /* ignore */ }
    throw new Error(why);
  };
  const version = await Promise.race([info, new Promise<number>((ok) => setTimeout(() => ok(-1), 5000))]);
  if (version !== EP_VERSION)
    await abandon(version < 0 ? "the bridge did not answer" : `the bridge speaks protocol ${version}, this panel ${EP_VERSION}: update the mods`);
  void send(encode.configure("1", codecId));
  const status = await Promise.race([answer, new Promise<number>((ok) => setTimeout(() => ok(-1), 5000))]);
  if (status !== CONFIGURE.READY)
    await abandon(status === CONFIGURE.UNSUPPORTED
      ? "the bridge is already showing something else: close PC Display on the goggles and start it again"
      : status < 0 ? "the bridge did not acknowledge the stream" : `the bridge refused the stream (status ${status})`);
  const setHeadTracking = (on: boolean) => { if (running) void send(encode.control(CONTROL.HEADTRACK, on)); };
  const recenter = () => { if (running) void send(encode.control(CONTROL.RECENTER)); };
  if (o.headTracking) setHeadTracking(true);

  // ---- encoder output → goggles ----
  route.chunk = (chunk) => {
    const t = nowUs();
    const tIn = capTs.get(chunk.timestamp);
    capTs.delete(chunk.timestamp);
    if (tIn !== undefined) st.enc.push((t - tIn) / 1000);
    // capture → send, if the frame timestamp is on the performance.now() clock (Chromium: yes)
    const age = t - chunk.timestamp;
    if (age > 0 && age < 500_000) st.cap.push(age / 1000);
    const au = new Uint8Array(chunk.byteLength);
    chunk.copyTo(au);
    // the codec per access unit must match the acknowledged Configure, or the bridge drops us
    void send(encode.video(t, codecId, chunk.type === "key", au));
    st.sent++; st.bytes += chunk.byteLength;
  };
  route.error = (e) => { if (running) stop("encoder: " + e.message); };

  // ---- frames: 16:9 + black bars on a GPU canvas when the source isn't W×H ----
  const canvas = new OffscreenCanvas(W, H);
  const ctx = canvas.getContext("2d", { alpha: false, desynchronized: true })!;
  let n = 0;
  const encodeFrame = (f: VideoFrame) => {
    if (!running) { f.close(); return; }
    st.captured++;
    st.source = `${f.displayWidth}x${f.displayHeight}`;
    if (encoder.encodeQueueSize > 1) { st.encDropped++; f.close(); return; }   // never queue: drop
    let frame = f;
    if (f.displayWidth !== W || f.displayHeight !== H) {
      const s = Math.min(W / f.displayWidth, H / f.displayHeight);
      const w = Math.round(f.displayWidth * s), h = Math.round(f.displayHeight * s);
      ctx.fillStyle = "#000"; ctx.fillRect(0, 0, W, H);
      ctx.drawImage(f, (W - w) >> 1, (H - h) >> 1, w, h);
      frame = new VideoFrame(canvas, { timestamp: f.timestamp });
      f.close();
    }
    capTs.set(frame.timestamp, nowUs());
    encoder.encode(frame, { keyFrame: n++ % gop === 0 });
    frame.close();
  };

  let readerAbort: (() => void) | null = null;
  const MSTP = (window as unknown as { MediaStreamTrackProcessor?: new (o: { track: MediaStreamTrack }) => { readable: ReadableStream<VideoFrame> } }).MediaStreamTrackProcessor;
  if (MSTP) {
    const r = new MSTP({ track }).readable.getReader();
    readerAbort = () => { void r.cancel(); };
    (async () => {
      try { for (;;) { const { value, done } = await r.read(); if (done) break; encodeFrame(value); } } catch { /* stopped */ }
    })();
  } else {
    // without MediaStreamTrackProcessor: one frame per repaint of a video element, so at most
    // this PC's display refresh rate
    say("capture: no MediaStreamTrackProcessor in this browser, frames are taken at the page's refresh rate");
    const v = document.createElement("video");
    v.srcObject = media; v.muted = true; await v.play();
    const cb = () => { if (!running) return; encodeFrame(new VideoFrame(v, { timestamp: nowUs() })); v.requestVideoFrameCallback(cb); };
    v.requestVideoFrameCallback(cb);
  }
  track.addEventListener("ended", () => stop("screen share ended"));

  // ---- stats ----
  let tLast = performance.now(), sentLast = 0, bytesLast = 0, capLast = 0, encDropLast = 0;
  const statT = setInterval(() => {
    const t = performance.now(), dt = (t - tLast) / 1000;
    o.onStatus?.({
      fps: (st.sent - sentLast) / dt, captureFps: (st.captured - capLast) / dt, trackFps: trackFps(), source: st.source,
      mbps: (st.bytes - bytesLast) * 8 / dt / 1e6,
      sendToShownP50: pct(st.lat, 0.5), sendToShownP95: pct(st.lat, 0.95),
      captureToSendP50: st.cap.length ? pct(st.cap, 0.5) : null,
      encodeP50: pct(st.enc, 0.5), decodeP50: pct(st.dec, 0.5),
      dropped: st.dropped, encDropped: st.encDropped - encDropLast, encoder: encName,
    });
    tLast = t; sentLast = st.sent; bytesLast = st.bytes; capLast = st.captured; encDropLast = st.encDropped;
    st.lat = []; st.cap = []; st.enc = []; st.dec = [];
  }, 3000);

  async function stop(reason = "stopped") {
    if (!running) return;
    running = false;
    clearInterval(ping); clearInterval(statT);
    readerAbort?.();
    media.getTracks().forEach(t => t.stop());
    try { encoder.close(); } catch { /* ignore */ }
    void send(encode.control(CONTROL.QUIT));   // the -1 bridge exits → UI restored; the close waits for it, bounded
    try { await writer.close(); } catch { /* ignore */ }   // releases the video interface
    o.onStop?.(reason);
  }

  return { get active() { return running; }, stop, setHeadTracking, recenter };
}
