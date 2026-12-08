// `tg screencast`: the goggles' liveview or the drone's picture on this computer, from the Screen Cast mod over the USB
// video interface (the session itself: mods/screencast/web/cast.ts). Frames go to ffplay, a
// file, stdout, or TCP clients on 127.0.0.1.
import { spawn } from "node:child_process";
import { createWriteStream } from "node:fs";
import { createServer, type Socket } from "node:net";
import { Writable } from "node:stream";
import { finished } from "node:stream/promises";
import { device } from "../../core/src/contract.ts";
import { Role } from "../../core/src/link.ts";
import { startCast } from "../../../mods/screencast/web/cast.ts";
import { Health, healthLine } from "../../../mods/screencast/web/health.ts";
import { PIXFMT, type Info, type Want } from "../../../mods/screencast/web/wire.ts";

export interface ScreencastOpts {
  want: Want;
  sink: "ffplay" | "stdout" | "file" | "tcp";
  file?: string;
  port?: number;
  /** the goggles' serial (USB iSerialNumber, the one adb shows) when more than one DJI device is attached */
  serial?: string;
  log: (s: string) => void;
}

/** What a sink may hold unwritten before frames are dropped. */
const BACKLOG_BYTES = 8 << 20;

/** `close` resolves once what the sink was given has been written out (or it failed or was given up on). */
export interface Sink { stream: Writable; close: () => Promise<void> }

/** Every sink's flush is bounded: a client or player that stopped reading must not hold the exit.
 *  False when the time ran out first (a rejection was reported where it happened). */
const FLUSH_MS = 2000;
const bounded = (p: Promise<unknown>) =>
  Promise.race([p.then(() => true, () => true), new Promise<boolean>((ok) => setTimeout(() => ok(false), FLUSH_MS).unref())]);
/** A recording or stdout still unwritten at the deadline is truncated: a failed cast. */
const UNWRITTEN = `not written out within ${FLUSH_MS / 1000} s, the output is incomplete`;

/** How ffmpeg reads this stream. */
function input(info: Info): string[] {
  if (info.pixfmt === PIXFMT.NV12) return ["-f", "rawvideo", "-pixel_format", "nv12", "-video_size", `${info.w}x${info.h}`, "-framerate", String(info.fps)];
  return ["-f", "h264", "-framerate", String(info.fps)];
}

function tcpSink(port: number, info: Info, log: (s: string) => void, fail: (why: string) => void): Sink {
  const clients = new Set<Socket>();
  const SLOW = 8 << 20;                 // a client this far behind is dropped
  const server = createServer((s) => {
    s.setNoDelay(true);
    clients.add(s);
    s.on("error", () => clients.delete(s));
    s.on("close", () => clients.delete(s));
  });
  server.on("error", (e) => fail(`TCP port ${port}: ${e.message}`));
  server.listen(port, "127.0.0.1", () => log(`listening on 127.0.0.1:${port}; watch with: ffplay ${input(info).join(" ")} tcp://127.0.0.1:${port}`));
  const stream = new Writable({
    write(chunk: Uint8Array, _enc: string, done: () => void) {
      for (const s of clients) {
        if (s.writableLength > SLOW) { log("dropping a slow TCP client"); s.destroy(); clients.delete(s); }
        else s.write(chunk);
      }
      done();
    },
  });
  return {
    stream,
    close: async () => {
      server.close();
      await bounded(Promise.all([...clients].map((s) => new Promise<void>((ok) => s.end(ok)))));
      for (const s of clients) s.destroy();
    },
  };
}

