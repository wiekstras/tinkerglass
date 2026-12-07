# Tinkerglass phone client (Android)

Native viewer for the goggles' Screen Cast stream. It talks only to Screen Cast's TCP and HTTP API
(`mods/screencast/README.md`); there is no ADB and no root. No Google Play services, no androidx: plain
`android.app.Activity`, `SurfaceView` and `MediaCodec` in async mode.

Permissions: `INTERNET`, `ACCESS_WIFI_STATE` (the DHCP info for discovery) and `ACCESS_NETWORK_STATE` (to bind
the process to the Wi-Fi network: Android otherwise sends traffic for a Wi-Fi network without internet, like the
goggles' hotspot, over mobile data). Cleartext is allowed; the app does not use HTTPS.

## Layout

| Path | What |
|---|---|
| `core/` | JVM-only Kotlin, no Android classes: wire format (`Wire.kt`), Annex-B NAL scan and SPS parsers (`Nal.kt`), the drop-to-IDR queue (`AuQueue.kt`), decoder options by vendor (`LowLatency.kt`), UDP discovery (`Discovery.kt`), the reconnecting `Streamer`, `/status` and `/control` clients (`BridgeStatus.kt`, `Control.kt`), the latency measurement (`LatencyProbe.kt`, `ClockSync.kt`, `LatencyStats.kt`) |
| `app/` | `MainActivity`, `ConnectScreen`, `StreamOverlay`, `SourceSheet` (platform views, no androidx), `StatusPoller`, `PhoneNet`, `VideoDecoder`, `Discoverer` |
| `tools/` | `fake-goggles.mjs`, a stand-in for the bridge's HTTP side |

## Behaviour

- Connects to TCP 47800 (HELO) or, with the HTTP switch, HTTP `GET /stream` on 47802. `host` or `host:port` in the
  address field; saved in preferences.
- **Find goggles**: sends `TGD?` to 255.255.255.255, the Wi-Fi's directed broadcast, its gateway and 192.168.4.1
  every 250 ms, and after 1 s sweeps the /22 around the phone's address for the `join` mode, where the goggles'
  Wi-Fi chip drops broadcasts. Gives up after 20 s.
- The first key frame's SPS gives the decoder size; a changed SPS or codec restarts the decoder.
- Decoder choice: hardware decoders for the stream's codec, `*.low_latency` variants first. `configure()` is tried
  with the low-latency options Moonlight uses per SoC vendor (`LowLatency.kt`); each failure drops the riskiest
  option and retries, then the next decoder.
- Queue of at most 4 access units. An IDR discards everything queued before it. When the decoder falls behind, the
  queue is emptied and everything is dropped up to the next IDR (the stream has no B-frames). Output buffers are
  released for immediate rendering.
- **Stream screen**: the picture alone, letterboxed, in portrait or landscape. A tap anywhere opens the panel; a tap
  outside it or Back closes it. The panel has **Frame rate** and **Bitrate** chips, applied live through the bridge's
  `POST /control` (the goggles restart their encoder with a key frame; no reconnect), Source, Disconnect and a red
  **Stop stream**. The choice is saved and sent again on every connect. It applies to the HEVC source only. Below
  that: codec, resolution, fps, kbit/s, drops, decode ms, latency p50/p95 (in-band stamps), the goggles' Wi-Fi from
  `/status` (`rssi_dbm`, band, mode, link) and the phone's own RSSI, with a warning below -70 dBm. `/status` is
  polled every 2 s while the panel or picker is open, else every 10 s. A `/status` without a `link` field is fine.
- **Stop stream** ends the session on both sides: the stream and the status poll stop first, then
  `POST /control?stop=1&network=down` makes the goggles end every stream, release their encoder and DJI's video
  channels and take their network link down; the connect screen says whether the goggles confirmed it.
  **Disconnect** only leaves (the goggles keep streaming for others).
- **Weak link**: when the phone's or the goggles' RSSI stays below -70 dBm for 5 s the app lowers the encoder once
  (24 fps, 2 Mbit/s) and shows a banner with Stop stream.
- **Source picker**: Auto, H.264 liveview, HEVC composite (the ids in `/status` `sources`). Over HTTP it is
  `/stream?source=`; over TCP Auto is HELO pixfmt 3 and liveview pixfmt 1; HEVC composite has no TCP form and forces
  HTTP. Without an HEVC decoder (`MediaCodecList`) everything falls back to the liveview and the sheet says so.
- **Connect screen**: address, Find goggles, recent hosts (6) with a green dot for the ones whose Screen Cast answers
  discovery now (`HostProbe`, every 3 s), error text with what to do (`Problems.kt`), phone Wi-Fi and USB state.
- **USB**: with the goggles plugged into the phone, **Watch over USB** claims the goggles' tinkerglass video
  interface, starts the bridge through control interface 0 (`Hello`, `Launch screencast usb`: `UsbControl.kt`) and
  reads the same wire format as TCP. No network and no `/status`, so the frame rate and bitrate chips do not apply.
  The phone must be the USB host: in Android's USB notification pick "USB controlled by: This device".
  Plugging the goggles in can also open the app (`USB_DEVICE_ATTACHED`, `res/xml/usb_goggles.xml`).
- Reconnects at most 3 times in a row (after 1, 2 and 4 s; a session that delivered video starts the count again),
  then shows **Disconnected** with the reason, Reconnect and Disconnect, and polls nothing until you choose. 3 s
  without data counts as lost.
- Launch extras for adb: `--es host IP --ez http false --es source auto|liveview|hevc --es probe LABEL`.

## Build

Needs a JDK 17 or newer, an Android SDK with platform 36 and build-tools, and Gradle 8.14 or newer (no wrapper is
checked in). Plugins are AGP 8.13.2 and Kotlin 2.2.21.

```sh
export JAVA_HOME=/path/to/jdk ANDROID_HOME=/path/to/android-sdk
echo "sdk.dir=$ANDROID_HOME" > local.properties
gradle :core:test                 # JVM tests, no device
gradle :app:assembleDebug         # app/build/outputs/apk/debug/app-debug.apk
```

## Install and use

```sh
adb install -r app/build/outputs/apk/debug/app-debug.apk
adb logcat -s tg-decoder          # which decoder and options were used
```

1. On the goggles, bring the network up in `ap` or `join` mode (More, Network, or `tg network`), then More, Screen Cast.
2. Join the phone to the `tinkerglass` hotspot (or the same network), open the app, tap **Find goggles** or type
   `192.168.4.1`. Android may ask to stay on a Wi-Fi without internet: say yes.
3. Over USB: plug the goggles into the phone, pick "USB controlled by: This device" if Android asks, then
   **Watch over USB**.

## H.264 and HEVC

With the source Auto the app sends `HELO` with pixel format 3 (HEVC), which asks for the codec Screen Cast's settings
choose; the H.264 liveview source sends format 1, which pins DJI's liveview. It reads which codec it got from `INFO`
(TCP) or from the flags byte of each record (HTTP `/stream`). For HEVC it reads the picture size from the SPS
(`Nal.findHevcSps`), picks a `video/hevc` decoder with the same ranking and options as for `video/avc`, and restarts
the decoder when the codec or size changes.

## Test without goggles

`tools/fake-goggles.mjs` serves `/stream` with a stamped H.264 test picture (needs `node` and `ffmpeg`). It speaks
HTTP only, so use the app's HTTP mode; the TCP path is covered by `StreamerTest` against an in-process fake bridge.
`--page FILE` also serves a page at `/`.

```sh
node tools/fake-goggles.mjs --port 47802 --fps 50 --bitrate 20M
```

In the app: address `PC_LAN_IP` (or `localhost` after `adb reverse tcp:47802 tcp:47802`), turn on
**Use HTTP /stream**, Connect. `--gop-cache` sends the last group of pictures to a new client, so it starts at once.
`/status`, `/ping` and `/control` are not served, so the panel shows no goggles signal and no latency.

## Latency measurement mode

`adb shell am start -n dev.tinkerglass.phone/.MainActivity --es host IP --ez http false --es probe stamp` (`probe`
is a label for the CSV name). The app joins the bridge's in-band stamps to its decoder output: over TCP the `STMP`
record before each `FRAM` (tap: the raw frame reached the bridge, done: encoder output, send: write begins, all in
the bridge's clock); over HTTP only the tap, carried as the record's pts. The clock offset comes from `PING` (TCP)
or `GET /ping` (HTTP) every 250 ms; the shortest round trip of the last 32 wins. The overlay shows the live p50/p95,
`adb logcat -s tg-probe` min/p50/p95/max of 30 s windows per stage, `files/probe-*.csv` every frame. Not included:
the compositor before the tap and the phone's display. The clock offset is wrong by up to half the path asymmetry.

## Not covered

- Which `low-latency` options a given SoC accepts is taken from Moonlight, not tested here.
- The goggles' audio is not streamed.
