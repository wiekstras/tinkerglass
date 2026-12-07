# Screen Cast

The drone's video on a PC, over USB or the network (Wi-Fi, through the Network mod), from one of three sources:

- **liveview** (default): the stream the goggles already encode for the phone app: the drone's
  video composited with the OSD, H.264 1920x1080, taken from DJI's media data service and
  forwarded unchanged. Nothing is captured or encoded by us. If it cannot start (other firmware,
  no frames within 4 s), the PC shows why.
- **gui** (the mod setting `source`): the same composited picture before DJI's encoder, encoded by
  us as HEVC on the goggles' hardware encoder (below, "Video source and encoder settings").
- **drone**: the camera picture alone, without OSD, menus or picture-in-picture, as raw NV12
  frames (1440x1080 from the O3 and O4 air units; the size is whatever the decoder produces). The goggles
  decode the radio stream for the display; the bridge takes the decoded frames from that
  decoder's media data channel (`zv900_liveview_pigeon_chn`; `liveview_wlvdec_chn` gave no
  frames). There is no encoder in this path, so it is raw: the source runs at about 50 fps, which
  USB 2.0 cannot carry at full size (about 10 fps, 170 to 190 Mbit/s); the default 720x540 at 30 fps
  is about 125 Mbit/s and arrives with about 30 ms of delay. The bridge keeps only the newest
  frame when the PC is behind.

## Use

```sh
tg screencast                       # the liveview in an ffplay window (needs ffmpeg)
tg screencast --source=drone        # the camera picture, no OSD, raw NV12 in ffplay
tg screencast --source=drone --scale=1 --fps=10   # 1440x1080, what USB 2.0 carries of it
tg screencast --source=drone --out=cam.nv12       # record; play with: ffplay -f rawvideo -pixel_format nv12 -video_size 720x540 cam.nv12
tg screencast --tcp=7878            # serve 127.0.0.1:7878 to players (OBS, ffplay)
tg screencast --out=lv.h264         # record; play with: ffplay -f h264 lv.h264
tg screencast --stdout | ffmpeg -f h264 -i - -c copy lv.mp4
tg screencast stop                  # Screen Cast off and the network down (the hidden menu entry)
```

Or the Screen Cast panel in the web app (format "H.264 liveview", the default; "Drone camera"
is shown with a canvas conversion of the NV12 frames). The liveview decodes with WebCodecs, so
it needs a browser that has them, e.g. Chrome or Edge, and says so when it does not. Both start
the bridge through the control link (control 0), so the goggles must be in the tinkerglass USB
mode with the mods running; ADB is not needed. More → Screen Cast on the goggles starts the
bridge too: a PC then has 30 s to connect.

`--tcp` listens on 127.0.0.1 only, but every program and every user account on this computer
that connects to the port gets the video; on a shared computer use ffplay, `--out` or `--stdout`.

