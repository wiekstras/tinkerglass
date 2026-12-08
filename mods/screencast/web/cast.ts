// One Screen Cast session from a PC (the web panel and `tg screencast`): start the bridge
// through the control link, take the USB video interface, say HELO, and hand each frame over.
import { device, devPath } from "#core/contract.ts";
import { connectControl, openInterface, Role, USB_PROTOCOL, type ControlLink, type UsbInterface } from "#core/link.ts";
import { accessUnit, type AccessUnit } from "./h264.ts";
import type { Health } from "./health.ts";
import { hello, newNonce, PIXFMT, ping, quit, Reader, type Info, type Want } from "./wire.ts";

export interface CastOptions {
  usb: USBDevice;
  /** an open control link (the web app's); without one, control 0 is opened for the launch */
  control?: ControlLink | null;
  role: Role;
  client: string;
  want: Want;
  /** fed with everything the session learns (frames, STAT, clock, the end); the caller reads it */
  health: Health;
  /** `au`: what the H.264 access unit holds (null for other formats) */
  onFrame: (data: Uint8Array, info: Info, ptsUs: number, au: AccessUnit | null) => void;
  onLog?: (line: string) => void;
  /** gives up the start: the interface goes back, and no bridge is launched after it */
  signal?: AbortSignal;
}

/** A liveview source that gives no frame within this long is taken as unavailable. */
const FIRST_FRAME_MS = 4000;
/** Stopping waits this long for QUIT to go out, and again for the interface to close. */
const STOP_WAIT_MS = 1000;
/** A started cast that hears nothing this long has lost its bridge (STAT comes every second): one
 *  that was replaced or killed sends no DONE, and the read just waits while tg-usbd keeps ep0. */
const SILENT_MS = 4000;

export interface Cast {
  info: Info;
  /** resolves with why the session ended */
  ended: Promise<string>;
  /** the session ended on a USB or parsing error or a bridge gone silent, not because either side ended it */
  failed: () => boolean;
  stop: (why?: string) => Promise<void>;
}

/** Replaces the USB video interface: the demo page and the host tests play a recorded stream.
 *  With `usb`, only for that device, so a real one connected later in the same page is not replaced. */
export const seam: { video?: () => Promise<UsbInterface>; usb?: USBDevice; control?: () => Promise<ControlLink> } = {};

const LOG = devPath("run", `screencast/${device.files.bridge_log}`);

/** Start the bridge, replacing a running one; a refusal carries the last line of its log. */
async function launch(control: ControlLink): Promise<number> {
  try {
    return (await control.launch({ entry: "screencast", replace: true, readyTimeoutMs: 10000 })).pid;
  } catch (e) {
    const log = await control.readWhole(LOG).catch(() => null);
    const last = log ? new TextDecoder().decode(log).trim().split("\n").pop()?.replace(/^\d+ /, "") : undefined;
    throw new Error(last ? `${(e as Error).message}: ${last}` : (e as Error).message);
  }
}

const CANCELLED = "the start was cancelled";

/** Our own control links whose release has not settled, per device. WebUSB releases by interface
 *  number, so control 0 stays ours until then, also after a start gave up waiting for it. */
const releasing = new WeakMap<USBDevice, Promise<void>>();

function release(usb: USBDevice, link: ControlLink): Promise<void> {
  const done = link.close().catch(() => {});
  releasing.set(usb, done);
  void done.then(() => { if (releasing.get(usb) === done) releasing.delete(usb); });
  return done;
}

