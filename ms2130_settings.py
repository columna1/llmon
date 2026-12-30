#!/usr/bin/env python3
"""open-ms2130 settings window for the LLMon launcher: live status, firmware settings and an
EDID editor. HID traffic goes through `llmon --ms2130-hid` (libusb on Linux, the Windows HID
driver on Windows: the same access path the viewer uses), one short batch at a time, so the viewer and open-ms2130-ctl can use the
interface in between. Protocol: open-ms2130 docs/registers.md (ops 0xA1 / 0xA2 / 0xA3 / 0xA4)."""
import os
import pathlib
import queue
import subprocess
import threading
import time
import tkinter as tk
from tkinter import filedialog, messagebox, ttk

import ms2130_edid as E

NO_WINDOW = {"creationflags": subprocess.CREATE_NO_WINDOW} if os.name == "nt" else {}
MONO_FONT = "Consolas" if os.name == "nt" else "Monospace"
OP_STATUS, OP_CONFIG, OP_EDID, OP_RELOAD = 0xA1, 0xA2, 0xA3, 0xA4
CFG_SAVED, CFG_RESET = 0x80, 0xFE
SAVE_TIMEOUT_MS = 3000  # a save may erase a 4 KB flash sector
# Restart through the ROM's flash loader (op 0xA4): status protocol >= 19 and status page 4 d4 bit 2
PROTO_RELOAD, BUILD_RELOAD = 19, 0x04
RELOAD_TIMEOUT_MS = 1000  # the firmware reads the image in the flash before it answers
RELOAD_LEAVE_S, RELOAD_BACK_S, RELOAD_STEP_S = 3, 10, 0.1
RELOAD_REFUSALS = {
    1: "this firmware build has no restart. Unplug and replug the card instead",
    2: "the firmware didn't accept the request",
    3: "the flash holds no firmware image (no header). Write one with open-ms2130-flash before you unplug the card",
    4: "the image in the flash can't be started this way (it lacks the hand-over code, like releases before "
       "this feature). Unplug and replug the card to start it",
    5: "the chip isn't in the state for it. Unplug and replug the card instead",
}
# An MS2130S or MS2131S answers 5 until it has written its flash header back, up to about 5 s after a start
RELOAD_NOT_YET_S = "the firmware hasn't finished its own start yet (about 5 s). Wait a few seconds and try again"
# A restart interrupts a running capture like a replug. False: don't offer it while the card streams video
RESTART_WHILE_STREAMING = True
# The chip's ROM loader as a USB device: what a card comes back as when the loader didn't accept the image
ROM_LOADER = ("534d", "2130")
ROM_LOADER_S = ("345f", "0001")  # that of an MS2130S or MS2131S
BOARDS = {"2130": "ms2130", "2131": "ms2131", "2132": "ms2130s", "2133": "ms2131s"}  # USB product ID of the card -> open-ms2130-flash -b
SYSFS_V4L = pathlib.Path("/sys/class/video4linux")
USBFS = pathlib.Path("/dev/bus/usb")
# Status page 3 d1: 1..11 (status protocol >= 9), 12..14 (>= 12: small ambilight sizes), 15 (>= 14), and
# from 16 on the sizes only the MS2130S and MS2131S have
UVC_SIZES = [(1920, 1080), (1600, 1200), (1360, 768), (1280, 1024), (1280, 960), (1280, 720),
             (1024, 768), (800, 600), (720, 576), (720, 480), (640, 480),
             (640, 360), (384, 216), (320, 240), (2560, 1440),
             (3840, 2160), (4096, 2160), (2560, 1080), (1920, 1200), (1280, 800)]
UVC_FORMATS = {1: "YUY2", 2: "MJPEG", 3: "NV12", 4: "RGB24"}  # the last two: MS2130S and MS2131S
LAYOUTS = {0: "stretch", 1: "pillarbox", 2: "native"}
CS_NAMES = ["RGB", "YCbCr 4:2:2", "YCbCr 4:4:4", "YCbCr 4:2:0"]
EDID_SOURCES = ["built-in", "uploaded (until replug)", "saved custom (loaded at boot)", "from the monitor on HDMI OUT"]
NOT_AVAILABLE = "Not available on this card"
SAVE_ERRORS = {1: "no settings store (flash smaller than 128 KB)", 2: "flash write/verify failed", 3: "unknown field"}

# 3.5 mm output level on the MS2131: 1 dB steps, 0x79 = 0 dB, mute below 0x30
JACK_LEVELS = {v: f"{v - 0x79:+d} dB" if v != 0x79 else "0 dB" for v in range(0x7F, 0x2F, -1)}
JACK_LEVELS[0] = "Mute"

# Status page 9: SDRAM clock (d3 bits 2:0, protocol >= 16; 3 = its PLL didn't lock) and the bus
# clock of the USB core (d4, protocol >= 20). Protocol 21 added 273 and 309 MHz, the clocks of a
# 2560x1440 stream at 60 fps in every latency mode; older firmware never reports those values.
SDRAM_MHZ = {0: 180, 1: 210, 2: 282, 4: 273}
USB_BUS_MHZ = {0: 250, 1: 320, 2: 309}

# key, label, {value: text}, minimum status protocol, live value changeable
SETTINGS = [
    (0x01, "FRC buffer mode", {2: "Extreme (low latency, every latency option on)",
                               1: "Low latency (can tear)", 0: "Tear-free (up to +1 frame)"}, 4, True),
    (0x06, "First-copy search, 30 fps output", {1: "On: for 30 fps games", 0: "Off: better for 60 fps content"}, 15, True),
    (0x02, "Aspect ratio", {1: "Pillarbox / letterbox", 2: "Native: 1:1 in the top-left corner", 0: "Stretch to fill"}, 5, True),
    (0x04, "HDMI hot-plug (HPD)", {1: "Only while streaming (stock-like, lowest idle power)", 0: "Always connected"}, 10, True),
    (0x05, "Inputs too fast for the output", {1: "Fit: store narrower, slightly softer", 0: "Show the OUT OF RANGE screen"}, 11, True),
    (0x07, "HDR of the HDMI OUT monitor", {1: "Offered to the source", 0: "Hidden from the source (as stock)"}, 15, True),
    (0x08, "3.5 mm output level", JACK_LEVELS, 15, True),
    (0x0D, "Line-in jack", {1: "Mixed into the USB audio", 0: "Off"}, 15, True),
    (0x09, "Fast SDRAM clock", {1: "On: 282 MHz for 1440p with low latency", 0: "Off: no 282 MHz"}, 16, True),
    (0x0C, "Fast USB bus clock", {1: "On: 320 MHz for 1440p YUY2 with low latency", 0: "Off: no 320 MHz"}, 20, True),
    (0x03, "USB link at boot", {1: "Force USB 2.0 High-Speed (testing)", 0: "USB 3.0 SuperSpeed capable"}, 5, False),
]
# Extreme counts these as on, whatever their own values say
EXTREME_OVERRIDES = (0x06, 0x09, 0x0C)
OVERRIDDEN = "overridden: on while extreme is set"
# Values that came after their setting: (key, value) -> minimum status protocol
VALUE_PROTO = {(0x01, 2): 20, (0x02, 2): 22}
# Values an MS2130S or MS2131S doesn't have. It would store them as a boot default all the same
NOT_ON_S = {(0x02, 2)}
# Settings of the MS2131 or of newer firmware, and their notes: hidden until the firmware answers for them
OPTIONAL_NOTES = {
    0x07: "HDR of the HDMI OUT monitor: lets the source send HDR. The capture isn't tone-mapped, so it looks washed out.",
    0x08: "3.5 mm output level: only the jack; USB audio and HDMI OUT stay as they are.",
    0x0D: "Line-in jack: mixed with the HDMI sound in the USB audio (MS2131S).",
    0x09: "Fast SDRAM clock: 2560×1440 streams started with low latency run the SDRAM at 282 MHz (an overclock; stock "
          "180), from the next stream start, if the chip passed the test at boot. The test only runs if the boot "
          "default was “On” at boot, so save it and restart or replug the card; the Status tab shows the result.",
    0x0C: "Fast USB bus clock: at 2560×1440 YUY2 with low latency on USB 3, the bus of the stick's USB core runs at "
          "320 MHz instead of 250 while the stream runs (an overclock; from the next stream start). “Extreme” is low "
          "latency with the first-copy search and the fast SDRAM and USB clocks on, whatever their own settings say; "
          "save it as the boot default and restart the card once, because the fast SDRAM clock needs its test at "
          "boot. If USB fails with either, replug and set them back. Firmware with status protocol 21 also has "
          "2560×1440 YUY2 at 60 and 50 fps, which raises the clocks by itself while such a stream runs, in every "
          "latency mode and with these two settings off (SDRAM 273 MHz, tested at the first such stream; USB bus "
          "309 MHz at 60 fps); the Status tab shows the clocks in use.",
}


