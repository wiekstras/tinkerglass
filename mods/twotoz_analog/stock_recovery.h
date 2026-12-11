/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef RK_STOCK_RECOVERY_H
#define RK_STOCK_RECOVERY_H

/* Use the same stock agent and reset line as the host's restore_stock.
 * This path is scoped to the Goggles 3 build used to develop that recovery. */
static const char stock_recovery[] =
    "PATH=/system/bin:/system/xbin; export PATH\n"
    "ipc=$1; gpio=/sys/class/gpio/gpio0; usb=/sys/bus/usb/devices\n"
    "agent=dji_sdrs_agent; prop=dji.sdrs_agent_service\n"
    "fail() { echo \"stock recovery: $*\" >&2; exit 1; }\n"
    "usb_present() {\n"
    "  for node in \"$usb\"/*; do\n"
    "    [ -r \"$node/idVendor\" ] && [ -r \"$node/idProduct\" ] || continue\n"
    "    read -r vendor < \"$node/idVendor\"; read -r product < \"$node/idProduct\"\n"
    "    [ \"$vendor:$product\" = 2ca3:1020 ] && return 0\n"
    "  done\n"
    "  return 1\n"
    "}\n"
    "[ \"$(id -u)\" = 0 ] && [ \"$(getprop ro.build.version.incremental)\" = 38460 ] || fail 'unsupported device or permissions'\n"
    "[ -w \"$gpio/value\" ] && [ -r \"$gpio/direction\" ] && [ -r \"$gpio/value\" ] || fail 'reset line inaccessible'\n"
    "[ \"$(cat \"$gpio/direction\")\" = out ] && [ \"$(cat \"$gpio/value\")\" = 1 ] || fail 'unexpected reset-line state'\n"
    "command -v pidof >/dev/null || fail 'pidof unavailable'\n"
    "restore_agent=0; reset_asserted=0\n"
    "cleanup() {\n"
    "  if [ \"$reset_asserted\" = 1 ]; then printf '1\\n' > \"$gpio/value\"; fi\n"
    "  if [ \"$restore_agent\" = 1 ]; then setprop \"$prop\" 1; fi\n"
    "}\n"
    "trap cleanup EXIT; trap 'exit 1' HUP INT TERM\n"
    "restore_agent=1\n"
    "setprop \"$prop\" 0 && [ \"$(getprop \"$prop\")\" = 0 ] || fail 'cannot stop stock agent'\n"
    "i=0; while pidof \"$agent\" >/dev/null; do\n"
    "  [ \"$i\" -lt 25 ] || fail 'stock agent still running'\n"
    "  sleep 0.2; i=$((i+1))\n"
    "done\n"
    "sleep 0.3\n"
    "rm -f \"$ipc/l1c.cfg\" \"$ipc/analog.status\" \"$ipc/analog.cmd\" \"$ipc/sdr-canvas.bin\" || fail 'cannot invalidate analog setup'\n"
    "reset_asserted=1\n"
    "printf '0\\n' > \"$gpio/value\" || fail 'cannot assert reset'\n"
    "sleep 0.3\n"
    "if usb_present; then fail 'receiver never disconnected'; fi\n"
    "printf '1\\n' > \"$gpio/value\" || fail 'cannot release reset'\n"
    "reset_asserted=0\n"
    "sleep 1\n"
    "setprop \"$prop\" 1 && [ \"$(getprop \"$prop\")\" = 1 ] || fail 'cannot start stock agent'\n"
    "restore_agent=0\n"
    "i=0; until usb_present && pidof \"$agent\" >/dev/null; do\n"
    "  [ \"$i\" -lt 75 ] || fail 'stock receiver did not reappear'\n"
    "  sleep 0.2; i=$((i+1))\n"
    "done\n"
    "echo 'stock recovery: stock agent running and receiver re-enumerated'\n";

#endif
