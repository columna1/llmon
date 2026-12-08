#!/usr/bin/env python3
"""Zero-dependency low-latency UDP KVM input receiver for Linux (/dev/uinput) and Windows (SendInput).

Run on the target machine whose HDMI output is connected to LLMon:
    Linux:   sudo python3 kvm_agent.py            # or grant your user /dev/uinput access
    Windows: python kvm_agent.py
"""
import argparse
import ctypes
import os
import signal
import socket
import struct
import sys
import time

PKT_MAGIC = b"LK"
PKT_VERSION = 1
PKT_KEY = 1
PKT_MOUSE_REL = 2
PKT_MOUSE_BTN = 3
PKT_MOUSE_ABS = 4
PKT_RELEASE_ALL = 5

# USB HID Usage Page 0x07 (SDL_Scancode) -> Linux KEY_* (linux/input-event-codes.h)
HID_TO_LINUX = {
    4: 30, 5: 48, 6: 46, 7: 32, 8: 18, 9: 33, 10: 34, 11: 35, 12: 23, 13: 36,
    14: 37, 15: 38, 16: 50, 17: 49, 18: 24, 19: 25, 20: 16, 21: 19, 22: 31, 23: 20,
    24: 22, 25: 47, 26: 17, 27: 45, 28: 21, 29: 44,
    30: 2, 31: 3, 32: 4, 33: 5, 34: 6, 35: 7, 36: 8, 37: 9, 38: 10, 39: 11,
    40: 28, 41: 1, 42: 14, 43: 15, 44: 57,
    45: 12, 46: 13, 47: 26, 48: 27, 49: 43, 50: 43, 51: 39, 52: 40, 53: 41, 54: 51, 55: 52, 56: 53,
    57: 58,
    58: 59, 59: 60, 60: 61, 61: 62, 62: 63, 63: 64, 64: 65, 65: 66, 66: 67, 67: 68, 68: 87, 69: 88,
    70: 99, 71: 70, 72: 119, 73: 110, 74: 102, 75: 104, 76: 111, 77: 107, 78: 109,
    79: 106, 80: 105, 81: 108, 82: 103,
    83: 69, 84: 98, 85: 55, 86: 74, 87: 78, 88: 96,
    89: 79, 90: 80, 91: 81, 92: 75, 93: 76, 94: 77, 95: 71, 96: 72, 97: 73, 98: 82, 99: 83,
    100: 86, 101: 127,
    224: 29, 225: 42, 226: 56, 227: 125, 228: 97, 229: 54, 230: 100, 231: 126,
}

# USB HID Usage Page 0x07 (SDL_Scancode) -> Windows Set 1 scan code (code, is_extended)
HID_TO_WIN_SCAN = {
    4: (0x1E, False), 5: (0x30, False), 6: (0x2E, False), 7: (0x20, False), 8: (0x12, False),
    9: (0x21, False), 10: (0x22, False), 11: (0x23, False), 12: (0x17, False), 13: (0x24, False),
    14: (0x25, False), 15: (0x26, False), 16: (0x32, False), 17: (0x31, False), 18: (0x18, False),
    19: (0x19, False), 20: (0x10, False), 21: (0x13, False), 22: (0x1F, False), 23: (0x14, False),
    24: (0x16, False), 25: (0x2F, False), 26: (0x11, False), 27: (0x2D, False), 28: (0x15, False),
    29: (0x2C, False),
    30: (0x02, False), 31: (0x03, False), 32: (0x04, False), 33: (0x05, False), 34: (0x06, False),
    35: (0x07, False), 36: (0x08, False), 37: (0x09, False), 38: (0x0A, False), 39: (0x0B, False),
    40: (0x1C, False), 41: (0x01, False), 42: (0x0E, False), 43: (0x0F, False), 44: (0x39, False),
    45: (0x0C, False), 46: (0x0D, False), 47: (0x1A, False), 48: (0x1B, False), 49: (0x2B, False),
    50: (0x2B, False), 51: (0x27, False), 52: (0x28, False), 53: (0x29, False), 54: (0x33, False),
    55: (0x34, False), 56: (0x35, False),
    57: (0x3A, False),
    58: (0x3B, False), 59: (0x3C, False), 60: (0x3D, False), 61: (0x3E, False), 62: (0x3F, False),
    63: (0x40, False), 64: (0x41, False), 65: (0x42, False), 66: (0x43, False), 67: (0x44, False),
    68: (0x57, False), 69: (0x58, False),
    70: (0x37, True), 71: (0x46, False), 72: (0x45, False),
    73: (0x52, True), 74: (0x47, True), 75: (0x49, True), 76: (0x53, True), 77: (0x4F, True), 78: (0x51, True),
    79: (0x4D, True), 80: (0x4B, True), 81: (0x50, True), 82: (0x48, True),
    83: (0x45, True), 84: (0x35, True), 85: (0x37, False), 86: (0x4A, False), 87: (0x4E, False), 88: (0x1C, True),
    89: (0x4F, False), 90: (0x50, False), 91: (0x51, False), 92: (0x4B, False), 93: (0x4C, False),
    94: (0x4D, False), 95: (0x47, False), 96: (0x48, False), 97: (0x49, False), 98: (0x52, False), 99: (0x53, False),
    100: (0x56, False), 101: (0x5D, True),
    224: (0x1D, False), 225: (0x2A, False), 226: (0x38, False), 227: (0x5B, True),
    228: (0x1D, True), 229: (0x36, False), 230: (0x38, True), 231: (0x5C, True),
}

