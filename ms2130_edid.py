#!/usr/bin/env python3
"""EDID model for the open-ms2130 settings window: build, parse and validate 256-byte EDIDs.

The MS2130's DDC EDID RAM holds 256 bytes: an EDID 1.3 base block and one CTA-861 extension.
build() writes the same structure as the firmware's built-in table and open-ms2130-ctl's presets
(base block with established/standard timings, up to two detailed timings, name and range
limits; CTA extension with a Video Data Block, 2-channel LPCM audio, a VCDB with QS = 1 and an
HDMI VSDB; optionally BT.2020 Colorimetry + HDR Static Metadata). parse() maps any EDID back onto that model and reports whether it round-trips, so
the editor can say when a loaded EDID holds things it doesn't model.
"""
import os
import shutil
import subprocess
import tempfile
from dataclasses import dataclass, field
from typing import Optional, Tuple

HEADER = bytes([0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00])
SIZE = 256


@dataclass(frozen=True)
class Timing:
    pclk_khz: int
    ha: int
    hbl: int
    hfp: int
    hsw: int
    va: int
    vbl: int
    vfp: int
    vsw: int
    hpos: bool
    vpos: bool

    @property
    def refresh(self):
        return self.pclk_khz * 1000.0 / ((self.ha + self.hbl) * (self.va + self.vbl))

    @property
    def hfreq_khz(self):
        return self.pclk_khz / (self.ha + self.hbl)


@dataclass(frozen=True)
class Mode:
    key: str
    label: str
    timing: Timing
    vics: Tuple[int, ...] = ()          # CTA-861 VICs (first = the one reported as native)
    std: Optional[Tuple[int, int]] = None  # EDID standard timing code
    est: Optional[Tuple[int, int]] = None  # (byte 0x23 / 0x24 index 0/1, bit mask)
    hdmi_vic: Optional[int] = None      # HDMI 1.4 VSDB VIC (4K modes)
    dtd_wanted: bool = False            # also give it a detailed timing if there is room


def _t(*a):
    return Timing(*a)