export function makeSink(o: ScreencastOpts, info: Info, fail: (why: string) => void, stopped: (why: string) => void): Sink {
  if (o.sink === "stdout") {
    process.stdout.on("error", (e) => fail(`stdout: ${e.message}`));
    return {
      stream: process.stdout,
      close: async () => { if (!await bounded(new Promise<void>((ok) => process.stdout.write("", () => ok())))) fail(`stdout: ${UNWRITTEN}`); },
    };
  }
  if (o.sink === "file") {
    const ws = createWriteStream(o.file!);
    ws.on("error", (e) => fail(`${o.file}: ${e.message}`));
    o.log(`writing to ${o.file}; play it with: ffplay ${input(info).join(" ")} ${o.file}`);
    return { stream: ws, close: async () => { ws.end(); if (!await bounded(finished(ws))) fail(`${o.file}: ${UNWRITTEN}`); } };
  }
  if (o.sink === "tcp") return tcpSink(o.port ?? 7878, info, o.log, fail);
  // a live source: no probing delay, no buffering. -autoexit: the end of its input ends the player.
  // Its own process group: Ctrl-C reaches tg, which drains the player before it ends it.
  const live = info.pixfmt === PIXFMT.H264 ? ["-fflags", "nobuffer", "-flags", "low_delay", "-probesize", "32768"] : [];
  const child = spawn("ffplay", ["-loglevel", "warning", "-autoexit", ...live, ...input(info), "-i", "-", "-window_title", `goggles ${info.w}x${info.h}`],
    { stdio: ["pipe", "inherit", "inherit"], detached: true });
  let closing = false, killed = false;
  const exited = new Promise<void>((gone) => {
    child.on("error", (e) => { fail(`ffplay: ${e.message} (install ffmpeg, or use --out)`); gone(); });
    child.on("exit", (code, signal) => {
      // a player that fails while it plays what was left is a failure too; only our own SIGTERM is not
      if (code === 0 && !closing) stopped("ffplay closed");
      else if (code !== 0 && !killed) fail(`ffplay ${code === null ? `killed by ${signal}` : `exited with ${code}`}`);
      gone();
    });
  });
  child.stdin.on("error", () => {});
  return {
    stream: child.stdin,
    close: async () => {
      closing = true;
      child.stdin.end();
      await bounded(exited);
      if (child.exitCode === null && child.signalCode === null) { killed = true; child.kill("SIGTERM"); await bounded(exited); }
    },
  };
}

/** The goggles among the DJI devices: by serial when given; else the goggles by name, since an air
 *  unit shares DJI's VID and usually enumerates first. */
export function pickGoggles(devs: USBDevice[], serial?: string): USBDevice {
  const dji = devs.filter((d) => d.vendorId === device.usb.vid);
  if (serial !== undefined) {
    const d = dji.find((x) => x.serialNumber === serial);
    if (!d) throw new Error(`no goggles with serial ${serial} on USB`);
    return d;
  }
  const d = dji.find((x) => /goggle/i.test(x.productName ?? "")) ?? dji[0];
  if (!d) throw new Error("no goggles on USB");
  return d;
}

async function goggles(serial?: string): Promise<USBDevice> {
  let mod: { WebUSB: new (o: { allowAllDevices: boolean }) => USB };
  try { mod = await import("usb"); }    // native (libusb): loaded only when a cast starts
  catch { throw new Error("the 'usb' package is missing (pnpm install; on Linux it needs libusb)"); }
  return pickGoggles(await new mod.WebUSB({ allowAllDevices: true }).getDevices(), serial);
}

/** Cast until the goggles end it or the user presses Ctrl-C. Resolves with why it ended. */
export async function screencast(o: ScreencastOpts): Promise<string> {
  const usb = await goggles(o.serial);
  let sink: Sink | null = null;
  const health = new Health(false);
  let cast: Awaited<ReturnType<typeof startCast>> | undefined;
  let failure = "";
  const fail = (why: string) => { failure ||= why; void cast?.stop(failure); };
  const stopped = (why: string) => void cast?.stop(why);
  // a sink this far behind drops frames (an H.264 stream resumes at a key frame) instead of buffering without bound
  let dropping = false;
  try {
    cast = await startCast({
      usb, role: Role.CLI, client: "tg screencast", want: o.want, onLog: o.log, health,
      onFrame: (data, info, _pts, au) => {
        const s = (sink ??= makeSink(o, info, fail, stopped)).stream;
        if (dropping && s.writableLength <= BACKLOG_BYTES / 2 && (!au || au.key)) dropping = false;
        if (!dropping && s.writableLength > BACKLOG_BYTES) { dropping = true; o.log("the sink is too slow: dropping frames"); }
        if (!dropping) s.write(data);
      },
    });
  } catch (e) {
    await usb.close().catch(() => {});
    throw e;
  }
  if (failure) void cast.stop(failure);
  const report = setInterval(() => { if (o.sink !== "stdout") o.log(healthLine(health.snapshot())); }, 5000);
  const { info } = cast;
  o.log(info.pixfmt === PIXFMT.NV12 ? `casting the drone's picture, NV12 ${info.w}x${info.h} at up to ${info.fps} fps`
    : `casting the liveview stream, H.264 ${info.w}x${info.h}`);
  const interrupt = () => void cast.stop("stopped here");
  process.once("SIGINT", interrupt);
  process.once("SIGTERM", interrupt);
  const why = await cast.ended;
  clearInterval(report);
  process.off("SIGINT", interrupt);
  process.off("SIGTERM", interrupt);
  await (sink as Sink | null)?.close();
  await usb.close().catch(() => {});
  // a sink that broke (ffplay missing, disk full, port taken) or a USB failure mid-cast is a failed
  // cast; Ctrl-C, a closed player and the goggles ending it are not
  if (cast.failed()) failure ||= why;
  if (failure) throw new Error(failure);
  return why;
}