LINUX_BTN_MAP = {1: 0x110, 2: 0x111, 3: 0x112, 4: 0x113, 5: 0x114}


def decode_packet(data: bytes):
    """Decode a 10-byte LLMon KVM packet into a tuple, or return None if invalid."""
    if len(data) < 10 or data[0:2] != PKT_MAGIC or data[2] != PKT_VERSION:
        return None
    kind = data[3]
    if kind == PKT_KEY:
        scancode, down = struct.unpack("!HB", data[4:7])
        return ("key", scancode, bool(down))
    if kind == PKT_MOUSE_REL:
        dx, dy, wy, wx = struct.unpack("!hhbb", data[4:10])
        return ("mouse_rel", dx, dy, wy, wx)
    if kind == PKT_MOUSE_BTN:
        btn, down = struct.unpack("!BB", data[4:6])
        return ("mouse_btn", btn, bool(down))
    if kind == PKT_MOUSE_ABS:
        x, y = struct.unpack("!HH", data[4:8])
        return ("mouse_abs", x, y)
    if kind == PKT_RELEASE_ALL:
        return ("release_all",)
    return None


class DryRunInjector:
    def key(self, scancode: int, down: bool):
        print(f"key scancode={scancode} down={int(down)}", flush=True)

    def mouse_rel(self, dx: int, dy: int, wy: int, wx: int):
        print(f"mouse_rel dx={dx} dy={dy} wy={wy} wx={wx}", flush=True)

    def mouse_btn(self, btn: int, down: bool):
        print(f"mouse_btn btn={btn} down={int(down)}", flush=True)

    def mouse_abs(self, x: int, y: int):
        print(f"mouse_abs x={x} y={y}", flush=True)

    def release_all(self):
        print("release_all", flush=True)

    def close(self):
        pass


class LinuxUinputInjector:
    EV_SYN = 0x00
    EV_KEY = 0x01
    EV_REL = 0x02
    EV_ABS = 0x03
    SYN_REPORT = 0
    REL_X = 0x00
    REL_Y = 0x01
    REL_HWHEEL = 0x06
    REL_WHEEL = 0x08
    ABS_X = 0x00
    ABS_Y = 0x01
    UI_SET_EVBIT = 0x40045564
    UI_SET_KEYBIT = 0x40045565
    UI_SET_RELBIT = 0x40045566
    UI_SET_ABSBIT = 0x40045567
    UI_DEV_CREATE = 0x5501
    UI_DEV_DESTROY = 0x5502

    def __init__(self):
        import fcntl
        self._fcntl = fcntl
        self.held_keys = set()
        self.held_btns = set()
        self.fd = os.open("/dev/uinput", os.O_WRONLY | os.O_NONBLOCK)
        for ev in (self.EV_KEY, self.EV_REL, self.EV_ABS):
            fcntl.ioctl(self.fd, self.UI_SET_EVBIT, ev)
        for code in set(HID_TO_LINUX.values()):
            fcntl.ioctl(self.fd, self.UI_SET_KEYBIT, code)
        for btn in LINUX_BTN_MAP.values():
            fcntl.ioctl(self.fd, self.UI_SET_KEYBIT, btn)
        for rel in (self.REL_X, self.REL_Y, self.REL_WHEEL, self.REL_HWHEEL):
            fcntl.ioctl(self.fd, self.UI_SET_RELBIT, rel)
        for ab in (self.ABS_X, self.ABS_Y):
            fcntl.ioctl(self.fd, self.UI_SET_ABSBIT, ab)
        # struct uinput_user_dev: name[80], id(4xH), ff_effects_max(I), absmax[64], absmin[64], absfuzz[64], absflat[64]
        absmax = [0] * 64
        absmin = [0] * 64
        absfuzz = [0] * 64
        absflat = [0] * 64
        absmax[self.ABS_X] = 65535
        absmax[self.ABS_Y] = 65535
        dev = struct.pack("80sHHHHI", b"LLMon Virtual KVM", 0x03, 0x1209, 0x4C4D, 1, 0)
        dev += struct.pack("64i", *absmax) + struct.pack("64i", *absmin) + struct.pack("64i", *absfuzz) + struct.pack("64i", *absflat)
        os.write(self.fd, dev)
        fcntl.ioctl(self.fd, self.UI_DEV_CREATE)
        time.sleep(0.1)

    def _emit(self, etype: int, code: int, value: int):
        os.write(self.fd, struct.pack("llHHi", 0, 0, etype, code, value))

    def _sync(self):
        self._emit(self.EV_SYN, self.SYN_REPORT, 0)

    def key(self, scancode: int, down: bool):
        code = HID_TO_LINUX.get(scancode)
        if code is None:
            return
        if down:
            self.held_keys.add(code)
        else:
            self.held_keys.discard(code)
        self._emit(self.EV_KEY, code, 1 if down else 0)
        self._sync()

    def mouse_rel(self, dx: int, dy: int, wy: int, wx: int):
        if dx:
            self._emit(self.EV_REL, self.REL_X, dx)
        if dy:
            self._emit(self.EV_REL, self.REL_Y, dy)
        if wy:
            self._emit(self.EV_REL, self.REL_WHEEL, wy)
        if wx:
            self._emit(self.EV_REL, self.REL_HWHEEL, wx)
        self._sync()

    def mouse_btn(self, btn: int, down: bool):
        code = LINUX_BTN_MAP.get(btn)
        if code is None:
            return
        if down:
            self.held_btns.add(code)
        else:
            self.held_btns.discard(code)
        self._emit(self.EV_KEY, code, 1 if down else 0)
        self._sync()

    def mouse_abs(self, x: int, y: int):
        self._emit(self.EV_ABS, self.ABS_X, x)
        self._emit(self.EV_ABS, self.ABS_Y, y)
        self._sync()

    def release_all(self):
        for code in list(self.held_keys):
            self._emit(self.EV_KEY, code, 0)
        for code in list(self.held_btns):
            self._emit(self.EV_KEY, code, 0)
        self.held_keys.clear()
        self.held_btns.clear()
        self._sync()

    def close(self):
        try:
            self.release_all()
            self._fcntl.ioctl(self.fd, self.UI_DEV_DESTROY)
        finally:
            os.close(self.fd)