# Every mode the firmware's input path handles (hdmirx_get_input_size(), TMDS bands up to 297 MHz)
CATALOG = [
    Mode("480p", "720×480 @ 59.94 (480p)", _t(27000, 720, 138, 16, 62, 480, 45, 9, 6, False, False), vics=(3, 2)),
    Mode("576p", "720×576 @ 50 (576p)", _t(27000, 720, 144, 12, 64, 576, 49, 5, 5, False, False), vics=(18, 17)),
    Mode("720x400", "720×400 @ 70 (VGA text, BIOS/PXE)", _t(28320, 720, 180, 18, 108, 400, 49, 12, 2, False, True), est=(0, 0x80)),
    Mode("640x480", "640×480 @ 60", _t(25175, 640, 160, 16, 96, 480, 45, 10, 2, False, False), vics=(1,), est=(0, 0x20)),
    Mode("800x600", "800×600 @ 60", _t(40000, 800, 256, 40, 128, 600, 28, 1, 4, True, True), est=(0, 0x01)),
    Mode("1024x768", "1024×768 @ 60", _t(65000, 1024, 320, 24, 136, 768, 38, 3, 6, False, False), est=(1, 0x08)),
    Mode("720p60", "1280×720 @ 60", _t(74250, 1280, 370, 110, 40, 720, 30, 5, 5, True, True), vics=(4,), std=(0x81, 0xC0)),
    Mode("720p50", "1280×720 @ 50", _t(74250, 1280, 700, 440, 40, 720, 30, 5, 5, True, True), vics=(19,)),
    Mode("720p120", "1280×720 @ 120", _t(148500, 1280, 370, 110, 40, 720, 30, 5, 5, True, True), vics=(47,), dtd_wanted=True),
    Mode("1280x800", "1280×800 @ 60", _t(83500, 1280, 400, 72, 128, 800, 31, 3, 6, False, True), std=(0x81, 0x00)),
    Mode("1280x1024", "1280×1024 @ 60", _t(108000, 1280, 408, 48, 112, 1024, 42, 1, 3, True, True), std=(0x81, 0x80)),
    Mode("1360x768", "1360×768 @ 60", _t(85500, 1360, 432, 64, 112, 768, 27, 3, 6, True, True)),
    Mode("1440x900", "1440×900 @ 60", _t(106500, 1440, 464, 80, 152, 900, 34, 3, 6, False, True), std=(0x95, 0x00)),
    Mode("1600x900", "1600×900 @ 60 (reduced blanking)", _t(108000, 1600, 200, 24, 80, 900, 100, 1, 3, True, True), std=(0xA9, 0xC0)),
    Mode("1080p120", "1920×1080 @ 120 (MS2130: up to 60 fps, softer)", _t(297000, 1920, 280, 88, 44, 1080, 45, 4, 5, True, True), vics=(63,), dtd_wanted=True),
    Mode("1080p60", "1920×1080 @ 60", _t(148500, 1920, 280, 88, 44, 1080, 45, 4, 5, True, True), vics=(16,), std=(0xD1, 0xC0)),
    Mode("1080p50", "1920×1080 @ 50", _t(148500, 1920, 720, 528, 44, 1080, 45, 4, 5, True, True), vics=(31,)),
    Mode("1080p30", "1920×1080 @ 30", _t(74250, 1920, 280, 88, 44, 1080, 45, 4, 5, True, True), vics=(34,)),
    Mode("1080p25", "1920×1080 @ 25", _t(74250, 1920, 720, 528, 44, 1080, 45, 4, 5, True, True), vics=(33,)),
    Mode("1080p24", "1920×1080 @ 24", _t(74250, 1920, 830, 638, 44, 1080, 45, 4, 5, True, True), vics=(32,)),
    Mode("1440p60", "2560×1440 @ 60 (reduced blanking)", _t(241500, 2560, 160, 48, 32, 1440, 41, 3, 5, True, False)),
    Mode("1440p30", "2560×1440 @ 30 (reduced blanking)", _t(120750, 2560, 160, 48, 32, 1440, 41, 3, 5, True, False)),
    Mode("2160p30", "3840×2160 @ 30", _t(297000, 3840, 560, 176, 88, 2160, 90, 8, 10, True, True), vics=(95,), hdmi_vic=1, dtd_wanted=True),
    Mode("2160p25", "3840×2160 @ 25", _t(297000, 3840, 1440, 1056, 88, 2160, 90, 8, 10, True, True), vics=(94,), hdmi_vic=2),
    Mode("2160p24", "3840×2160 @ 24", _t(297000, 3840, 1660, 1276, 88, 2160, 90, 8, 10, True, True), vics=(93,), hdmi_vic=3),
]
BY_KEY = {m.key: m for m in CATALOG}
# The built-in EDID of the MS2130 and MS2131 leaves 1080p120 out: they store it narrower, at up to 60 fps
BUILT_IN = {m.key for m in CATALOG} - {"1080p120"}


@dataclass
class EdidConfig:
    name: str = "open-ms2130"
    serial: int = 1
    preferred: str = "1080p60"
    modes: set = field(default_factory=lambda: set(BUILT_IN))
    audio_rates: set = field(default_factory=lambda: {32, 44, 48})  # kHz (44 = 44.1)
    qs: bool = True          # RGB quantization range selectable (VCDB): sources send an explicit AVI Q
    ycbcr: bool = True       # advertise YCbCr 4:4:4 and 4:2:2 input
    width_mm: int = 600
    height_mm: int = 340
    hdr: bool = False        # BT.2020 Colorimetry + HDR Static Metadata (SDR, PQ, HLG). Never deep colour: the
                             # firmware decodes 10/12-bit, but the output is 8-bit, so it only costs TMDS clock

    def copy(self):
        return EdidConfig(self.name, self.serial, self.preferred, set(self.modes), set(self.audio_rates),
                          self.qs, self.ycbcr, self.width_mm, self.height_mm, self.hdr)