def listed(choices, value):
    """Position in choices of value, or of the next lower one listed (levels below -73 dB are mute)."""
    return list(choices).index(max((c for c in choices if c <= value), default=0))


def offered(key, choices, proto, chip_s=False):
    """The choices of a setting that firmware with this status protocol has (chip_s: on an MS2130S or MS2131S)."""
    return {v: text for v, text in choices.items()
            if proto >= VALUE_PROTO.get((key, v), 0) and not (chip_s and (key, v) in NOT_ON_S)}


def needs_proto(key, value):
    """Minimum status protocol for writing value to a settings key (live or saved), 0 if the key isn't listed."""
    if key == CFG_RESET:
        return 0
    key &= ~CFG_SAVED
    return max([proto for k, _label, _choices, proto, _live in SETTINGS if k == key] + [VALUE_PROTO.get((key, value), 0)])


def restart_blocked(s):
    """Why the card can't be restarted from here now, or "" if it can."""
    if s["proto"] < PROTO_RELOAD:
        return (f"this firmware (status protocol {s['proto']}) can't restart the card, which needs protocol "
                f"{PROTO_RELOAD}. Unplug and replug it instead")
    if not s["build_flags"] & BUILD_RELOAD:
        return RELOAD_REFUSALS[1]
    if streaming(s) and not RESTART_WHILE_STREAMING:
        return "the card is streaming video. Close the viewer or other capture program first"
    return ""


def streaming(s):
    """Whether a capture (LLMon's viewer, OBS, ...) has a video stream open."""
    return bool(s["flags"] & 0x08)


def usb_port(device, sysfs=None):
    """sysfs directory of the USB device behind /dev/videoN (the one with idVendor), or None. It
    names the port, so a restart keeps it, but not always the node's number."""
    link = (sysfs or SYSFS_V4L) / pathlib.Path(device).name / "device"
    if not link.exists():
        return None
    port = link.resolve()
    for _ in range(4):
        if (port / "idVendor").exists():
            return port
        port = port.parent
    return None


def usb_id(port):
    """(vendor, product) of the USB device on that port now, as sysfs spells them, or None."""
    try:
        return (port / "idVendor").read_text().strip(), (port / "idProduct").read_text().strip()
    except (OSError, TypeError):  # nothing there now, or no port known
        return None


def host_awake(port):
    """Keep the USB controller of that port awake: an open root hub does that, and anyone may open it to
    read. Without it a controller that suspends the moment its only device leaves can miss the card's
    return (seen on a laptop's USB-C port: the card stayed off USB until a replug). Returns the file to
    close afterwards, or None where there is nothing to open (no port known, or not Linux)."""
    try:
        bus = int((port / "busnum").read_text())
        return os.open(USBFS / f"{bus:03d}" / "001", os.O_RDONLY | getattr(os, "O_CLOEXEC", 0))
    except (OSError, TypeError, ValueError):
        return None


def video_node(port, sysfs=None):
    """The capture node (the first of its interface) of the USB device on that port now, or None."""
    if port is None:
        return None
    for node in sorted((sysfs or SYSFS_V4L).glob("video*")):
        try:
            if usb_port(node, sysfs) == port and (node / "index").read_text().strip() == "0":
                return "/dev/" + node.name
        except OSError:
            pass
    return None


class StickError(Exception):
    pass


def windows_usb_instance(device):
    """Check the selected Media Foundation link without opening HID during a restart."""
    import ctypes

    # Same device instance ID as node_of_interface() in ms2130_usb_win.hpp.
    parts = device[4:].split("#", 3)
    if len(parts) != 4:
        raise StickError("cannot identify the Windows capture device")
    instance = "\\".join(parts[:3])
    node = ctypes.c_ulong()
    result = ctypes.windll.cfgmgr32.CM_Locate_DevNodeW(ctypes.byref(node), instance, 0)
    if result in (0x0D, 0x24):  # CR_NO_SUCH_DEVNODE, CR_DEVICE_NOT_THERE
        return None
    if result:
        raise StickError(f"cannot check the Windows capture device (Config Manager error {result:#x})")
    return instance


