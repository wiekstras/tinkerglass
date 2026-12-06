# Controlling the goggles over the network

Status: host-tested; on hardware see [safety.md](safety.md).

Goal: every `./tg` command (status, doctor, start, stop, config, logs, install, `dev push|shell|snap|key|open`) works over
an IP network the way it does over USB, with `--host=<address[:port]>` or `TG_HOST`. Which link carries it does not
matter; this change brings none up. The goggles have `rndis0` (192.168.60.2/24), but in the USB modes tried the host got no
USB network interface, so on hardware it ran over `adb forward` (safety.md).

**What it is:** a root shell, file upload and download over TCP 47820, for hosts paired over USB. It is off until
`./tg remote on` (over USB) and nothing starts it at boot.

## What a transport has to carry

Host code needs one thing, the `Device` interface of `host/core/src/device.ts`: `sh(cmd)` (a root shell, exit code), `push`,
`pull`, `reconnect`. `tgd` is not a protocol: every `tgd` command is `sh("tgd …")` and a JSON line back. The commands also use
arbitrary shell (`getprop`, `sendevent`, `tail`, `df`). So a transport that carries only "tgd commands" cannot run `./tg`; it
has to be a root shell plus file transfer. `Transport` (`host/core/src/transport.ts`) is the factory for such a `Device`:
`AdbTransport` (USB) and `NetTransport` (network).

## The options

| | (a) adbd over TCP | (b) a listener that speaks only tgd | (c) an authenticated shell/push/pull tunnel (**chosen**) |
|---|---|---|---|
| Device code | none | new | new, ~700 lines of C in `device/runtime/tgd` |
| Covers `./tg` | all | no (see above) | all |
| Auth | adbd's: unknown on this build | ours | ours: per-host 256-bit key, mutual proof, AEAD records |
| Needs USB first | yes (ADB must be enabled by DUML after each power cycle) | yes | yes (pairing, start) |
| Testable on the host | no | yes | yes |

**(a) `adb tcpip` / `service.adb.tcp.port`.** DJI's own init sets `service.adb.tcp.port` to 5555. On the goggles tried,
adbd did not listen on TCP (tinkerglass USB mode and DJI's `acm,adb`; `tg remote status`, 2026-12-06). [INFERENCE] if
it ever does, it may not ask for a key: `ro.adb.secure` is not among the properties, and the repository never mentions an
authorization prompt. Then anyone on a network the goggles join would have a root shell on port 5555, whatever
tinkerglass does. `tg doctor` and `tg remote status` report this (`adbd on TCP`, from `service.adb.tcp.port` and
`/proc/net/tcp`). We cannot change `/system` or init's property (`setprop` of protected properties is refused to the
shell), so tinkerglass cannot close it; a candidate, untested: an `iptables` rule from `tgd`. Because its authentication
cannot be assumed, (a) is not used as the transport.

**(b)** is ruled out by the first section. **(c)** is `tgd remote`.

## Design of (c)

* **Pairing (once, over USB).** `./tg remote pair [name]` runs `tgd remote pair <label>` in the ADB shell: the goggles create
  a key id (8 bytes) and a key (32 bytes from `/dev/urandom`), store them in `state/remote.keys` (mode 0600, one line per
  host, at most 16), and print them once. The host writes them to `~/.config/tinkerglass/remote.json`
  (`$TG_CONFIG_DIR`, `%APPDATA%` on Windows; mode 0600). One key per host; `./tg remote revoke <name|kid|all>` (USB) removes
  it on the goggles and here, `./tg remote forget` only here.
* **Disabled by default.** Nothing starts the listener. `./tg remote on` (USB) runs `tgd remote serve --detach` in the ADB
  shell; it refuses to start with nobody paired. It dies with a reboot or a USB-mode switch (init kills adbd's cgroup).
  `./tg remote off` (USB) stops it. Port, limits and file names are in `contract/device.json` (`limits.remote_*`,
  `files.remote_*`).
* **Uninstall leaves nothing.** `tgd uninstall` stops the listener before it removes anything and deletes `state` (the keys
  with it), purge or not: every host is unpaired. `./tg uninstall` refuses over the network, since it would end the
  connection it runs through.
* **Only local peers.** The listener accepts a peer only if its address is loopback, or private/link-local (10/8,
  172.16/12, 192.168/16, 169.254/16) **and** on the same subnet as an interface that is up. The host refuses to connect to
  any other address (names are resolved first), so a typo cannot send a handshake to the internet.
* **Wire format (`TGR1`).** Client: `"TGR1" | kid(8) | nonce_c(32)`. Server: `nonce_s(32) | HMAC(key,"tgr1-server"|kid|nc|ns)`.
  Client: `HMAC(key,"tgr1-client"|kid|nc|ns)`. Both sides then derive two directional keys
  `HMAC(key,"tgr1-c2s"|…)`, `HMAC(key,"tgr1-s2c"|…)` and exchange records `u32 len | ChaCha20-Poly1305(type|body)` with a
  counter nonce and the length as associated data. So: mutual authentication before any command, integrity and
  confidentiality after, no replay of a recorded session (fresh server nonce), reordering/dropping detected. No forward
  secrecy (the key is a pre-shared secret). Primitives are the standard ones (RFC 4231 HMAC-SHA256, RFC 8439); the C
  implementation is checked against the RFC vectors and against Node's crypto (`device/runtime/tgd/test/crypto.test.ts`).
* **One request per connection** (`EXEC`, `PUT`, `GET`, `PING`): no session state, so `reconnect` is a ping. `EXEC` runs
  `sh -c` in its own process group, stdin closed, stdout and stderr apart, heartbeat every 5 s, a time limit (client
  default 10 min, server cap 15 min) that kills the group, and a hangup kills it too. `PUT` writes a temporary file beside
  the target and renames it; it refuses `/system`, `/vendor`, relative paths and `..`, and never creates directories (the
  ADB-shell rule). The listener holds its version lock, like `tg-usbd`, so an install never deletes the binary it runs from.
* **Bounds.** 4 conversations at once, 5 s to finish the handshake, 10 s for the request. An unauthenticated LAN peer can
  therefore hold the four slots for 5 s at a time (denial of service of the remote control only).

## Host side

`./tg --host=<address> status`, or `TG_HOST=<address>`; through ADB, `adb forward tcp:47821 tcp:47820` and
`--host=127.0.0.1:47821`. `--pairing=<name>` (`TG_PAIRING`) picks one when several are
stored; otherwise the pairing last used for that address, or the only one. The address that worked is remembered. Over the
network the USB-mode switch is skipped, and the commands that are about USB (`tg adb`, `remote pair|on|off|revoke`,
`dev usb switch`, `uninstall`, the interactive `dev shell`) say so and stop. The connection records the firmware and the
SELinux mode as an ADB connection does but never switches it: the listener was started over USB, whose connection already
did.

## Limits

* The link has to exist: the listener answers on whatever interfaces are up. If a mod brings the link up, `tg stop`, an
  install, `dev push` and anything that restarts the UI may end it; the host then reports a lost connection after its
  reconnect wait. First install, `./tg adb`, pairing and `remote on` need USB. After a reboot the listener must be started
  again over USB.

## Not done

* Starting the listener at boot or with the session (a supervised child like the cores); needs a host test in `tgd.test`.
* An interactive terminal over the network (needs a pty).
* Closing adbd's TCP port (it did not listen where tried; whether it would ask for a key is unmeasured).