export async function startCast(o: CastOptions): Promise<Cast> {
  const cancelled = new Promise<string>((ok) => {
    if (o.signal?.aborted) ok(CANCELLED);
    else o.signal?.addEventListener("abort", () => ok(CANCELLED), { once: true });
  });
  // a start that fails before the session ends the health it was given: the panel shows why, not "connecting"
  const startFailed = (e: unknown) => { o.health.end(e instanceof Error ? e.message : String(e)); return e; };
  // Claim video first: a launch replaces a running bridge, which must not happen when this claim would be refused.
  const fake = seam.video && (!seam.usb || seam.usb === o.usb) ? seam.video : null;
  let video: UsbInterface;
  try {
    if (!o.control && releasing.has(o.usb)) throw new Error("the control interface of the last start is still being released: try again");
    video = await (fake ?? (() => openInterface(o.usb, USB_PROTOCOL.video, "video interface")))();
  } catch (e) {
    throw startFailed(e);
  }
  const own = !o.control;
  let control: ControlLink | null = o.control ?? null;
  let released = false;
  try {
    if (o.signal?.aborted) throw new Error(CANCELLED);
    if (!control) control = await (fake && seam.control ? seam.control() : connectControl(o.usb, 0, o.role, o.client));
    const link = control;
    const launching = (async () => {
      if (o.signal?.aborted) throw new Error(CANCELLED);
      return await launch(link);
    })();
    // A cancel does not wait for a launch already sent: its bridge never gets a HELO and gives the
    // interface back after FIRST_CLIENT_S. No QUIT for it either: an unanswered QUIT stays in the
    // endpoint and would end the next PC's cast.
    const pid = await Promise.race([launching, cancelled]);
    if (typeof pid === "string" || o.signal?.aborted) throw new Error(CANCELLED);
    o.onLog?.(`bridge started (pid ${pid})`);
    if (own) {
      released = true;
      await Promise.race([release(o.usb, link), cancelled]);   // `releasing` still guards control 0 until it settles
    }
    if (o.signal?.aborted) throw new Error(CANCELLED);
  } catch (e) {
    // our own control pipe goes first: a retry that gets the video interface claims control 0
    // again, and a release of the old pipe after that would take the retry's claim with it
    if (own && control && !released) await Promise.race([release(o.usb, control), new Promise((ok) => setTimeout(ok, STOP_WAIT_MS))]);
    await video.close().catch(() => {});
    throw startFailed(e);
  }
  const nonce = newNonce();
  const reader = new Reader(nonce);
  let info: Info | null = null;
  let running = true, failed = false;
  let finish!: (why: string) => void;
  const ended = new Promise<string>((ok) => { finish = ok; });
  let gotInfo!: (i: Info) => void;
  const infoSeen = new Promise<Info>((ok) => { gotInfo = ok; });
  let tail: Promise<void> = Promise.resolve();
  let heard = performance.now();
  // a USB failure or a silent bridge after the start ends the cast as failed and releases the interface
  const lost = (why: string) => { if (running) { failed = true; void stop(why); } };
  const send = (b: Uint8Array) => (tail = tail.then(() => video.send(b)).catch((e) => lost(`USB: ${(e as Error).message}`)));
  const pinger = setInterval(() => {
    if (info && performance.now() - heard > SILENT_MS) lost(`the Screen Cast bridge sent nothing for ${SILENT_MS / 1000} s`);
    else send(ping(performance.now() * 1000));
  }, 1000);
  const h = o.health;
  let gotFrame!: () => void;
  const firstFrame = new Promise<void>((ok) => { gotFrame = ok; });

  // every caller waits for the one shutdown: a retry must not start while it can still end the shared health
  let stopping: Promise<void> | undefined;
  const stop = (why = "stopped") => stopping ??= (async () => {
    running = false;
    clearInterval(pinger);
    // only once answered: a QUIT the bridge never read stays in the endpoint after the HELO before
    // it, and a later bridge would answer that HELO and then end the next PC's cast on it
    if (info) send(quit());
    // the bridge may be gone or not reading: QUIT and the close are best-effort, bounded
    await Promise.race([tail, new Promise((ok) => setTimeout(ok, STOP_WAIT_MS))]);
    await Promise.race([video.close().catch(() => {}), new Promise((ok) => setTimeout(ok, STOP_WAIT_MS))]);
    h.end(why);
    finish(why);
  })();
  (async () => {
    try {
      while (running) {
        const chunk = await video.recv();
        if (!running) break;              // stop() ran while the read was pending: nothing more reaches the caller
        heard = performance.now();
        h.rx(chunk.length);
        for (const m of reader.push(chunk)) {
          if (!running) break;
          if (m.type === "info") { info = m.info; h.start(m.info); gotInfo(m.info); }
          else if (m.type === "frame" && info) {
            const au = info.pixfmt === PIXFMT.H264 ? accessUnit(m.data) : null;
            h.frame(m.data.length, au ? au.key : true, m.ptsUs);
            o.onFrame(m.data, info, m.ptsUs, au);
            gotFrame();
          }
          else if (m.type === "stat") h.stat(m.stat);
          else if (m.type === "pong") h.clock.sample(m.pcUs, m.deviceUs, performance.now() * 1000);
          else if (m.type === "done") { await stop(`the goggles ended the cast: ${m.reason}`); return; }
        }
      }
    } catch (e) {
      lost(`USB: ${(e as Error).message}`);
    }
  })();
  send(ping(performance.now() * 1000));
  send(hello(nonce, o.want));
  let timedOut!: (why: string) => void;
  const timeout = new Promise<string>((ok) => { timedOut = ok; });
  // the drone source answers once its first frame is in: the bridge waits for each of two channels
  const answerMs = o.want.format === "nv12" ? 2 * device.liveview_clean.first_frame_ms + 6000 : 5000;
  const timer = setTimeout(() => timedOut("the Screen Cast bridge did not answer on the USB video interface"), answerMs);
  const first = await Promise.race([infoSeen, ended, timeout, cancelled]);
  clearTimeout(timer);
  if (typeof first === "string") {
    await stop(first);
    throw new Error(first);
  }
  {
    let late!: (why: string) => void;
    const lateness = new Promise<string>((ok) => { late = ok; });
    const t = setTimeout(() => late(`no frame within ${FIRST_FRAME_MS / 1000} s`), FIRST_FRAME_MS);
    const r = await Promise.race([firstFrame, ended, lateness, cancelled]);
    clearTimeout(t);
    if (typeof r === "string") {
      await stop(r);
      throw new Error(r);
    }
  }
  if (reader.skipped) o.onLog?.(`skipped ${reader.skipped} bytes of an earlier session`);
  return { info: first, ended, failed: () => failed, stop };
}