class Stick:
    """Batches of 8-byte HID requests through `llmon --ms2130-hid DEVICE`."""

    def __init__(self, binary, device):
        self.binary, self.device = str(binary), device
        self.windows_link = str(device).startswith("\\\\?\\")
        self.port = None if self.windows_link else usb_port(device)
        self.proto = None  # status protocol of the firmware, once a status was read
        self.chip_s = False  # an MS2130S or MS2131S, likewise

    def _hid_command(self):
        # A queued write or a refresh can run even after a restart timed out.
        if self.port is not None and usb_port(self.device) != self.port:
            raise StickError("the card is no longer at this video node. Refresh the launcher and reopen settings")
        return [self.binary, "--ms2130-hid", self.device]

    def xfer(self, reqs):
        reqs = [(bytes(r), 300) if isinstance(r, (bytes, bytearray, list)) else (bytes(r[0]), r[1]) for r in reqs]
        data = "".join(f"{t} {b.hex()}\n" for b, t in reqs)
        try:
            p = subprocess.run(self._hid_command(), input=data, capture_output=True, **NO_WINDOW,
                               text=True, timeout=10 + sum(t for _, t in reqs) / 1000)
        except subprocess.TimeoutExpired as exc:
            raise StickError("the stick stopped answering") from exc
        lines = p.stdout.splitlines()
        if p.returncode and (not lines or len(lines) < len(reqs)):
            raise StickError(lines[-1][4:] if lines and lines[-1].startswith("ERR") else p.stderr.strip() or "HID access failed")
        out = []
        for line in lines:
            if not line.startswith("OK "):
                raise StickError(line[4:] or "HID error")
            out.append(bytes.fromhex(line[3:]))
        if len(out) != len(reqs):
            raise StickError("short HID answer")
        return out

    # ---- status (0xA1) and settings (0xA2) ----
    def status(self):
        pages = [0, 1, 2, 3, 4, 8, 9, 11, 12, 13, 14, 15, 16, 17, 18]
        keys = [k for k, *_ in SETTINGS] + [k | CFG_SAVED for k, *_ in SETTINGS]
        r = self.xfer([bytes([OP_STATUS, p]) for p in pages] + [bytes([OP_CONFIG, k, 0, 0]) for k in keys])
        pg = {}
        for p, resp in zip(pages, r):
            pg[p] = resp[2:8] if resp[0] == OP_STATUS and resp[1] == p else None
        cfg = {}
        for k, resp in zip(keys, r[len(pages):]):
            cfg[k] = resp[2] if resp[0] == OP_CONFIG and resp[1] == k and resp[3] == 1 else None
        if pg[0] is None or pg[4] is None:
            raise StickError("firmware has no status op (too old)")
        le = lambda b, o, n: int.from_bytes(b[o:o + n], "little")
        d0, d1, d2, d3, d4 = pg[0], pg[1], pg[2], pg[3], pg[4]
        s = {"proto": d4[0], "flags": d0[0], "in_w": le(d0, 1, 2), "in_h": le(d0, 3, 2), "cs": d0[5],
             "ticks": le(d1, 0, 4) if d1 else 0, "clk_raw": le(d1, 4, 2) if d1 else 0,
             "audio_rate": le(d2, 0, 4) if d2 else 0, "mute": d2[4] if d2 else 0, "audio_alt": d2[5] if d2 else 0,
             "fmt": d3[0] if d3 else 0, "frame": d3[1] if d3 else 0, "interval": le(d3, 2, 4) if d3 else 0,
             "uid_valid": d4[2], "low_latency": d4[3] & 1, "extreme": int(d4[0] >= 20 and d4[3] & 2 != 0),
             "build_flags": d4[4], "edid_flags": d4[5], "cfg": cfg}
        # Those chips have another video path, without the latency setting that every other build has
        s["chip_s"] = s["proto"] >= 4 and cfg.get(0x01) is None
        self.proto, self.chip_s = s["proto"], s["chip_s"]
        if pg[8]:
            s.update(hw_live=pg[8][5] & 1)
        # An MS2130S has neither clock to choose: it answers "unknown" for both settings, and 3 and 0 here
        if pg[9] and s["proto"] >= 16 and cfg.get(0x09) is not None:
            s.update(sdram_clock=pg[9][3])
        if pg[9] and s["proto"] >= 20 and cfg.get(0x0C) is not None:
            s.update(usb_clock=pg[9][4])
        if pg[11]:
            s.update(git=le(pg[11], 0, 4), git_count=le(pg[11], 4, 2))
        if pg[12]:
            s.update(store=pg[12][0], store_slots=le(pg[12], 1, 2))
        if pg[13] and s["proto"] >= 7:
            s.update(avi_q=pg[13][0], avi_vic=pg[13][1], rgb_full=pg[13][2] & 1,
                     bpc=pg[13][3] if s["proto"] >= 13 and pg[13][3] else 8)
        if pg[14] and s["proto"] >= 8:
            s.update(volume=int.from_bytes(pg[14][0:2], "little", signed=True) / 256, aud_health=pg[14][3],
                     aud_recovers=pg[14][4])
        if pg[15] and pg[16] and s["proto"] >= 11:
            s.update(in_state=pg[15][0], fit_flags=pg[15][1], mem_w=le(pg[15], 2, 2), sdram_load=le(pg[15], 4, 2),
                     raw_w=le(pg[16], 0, 2), raw_h=le(pg[16], 2, 2), in_htot=le(pg[16], 4, 2))
        if pg[17] and s["proto"] >= 17:
            s.update(link_errors=[le(pg[17], o, 2) for o in (0, 2, 4)])
        if pg[18] and s["proto"] >= 22 and not s["chip_s"]:  # all 0 on an MS2130S
            s.update(pic_w=le(pg[18], 0, 2), pic_h=le(pg[18], 2, 2), pic_flags=pg[18][4], layout=pg[18][5])
        return s

    def config(self, key, value):
        if self.proto is not None and self.proto < needs_proto(key, value):  # never sent to firmware that predates it
            raise StickError(f"this firmware (status protocol {self.proto}) doesn't have this setting")
        if self.chip_s and (key & ~CFG_SAVED, value) in NOT_ON_S:
            raise StickError("the MS2130S and MS2131S don't have this value")
        r = self.xfer([(bytes([OP_CONFIG, key, 1, value]), SAVE_TIMEOUT_MS if key & CFG_SAVED or key == CFG_RESET else 300)])[0]
        if r[0] != OP_CONFIG or r[1] != key or r[3] != 1:
            raise StickError("the firmware doesn't support this setting")
        if r[4]:
            raise StickError("saving failed: " + SAVE_ERRORS.get(r[4], "unknown error"))
        return r[2]

    # ---- restart (0xA4, protocol >= 19) ----
    def _usb_instance(self):
        """The selected USB device instance, or None while the card is off the bus."""
        if self.windows_link:
            return windows_usb_instance(self.device)
        if self.port is None:
            return None
        try:
            return (self.port / "devnum").read_text().strip()
        except FileNotFoundError:
            return None

    def restart(self, sleep=time.sleep, clock=time.monotonic):
        """Restart the card through its ROM's flash loader, as a replug does, and return the status
        it comes back with. The firmware first only checks (go = 0), so nothing is started that it
        would refuse."""
        why = restart_blocked(self.status())
        if why:
            raise StickError(why)
        port = self.port
        product = self.device.lower().partition("&pid_")[2][:4] if self.windows_link else (usb_id(port) or ("", ""))[1]
        board = BOARDS.get(product)
        loader = ROM_LOADER_S if board in ("ms2130s", "ms2131s") else ROM_LOADER
        awake = host_awake(port)
        try:
            return self._restart(port, board, loader, sleep, clock)
        finally:
            if awake is not None:
                os.close(awake)

    def _restart(self, port, board, loader, sleep, clock):
        before = self._usb_instance()
        if not before:
            raise StickError("cannot locate the card on USB. Nothing was restarted")
        for go in (0, 1):
            r = self.xfer([(bytes([OP_RELOAD, go]) + b"LD", RELOAD_TIMEOUT_MS)])[0]
            if r[0] != OP_RELOAD or r[1] != go:
                raise StickError("bad answer from the firmware. Nothing was restarted")
            if r[2]:
                why = RELOAD_NOT_YET_S if r[2] == 5 and loader == ROM_LOADER_S else RELOAD_REFUSALS.get(
                    r[2], f"the firmware refused (code {r[2]})")
                raise StickError(why + ". Nothing was restarted")
        # A busy or silent HID interface doesn't prove a disconnect. A new device number
        # also catches a card that left and returned between two polls.
        end = clock() + RELOAD_LEAVE_S
        while True:
            sleep(RELOAD_STEP_S)
            if self._usb_instance() != before:
                break
            if clock() >= end:
                raise StickError("the card stayed on USB and did not restart")
        end = clock() + RELOAD_BACK_S
        while clock() < end:
            sleep(RELOAD_STEP_S)
            if usb_id(port) == loader:  # only on the card's own port: a loader elsewhere is another card
                raise StickError(
                    f"the card came back in recovery mode (USB {':'.join(loader)}): the chip's loader did not accept the firmware "
                    "image in the flash. Write the firmware again with open-ms2130-flash " +
                    (f"-b {board} IMAGE" if board else "-b ms2130 IMAGE or -b ms2131 IMAGE, whichever chip the card has "
                     "(the loader can't tell)") + "; no replug is needed for that")
            if port is not None:
                node = video_node(port)
                if node is None:
                    continue  # the old node may already belong to a different card
                self.device = node
            elif not self._usb_instance():
                continue
            try:
                return self.status()
            except StickError:
                pass
        raise StickError(f"the card did not come back within {RELOAD_BACK_S} s. Unplug and replug it (if it doesn't "
                         "start then either, write a firmware image with open-ms2130-flash)")

    # ---- EDID (0xA3, protocol >= 6) ----
    def edid_read(self, sub=0x02):
        offs = range(0, 256, 5)
        r = self.xfer([bytes([OP_EDID, sub, o]) for o in offs])
        e = bytearray()
        for o, resp in zip(offs, r):
            if resp[0] != OP_EDID or resp[1] != sub or resp[2] != o:
                raise StickError("bad EDID read answer (firmware too old?)")
            e += resp[3:3 + min(5, 256 - o)]
        return bytes(e)

    def edid_info(self):
        r = self.xfer([bytes([OP_EDID, 0])])[0]
        if r[0] != OP_EDID or r[1] != 0:
            raise StickError("firmware has no live EDID op (needs status protocol 6)")
        return {"source": r[2], "saved": r[3], "pulse": r[4]}

    def edid_apply(self, e, save):
        """Stage e, verify the staging buffer, then apply (and with save, make it the boot EDID)."""
        if len(e) != 256:
            raise StickError("expected a 256-byte EDID")
        # One passthrough process holds the device lock across all three steps.
        # Never queue the apply until every staged byte has been checked.
        with subprocess.Popen(self._hid_command(), text=True,
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, **NO_WINDOW) as proc:
            def send(cmd, timeout=300):
                proc.stdin.write(f"{timeout} {cmd.hex()}\n")
                proc.stdin.flush()
                line = proc.stdout.readline().strip()
                if not line.startswith("OK "):
                    raise StickError(line[4:] if line.startswith("ERR ") else "EDID transfer interrupted")
                return bytes.fromhex(line[3:])

            timer = threading.Timer(45, proc.kill)
            timer.start()
            try:
                for o in range(0, 256, 5):
                    send(bytes([OP_EDID, 1, o]) + e[o:o + 5])
                for o in range(0, 256, 5):
                    cmd = bytes([OP_EDID, 4, o])
                    if not send(cmd).startswith(cmd + e[o:o + 5]):
                        raise StickError("EDID upload verify failed (staging buffer differs)")
                self._check_apply(send(bytes([OP_EDID, 3, 2 if save else 0]), SAVE_TIMEOUT_MS))
            finally:
                timer.cancel()

    def edid_default(self, clear_saved):
        flags = 0x01 | (0x02 if clear_saved else 0)
        self._check_apply(self.xfer([(bytes([OP_EDID, 3, flags]), SAVE_TIMEOUT_MS)])[0])

    @staticmethod
    def _check_apply(r):
        errs = {1: "no flash store", 2: "flash write/verify failed", 4: "not a valid EDID (bad header or > 1 extension)"}
        if r[0] != OP_EDID or r[1] != 3:
            raise StickError("bad EDID apply answer")
        if r[2]:
            raise StickError("EDID apply failed: " + errs.get(r[2], "unknown error"))