class WindowsSendInputInjector:
    INPUT_MOUSE = 0
    INPUT_KEYBOARD = 1
    KEYEVENTF_EXTENDEDKEY = 0x0001
    KEYEVENTF_KEYUP = 0x0002
    KEYEVENTF_SCANCODE = 0x0008
    MOUSEEVENTF_MOVE = 0x0001
    MOUSEEVENTF_LEFTDOWN = 0x0002
    MOUSEEVENTF_LEFTUP = 0x0004
    MOUSEEVENTF_RIGHTDOWN = 0x0008
    MOUSEEVENTF_RIGHTUP = 0x0010
    MOUSEEVENTF_MIDDLEDOWN = 0x0020
    MOUSEEVENTF_MIDDLEUP = 0x0040
    MOUSEEVENTF_XDOWN = 0x0080
    MOUSEEVENTF_XUP = 0x0100
    MOUSEEVENTF_WHEEL = 0x0800
    MOUSEEVENTF_HWHEEL = 0x1000
    MOUSEEVENTF_ABSOLUTE = 0x8000

    def __init__(self):
        self.user32 = ctypes.windll.user32
        self.held_keys = set()
        self.held_btns = set()
        ULONG_PTR = ctypes.POINTER(ctypes.c_ulong)

        class MOUSEINPUT(ctypes.Structure):
            _fields_ = [("dx", ctypes.c_long), ("dy", ctypes.c_long), ("mouseData", ctypes.c_ulong),
                        ("dwFlags", ctypes.c_ulong), ("time", ctypes.c_ulong), ("dwExtraInfo", ULONG_PTR)]

        class KEYBDINPUT(ctypes.Structure):
            _fields_ = [("wVk", ctypes.c_ushort), ("wScan", ctypes.c_ushort), ("dwFlags", ctypes.c_ulong),
                        ("time", ctypes.c_ulong), ("dwExtraInfo", ULONG_PTR)]

        class _INPUT_UNION(ctypes.Union):
            _fields_ = [("mi", MOUSEINPUT), ("ki", KEYBDINPUT)]

        class INPUT(ctypes.Structure):
            _fields_ = [("type", ctypes.c_ulong), ("union", _INPUT_UNION)]

        self.INPUT = INPUT

    def _send(self, inp):
        self.user32.SendInput(1, ctypes.byref(inp), ctypes.sizeof(inp))

    def key(self, scancode: int, down: bool):
        mapped = HID_TO_WIN_SCAN.get(scancode)
        if mapped is None:
            return
        scan, ext = mapped
        if down:
            self.held_keys.add(scancode)
        else:
            self.held_keys.discard(scancode)
        flags = self.KEYEVENTF_SCANCODE | (self.KEYEVENTF_EXTENDEDKEY if ext else 0) | (0 if down else self.KEYEVENTF_KEYUP)
        inp = self.INPUT(type=self.INPUT_KEYBOARD)
        inp.union.ki.wScan = scan
        inp.union.ki.dwFlags = flags
        self._send(inp)

    def mouse_rel(self, dx: int, dy: int, wy: int, wx: int):
        if dx or dy:
            inp = self.INPUT(type=self.INPUT_MOUSE)
            inp.union.mi.dx = dx
            inp.union.mi.dy = dy
            inp.union.mi.dwFlags = self.MOUSEEVENTF_MOVE
            self._send(inp)
        if wy:
            inp = self.INPUT(type=self.INPUT_MOUSE)
            inp.union.mi.mouseData = ctypes.c_ulong(wy * 120).value
            inp.union.mi.dwFlags = self.MOUSEEVENTF_WHEEL
            self._send(inp)
        if wx:
            inp = self.INPUT(type=self.INPUT_MOUSE)
            inp.union.mi.mouseData = ctypes.c_ulong(wx * 120).value
            inp.union.mi.dwFlags = self.MOUSEEVENTF_HWHEEL
            self._send(inp)

    def mouse_btn(self, btn: int, down: bool):
        table = {
            1: (self.MOUSEEVENTF_LEFTDOWN, self.MOUSEEVENTF_LEFTUP, 0),
            2: (self.MOUSEEVENTF_RIGHTDOWN, self.MOUSEEVENTF_RIGHTUP, 0),
            3: (self.MOUSEEVENTF_MIDDLEDOWN, self.MOUSEEVENTF_MIDDLEUP, 0),
            4: (self.MOUSEEVENTF_XDOWN, self.MOUSEEVENTF_XUP, 1),
            5: (self.MOUSEEVENTF_XDOWN, self.MOUSEEVENTF_XUP, 2),
        }
        entry = table.get(btn)
        if entry is None:
            return
        if down:
            self.held_btns.add(btn)
        else:
            self.held_btns.discard(btn)
        inp = self.INPUT(type=self.INPUT_MOUSE)
        inp.union.mi.dwFlags = entry[0] if down else entry[1]
        inp.union.mi.mouseData = entry[2]
        self._send(inp)

    def mouse_abs(self, x: int, y: int):
        inp = self.INPUT(type=self.INPUT_MOUSE)
        inp.union.mi.dx = x
        inp.union.mi.dy = y
        inp.union.mi.dwFlags = self.MOUSEEVENTF_MOVE | self.MOUSEEVENTF_ABSOLUTE
        self._send(inp)

    def release_all(self):
        for sc in list(self.held_keys):
            self.key(sc, False)
        for btn in list(self.held_btns):
            self.mouse_btn(btn, False)

    def close(self):
        self.release_all()