`--source=drone` takes `--scale` (1: 1440x1080, 2: 720x540, the default, 4: 360x270) and `--fps`
(default 30, 1 to `limits.screencast_fps_max`, at most the source's rate); the bridge answers
INFO only after the first frame is in, so it carries the real size, and ends the session with
"no video within 3 s" when neither channel delivers (drone off, no link).

`--source=liveview` takes neither: the stream has the size and rate the goggles encode it at,
and `tg screencast` refuses `--scale` and `--fps` with it. It is a
plain H.264 stream (High profile, IDR every 30 frames, SPS/PPS in front of every IDR), so any
player takes it; the first frame the PC gets is an IDR frame. With `source` `gui` the same option
gets our HEVC stream instead (`tg screencast` and the panel decode both; `ffplay -f hevc` plays a
recording). The PC sees no gap inside a GOP: when it reads too slowly the bridge drops what is
queued and resumes at the next IDR frame (under a second) instead of sending broken pictures.

The PC sends its choices (format, scale, fps) in its HELO; the mod's settings (below) choose the source for
HEVC viewers and the network side.

## Stream health

Every second the bridge sends a `STAT` record (frames the source made, sent and dropped, queue
depth, bytes, smallest and largest frame, key frames, mean delay from a frame's stamp to the end
of its write to USB or TCP, longest write). The PC adds what only it knows: frames received and shown,
Mbit/s of video and of all reads, frame sizes, key-frame interval, frames its decoder
skipped, the decoder queue, and a latency estimate (the bridge's stamp to the picture on the
page; the offset between the two clocks comes from PING/PONG round trips, the shortest one
wins; the encoder's own delay and the display's are not included). The panel shows it with two
sparklines and one of five states: connecting, waiting (for a key frame), live, stalled (no
frame for 1 s), ended (with the reason). `tg screencast` prints the same as one line every 5 s.
The logic is [web/health.ts](web/health.ts), tested in `test/health.test.ts`; `test/cast.test.ts`
runs a whole session against a recorded stream (`web/replay.ts`), which is also what the web
app's `?demo=cast` plays (docs/dev.md).

## Video source and encoder settings

`source` (mod setting, live; used from the next PC or browser session) chooses where the video comes from:

| `source` | what | codec |
|---|---|---|
| `liveview` (default) | DJI's own liveview stream, forwarded as it is: the drone's video with the OSD. Its bitrate (20 Mbit/s cap), key-frame interval (30), frame rate and size are DJI's encoder's (VC8000E in `dji_media_server`); only its owner can change them, so this source has no control for them | H.264 |
| `gui` | the composited picture (video and OSD, what DJI's encoder reads) from DJI's unencoded `zv900_liveview_lcdc_chn`, encoded by us on the goggles' hardware encoder: the bypass | HEVC |

Our encoder makes HEVC (Main, 1 slice, no B frames, CBR). If it cannot start, the session forwards DJI's liveview
stream instead and says so in `bridge.log`. `INFO` (TCP) and the flags byte of each `/stream` record (HTTP) name the
codec. A PC client gets HEVC only when its `HELO` says it decodes it (see Wire format); a browser picks the source with
`/stream?source=`.
`enc_mbit` (2 to 20, default 4) is our encoder's constant bitrate, `enc_fps` (5 to 60, default 50) its frame rate. The
source sets the ceiling: the lcdc channel delivers 50 fps (measured: 49.5 to 50.0 fps at the viewer), so 60 gives 50;
below that the MDC callback leaves frames out evenly (50 to 30 keeps 3 of 5) and the rate control is told the kept
rate. Measured over `/stream` on Wi-Fi: 15, 24, 30 and 50 asked gave 15.0, 23.6, 29.8 and 49.8 fps at the viewer. The
picture is always the source's size (1920x1080): the encoder's own size field below the input size crops the top left
corner instead of scaling (measured with a test pattern and on the lcdc picture), and no scaler on the path takes the
MDC frame without a CPU copy (40 ms per 1080p frame), so there is no resolution setting. Key frame every second.

Why it is faster: DJI's chain from the GUI plane to the access unit is compositor, lcdc writeback, DJI's encoder and
its sender queue, 140 ms in all. The lcdc frame reaches us about 15 ms after the GUI plane is drawn, so `gui` skips
DJI's encoder and queue.

How it works ([bridge/hevc_enc.c](bridge/hevc_enc.c)): the MDC receiver gets a `duss_frame_buffer`; that is also
the input type of DJI's DUSS venc HAL (`libduml_hal.so`, `libduml_vcodec.so`, called in the order DJI's own encoders
call it: `duss_hal_attach_dji_venc`, `device_open("/dev/venc0")`, `set_cfg`, `start`, `venc_set_ratectrl`,
`venc_encfrm`), so the callback passes it on **without copying** (CPU reads of that memory run at about 75 MB/s, a
1080p copy took 40 ms and capped the stream at 25 fps). The callback must not wait for the encoder (it holds a frame
about 20 ms; a callback that waited made MDC queue frames and added about 150 ms): up to three frames are in the
encoder at once. The HAL's stream callback copies the access unit into a queue of 4 for the sender. The HAL writes
VPS/SPS/PPS once; the bridge puts them in front of every IDR frame, and drops NAL units of types 41 and up (the HAL adds
one of type 51 per IDR frame; it is not HEVC). The struct offsets and the call sequence were learned by calling DJI's
libraries on the goggles at run time and watching what they read and write; nothing of DJI's is in this repository.

Key frames on demand: every session opens a fresh encoder, so its first access unit is an IDR frame (a join is instant).
A later key frame (a viewer fell behind and the bridge dropped stale units) is made by stopping and restarting the
encoder (`device_stop`, `set_cfg`, `device_start`; 2 to 5 ms each on hardware, at most once per 2 s: on a failing
link it restarted every 0.35 s for minutes). The HAL's own "force IDR" (an IQ-debug request, `set_info` 0xe) was tried
and rejected: it stalled the encoder.

H.264 on the DUSS venc (the `avcenc` core) gave no output (0 frame IRQs) before and after the stock liveview was brought back
(see docs/safety.md), and trying it stopped DJI's own liveview until `dji_media_server` was restarted; DJI's liveview encodes
H.264 with a different core. So our encoder makes HEVC only, and H.264 viewers get DJI's stream. HEVC needs a phone or browser
with an HEVC decoder (Chrome on Android, Safari 17+; a PC's `ffplay` is fine).

### While the Album plays a recording

DJI stops the liveview graph and the lcdc writeback source while a clip plays (the player draws through a path with no
MDC sender), so `gui` has no frames until the player is left, and a recording cannot be streamed through it. The bridge
keeps running: after 1 s without a frame it logs `hevc: source paused ... waiting` (the stream stays open and silent)
and `hevc: source resumed` when frames return, 3 to 4.5 s after the player is left (DJI restarting its graph). Each MDC
buffer handed to the encoder is retained until the HAL returns it: before that, the source stopping while frames were
in the encoder crashed the HAL thread (SIGSEGV in `priv_hevc_callback_event_handler`, docs/safety.md).

### When the encoder fails

Measured 2026-12-05: in some bridge processes the DUSS HEVC library's rate control gave the first IDR frame QP 0 (slice
QP delta -26; a healthy start is QP 33 to 37): 430 kB at 4 Mbit/s instead of 14 to 25 kB. The next frames then either
crawled (1 to 2 fps, 380 kB each) or failed the library's own parameter check (`priv_confirm_para_cfg`: "aq_th3_val in
[0,523776]", or the SAO rule), which calls `exit(-9998)` (exit status 242) or `exit(-9997)` on the encoder thread; exit's
destructors can race DJI's binder thread into an abort ("pthread_mutex_lock called on a destroyed mutex", a tombstone).
The state belonged to the bridge process (every forked session had it, a new bridge drew again, a separate test program
was healthy) and followed the binary's layout, not its logic.

Cause, found by measuring in that test program: `duss_hal_venc_encfrm` reads its encode request well past the 0x40
bytes the bridge handed over (zeros up to about 0x1a0 keep the encoder healthy; nonzero bytes from 0x180 on break it).
The rest was whatever the MDC thread's stack held at that spot (canaries, pointers), the same in every frame and session
of one bridge process and different per build and start, hence the "draw". The request is now a zeroed 0x200-byte
buffer (`REQ_SZ` in `bridge/hevc_enc.c`); 0 bad of 60 starts since (30 HTTP, 30 TCP: first IDR 13.9 kB, no new
tombstones). The frame buffer's own members the HAL reads (`+0x7c`, `+0xbc`) were ruled out: always 0 from the MDC.

The fallback stays as a safety net: a session process that dies with the encoder open, or an encoder judged bad over
its first 2 s (a first key frame over 10 frames' worth of the bitrate, or fewer access units out than half the frames
handed in; `enc_judge` in `bridge/status.c`), turns our encoder off for the bridge: `/status` says `fallback`
`"enc_failed"` or `"enc_slow"`, and every viewer gets DJI's H.264 liveview. Once no session runs, the bridge executes
itself again in place (same pid; at most twice per start) for a fresh draw, which clears the fallback; it executes the
binary by its real path (not `/proc/self/exe`, which would rename the process `exe` and hide it from the menu toggle and
`tg screencast stop`). Over USB the bridge is the session: a death ends it.

## How it works

- **The bridge** connects only once a PC has said HELO and disconnects when the PC goes. It
  takes the USB video interface through `device/lib/usbvideo` (shared with PC Display), which
  holds `run/video.lock`: one program at a time. A newer Screen Cast bridge replaces an older
  one: it signals the holder only after checking that the pid and start time written in the lock
  name a live process running the Screen Cast bridge binary, so a stale or reused pid is never
  signalled. While PC Display has the interface the bridge exits with "the USB video interface
  is in use by pcdisplay (pid N, start T): close it first", and the PC shows that line.
- **The liveview source** (`bridge/liveview.c`) subscribes to the media data channel of the phone
  app's liveview (`zv900_app_liveview_chn`, registration values under `liveview` in
  `contract/device.json`) through DJI's own client libraries, loaded at run time from
  `/system/lib64`. `dji_media_server` already encodes that stream whenever the liveview runs, so
  there is no toggle and no cost to it when nobody listens; the bridge subscribes only once a PC
  has said HELO and unsubscribes when it leaves. It reads, never writes: no file of DJI's is
  touched, the pipeline is not restarted, and the phone-app share is not switched. The library
  may refuse or change on another firmware: the session then ends with the reason (library or
  symbol missing, channel unavailable, service died).