def clock_text(table, value):
    return f"{table[value]} MHz" if value in table else f"unknown (value {value})"


def link_text(errors):
    """TMDS errors per channel (0x7FFF = that many or more, 0xFFFF = no count), or None without any count."""
    if all(n == 0xFFFF for n in errors):
        return None
    if not any(errors):
        return "no errors since the last link setup"
    counts = ", ".join(f"ch{i} " + ("no count" if n == 0xFFFF else f"{n}+" if n == 0x7FFF else str(n)) for i, n in enumerate(errors))
    hint = " (cable or source at its limit?)" if any(0 < n < 0xFFFF for n in errors) else ""
    return f"errors since the last link setup: {counts}{hint}"


def describe(s):
    """Status lines as (label, text) for the Status tab."""
    f = s["flags"]
    rows = []
    no_frames = f & 1 and s.get("fit_flags", 0) & 4
    if no_frames:
        rows.append(("HDMI input", f"a {s['clk_raw'] * 375 / 64 / 1000:.2f} MHz clock but no picture: a bad cable or connection, "
                                   "or a source above 340 MHz (e.g. 4K60), whose clock is a quarter of the link rate"))
        rows.append(("HDMI audio", "—"))
    elif f & 1:
        fps = 24e6 / s["ticks"] if s["ticks"] else 0
        cs = CS_NAMES[s["cs"]] if s["cs"] < 4 else "?"
        if s["cs"] == 0 and "rgb_full" in s:
            q = s["avi_q"]
            why = "DVI" if q == 0xFF else "AVI Q=limited" if q == 1 else "AVI Q=full" if q == 2 else (
                "CE timing" if s["avi_vic"] > 1 else "IT timing")
            cs = f"RGB {'full' if s['rgb_full'] else 'limited'} range ({why})"
        iw, ih = (s["raw_w"], s["raw_h"]) if not s["in_w"] and "raw_w" in s else (s["in_w"], s["in_h"])
        dc = f"{s['bpc']}-bit deep colour, " if s.get("bpc", 8) > 8 else ""
        rows.append(("HDMI input", f"{iw}×{ih} @ {fps:.3f} Hz, {cs}, {dc}TMDS {s['clk_raw'] * 375 / 64 / 1000:.2f} MHz"))
        if "in_state" in s:
            load = f", SDRAM load {s['sdram_load']} Mpx/s" if s["sdram_load"] else ""
            st = s["in_state"]
            rows.append(("Input fit", {
                1: f"full width ({s['mem_w']} px stored{load})",
                2: f"fitted: stored {s['mem_w']} px wide (slightly softer) to fit the SDRAM bandwidth{load}",
                3: f"OUT OF RANGE: unsupported input size {s['raw_w']}×{s['raw_h']}",
                4: f"OUT OF RANGE: too fast for this output mode{load}",
            }.get(st, "—")))
        rate = s["audio_rate"]
        most = 96000 if s["proto"] >= 18 else 48000
        note = (f" (unsupported: this firmware only takes ≤ {most // 1000} kHz)" if rate > most else
                " (resampled to 48 kHz)" if rate != 48000 else "")
        if s.get("aud_health", 0) & 1:
            note += ", audio FIFO stuck"
        link = link_text(s["link_errors"]) if "link_errors" in s else None
        if link:
            rows.append(("HDMI link", link))
        rows.append(("HDMI audio", f"{rate} Hz{note}"))
    else:
        rows.append(("HDMI input", f"NO SIGNAL (+5V {'present' if f & 2 else 'absent'}, TMDS clock "
                                   f"{'stable' if f & 4 else 'not stable'})"))
        rows.append(("HDMI audio", "—"))
    if s["proto"] >= 10:
        ef = s["edid_flags"]
        rows.append(("Hot-plug (HPD)", ("high" if ef & 0x20 else "low: the source sees no display") + ", " +
                     ("only while streaming" if ef & 0x10 else "always connected")))
    i = max(0, s["frame"] - 1)
    w, h = UVC_SIZES[i] if s["proto"] >= 9 and i < (len(UVC_SIZES) if s["proto"] >= 14 else 14 if s["proto"] >= 12 else 11) else (0, 0)
    fps = 1e7 / s["interval"] if s["interval"] else 0
    screen = "OUT OF RANGE" if s.get("fit_flags", 0) & 2 else "NO SIGNAL"
    state = (f"streaming the {screen} screen" if f & 0x10 else "streaming live") if f & 8 else "idle"
    rows.append(("UVC output", f"{UVC_FORMATS.get(s['fmt'], 'YUY2')} {w}×{h} @ {fps:.2f} fps, {state}, "
                               f"{LAYOUTS.get(s.get('layout', int(f & 0x80 != 0)), 'unknown layout')}"))
    if f & 1 and s.get("pic_w"):
        rows.append(("Picture", f"{s['pic_w']}×{s['pic_h']}, {'top left' if s['pic_flags'] & 1 else 'centred'} in the frame, "
                                f"{'1:1 (pixel-exact)' if s['pic_flags'] & 2 else 'scaled'}"))
    if not s.get("chip_s"):
        rows.append(("FRC mode", "extreme: low latency, every latency option on" if s.get("extreme") else
                     "low latency (can tear)" if s["low_latency"] else "tear-free (whole frames)"))
    clocks = []
    if "usb_clock" in s:
        clocks.append("USB bus " + clock_text(USB_BUS_MHZ, s["usb_clock"]))
    if "sdram_clock" in s:
        clocks.append("SDRAM " + clock_text(SDRAM_MHZ, s["sdram_clock"] & 7) + (
            " (passed the 282 MHz test at boot)" if s["sdram_clock"] & 0x80 else
            " (failed the 282 MHz test at boot, so never 282 MHz)" if s["sdram_clock"] & 0x40 else
            " (not tested for 282 MHz: the fast SDRAM clock was off at boot)"))
    if clocks:
        rows.append(("Clocks", ", ".join(clocks)))
    aud = "streaming" if f & 0x40 else "armed" if s["audio_alt"] else "idle"
    if "volume" in s:
        aud += f", volume {s['volume']:.0f} dB"
    if s["mute"]:
        aud += ", muted"
    rows.append(("UAC audio", aud))
    if s["proto"] >= 6:
        ef = s["edid_flags"]
        rows.append(("EDID", EDID_SOURCES[ef & 3]))
    rows.append(("USB link", "SuperSpeed (5 Gbps)" if f & 0x20 else "High-Speed (480 Mbps): USB 2.0 port, hub or cable"))
    if "git" in s:
        rows.append(("Firmware", f"git {s['git']:08x}, commit #{s['git_count']}"
                                 f"{', dirty' if s['build_flags'] & 1 else ''}, status protocol {s['proto']}"))
    return rows


