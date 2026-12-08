# Screen Cast

The drone's video on a PC, over USB, from one of two sources:

- **liveview** (default): the stream the goggles already encode for the phone app: the drone's
  video composited with the OSD, H.264 1920x1080, taken from DJI's media data service and
  forwarded unchanged. Nothing is captured or encoded by us. If it cannot start (other firmware,
  no frames within 4 s), the PC shows why.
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
(default 30, 1 to `limits.screencast_fps_max`, at most the source's rate). `--fps` is an average:
any N/fps seconds carry at most N+1 frames, and from the source's 20 ms grid the gaps between
frames vary (at 30 fps about 20 or 40 ms). The bridge answers
INFO only after the first frame is in, so it carries the real size, and ends the session with
"no video within 3 s" when neither channel delivers (drone off, no link).

`--source=liveview` takes neither: the stream has the size and rate the goggles encode it at,
and `tg screencast` refuses `--scale` and `--fps` with it. It is a
plain H.264 stream (High profile, IDR every 30 frames, SPS/PPS in front of every IDR), so any
player takes it; the first frame the PC gets is an IDR frame. The PC sees no gap inside a GOP:
when it reads too slowly the bridge drops what is queued and resumes at the next IDR frame
(under a second) instead of sending broken pictures.

The PC sends its choices in its HELO; the goggles keep no settings for this mod.

## Stream health

Every second the bridge sends a `STAT` record (frames the source made, sent and dropped, queue
depth, bytes, smallest and largest frame, key frames, mean delay from a frame's stamp to the end
of its write to the USB pump's socket, longest such write; the endpoint write follows by what
the socket buffers). The PC adds what only it knows: frames received and shown,
Mbit/s of video and of all USB reads, frame sizes, key-frame interval, frames its decoder
skipped, the decoder queue, and a latency estimate (the bridge's stamp to the picture on the
page; the offset between the two clocks comes from PING/PONG round trips, the shortest one
wins; the encoder's own delay and the display's are not included). The panel shows it with two
sparklines and one of five states: connecting, waiting (for a key frame), live, stalled (no
frame for 1 s), ended (with the reason). `tg screencast` prints the same as one line every 5 s.
The logic is [web/health.ts](web/health.ts), tested in `test/health.test.ts`; `test/cast.test.ts`
runs a whole session against a recorded stream (`web/replay.ts`), which is also what the web
app's `?demo=cast` plays (docs/dev.md).

## Encoder settings

None. The liveview's bitrate (20 Mbit/s cap), key-frame interval (30), frame rate and size are
DJI's encoder's (VC8000E in `dji_media_server`), configured when its pipeline starts. The
encoder component can change its bitrate and IDR period while running, but only its owner, inside
`dji_media_server`, can ask it: no binder, DUML or property interface reaches it from another
process, and changing the pipeline file is a write to `/system`. This mod offers no control for
them rather than a fake one.

## How it works

- **The bridge** connects only once a PC has said HELO and disconnects when the PC goes. It
  takes the USB video interface through `device/lib/usbvideo` (shared with PC Display), which
  holds `run/video.lock`: one program at a time. A newer Screen Cast bridge replaces an older
  one: it signals the holder through a pidfd, only after checking that the pid and start time
  written in the lock name a live process running the Screen Cast bridge binary, so a stale or
  reused pid is never signalled. On a kernel without pidfds (before 5.3) it signals nothing and
  exits with "close it first". A holder that has not written its name yet (or whose text in the
  lock is still a dead holder's) gets a second to write it. While PC Display has the interface the
  bridge exits with "the USB video interface is in use by pcdisplay (pid N, start T): close it
  first", and the PC shows that line. A bridge that cannot write its `ready` marker gives the
  interface back and exits at once.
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
  maps each frame, copies the planes out (every `--scale`th pixel, at `--fps` on average) and
  unmaps inside the callback, because the library releases the buffer when the callback returns.
  It tries `liveview_wlvdec_chn` and then `zv900_liveview_pigeon_chn`, 3 s each, and logs the first
  frame's format, size, strides and plane count to the bridge log. The session ends with the
  reason on a missing library or symbol, an unavailable channel, no frame (no link), a changed
  frame size, or the service dying.

## Wire format

In [bridge/bridge.h](bridge/bridge.h): length-prefixed records with a 4-byte tag. The PC sends
`HELO` (version, a random nonce, its choices), `PING` and `QUIT`; the bridge answers `INFO`
(echoing the nonce, the actual size and rate), then `FRAM` records (with the NV12 format, one frame: Y plane, then interleaved UV, `w*h*3/2` bytes; with the H264 format, `FRAM` is one Annex-B access unit of the liveview stream),
`PONG`, `STAT` (once a second), and `DONE` with the
reason the session ended. Bytes an earlier session left in the endpoints are skipped on both
sides: the bridge waits for a `HELO`, the PC for the `INFO` with its nonce
([web/wire.ts](web/wire.ts), tested in [test/wire.test.ts](test/wire.test.ts)). A later `HELO`
for the same stream (defaults resolved) gets its own `INFO` (a stale one may have been answered
first); one with other choices ends the session. A PC sends `QUIT` only after its `INFO`, and a
`QUIT` followed by a `HELO` in what the bridge has read is the earlier session's
([test/bridge_test.c](test/bridge_test.c)).