- **The drone source** (`bridge/drone.c`, registration under `liveview_clean`; the shared client loading is
  `bridge/mdc.c`) subscribes like the liveview source but to a channel of `duss_frame_buffer`s. It
  maps each frame, copies the planes out (every `--scale`th pixel, only as often as `--fps`) and
  unmaps inside the callback, because the library releases the buffer when the callback returns.
  It tries `liveview_wlvdec_chn` and then `zv900_liveview_pigeon_chn`, 3 s each, and logs the first
  frame's format, size, strides and plane count to the bridge log. The session ends with the
  reason on a missing library or symbol, an unavailable channel, no frame (no link), a changed
  frame size, or the service dying.

## Over the network

The link is the [Network mod](../network/README.md)'s (Screen Cast requires it). When its link is
up, or its mode is `ap` or `join`, the Screen Cast switch (Tinkerglass, Controls) asks it for the link (`network up`, which waits
for the address) and serves the same protocol as over USB (the wire format below, no new records)
on TCP port `port` (47800) of the link's address instead of the USB interface. Switching it off
stops the bridge; the switch shows on while the bridge in `bridge.pid` lives. After 30 minutes without a casting PC or a discovery request on the
link the bridge exits. `tg screencast` without `--host` or `--discover` always starts the bridge
for USB (`usb`). The settings `port`, `discovery`, `discovery_port` and `leave_up` are live: a
running bridge reads them again each second and moves, opens or closes its listeners (sessions
already open go on).

