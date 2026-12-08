"""Read a coherent LCD screenshot from the running firmware through J-Link."""
import argparse
import ctypes as c
from pathlib import Path
import os
import re
import struct
import sys
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_DLL = Path(r"C:\Program Files\SEGGER\JLink\JLink_x64.dll")


def symbol(map_text, name):
    match = re.search(r"^\s*" + re.escape(name) + r"\s+(0x[0-9a-f]+)\b",
                      map_text, re.M | re.I)
    if not match:
        raise RuntimeError(f"Cannot find {name} in the map for the running firmware")
    address = int(match.group(1), 16)
    if not 0x20000000 <= address < 0x20020000:
        raise RuntimeError(f"Unexpected SRAM address for {name}: {address:#010x}")
    return address


class Probe:
    def __init__(self, dll):
        self.link = c.WinDLL(str(dll))
        self.link.JLINKARM_EMU_GetList.argtypes = [c.c_int, c.c_void_p, c.c_int]
        self.link.JLINKARM_EMU_GetList.restype = c.c_int
        self.link.JLINKARM_Open.restype = c.c_char_p
        self.link.JLINKARM_ExecCommand.argtypes = [c.c_char_p, c.c_char_p, c.c_int]
        self.link.JLINKARM_ReadMemU8.argtypes = [c.c_uint32, c.c_uint32, c.c_void_p, c.c_void_p]
        self.link.JLINKARM_WriteU32.argtypes = [c.c_uint32, c.c_uint32]
        self.link.JLINKARM_WriteU32.restype = c.c_int

    def __enter__(self):
        if self.link.JLINKARM_EMU_GetList(1, None, 0) <= 0:
            raise RuntimeError("No USB J-Link probe detected")
        self.link.JLINKARM_ExecCommand(b"SuppressEmuUSBDialog", None, 0)
        error = self.link.JLINKARM_Open()
        if error:
            raise RuntimeError(error.decode(errors="replace"))
        try:
            reply = c.create_string_buffer(256)
            result = self.link.JLINKARM_ExecCommand(b"Device = STM32F429BI", reply, len(reply))
            if result < 0:
                raise RuntimeError(reply.value.decode(errors="replace"))
            if self.link.JLINKARM_TIF_Select(1) < 0:
                raise RuntimeError("Cannot select SWD")
            self.link.JLINKARM_SetSpeed(4000)
            if self.link.JLINKARM_Connect() < 0:
                raise RuntimeError("Cannot connect to STM32F429BI over SWD")
            return self
        except BaseException:
            self.link.JLINKARM_Close()
            raise

    def __exit__(self, *_):
        self.link.JLINKARM_Close()

    def read(self, addr, count):
        data = c.create_string_buffer(count)
        if self.link.JLINKARM_ReadMemU8(addr, count, data, None) != count:
            raise RuntimeError(f"J-Link read failed at {addr:#010x}")
        return data.raw

    def write(self, addr, value):
        if self.link.JLINKARM_WriteU32(addr, value) < 0:
            raise RuntimeError(f"J-Link write failed at {addr:#010x}")


def command(probe, mailbox, cmd, first=0, rows=0):
    probe.write(mailbox + 8, first)
    probe.write(mailbox + 12, rows)
    probe.write(mailbox + 16, 0)
    probe.write(mailbox + 4, cmd)
    deadline = time.monotonic() + 3
    while time.monotonic() < deadline:
        request, _, _, status = struct.unpack("<4I", probe.read(mailbox + 4, 16))
        if not request:
            if status == 1:
                return
            raise RuntimeError(f"Firmware rejected screenshot request {cmd}")
        time.sleep(0.01)
    raise RuntimeError("Screenshot timed out. Check that the matching firmware is running.")


def capture(probe, mailbox, buffer):
    deadline = time.monotonic() + 8
    while True:
        magic, _, _, _, _, width, height, lines = struct.unpack("<8I", probe.read(mailbox, 32))
        if magic == 0x5343524E and 0 < width <= 800 and 0 < height <= 800 and lines == 8:
            break
        if time.monotonic() >= deadline:
            raise RuntimeError("Screenshot mailbox not ready; check the firmware and map")
        time.sleep(0.05)
    image = bytearray()
    command(probe, mailbox, 1)
    try:
        for row in range(0, height, lines):
            count = min(lines, height - row)
            command(probe, mailbox, 2, row, count)
            image.extend(probe.read(buffer, width * count * 2))
    finally:
        command(probe, mailbox, 3)
    return width, height, image


def write_bmp(path, width, height, rgb565):
    pitch = (3 * width + 3) & ~3
    pixels = bytearray(pitch * height)
    for row in range(height):
        for col in range(width):
            value = struct.unpack_from("<H", rgb565, 2 * (row * width + col))[0]
            off = (height - row - 1) * pitch + col * 3
            pixels[off:off+3] = bytes(((value & 31) * 255 // 31,
                                       ((value >> 5) & 63) * 255 // 63,
                                       (value >> 11) * 255 // 31))
    path.write_bytes(struct.pack("<2sIHHI", b"BM", 54 + len(pixels), 0, 0, 54)
                     + struct.pack("<IiiHHIIiiII", 40, width, height, 1, 24, 0,
                                   len(pixels), 0, 0, 0, 0) + pixels)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--dll", type=Path, default=DEFAULT_DLL)
    parser.add_argument("--map", type=Path, default=ROOT / "OBJ/V6_MP3_Player.map")
    args = parser.parse_args()
    probe = None
    status = 1
    try:
        link_map = args.map.read_text(errors="replace")
        mailbox = symbol(link_map, "screen_debug")
        buffer = symbol(link_map, "screen_pixels")
        probe = Probe(args.dll).__enter__()
        width, height, image = capture(probe, mailbox, buffer)
        write_bmp(args.output, width, height, image)
        print(f"Saved {width}x{height} LCD capture to {args.output}", flush=True)
        status = 0
    except (RuntimeError, OSError) as error:
        print(error, file=sys.stderr, flush=True)
    finally:
        if probe is not None:
            # Some older USB probes stall during DLL disconnect after a full read.
            closer = threading.Thread(target=probe.link.JLINKARM_Close, daemon=True)
            closer.start()
            closer.join(3)
            if closer.is_alive():
                print("J-Link disconnect timed out after capture", file=sys.stderr, flush=True)
                os._exit(status)
    return status


if __name__ == "__main__":
    raise SystemExit(main())

