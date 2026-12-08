// One Screen Cast session, shared by the panel and `tg screencast`: start the bridge through the
// control link and read the USB video interface, or talk to a bridge over a network pipe.
import { device, devPath } from "#core/contract.ts";
import { connectControl, openInterface, Role, USB_PROTOCOL, type ControlLink, type Pipe, type UsbInterface } from "#core/link.ts";
import { accessUnit, type AccessUnit } from "./h264.ts";
import type { Health } from "./health.ts";
import { hello, newNonce, PIXFMT, ping, quit, Reader, type Info, type Want } from "./wire.ts";

export interface CastOptions {
  /** over USB: the goggles (the bridge is started through the control link) */
  usb?: USBDevice;
  /** over the network: a connection to a running bridge */
  pipe?: Pipe;
  /** the control link to use; without one a link is opened for the start and closed again */
  control?: ControlLink | null;
  role: Role;
  client: string;
  want: Want;
  health: Health;
  onFrame: (data: Uint8Array, info: Info, ptsUs: number, au: AccessUnit | null) => void;
  onLog?: (line: string) => void;
  /** gives up the start: the interface goes back, and no bridge is launched after it */
  signal?: AbortSignal;
}

export interface Cast {
  info: Info;
  /** resolves with why the session ended */
  ended: Promise<string>;
  /** the session ended on a transport or parsing error or a bridge gone silent, not because either side ended it */
  failed: () => boolean;
  stop: (why?: string) => Promise<void>;
}

/** The bridge answers HELO with INFO within this long; NV12 longer: its INFO waits for the first frame, from
 *  either of two channels it tries in turn. */
const INFO_MS = 5000;
const NV12_INFO_MS = 2 * device.liveview_clean.first_frame_ms + 6000;
/** A liveview source that gives no frame within this long is taken as unavailable. */
const FIRST_FRAME_MS = 4000;
/** Stopping waits this long for QUIT to go out, and again for the interface to close. */
const STOP_WAIT_MS = 1000;
const PING_MS = 1000;
/** A started cast that hears nothing this long has lost its bridge (STAT comes every second): one
 *  that was replaced or killed sends no DONE, and the read just waits while tg-usbd keeps ep0. */
const SILENT_MS = 4000;
/** The most the control link waits: a running network bridge may take most of it to release its link. */
const LAUNCH_READY_MS = device.limits.link_ready_max_ms;

/** Replaces the USB video interface: the demo page and the host tests play a recorded stream.
 *  With `usb`, only for that device, so a real one connected later in the same page is not replaced. */
export const seam: { video?: () => Promise<UsbInterface>; usb?: USBDevice; control?: () => Promise<ControlLink> } = {};

const LOG = devPath("run", `screencast/${device.files.bridge_log}`);

/** Start the bridge for USB (a launch request always is; a tap in the menu may serve the network); a refusal carries
 *  the last line of its log (it says why). */
async function launch(control: ControlLink): Promise<number> {
  try {
    return (await control.launch({ entry: "screencast", replace: true, readyTimeoutMs: LAUNCH_READY_MS })).pid;
  } catch (e) {
    const log = await control.readWhole(LOG).catch(() => null);
    const last = log ? new TextDecoder().decode(log).trim().split("\n").pop()?.replace(/^\d+ /, "") : undefined;
    throw new Error(last ? `${(e as Error).message}: ${last}` : (e as Error).message);
  }
}

const CANCELLED = "the start was cancelled";

/** Resolves with CANCELLED once `signal` aborts; never without one. */
function cancelledBy(signal?: AbortSignal): Promise<string> {
  return new Promise<string>((ok) => {
    if (signal?.aborted) ok(CANCELLED);
    else signal?.addEventListener("abort", () => ok(CANCELLED), { once: true });
  });
}

/** Our own control links whose release has not settled, per device. WebUSB releases by interface
 *  number, so control 0 stays ours until then, also after a start gave up waiting for it. */
const releasing = new WeakMap<USBDevice, Promise<void>>();

function release(usb: USBDevice, link: ControlLink): Promise<void> {
  const done = link.close().catch(() => {});
  releasing.set(usb, done);
  void done.then(() => { if (releasing.get(usb) === done) releasing.delete(usb); });
  return done;
}

/** The video pipe over USB. The interface is claimed before the launch: a launch replaces a running bridge,
 * which must not happen when this claim would be refused. */
async function usbVideo(usb: USBDevice, o: CastOptions, cancelled: Promise<string>): Promise<Pipe> {
  if (!o.control && releasing.has(usb)) throw new Error("the control interface of the last start is still being released: try again");
  const fake = seam.video && (!seam.usb || seam.usb === usb) ? seam.video : null;
  const video = await (fake ?? (() => openInterface(usb, USB_PROTOCOL.video, "video interface")))();
  const own = !o.control;
  let control: ControlLink | null = o.control ?? null;
  let released = false;
  try {
    if (o.signal?.aborted) throw new Error(CANCELLED);
    if (!control) control = await (fake && seam.control ? seam.control() : connectControl(usb, 0, o.role, o.client));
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
      await Promise.race([release(usb, link), cancelled]);   // `releasing` still guards control 0 until it settles
    }
    if (o.signal?.aborted) throw new Error(CANCELLED);
  } catch (e) {
    // our own control pipe goes first: a retry that gets the video interface claims control 0
    // again, and a release of the old pipe after that would take the retry's claim with it
    if (own && control && !released) await Promise.race([release(usb, control), new Promise((ok) => setTimeout(ok, STOP_WAIT_MS))]);
    await video.close().catch(() => {});
    throw e;
  }
  return video;
}