def create_injector(dry_run: bool):
    if dry_run:
        return DryRunInjector()
    if sys.platform.startswith("linux"):
        return LinuxUinputInjector()
    if sys.platform == "win32":
        return WindowsSendInputInjector()
    raise RuntimeError(f"Unsupported platform for KVM injection: {sys.platform}")


def main():
    parser = argparse.ArgumentParser(description="LLMon low-latency UDP KVM input agent (Linux & Windows)")
    parser.add_argument("--bind", default="0.0.0.0", help="Address to bind (default: 0.0.0.0)")
    parser.add_argument("--port", type=int, default=5909, help="UDP port (default: 5909)")
    parser.add_argument("--dry-run", action="store_true", help="Print decoded events without injecting OS input")
    args = parser.parse_args()

    injector = create_injector(args.dry_run)
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind((args.bind, args.port))
    sock.settimeout(0.5)
    running = True

    def stop(_sig, _frame):
        nonlocal running
        running = False

    signal.signal(signal.SIGINT, stop)
    if hasattr(signal, "SIGTERM"):
        signal.signal(signal.SIGTERM, stop)

    print(f"LLMon KVM agent listening on udp://{args.bind}:{args.port} ({type(injector).__name__})", flush=True)
    try:
        while running:
            try:
                data, _addr = sock.recvfrom(64)
            except socket.timeout:
                continue
            ev = decode_packet(data)
            if not ev:
                continue
            kind = ev[0]
            if kind == "key":
                injector.key(ev[1], ev[2])
            elif kind == "mouse_rel":
                injector.mouse_rel(ev[1], ev[2], ev[3], ev[4])
            elif kind == "mouse_btn":
                injector.mouse_btn(ev[1], ev[2])
            elif kind == "mouse_abs":
                injector.mouse_abs(ev[1], ev[2])
            elif kind == "release_all":
                injector.release_all()
    finally:
        sock.close()
        injector.close()


if __name__ == "__main__":
    main()