# Same intent as open-ms2130-ctl's presets ("edid presets")
PRESETS = {
    "All supported modes (like built-in)": EdidConfig(),
    "1080p: nothing above 1080p": EdidConfig(
        name="OMS 1080p", serial=2,
        modes={"480p", "640x480", "800x600", "1024x768", "720p60", "720p50", "1280x800", "1280x1024",
               "1440x900", "1600x900", "1080p60", "1080p50", "1080p30", "1080p24"}),
    "1080p60 only": EdidConfig(name="OMS 1080p60", serial=3, modes={"640x480", "1080p60"}),
    "1440p30 (true 30 Hz sources)": EdidConfig(name="OMS 1440p30", serial=7, preferred="1440p30",
                                               modes={"640x480", "1440p30"}),
    "1080p120 (consoles with a 120 Hz option)": EdidConfig(name="OMS 1080p120", serial=8,
                                                           modes={"640x480", "720p60", "1080p60", "1080p120"}),
    "720p120 (high frame rate)": EdidConfig(name="OMS 720p120", serial=4, preferred="720p120",
                                            modes={"640x480", "720p60", "720p120"}),
    "4:3 retro / BIOS": EdidConfig(name="OMS 4x3", serial=5, preferred="1024x768", width_mm=400, height_mm=300,
                                   modes={"640x480", "800x600", "1024x768", "480p"}),
    "HDR (PQ/HLG, BT.2020; splitters, HyperHDR)": EdidConfig(
        name="OMS HDR", serial=6, hdr=True,
        modes={"640x480", "720p60", "720p50", "1080p60", "1080p50", "1080p30", "1080p24", "2160p30"}),
}


