"""Generate small local SWF workloads. No external assets or libraries required."""
from pathlib import Path
import struct
import zlib


def u16(value):
    return struct.pack("<H", value)


def u32(value):
    return struct.pack("<I", value)


def bits(*fields):
    value = count = 0
    for width, number in fields:
        value = (value << width) | (number & ((1 << width) - 1))
        count += width
    return (value << (-count % 8)).to_bytes((count + 7) // 8, "big")


def rect(w, h):
    return bits((5, 16), (16, 0), (16, w * 20), (16, 0), (16, h * 20))


def tag(code, body=b""):
    size = len(body)
    return u16(code * 64 + min(size, 63)) + (u32(size) if size >= 63 else b"") + body


def matrix(x, y, sx=1, sy=1):
    return bits((1, 1), (5, 24), (24, int(sx * 65536)), (24, int(sy * 65536)),
                (1, 0), (5, 16), (16, x * 20), (16, y * 20))


def shape(symbol, w, h, fill):
    # DefineShape3 with a single clockwise rectangular path.
    path = [(6, 5), (5, 1), (2, 0), (1, 1)]
    for vertical, delta in [(0, w), (1, h), (0, -w), (1, -h)]:
        path.extend([(2, 3), (4, 14), (1, 0), (1, vertical), (16, delta * 20)])
    path.append((6, 0))
    return tag(32, u16(symbol) + rect(w, h) + b"\1" + fill + b"\0\x10" + bits(*path))


def place(frame, depth, symbol, x, y, scale=1, tint=False):
    # PlaceObject2. Move the same instance after the first frame.
    flags = 5 if frame else 6
    body = u16(depth) + (b"" if frame else u16(symbol)) + matrix(x, y, scale, scale)
    if tint:
        flags |= 8
        body += bits((2, 3), (4, 11), *((11, i) for i in [180, 400, -110, 150, 5, -12, 88, 0]))
    return tag(26, bytes([flags]) + body)


def movie(mode):
    width = 480 if mode == "aspect" else 640
    body = bytearray(rect(width, 360) + u16(60 * 256) + u16(60) + tag(9, b"\x11\x33\x55"))
    if mode in ("tiles", "bitmap", "tint", "layers"):
        pixels = bytes(c for y in range(128) for x in range(128) for c in (255, x * 2, y * 2, x ^ y))
        body += tag(36, u16(5) + b"\5" + u16(128) * 2 + zlib.compress(pixels))
    grad = matrix(320, 180, .4, .25) + bytes([2, 0, 20, 90, 240, 255, 255, 240, 80, 40, 255])
    fills = {
        "linear": b"\x10" + grad,
        "tiles": b"\x40" + u16(5) + matrix(0, 0, 20, 20),
        "alpha": bytes([0, 10, 170, 255, 128]),
        "aspect": bytes([0, 221, 33, 69, 255]),
    }
    body += shape(1, 720, 400, fills.get(mode, b"\x12" + grad))
    body += shape(2, 70, 50, bytes([0, 220, 50, 90, 170]))
    for frame in range(60):
        if mode == "layers":
            # Three moving translucent layers at 60 Hz to exercise overdraw.
            for i in range(3):
                body += place(frame, i + 1, 5, -(frame * (i + 1) % 120), -10 * i, 6, True)
        elif mode == "stamps":
            for i in range(220):
                body += place(frame, i + 1, 1, i % 20 * 32 + frame % 8, i // 20 * 32, .04)
        elif mode == "aspect":
            if not frame:
                body += place(frame, 1, 1, 0, 0)
        else:
            if mode in ("bitmap", "tint"):
                body += place(frame, 1, 5, -frame, -10, 6, mode == "tint")
            elif mode != "sprite" or not frame:
                body += place(frame, 1, 1, -frame, -10)
            body += place(frame, 2, 2, frame * 9, 140)
        body += tag(1)
    body += tag(0)
    return b"FWS\x08" + u32(len(body) + 8) + body


if __name__ == "__main__":
    directory = Path("build/scenes")
    directory.mkdir(parents=True, exist_ok=True)
    for name in ("radial", "linear", "tiles", "alpha", "bitmap", "sprite", "aspect", "stamps", "tint", "layers"):
        (directory / (name + ".swf")).write_bytes(movie(name))