interface Deadline { expired: Promise<string>; cancel: () => void }

/** Resolves with `why` after `ms`, unless cancelled. */
function deadline(ms: number, why: string): Deadline {
  let t: ReturnType<typeof setTimeout>;
  const expired = new Promise<string>((ok) => { t = setTimeout(() => ok(why), ms); });
  return { expired, cancel: () => clearTimeout(t) };
}

/** A promise and the function that resolves it. */
function signal<T>() {
  let resolve!: (v: T) => void;
  const promise = new Promise<T>((ok) => { resolve = ok; });
  return { promise, resolve };
}

export async function startCast(o: CastOptions): Promise<Cast> {
  if (!o.usb && !o.pipe) throw new Error("startCast needs a USB device or a pipe");
  const where = o.pipe ? "network connection" : "USB video interface";
  const cancelled = cancelledBy(o.signal);
  // a start that fails before the session ends the health it was given: the panel shows why, not "connecting"
  const startFailed = (e: unknown) => { o.health.end(e instanceof Error ? e.message : String(e)); return e; };
  const video = o.pipe ?? await usbVideo(o.usb!, o, cancelled).catch((e) => { throw startFailed(e); });
  if (o.signal?.aborted) {
    await video.close().catch(() => {});
    throw startFailed(new Error(CANCELLED));
  }
  const h = o.health;
  const nonce = newNonce();
  const reader = new Reader(nonce);
  let info: Info | null = null;
  let running = true, failed = false;
  const ended = signal<string>();
  const gotInfo = signal<Info>();
  const gotFrame = signal<void>();

  // sends go out in order
  let tail: Promise<void> = Promise.resolve();
  let heard = performance.now();
  const transport = o.pipe ? "network" : "USB";
  // a transport failure or a silent bridge after the start ends the cast as failed and releases the transport
  const lost = (why: string) => { if (running) { failed = true; void stop(why); } };
  const send = (b: Uint8Array) => (tail = tail.then(() => video.send(b)).catch((e) => lost(`${transport}: ${(e as Error).message}`)));
  const pinger = setInterval(() => {
    if (info && performance.now() - heard > SILENT_MS) lost(`the Screen Cast bridge sent nothing for ${SILENT_MS / 1000} s`);
    else send(ping(performance.now() * 1000));
  }, PING_MS);

  // every caller waits for the one shutdown: a retry must not start while it can still end the shared health
  let stopping: Promise<void> | undefined;
  const stop = (why = "stopped") => stopping ??= (async () => {
    running = false;
    clearInterval(pinger);
    // only once answered: a QUIT the bridge never read stays in the endpoint after the HELO before
    // it, and a later bridge would answer that HELO and then end the next PC's cast on it
    if (info) send(quit());
    // the bridge may be gone or not reading: QUIT and the close are best-effort, bounded
    await Promise.race([tail, deadline(STOP_WAIT_MS, "").expired]);
    await Promise.race([video.close().catch(() => {}), deadline(STOP_WAIT_MS, "").expired]);
    h.end(why);
    ended.resolve(why);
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
          if (m.type === "info") { info = m.info; h.start(m.info); gotInfo.resolve(m.info); }
          else if (m.type === "frame" && info) {
            const au = info.pixfmt === PIXFMT.H264 ? accessUnit(m.data) : null;
            h.frame(m.data.length, au ? au.key : true, m.ptsUs);
            o.onFrame(m.data, info, m.ptsUs, au);
            gotFrame.resolve();
          }
          else if (m.type === "stat") h.stat(m.stat);
          else if (m.type === "pong") h.clock.sample(m.pcUs, m.deviceUs, performance.now() * 1000);
          else if (m.type === "done") { await stop(`the goggles ended the cast: ${m.reason}`); return; }
        }
      }
    } catch (e) {
      lost(`${transport}: ${(e as Error).message}`);
    }
  })();

  /** The session up to `step`, or why it failed (the session is stopped then). */
  const until = async <T>(step: Promise<T>, d: Deadline): Promise<T> => {
    const r = await Promise.race([step, ended.promise, d.expired, cancelled]);
    d.cancel();
    if (typeof r !== "string") return r;
    await stop(r);
    throw new Error(r);
  };

  send(ping(performance.now() * 1000));
  send(hello(nonce, o.want));
  const first = await until(gotInfo.promise, deadline(o.want.format === "nv12" ? NV12_INFO_MS : INFO_MS, `the Screen Cast bridge did not answer on the ${where}`));
  // INFO then DONE is a refusal for any format: a frame, or the end, decides
  await until(gotFrame.promise, deadline(FIRST_FRAME_MS, `no frame within ${FIRST_FRAME_MS / 1000} s`));
  if (reader.skipped) o.onLog?.(`skipped ${reader.skipped} bytes of an earlier session`);
  return { info: first, failed: () => failed, ended: ended.promise, stop };
}