def fix_checksums(e):
    e = bytearray(e)
    for b in range(len(e) // 128):
        e[b * 128 + 127] = (-sum(e[b * 128:b * 128 + 127])) & 0xFF
    return bytes(e)


def _dtd(t, wmm, hmm):
    pc = t.pclk_khz // 10
    return bytes([
        pc & 0xFF, pc >> 8,
        t.ha & 0xFF, t.hbl & 0xFF, ((t.ha >> 8) << 4) | (t.hbl >> 8),
        t.va & 0xFF, t.vbl & 0xFF, ((t.va >> 8) << 4) | (t.vbl >> 8),
        t.hfp & 0xFF, t.hsw & 0xFF, ((t.vfp & 0x0F) << 4) | (t.vsw & 0x0F),
        (((t.hfp >> 8) & 3) << 6) | (((t.hsw >> 8) & 3) << 4) | (((t.vfp >> 4) & 3) << 2) | ((t.vsw >> 4) & 3),
        wmm & 0xFF, hmm & 0xFF, ((wmm >> 8) << 4) | (hmm >> 8), 0, 0,
        0x18 | (0x04 if t.vpos else 0) | (0x02 if t.hpos else 0),
    ])


def _text_desc(tag, s):
    s = s.encode("ascii", "replace")[:13]
    body = s + (b"\n" + b" " * (12 - len(s)) if len(s) < 13 else b"")
    return bytes([0, 0, 0, tag, 0]) + body


def _parse_dtd(d):
    pc = d[0] | (d[1] << 8)
    if pc == 0:
        return None
    return Timing(pc * 10, d[2] | ((d[4] & 0xF0) << 4), d[3] | ((d[4] & 0x0F) << 8),
                  d[8] | ((d[11] >> 6) << 8), d[9] | (((d[11] >> 4) & 3) << 8),
                  d[5] | ((d[7] & 0xF0) << 4), d[6] | ((d[7] & 0x0F) << 8),
                  (d[10] >> 4) | (((d[11] >> 2) & 3) << 4), (d[10] & 0x0F) | ((d[11] & 3) << 4),
                  bool(d[17] & 0x02), bool(d[17] & 0x04))


def match_timing(t):
    """Catalogue key for a detailed timing (same active size, refresh within 0.5 %), or None."""
    for m in CATALOG:
        c = m.timing
        if c.ha == t.ha and c.va == t.va and abs(c.refresh - t.refresh) < 0.005 * c.refresh:
            return m.key
    return None


def build(cfg: EdidConfig) -> bytes:
    """256-byte EDID for cfg. Raises ValueError if the selection doesn't fit or makes no sense."""
    if cfg.preferred not in BY_KEY:
        raise ValueError("Pick a preferred mode")
    # 640x480p60 is mandatory for CTA-861 / HDMI sinks
    modes = [m for m in CATALOG if m.key in cfg.modes or m.key in (cfg.preferred, "640x480")]
    pref = BY_KEY[cfg.preferred]
    # Image size follows the preferred mode's aspect ratio (sources use it for the display AR)
    cfg = cfg.copy()
    cfg.height_mm = round(cfg.width_mm * pref.timing.va / pref.timing.ha)
    if not cfg.name.isascii():
        raise ValueError("The monitor name must be plain ASCII")
    e = bytearray(SIZE)
    e[0:8] = HEADER
    e[8:12] = bytes([0x3D, 0xB3, 0x30, 0x21])           # PNP ID "OMS" (unregistered), product 0x2130
    e[12:16] = (cfg.serial & 0xFFFFFFFF).to_bytes(4, "little")
    e[16:20] = bytes([0x01, 0x24, 0x01, 0x03])          # week 1 2026, EDID 1.3
    e[20:25] = bytes([0x80, (cfg.width_mm + 5) // 10, (cfg.height_mm + 5) // 10, 0x78, 0x0E])
    e[25:35] = bytes([0xEE, 0x91, 0xA3, 0x54, 0x4C, 0x99, 0x26, 0x0F, 0x50, 0x54])  # sRGB
    for m in modes:
        if m.est:
            e[35 + m.est[0]] |= m.est[1]
    stds = [m.std for m in modes if m.std][:8]
    e[38:54] = b"".join(bytes(s) for s in stds) + b"\x01\x01" * (8 - len(stds))

    # Detailed timings: the preferred mode, then modes no other block can describe, then the
    # high-rate ones sources often only pick from a DTD
    no_code = [m for m in modes if not (m.vics or m.std or m.est) and m is not pref]
    extra = [m for m in modes if m.dtd_wanted and m is not pref and m not in no_code]
    dtds = [pref] + no_code + extra
    e[54:72] = _dtd(pref.timing, cfg.width_mm, cfg.height_mm)
    if len(dtds) > 1:
        e[72:90] = _dtd(dtds[1].timing, cfg.width_mm, cfg.height_mm)
    else:
        e[72:90] = bytes([0, 0, 0, 0x10] + [0] * 14)    # dummy descriptor
    e[90:108] = _text_desc(0xFC, cfg.name)
    ts = [m.timing for m in modes]
    vmin = max(1, int(min(t.refresh for t in ts)) - 1)
    vmax = min(255, int(max(t.refresh for t in ts)) + 2)
    hmin = max(1, int(min(t.hfreq_khz for t in ts)) - 1)
    hmax = min(255, int(max(t.hfreq_khz for t in ts)) + 2)
    maxclk = -(-max(t.pclk_khz for t in ts) // 10000)
    e[108:126] = bytes([0, 0, 0, 0xFD, 0, vmin, vmax, hmin, hmax, maxclk, 0x00, 0x0A] + [0x20] * 6)
    e[126] = 1

    x = bytearray(128)
    x[0:2] = bytes([0x02, 0x03])
    x[3] = 0x80 | (0x40 if cfg.audio_rates else 0) | (0x30 if cfg.ycbcr else 0) | 0x01
    blocks = bytearray()
    vics = list(pref.vics[:1]) if pref.vics else []
    for m in modes:
        for v in m.vics:
            if v not in vics:
                vics.append(v)
    if vics:
        if len(vics) > 31:
            raise ValueError("Too many CTA video modes")
        blocks += bytes([0x40 | len(vics)]) + bytes(
            (v | 0x80) if (i == 0 and pref.vics and v == pref.vics[0] and v <= 64) else v for i, v in enumerate(vics))
    if cfg.audio_rates:
        mask = (1 if 32 in cfg.audio_rates else 0) | (2 if 44 in cfg.audio_rates else 0) | (4 if 48 in cfg.audio_rates else 0)
        blocks += bytes([0x23, 0x09, mask, 0x01])       # 2ch LPCM, 16-bit
        blocks += bytes([0x83, 0x01, 0x00, 0x00])       # speakers FL/FR
    blocks += bytes([0xE2, 0x00, (0x40 if cfg.qs else 0) | 0x0A])  # VCDB: QS, IT + CE underscanned
    if cfg.hdr:
        blocks += bytes([0xE3, 0x05, 0xC0, 0x00])       # Colorimetry: BT.2020 RGB + YCC
        blocks += bytes([0xE3, 0x06, 0x0D, 0x01])       # HDR Static Metadata: SDR, PQ, HLG; type 1
    hvics = [m.hdmi_vic for m in modes if m.hdmi_vic]
    max_tmds = max(33, -(-max(t.pclk_khz for t in ts) // 5000))
    vsdb = bytes([0x03, 0x0C, 0x00, 0x10, 0x00, 0x00, max_tmds])
    if hvics:
        vsdb += bytes([0x20, 0x00, len(hvics) << 5]) + bytes(hvics)
    blocks += bytes([0x60 | len(vsdb)]) + vsdb
    pos = 4 + len(blocks)
    x[4:pos] = blocks
    x[2] = pos
    for m in dtds[2:]:
        if pos + 18 > 127:
            if m in no_code:
                raise ValueError(f"No room left for {m.label}: it needs a detailed timing. Deselect some modes.")
            break
        x[pos:pos + 18] = _dtd(m.timing, cfg.width_mm, cfg.height_mm)
        pos += 18
    e[128:] = x
    return fix_checksums(e)


def check_bytes(e):
    """Problems that stop the firmware from accepting e (same checks as HID op A3 03)."""
    if len(e) not in (128, 256):
        return f"expected 128 or 256 bytes, got {len(e)}"
    if bytes(e[:8]) != HEADER:
        return "not an EDID (bad header)"
    if e[126] > 1 or (len(e) == 128 and e[126]):
        return f"{e[126]} extension blocks; the MS2130 EDID RAM holds the base block and one extension"
    return None


def normalize(e):
    """Pad a 128-byte EDID to 256 and fix both checksums (the firmware recomputes them too)."""
    e = bytes(e) + bytes(SIZE - len(e)) if len(e) == 128 else bytes(e)
    return fix_checksums(e)


def parse(e):
    """(EdidConfig, notes, exact) for a 256-byte EDID. exact = build(config) reproduces e."""
    notes = []
    cfg = EdidConfig(name="", serial=int.from_bytes(e[12:16], "little"), modes=set(), audio_rates=set(),
                     qs=False, ycbcr=False, width_mm=0, height_mm=0)
    found_pref = None
    unknown = []
    for k in range(4):
        d = e[54 + 18 * k:72 + 18 * k]
        if d[0] or d[1]:
            t = _parse_dtd(d)
            key = match_timing(t)
            if k == 0:
                found_pref = key
                cfg.width_mm = d[12] | ((d[14] >> 4) << 8)
                cfg.height_mm = d[13] | ((d[14] & 0x0F) << 8)
            if key:
                cfg.modes.add(key)
            else:
                unknown.append(f"{t.ha}×{t.va} @ {t.refresh:.2f}")
        elif d[3] == 0xFC:
            cfg.name = bytes(d[5:18]).split(b"\n")[0].decode("ascii", "replace").rstrip()
    for m in CATALOG:
        if m.est and e[35 + m.est[0]] & m.est[1]:
            cfg.modes.add(m.key)
        if m.std and any(e[38 + 2 * i] == m.std[0] and e[39 + 2 * i] == m.std[1] for i in range(8)):
            cfg.modes.add(m.key)
    if len(e) >= 256 and e[126] >= 1 and e[128] == 0x02:
        x = e[128:256]
        cfg.ycbcr = bool(x[3] & 0x30)
        end = x[2] if 4 <= x[2] <= 127 else 4
        i = 4
        while i < end:
            tag, n = x[i] >> 5, x[i] & 0x1F
            body = x[i + 1:i + 1 + n]
            if tag == 2:                                  # Video Data Block
                for v in body:
                    v = v & 0x7F if (v & 0x7F) <= 64 else v
                    key = next((m.key for m in CATALOG if v in m.vics), None)
                    if key:
                        cfg.modes.add(key)
                    else:
                        unknown.append(f"VIC {v}")
            elif tag == 1:                                # Audio Data Block
                for j in range(0, n - 2, 3):
                    if (body[j] >> 3) & 0x0F == 1:        # LPCM
                        r = body[j + 1]
                        cfg.audio_rates |= {k for k, bit in ((32, 1), (44, 2), (48, 4)) if r & bit}
                        if r & 0x78:
                            notes.append("Audio rates above 48 kHz dropped: the USB audio is 48 kHz")
            elif tag == 7 and n >= 2 and body[0] == 0:    # Video Capability Data Block
                cfg.qs = bool(body[1] & 0x40)
            elif tag == 7 and n >= 2 and body[0] == 6:    # HDR Static Metadata Data Block
                cfg.hdr = True
            elif tag == 3 and n >= 3 and bytes(body[:3]) == b"\x03\x0c\x00":   # HDMI VSDB
                if n >= 6 and body[5] & 0x70:
                    notes.append("Deep colour (10/12-bit) dropped: the capture is 8-bit, so it only raises the link clock")
                # byte 8 (body[7]) bit 5 = HDMI_Video_present, then 3D flags, VIC/3D lengths, VICs
                # (only when no latency fields precede them, as build() writes it)
                hlen = body[9] >> 5 if n >= 10 and body[7] & 0x20 and not body[7] & 0xC0 else 0
                for hv in body[10:10 + hlen]:
                    key = next((m.key for m in CATALOG if m.hdmi_vic == hv), None)
                    if key:
                        cfg.modes.add(key)
            i += 1 + n
        for k in range(end, 110, 18):
            if x[k] or x[k + 1]:
                t = _parse_dtd(x[k:k + 18])
                key = match_timing(t)
                if key:
                    cfg.modes.add(key)
                else:
                    unknown.append(f"{t.ha}×{t.va} @ {t.refresh:.2f}")
    cfg.preferred = found_pref or (sorted(cfg.modes, key=lambda k: -BY_KEY[k].timing.ha * BY_KEY[k].timing.va)[0]
                                   if cfg.modes else "1080p60")
    if not found_pref:
        notes.append("The preferred mode isn't one the editor offers")
    if unknown:
        notes.append("Modes the editor doesn't offer: " + ", ".join(dict.fromkeys(unknown)))
    if not cfg.width_mm:
        cfg.width_mm, cfg.height_mm = 600, 340
    try:
        exact = build(cfg) == bytes(e)
    except ValueError:
        exact = False
    return cfg, notes, exact


def summary(e):
    cfg, notes, _ = parse(e)
    p = BY_KEY[cfg.preferred]
    lines = [f"Name       : {cfg.name or '(none)'}",
             f"Preferred  : {p.label}",
             "Modes      : " + ", ".join(BY_KEY[k].label for k in (m.key for m in CATALOG) if k in cfg.modes),
             "Audio      : " + (", ".join({32: "32", 44: "44.1", 48: "48"}[r] for r in sorted(cfg.audio_rates)) + " kHz LPCM stereo"
                                if cfg.audio_rates else "none"),
             f"RGB range  : {'selectable (sources send AVI Q)' if cfg.qs else 'not selectable'}",
             f"YCbCr      : {'4:4:4 + 4:2:2 offered' if cfg.ycbcr else 'RGB only'}",
             f"HDR        : {'PQ + HLG, BT.2020 (8-bit, no tone mapping)' if cfg.hdr else 'not offered'}"]
    return "\n".join(lines + notes)


def edid_decode(e):
    """(ok, text) from `edid-decode --check`, or (None, reason) when it isn't installed."""
    exe = shutil.which("edid-decode")
    if not exe:
        return None, "edid-decode not installed: only the editor's own summary is shown."
    # Closed before edid-decode runs: Windows won't let another process open it while we hold it
    with tempfile.NamedTemporaryFile(suffix=".bin", delete=False) as f:
        f.write(bytes(e))
    try:
        p = subprocess.run([exe, "--check", f.name], capture_output=True, text=True, timeout=10,
                           **({"creationflags": subprocess.CREATE_NO_WINDOW} if os.name == "nt" else {}))
    finally:
        os.unlink(f.name)
    text = (p.stdout + p.stderr).strip()
    # It exits non-zero for warnings too; only failures matter here
    return "EDID conformity: PASS" in text or p.returncode == 0, text