The bridge follows the link: each second it reads the Network mod's state file, and when another link
has replaced the one it got (a new mode or network applies at once, or the user turned Wi-Fi off and on)
it moves its TCP listeners to the new address and answers discovery on the new interface; sessions on the
old link end with it. While no link is up it waits for one (until the idle exit). The Network page shows
the address it listens on, or why there is none (`net` in its run directory). A replacement was not
brought up by the bridge, so it never takes that one down.

When the bridge stops, a link that was already up is never taken down. A link it brought up itself
follows `leave_up`: `auto` (the default) leaves a joined network up and takes a hotspot down, `on`
leaves it, `off` takes it down; and only while that link is still the one it got (`network down
--holder=`): a link the user took down and brought up again meanwhile stays up. The second menu
entry, **Stop Screen Cast** (`"kind": "hidden"`: not on the goggles' list, for
`tg screencast stop`), runs `screencast_bridge stop`: a running bridge is asked to exit (it ends its
streams and releases the encoder and DJI's channels), then `network down` runs, whether or not Screen
Cast brought the link up. It starts nothing. `tg stop` ends Screen Cast and the link too (tgd stops
every app started from the menu, and the network mod's holder takes the link down on SIGTERM), but it
also stops all mods and restarts DJI's UI (1 to 2 s of no picture in the goggles): not for use in flight.

```sh
tg network --mode=ap --psk='a long passphrase'     # or --mode=join --ssid=home --psk='…'
# then More → Screen Cast on the goggles, and on the PC:
tg screencast --host=192.168.4.1                    # ap, once the PC has joined the hotspot
tg screencast --discover                            # ap or join: finds the goggles
tg config screencast leave_up=on                    # keep a link Screen Cast brought up
```

The web app's panel cannot play the TCP stream (a browser opens no raw TCP or UDP connections) and
always uses USB; `tg screencast` receives it (ffplay, `--tcp` for OBS, `--out` to record), and a
browser on the network watches the bridge's own page (below).

- **Discovery**: while it runs the bridge answers a UDP datagram `TGD?` on `discovery_port`
  (47801, `discovery`) with `TGD! <ipv4> <port>\n`, the address of the interface the request
  arrived on. The PC sends it to each interface's directed broadcast and to 192.168.4.1, every
  250 ms. In `join` mode the goggles' Wi-Fi chip (Unisoc `sprdwl`) sleeps between frames
  addressed to it and then drops broadcasts (`iw ... set power_save off` does not change that; on
  hardware an idle bridge received nothing for over a minute while unicast still worked). So after
  1 s without an answer the PC sends the request to each address of its networks of up to 1024
  addresses (/22), nearest to its own first, 160 a second; a frame to the goggles' own address
  wakes the chip. That takes up to about 9 s on a /22; `--host=ADDRESS` skips it. A
  `discovery_port` other than 47801 needs `--discover --discovery-port=PORT`. The PC takes only a
  reply whose address is the one it came from, so a responder cannot point it at another host.
- **Raw NV12 is limited**: 720x540 at 30 fps is about 125 Mbit/s, which Wi-Fi 4 does not carry.
  Over the network the bridge refuses `--scale=1` and `--scale=2` with "NV12 over the network
  needs --scale=4" (360x270, about 31 Mbit/s). The H.264 liveview (20 Mbit/s at most) is the default.
- **Security**: the stream, the browser viewer and `POST /control` have no authentication; only
  HTTPS (below) is encrypted. Anyone on the network can watch, change the encoder or stop the
  bridge. Change the hotspot's default password, or use `join` on a network you trust.
  The listeners and discovery serve only the Network mod's link, not other interfaces of the goggles.
- **One stream at a time**, across every way of watching: a second browser, or a PC running `tg screencast`
  while a browser watches, is refused with "another PC is already casting: one at a time" (a lock in the run
  directory). Each connection, `/status` and `/ping` included, is a process of its own; at most 4 run at once.
- **Ownership is lost on a crash**: the Network mod has a link up and its holder running before the
  bridge reads `changed=1`. A bridge killed in that window (or later, by SIGKILL) never releases
  the link, and the next bridge sees it as already up (`changed=0`) and leaves it up when it stops:
  take it down with Tinkerglass → Wi-Fi or `network down`.
- Host tests: `test/net.test.ts` (discovery and the listener), `test/net_client.test.ts` (the PC
  side), `test/net_ask.test.ts` (asking the Network mod for the link and its signal, and Screen
  Cast's own settings, against the network program).

### The control API

On the viewer ports (`http_port` 47802 and `https_port` 47803) the bridge answers, to local-network addresses only
(loopback, 10/8, 172.16/12, 192.168/16 and 169.254/16; anything else is dropped), with no password:

- `GET /stream`: 200, no length, until either side closes: records of u32 length, u8 flags (bit 0 key, bit 1 HEVC),
  u32 pts in ms of the bridge's clock, one Annex-B access unit; the first is an IDR frame. `?source=liveview|hevc` picks
  the source (an unknown id is a 400; a source that cannot start is served as the liveview, as the setting does). The
  bridge sends over a 48 KiB socket buffer and drops units older than 100 ms until the next key frame.
- `GET /ping`: `{"us": the bridge's CLOCK_MONOTONIC}`, the clock of the `/stream` stamps, for latency measurement.
- `GET /status` (no-store JSON, answered while another viewer holds the stream) is schema 1, additive only:
  `schema`, `version`, `uptime_s`, `source`, `sources`, `codec` (`h264`|`hevc`), `width`, `height`, `fps`, `kbit_s` (the
  last second at the bridge's socket), `target_kbit_s` (our encoder's setting), `drops`, `stale_drops`, `write_ms_max`,
  `clients` (0 or 1), `busy` (a viewer or a PC holds the lock), `wifi` (the JSON `network signal` prints: `link`,
  `mode`, `band`, `channel`, `rssi_dbm`, `link_mbps`, `signal_error` and the band fields, sampled every 2 s while a
  client polls `/status`; older than 6 s it reads null with `signal_error`), `https` (port or 0), `source_fps` (frames
  the source delivered in the last second while our encoder streams), `enc_fps` and `enc_mbit` (our encoder's settings
  in effect, `POST /control` included), `control` (true: the bridge serves `POST /control`), `fallback` (null, or why
  our encoder is off: `enc_failed`, `enc_slow`; see "When the encoder fails"). Numbers that are not known are `null`. In
  `ap` the signal is the viewing client's own link, in `join` the goggles' link to the router.
- `POST /control` is the only POST the bridge takes, and `/control` takes nothing else (a prefetch or a link never
  stops anything):
  - `POST /control?fps=N&mbit=M` (each optional): replaces `enc_fps` and `enc_mbit` until the bridge stops (nothing is
    saved). A running HEVC stream, browser or TCP, applies it before its next frame by restarting the encoder (a few
    ms, a key frame); the next stream opens with it. Answer: `{"enc_fps":N,"enc_mbit":M}`, or 400 with the reason.
  - `POST /control?stop=1&network=down`: ends every stream and the bridge (the same path as SIGTERM: listeners closed,
    session processes stopped, encoder drained and closed, DJI's channels released), then takes the network mod's link
    down whatever `leave_up` says and whoever brought it up. `stop=1` alone leaves the link to `leave_up`. Answer
    `{"stopping":true,"network_down":…}` before it happens, so the client hears it while the link is still up.

The code is `bridge/http.c`, `bridge/status.c` and `bridge/control.c` (`test/http.test.ts`, `test/status.test.ts`,
`test/control.test.ts`). Set `http` to off to serve none of it on 47802.

## In a browser (a phone)

`GET /` on the viewer port is a page that plays the stream: open `http://192.168.4.1:47802/` on a phone joined to the
hotspot, or `http://<goggles address>:47802/` on the home network. It plays the video (H.264, or HEVC when `source` is
`gui`) with no app and no password ([bridge/viewer.html](bridge/viewer.html)). Where the browser has WebCodecs, the page
decodes the units directly and draws them on a canvas; otherwise it remuxes them to fragmented MP4 and plays them with
Media Source Extensions, which a plain `http://` page may use. Chrome and Edge give a page WebCodecs only in a secure
context, so on a phone that means HTTPS (below); the page tests for `VideoDecoder` and `EncodedVideoChunk`, not for the
scheme. The corner names the path in use: `codecs` or `mse`. Media Source works in Chrome and Edge, and in Safari from
iOS 17.1 (ManagedMediaSource); a browser without either says so. Latency control: the Media Source player holds the
playhead within about 0.04 s of the newest picture (playback rate up to 1.25 above that, a seek above 0.2 s) and keeps
at most 10 queued units, the WebCodecs player at most 3 in the decoder; both drop to the next key frame when behind. It
reconnects after a drop. Not done: a cache of the last GOP for an instant start, because each connection is its own
process that subscribes to the liveview on connect, so there is nothing to replay; a new viewer waits for the next key
frame (up to 0.7 s).

The page is the whole viewport with overlays that hide after 3 s: a header (state, size, codec, signal bars), and
`Full screen`, `Stats` and `Source` buttons. Keys: `f` full screen, `s` stats, `c` the Source sheet, Esc closes the sheets.
`Full screen` uses element full screen where `document.fullscreenEnabled` is true (desktop, Android, iPadOS); on an
iPhone the `<video>` goes native full screen (Media Source path) or, on the canvas path, the button explains Add to
Home Screen and offers the video player. `Stats` shows state, codec and path, size, fps in and shown, Mbit/s, dropped,
buffer lead, reconnects, latency p50 and p95 (bridge stamp to presented picture), round trip and jitter, signal, and
what the bridge reports. `Source` lists Auto, H.264 liveview and HEVC composite, each marked with what this browser can
decode (feature detection, `isTypeSupported`, `VideoDecoder.isConfigSupported`, `mediaCapabilities`); the choice is kept
in `localStorage` and sent as `GET /stream?source=`. The page asks `/ping` at most once a second and only while a
stream is open and the page is visible, and `/status` every 2 s (10 s with the chrome hidden); neither counts as
activity for the bridge's 30 minute idle timer, a page load and an open `/stream` do.

`bridge/viewer.c` is `viewer.html` built in; after editing the page run `node mods/screencast/tools/embed_viewer.ts`
(a test fails while they differ). Host tests: `test/viewer.test.ts` (the page's logic in node, and its remux checked
by ffmpeg decoding every frame).

### HTTPS: WebCodecs on a phone

Chrome and Edge give a page `VideoDecoder` only in a secure context, which `http://<address>` is not, so over plain HTTP
the page remuxes to MP4. With `https` on (the default) the bridge serves the same page, stream and API on TCP
`https_port` (47803): TLS 1.2 only, `ECDHE-ECDSA-AES128-GCM-SHA256` on P-256, with [BearSSL](https://bearssl.org) 0.6
(MIT; `tg dev build` downloads the pinned release, checks its sha256 and compiles it, `device/lib/bearssl`; about 64 KB
of the bridge). The page feature-detects `VideoDecoder` and `EncodedVideoChunk` instead of testing the scheme, so a
Safari that has them on plain HTTP uses them too; where a browser lacks them over plain HTTP it shows a "Lower latency:
HTTPS" link, and a WebCodecs decoder that fails before its first picture hands over to the Media Source player.

The goggles keep a certificate authority of their own in the mod's data folder (`ca.key`, mode 0600, and `ca.crt`).
It is made on the first HTTPS start (10 years) and replaced when under 400 days remain or the key does not fit the
certificate. Its name constraints allow only private network addresses (127/8, 10/8, 172.16/12, 192.168/16,
169.254/16), so a phone that trusts it can be impersonated only inside those networks. At every start the bridge signs a
certificate for the link's current address (397 days; the clock is never taken before the build date or 2026-12-01) and keeps it in
RAM. Without trusting the authority a browser shows its certificate warning, which you may continue past; the page then
has WebCodecs, and the warning returns whenever the viewer restarts. To trust the authority open `/ca` on either port:
`/ca.crt` (Android: Settings, Security, Encryption and credentials, Install a certificate, CA certificate), and
`/ca.mobileconfig` (iPhone: Allow, install the profile, then Settings, General, About, Certificate Trust Settings).
`/tls.json` is `{"https": 47803, "ca": "<sha256 of ca.crt>"}`, `{"https": 0}` when HTTPS is off or the address is not
private. Set `https` to off to serve no HTTPS port and make no authority. `bridge/trust.c` is `trust.html` built in
(`tools/embed_viewer.ts`). Host tests: `test/tls.test.ts` (node's TLS client and openssl against the C code).

## Wire format

In [bridge/bridge.h](bridge/bridge.h): length-prefixed records with a 4-byte tag. The PC sends
`HELO` (version, a random nonce, its choices), `PING` and `QUIT`; the bridge answers `INFO`
(echoing the nonce, the actual size and rate, and the pixel format: 1 H264, 2 NV12, 3 HEVC), then
`FRAM` records (with the NV12 format, one frame: Y plane, then interleaved UV, `w*h*3/2` bytes;
with H264 or HEVC, `FRAM` is one Annex-B access unit, IDR frames with their parameter sets in
front). A `HELO` with format 3 (HEVC) says the client decodes either codec and gets the video
source the settings choose, so it reads the codec from `INFO`; format 0 or 1 (H264), which every
client from before HEVC sends, always gets DJI's H.264 liveview (so the version stays 5). Before
each `FRAM` the bridge sends `STMP` (sequence, then the bridge's clock when the picture reached
it, when the encoder finished it and when the write began; readers that do not know the tag skip
it), `PONG`, `STAT` (once a second), and `DONE` with the
reason the session ended. Bytes an earlier session left in the endpoints are skipped on both
sides: the bridge waits for a `HELO`, the PC for the `INFO` with its nonce
([web/wire.ts](web/wire.ts), tested in [test/wire.test.ts](test/wire.test.ts)).
