#!/usr/bin/env python3
"""Generate NC01 RGBA assets for Twotoz-Analog:
- tile.rgba (200x120): OEM-style quad/VTX icon for DJI Select Aircraft
- icon.rgba (64x64):   clean 5.8G antenna icon for the More menu
"""
from __future__ import annotations

import struct
from pathlib import Path


def write_nc01(path: Path, w: int, h: int, buf: bytearray) -> None:
    hdr = struct.pack("<4sII", b"NC01", w, h)
    path.write_bytes(hdr + bytes(buf))


def draw_rect(buf: bytearray, w: int, h: int, x0: int, y0: int, x1: int, y1: int, rgba: tuple[int, int, int, int]) -> None:
    r, g, b, a = rgba
    for y in range(max(0, y0), min(h, y1)):
        row = y * w * 4
        for x in range(max(0, x0), min(w, x1)):
            idx = row + x * 4
            buf[idx:idx + 4] = bytes((r, g, b, a))


def draw_circle(buf: bytearray, w: int, h: int, cx: int, cy: int, rad: int, thick: int, rgba: tuple[int, int, int, int]) -> None:
    r, g, b, a = rgba
    r_out = rad * rad
    r_in = max(0, rad - thick) ** 2
    for y in range(max(0, cy - rad), min(h, cy + rad + 1)):
        dy = y - cy
        row = y * w * 4
        for x in range(max(0, cx - rad), min(w, cx + rad + 1)):
            dx = x - cx
            d2 = dx * dx + dy * dy
            if r_in <= d2 <= r_out:
                idx = row + x * 4
                buf[idx:idx + 4] = bytes((r, g, b, a))


def make_tile(out: Path) -> None:
    w, h = 200, 120
    buf = bytearray(w * h * 4)
    white = (242, 245, 248, 255)
    dim = (190, 200, 210, 230)
    teal = (47, 211, 200, 255)

    # Clean quadcopter silhouette + analog VTX dipole
    # Arms
    for t in range(-22, 23):
        draw_rect(buf, w, h, 100 + t - 2, 60 + int(t * 0.55) - 2, 100 + t + 3, 60 + int(t * 0.55) + 3, dim)
        draw_rect(buf, w, h, 100 + t - 2, 60 - int(t * 0.55) - 2, 100 + t + 3, 60 - int(t * 0.55) + 3, dim)
    # Prop rings
    for px, py in ((68, 42), (132, 42), (68, 78), (132, 78)):
        draw_circle(buf, w, h, px, py, 14, 3, white)
    # Center fuselage
    draw_rect(buf, w, h, 88, 51, 112, 69, white)
    # Analog VTX antenna + RF wave arcs
    draw_rect(buf, w, h, 98, 28, 102, 51, teal)
    draw_rect(buf, w, h, 95, 24, 105, 30, teal)
    for r in (12, 20):
        for y in range(10, 32):
            for x in range(74, 126):
                dx, dy = x - 100, y - 27
                d2 = dx * dx + dy * dy
                if (r - 2) ** 2 <= d2 <= r ** 2 and abs(dx) >= abs(dy):
                    idx = (y * w + x) * 4
                    buf[idx:idx + 4] = bytes(teal)
    write_nc01(out, w, h, buf)


def make_icon(out: Path) -> None:
    w, h = 64, 64
    buf = bytearray(w * h * 4)
    white = (240, 244, 248, 255)
    teal = (47, 211, 200, 255)
    # Tower mast + base + concentric waves
    draw_rect(buf, w, h, 30, 24, 34, 52, white)
    draw_rect(buf, w, h, 22, 50, 42, 54, white)
    draw_circle(buf, w, h, 32, 22, 5, 5, teal)
    for r in (12, 20):
        for y in range(2, 42):
            for x in range(8, 56):
                dx, dy = x - 32, y - 22
                d2 = dx * dx + dy * dy
                if (r - 2) ** 2 <= d2 <= r ** 2 and abs(dx) >= abs(dy) // 2:
                    idx = (y * w + x) * 4
                    buf[idx:idx + 4] = bytes(teal)
    write_nc01(out, w, h, buf)


if __name__ == "__main__":
    here = Path(__file__).resolve().parent
    make_tile(here / "tile.rgba")
    make_icon(here / "icon.rgba")
    print("generated tile.rgba and icon.rgba")