class SettingsWindow(tk.Toplevel):
    chip_s = False  # an MS2130S or MS2131S, as the last status said

    def __init__(self, master, binary, device, name="open-ms2130"):
        super().__init__(master)
        self.stick = Stick(binary, device)
        self.title(f"open-ms2130 settings · {device}")
        self.geometry("960x880")
        self.minsize(820, 640)
        self.configure(bg="#11151c")
        self.jobs = queue.Queue()
        self.results = queue.Queue()
        self.closed = False
        self.status_busy = False
        self.restarting = False
        self.streaming = False
        self.proto = 0
        self.edid_bytes = None       # bytes as loaded/read, kept until a form field changes
        self.edid_origin = ""
        self.loading_form = False
        self.check_after = None
        threading.Thread(target=self._worker, daemon=True).start()

        top = ttk.Frame(self, padding=(18, 14, 18, 4))
        top.pack(fill="x")
        ttk.Label(top, text="open-ms2130", style="Title.TLabel").pack(side="left")
        self.header = tk.StringVar(value=f"{name} · {device}")
        ttk.Label(top, textvariable=self.header, style="Muted.TLabel").pack(side="left", padx=14, pady=(10, 0))
        self.message = tk.StringVar(value="Reading the stick…")
        ttk.Label(self, textvariable=self.message, style="Muted.TLabel", wraplength=860, padding=(18, 0)).pack(fill="x")
        nb = ttk.Notebook(self)
        nb.pack(fill="both", expand=True, padx=14, pady=10)
        self._build_status(nb)
        self._build_settings(nb)
        self._build_edid(nb)
        self.protocol("WM_DELETE_WINDOW", self.close)
        self.run(self.stick.status, self._got_status)
        self.run(self._edid_initial, self._got_edid_initial, quiet=True)
        self.after(100, self._poll)
        self.after(1500, self._refresh_status)

    # ---- background work ----
    def run(self, fn, done=None, err=None, quiet=False):
        self.jobs.put((fn, done, err, quiet))

    def _worker(self):
        while True:
            fn, done, err, quiet = self.jobs.get()
            try:
                self.results.put((done, fn(), None, quiet, err))
            except Exception as exc:  # StickError, OSError, ValueError
                self.results.put((done, None, exc, quiet, err))

    def _poll(self):
        if self.closed:
            return
        try:
            while True:
                done, value, exc, quiet, err = self.results.get_nowait()
                if exc is not None:
                    if err:
                        err(exc)
                    elif not quiet:
                        self.message.set(f"Error: {exc}")
                elif done:
                    done(value)
        except queue.Empty:
            pass
        self.after(100, self._poll)

    def _refresh_status(self):
        if self.closed:
            return
        if self.status_busy or not self.jobs.empty():
            self.after(500, self._refresh_status)
            return
        self.status_busy = True

        def fail(exc):
            self.status_busy = False
            self.status_note.set(f"Status unavailable: {exc}")
        self.run(self.stick.status, self._got_status, err=fail)
        self.after(1500, self._refresh_status)

    def close(self):
        self.closed = True
        self.destroy()

    # ---- Status tab ----
    def _build_status(self, nb):
        f = ttk.Frame(nb, padding=16)
        nb.add(f, text="Status")
        self.status_rows = {}
        self.status_grid = ttk.Frame(f)
        self.status_grid.pack(fill="x", anchor="n")
        self.status_note = tk.StringVar(value="Refreshes every 1.5 s while this window is open.")
        ttk.Label(f, textvariable=self.status_note, style="Muted.TLabel").pack(anchor="w", pady=(16, 0))

    def _got_status(self, s):
        self.status_busy = False
        first = self.proto == 0
        self.proto, self.chip_s = s["proto"], s["chip_s"]
        rows = describe(s)
        for label in self.status_rows.keys() - dict(rows).keys():  # e.g. the link errors, once the signal is gone
            for w in self.status_rows.pop(label)[1]:
                w.destroy()
        for i, (label, text) in enumerate(rows):
            if label not in self.status_rows:
                var = tk.StringVar()
                self.status_rows[label] = var, (
                    ttk.Label(self.status_grid, text=label.upper(), style="Muted.TLabel", width=16),
                    ttk.Label(self.status_grid, textvariable=var, wraplength=640))
            var, (name, value) = self.status_rows[label]
            name.grid(row=i, column=0, sticky="nw", pady=3)
            value.grid(row=i, column=1, sticky="w", pady=3)
            var.set(text)
        self.status_note.set("Refreshes every 1.5 s while this window is open.")
        self._show_settings(s)
        self._show_restart(s)
        self._show_overrides(s)
        if first:
            self.message.set("Changes apply immediately. “Boot default” is stored in the stick's flash and survives "
                             "replugs and reflashing.")
        if self.proto >= 6:
            ef = s["edid_flags"]
            self.edid_live.set(f"Stick: {EDID_SOURCES[ef & 3]} EDID live"
                               f"{', custom EDID saved for boot' if ef & 4 else ''}"
                               f"{' · HPD pulse in progress' if ef & 8 else ''}")

    # ---- Settings tab ----
    def _build_settings(self, nb):
        f = ttk.Frame(nb, padding=16)
        nb.add(f, text="Settings")
        ttk.Label(f, text="SETTING", style="Muted.TLabel").grid(row=0, column=0, sticky="w")
        ttk.Label(f, text="NOW", style="Muted.TLabel").grid(row=0, column=1, sticky="w", padx=10)
        ttk.Label(f, text="BOOT DEFAULT (SAVED IN FLASH)", style="Muted.TLabel").grid(row=0, column=2, sticky="w")
        self.setting_widgets = {}
        self.setting_names = {}
        self.hidden_rows = {}
        for row, (key, label, choices, proto, live_ok) in enumerate(SETTINGS, start=1):
            name = ttk.Label(f, text=label)
            name.grid(row=row, column=0, sticky="w", pady=8)
            live = ttk.Combobox(f, state="disabled", width=36, values=list(choices.values()))
            live.grid(row=row, column=1, sticky="w", padx=10)
            saved = ttk.Combobox(f, state="disabled", width=36, values=["Not saved (built-in default)", *choices.values()])
            saved.grid(row=row, column=2, sticky="w")
            live.bind("<<ComboboxSelected>>", lambda _e, k=key: self._set_live(k))
            saved.bind("<<ComboboxSelected>>", lambda _e, k=key: self._set_saved(k))
            self.setting_widgets[key] = (live, saved, choices, proto, live_ok)
            self.setting_names[key] = (name, label)
            if key in OPTIONAL_NOTES:
                self.hidden_rows[key] = (name, live, saved)
                for w in self.hidden_rows[key]:
                    w.grid_remove()
        notes = ("FRC buffer mode: LLMon switches to low latency while the viewer runs (L toggles) and restores the "
                 "previous mode when it exits.\n"
                 "First-copy search: less delay for 30 fps games in a 30 fps YUY2 output with low latency. With 60 fps "
                 "content it can show a tear near the bottom every few seconds.\n"
                 "Aspect ratio: “Native” (firmware with status protocol 22, not on the MS2130S and MS2131S) shows an input "
                 "that fits the frame pixel for pixel, black to the right and below; larger ones are scaled down.\n"
                 "HDMI hot-plug: “Only while streaming” makes the source drop the display ~3 s after the last video or "
                 "audio stream stops (idle ~35 mA instead of ~100 mA); each stream start then waits for the source to "
                 "modeset (~1–4 s of NO SIGNAL), and status can't see the input while idle.\n"
                 "Inputs too fast for the output: a fast input into a fast output mode (e.g. 1080p at 75–120 Hz into "
                 "1080p60) exceeds the stick's SDRAM bandwidth. “Fit” stores it narrower (the Status tab shows the "
                 "width); otherwise the OUT OF RANGE screen shows. Unsupported input sizes always show OUT OF RANGE.\n"
                 "USB link at boot: takes effect at the next replug; for testing the USB 2.0 path on a USB 3 port.")
        self.setting_notes = tk.StringVar(value=notes)
        ttk.Label(f, textvariable=self.setting_notes, style="Muted.TLabel", wraplength=820, justify="left").grid(
            row=len(SETTINGS) + 2, column=0, columnspan=3, sticky="w", pady=(10, 0))
        ttk.Button(f, text="Reset all boot defaults…", command=self._reset_saved).grid(
            row=len(SETTINGS) + 1, column=0, sticky="w", pady=(12, 0))
        self.restart_button = ttk.Button(f, text="Restart card…", command=self._restart, state="disabled")
        self.restart_button.grid(row=len(SETTINGS) + 1, column=1, sticky="w", padx=10, pady=(12, 0))
        self.restart_note = tk.StringVar(value="")
        ttk.Label(f, textvariable=self.restart_note, style="Muted.TLabel", wraplength=330, justify="left").grid(
            row=len(SETTINGS) + 1, column=2, sticky="w", pady=(12, 0))

    def _show_settings(self, s):
        cfg = s["cfg"]
        for key, (live, saved, choices, proto, live_ok) in self.setting_widgets.items():
            v, sv = cfg.get(key), cfg.get(key | CFG_SAVED)
            ok = s["proto"] >= proto and v is not None
            if ok and key in self.hidden_rows:
                for w in self.hidden_rows.pop(key):
                    w.grid()
                self.setting_notes.set(self.setting_notes.get() + "\n" + OPTIONAL_NOTES[key])
            choices = offered(key, choices, s["proto"], s.get("chip_s", False))
            if not self._has_focus(live, saved):  # don't fight an open dropdown
                live["values"] = list(choices.values())
                saved["values"] = ["Not saved (built-in default)", *choices.values()]
                if v is not None:
                    live.current(listed(choices, v))
                else:  # the MS2130S lacks some of them; an empty menu looks broken
                    live.set(NOT_AVAILABLE)
                if sv is not None:
                    saved.current(0 if sv == 0xFF else 1 + listed(choices, sv))
                else:
                    saved.set(NOT_AVAILABLE)
            live.configure(state="readonly" if ok and live_ok else "disabled")
            saved.configure(state="readonly" if ok and sv is not None else "disabled")

    def _has_focus(self, *widgets):
        """Whether one of the widgets or its open dropdown list has the focus. Tkinter's focus_get()
        raises KeyError for that list, which would end the refresh loop."""
        focus = str(self.tk.call("focus"))
        return any(focus == str(w) or focus.startswith(f"{w}.") for w in widgets)

    def _show_restart(self, s):
        why = restart_blocked(s)
        self.streaming = streaming(s)
        self.restart_button.configure(state="disabled" if why or self.restarting else "normal")
        self.restart_note.set(why[:1].upper() + why[1:] + "." if why else
                              "Starts the firmware again without a replug, e.g. to boot with new boot defaults." +
                              (" Interrupts the running capture for a couple of seconds." if self.streaming else ""))

    def _show_overrides(self, s):
        """Say on their rows which settings extreme overrides: they keep their own values meanwhile."""
        for key in EXTREME_OVERRIDES:
            name, label = self.setting_names[key]
            name.configure(text=f"{label}\n({OVERRIDDEN})" if s.get("extreme") else label)

    def _restart(self):
        capture = ("\n\nThe card is streaming video: the running capture (LLMon's viewer, OBS, …) is interrupted for a "
                   "couple of seconds and should reconnect by itself." if self.streaming else "")
        if not messagebox.askyesno("Restart the card",
                                   "Restart the card now? It leaves USB for a second or two and starts its firmware "
                                   "again, like a replug: live settings go back to their boot defaults, and an "
                                   "uploaded EDID that isn't saved is gone." + capture, parent=self):
            return
        self.restarting = True
        self.restart_button.configure(state="disabled")
        self.message.set("Restarting the card…")
        before = self.stick.device

        def done(s):
            self.restarting = False
            self._got_status(s)
            moved = ""
            if self.stick.device != before:
                self.title(f"open-ms2130 settings · {self.stick.device}")
                moved = f" It is {self.stick.device} now: press Refresh in the launcher before you open the viewer."
            self.message.set("The card restarted and runs the firmware in its flash, with its saved settings." + moved)

        def fail(exc):
            self.restarting = False  # the button comes back with the next status the card answers
            self.message.set(f"Restart failed: {exc}.")
        self.run(self.stick.restart, done, err=fail)

    def _set_live(self, key):
        live, _saved, choices, *_ = self.setting_widgets[key]
        val = list(offered(key, choices, self.proto, self.chip_s))[live.current()]
        self.run(lambda: self.stick.config(key, val), lambda _v: self.message.set("Applied."))

    def _set_saved(self, key):
        _live, saved, choices, *_ = self.setting_widgets[key]
        val = [0xFF, *offered(key, choices, self.proto, self.chip_s)][saved.current()]
        note = " Replug the stick to apply it." if key == 0x03 else ""
        self.run(lambda: self.stick.config(key | CFG_SAVED, val), lambda _v: self.message.set("Boot default saved." + note))

    def _reset_saved(self):
        if messagebox.askyesno("Reset boot defaults",
                               "Clear every saved boot default and the saved custom EDID?\n"
                               "The live settings stay until the next replug.", parent=self):
            self.run(lambda: self.stick.config(CFG_RESET, 0),
                     lambda _v: self.message.set("Saved defaults cleared; the next replug uses the built-in defaults."))

    # ---- EDID tab ----
    def _build_edid(self, nb):
        f = ttk.Frame(nb, padding=12)
        nb.add(f, text="EDID")
        bar = ttk.Frame(f)
        bar.pack(fill="x")
        ttk.Label(bar, text="Start from").pack(side="left")
        self.preset = ttk.Combobox(bar, state="readonly", width=34, values=list(E.PRESETS))
        self.preset.pack(side="left", padx=6)
        self.preset.bind("<<ComboboxSelected>>", self._load_preset)
        ttk.Button(bar, text="Read from stick", command=self._read_live).pack(side="left", padx=4)
        ttk.Button(bar, text="Open .bin…", command=self._open_file).pack(side="left", padx=4)
        ttk.Button(bar, text="Save .bin…", command=self._save_file).pack(side="left", padx=4)
        self.edid_live = tk.StringVar(value="")
        ttk.Label(f, textvariable=self.edid_live, style="Muted.TLabel").pack(anchor="w", pady=(6, 0))

        act = ttk.Frame(f)
        act.pack(side="bottom", fill="x", pady=(6, 0))
        ttk.Button(act, text="Apply to stick", style="Go.TButton", command=lambda: self._apply(False)).pack(side="left")
        ttk.Button(act, text="Apply and save for boot", command=lambda: self._apply(True)).pack(side="left", padx=8)
        ttk.Button(act, text="Built-in EDID", command=lambda: self._default(False)).pack(side="left", padx=(20, 0))
        ttk.Button(act, text="Built-in + clear saved", command=lambda: self._default(True)).pack(side="left", padx=8)
        body = ttk.Frame(f)
        body.pack(fill="both", expand=True, pady=8)
        form = ttk.Frame(body)
        form.pack(side="left", fill="y", anchor="n")
        self.v_name = tk.StringVar(value="open-ms2130")
        self.v_serial = tk.StringVar(value="1")
        self.v_pref = tk.StringVar()
        self.v_modes = {m.key: tk.BooleanVar(value=True) for m in E.CATALOG}
        self.v_audio = {r: tk.BooleanVar(value=True) for r in (32, 44, 48)}
        self.v_ycbcr = tk.BooleanVar(value=True)
        self.v_hdr = tk.BooleanVar(value=False)
        r = ttk.Frame(form)
        r.pack(fill="x")
        ttk.Label(r, text="Monitor name").grid(row=0, column=0, sticky="w")
        ttk.Entry(r, textvariable=self.v_name, width=16).grid(row=0, column=1, sticky="w", padx=6)
        ttk.Label(r, text="Serial").grid(row=0, column=2, sticky="w", padx=(10, 0))
        ttk.Spinbox(r, textvariable=self.v_serial, from_=0, to=99999, width=7).grid(row=0, column=3, sticky="w", padx=6)
        ttk.Label(r, text="Preferred mode").grid(row=1, column=0, sticky="w", pady=6)
        self.pref_box = ttk.Combobox(r, state="readonly", width=34, values=[m.label for m in E.CATALOG])
        self.pref_box.grid(row=1, column=1, columnspan=3, sticky="w", padx=6)
        self.pref_box.bind("<<ComboboxSelected>>", lambda _e: self._form_changed())
        ttk.Label(form, text="MODES OFFERED TO THE SOURCE", style="Muted.TLabel").pack(anchor="w", pady=(8, 2))
        grid = ttk.Frame(form)
        grid.pack(fill="x")
        for i, m in enumerate(E.CATALOG):
            cb = ttk.Checkbutton(grid, text=m.label, variable=self.v_modes[m.key], command=self._form_changed)
            cb.grid(row=i % 11, column=i // 11, sticky="w", padx=(0, 12))
            if m.key == "640x480":
                cb.configure(state="disabled")  # mandatory for HDMI
        ttk.Label(form, text="AUDIO (2-CHANNEL LPCM)", style="Muted.TLabel").pack(anchor="w", pady=(8, 2))
        a = ttk.Frame(form)
        a.pack(fill="x")
        for rate, text in ((32, "32 kHz"), (44, "44.1 kHz"), (48, "48 kHz")):
            ttk.Checkbutton(a, text=text, variable=self.v_audio[rate], command=self._form_changed).pack(side="left", padx=(0, 10))
        ttk.Checkbutton(form, text="Offer YCbCr 4:4:4 / 4:2:2 input (otherwise RGB only)", variable=self.v_ycbcr,
                        command=self._form_changed).pack(anchor="w", pady=(8, 0))
        ttk.Checkbutton(form, text="Offer HDR (PQ / HLG, BT.2020) for HDR sources and splitters; no tone mapping",
                        variable=self.v_hdr, command=self._form_changed).pack(anchor="w", pady=(4, 0))
        ttk.Label(form, text="Always set: 640×480 (required by HDMI) and selectable RGB range (the firmware reads "
                             "the source's AVI range bits).\nNot offered: audio above 48 kHz (the USB audio is 48 kHz) and 10/12-bit deep colour\n(captured, but the output is 8-bit, so it only raises the link clock).",
                  style="Muted.TLabel", wraplength=500, justify="left").pack(anchor="w", pady=(8, 0))
        for var in [self.v_name, self.v_serial]:
            var.trace_add("write", lambda *_: self._form_changed())

        right = ttk.Frame(body)
        right.pack(side="left", fill="both", expand=True, padx=(14, 0))
        self.check_label = tk.StringVar(value="")
        ttk.Label(right, textvariable=self.check_label, wraplength=400).pack(anchor="w", fill="x")
        self.preview = tk.Text(right, height=20, width=50, bg="#0b0e13", fg="#cfd8e6", insertbackground="#cfd8e6",
                               font=(MONO_FONT, 9), relief="flat", wrap="word")
        self.preview.pack(fill="both", expand=True, pady=4)

        self.preset.current(0)
        self._set_form(E.PRESETS[self.preset.get()], origin="preset")

    def _edid_initial(self):
        return self.stick.edid_read()

    def _got_edid_initial(self, e):
        self._load_bytes(e, "the stick's live EDID")

    def _form_config(self):
        modes = {k for k, v in self.v_modes.items() if v.get()}
        i = self.pref_box.current()
        pref = E.CATALOG[i].key if i >= 0 else "1080p60"
        try:
            serial = int(self.v_serial.get() or 0)
        except ValueError:
            raise ValueError("Serial must be a number")
        return E.EdidConfig(name=self.v_name.get()[:13], serial=serial, preferred=pref, modes=modes | {pref},
                            audio_rates={r for r, v in self.v_audio.items() if v.get()}, ycbcr=self.v_ycbcr.get(),
                            hdr=self.v_hdr.get())

    def _set_form(self, cfg, origin):
        self.loading_form = True
        self.v_name.set(cfg.name)
        self.v_serial.set(str(cfg.serial))
        self.pref_box.current([m.key for m in E.CATALOG].index(cfg.preferred))
        for k, v in self.v_modes.items():
            v.set(k in cfg.modes or k == "640x480")
        for r, v in self.v_audio.items():
            v.set(r in cfg.audio_rates)
        self.v_ycbcr.set(cfg.ycbcr)
        self.v_hdr.set(cfg.hdr)
        self.loading_form = False
        if origin == "preset":
            self.edid_bytes = None
            self.edid_origin = ""
        self._schedule_check()

    def _form_changed(self):
        if self.loading_form:
            return
        if self.pref_box.current() >= 0:
            self.v_modes[E.CATALOG[self.pref_box.current()].key].set(True)
        if self.edid_bytes is not None:
            self.edid_bytes = None
            self.edid_origin = ""
        self._schedule_check()

    def _load_preset(self, _e=None):
        self._set_form(E.PRESETS[self.preset.get()], origin="preset")
        self.message.set(f"Loaded preset “{self.preset.get()}”. Apply it to the stick to make the source renegotiate.")

    def _load_bytes(self, e, origin):
        problem = E.check_bytes(e)
        if problem:
            self.message.set(f"Can't use {origin}: {problem}")
            return
        e = E.normalize(e)
        cfg, notes, exact = E.parse(e)
        self.preset.set("")
        self._set_form(cfg, origin="bytes")
        self.edid_bytes = None if exact else e
        self.edid_origin = origin
        extra = "" if exact else " It's kept byte for byte until you change a field (editing regenerates it from the form)."
        self.message.set(f"Loaded {origin}.{extra}" + (" " + " ".join(notes) if notes else ""))
        self._schedule_check()

    def current_bytes(self):
        if self.edid_bytes is not None:
            return self.edid_bytes
        return E.build(self._form_config())

    def _schedule_check(self):
        if self.check_after:
            self.after_cancel(self.check_after)
        self.check_after = self.after(250, self._check)

    def _check(self):
        self.check_after = None
        try:
            e = self.current_bytes()
        except ValueError as exc:
            self.check_label.set(f"✗ {exc}")
            self.preview.delete("1.0", "end")
            return
        src = f"Using {self.edid_origin} as loaded." if self.edid_bytes is not None else "Generated from the form."
        ok, text = E.edid_decode(e)
        verdict = "edid-decode --check: PASS" if ok else "edid-decode --check: FAIL" if ok is False else "edid-decode not installed"
        self.check_label.set(f"{'✓' if ok else '!'} {verdict} · {src}")
        hexdump = "\n".join(" ".join(f"{b:02x}" for b in e[i:i + 16]) for i in range(0, 256, 16))
        self.preview.delete("1.0", "end")
        self.preview.insert("end", E.summary(e) + "\n\n" + (text + "\n\n" if ok is not None else "") + hexdump)

    def _read_live(self):
        self.message.set("Reading the live EDID…")
        self.run(self.stick.edid_read, lambda e: self._load_bytes(e, "the stick's live EDID"))

    def _open_file(self):
        path = filedialog.askopenfilename(parent=self, title="Open EDID", filetypes=[("EDID", "*.bin *.edid *.raw"), ("All files", "*")])
        if not path:
            return
        try:
            data = pathlib.Path(path).read_bytes()
        except OSError as exc:
            self.message.set(f"Can't read {path}: {exc}")
            return
        if len(data) > 256 and data[:8] == E.HEADER and data[126] > 1:
            if not messagebox.askyesno("Too many extension blocks",
                                       f"This EDID has {data[126]} extension blocks; the stick holds the base block "
                                       "and one extension. Keep only the first extension?", parent=self):
                return
            data = data[:126] + b"\x01" + data[127:256]
        self._load_bytes(data, pathlib.Path(path).name)

    def _save_file(self):
        try:
            e = self.current_bytes()
        except ValueError as exc:
            self.message.set(str(exc))
            return
        path = filedialog.asksaveasfilename(parent=self, title="Save EDID", defaultextension=".bin",
                                            initialfile="open-ms2130-edid.bin", filetypes=[("EDID", "*.bin")])
        if path:
            pathlib.Path(path).write_bytes(e)
            self.message.set(f"Saved {path} (check it with: edid-decode {path})")

    def _apply(self, save):
        try:
            e = self.current_bytes()
        except ValueError as exc:
            self.message.set(str(exc))
            return
        ok, _ = E.edid_decode(e)
        if ok is False and not messagebox.askyesno("EDID check failed",
                                                   "edid-decode reports conformity failures for this EDID. Some sources "
                                                   "may reject it. Apply anyway?", parent=self):
            return
        self.message.set("Uploading the EDID…")

        def done(_v):
            self.message.set("EDID applied" + (" and saved for boot" if save else " (until replug)") +
                             ". HPD was pulsed, so the source re-reads it now (expect a short NO SIGNAL while it "
                             "renegotiates; with hot-plug set to “only while streaming”, the source only sees it at "
                             "the next stream).")
        self.run(lambda: self.stick.edid_apply(e, save), done)

    def _default(self, clear):
        if clear and not messagebox.askyesno("Built-in EDID", "Go back to the built-in EDID and delete the saved custom one?", parent=self):
            return
        self.run(lambda: self.stick.edid_default(clear),
                 lambda _v: self.message.set("Built-in EDID restored" + (" and the saved one cleared." if clear else
                                             " (a saved custom EDID still loads at the next boot).")))
