"""open-ms2130 launcher support: EDID model, USB 2.0 warning, HID passthrough errors, and the
settings protocol against a simulated card."""
import json
import os
from pathlib import Path
import random
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import MagicMock, patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
import ms2130_edid as E  # noqa: E402
import launcher  # noqa: E402
import ms2130_settings as S  # noqa: E402

BIN = ROOT / "build" / ("llmon.exe" if os.name == "nt" else "llmon")
HAVE_EDID_DECODE = E.edid_decode(b"")[0] is not None


class EdidTests(unittest.TestCase):
    def check(self, cfg):
        e = E.build(cfg)
        self.assertEqual(len(e), 256)
        self.assertIsNone(E.check_bytes(e))
        for b in (0, 128):
            self.assertEqual(sum(e[b:b + 128]) & 0xFF, 0)
        parsed, notes, exact = E.parse(e)
        self.assertTrue(exact, notes)
        self.assertEqual(parsed.modes, cfg.modes | {cfg.preferred, "640x480"})
        self.assertEqual(parsed.preferred, cfg.preferred)
        if HAVE_EDID_DECODE:
            ok, text = E.edid_decode(e)
            self.assertTrue(ok, text[-1500:])

    def test_presets(self):
        for name, cfg in E.PRESETS.items():
            with self.subTest(preset=name):
                self.check(cfg)

    def test_random_selections(self):
        rng = random.Random(7)
        keys = [m.key for m in E.CATALOG]
        for i in range(40 if HAVE_EDID_DECODE else 300):
            sel = set(rng.sample(keys, rng.randint(1, len(keys))))
            cfg = E.EdidConfig(name=f"T{i}", serial=100 + i, preferred=rng.choice(sorted(sel)), modes=sel,
                               audio_rates=set(rng.sample([32, 44, 48], rng.randint(0, 3))), ycbcr=rng.random() < .5,
                               hdr=rng.random() < .5)
            with self.subTest(i=i):
                self.check(cfg)

    def test_catalog_timings_match_refresh(self):
        for m in E.CATALOG:
            label_hz = float(m.label.split("@")[1].split()[0])
            self.assertAlmostEqual(m.timing.refresh, label_hz, delta=0.35, msg=m.key)  # DMT 60 Hz modes run at 59.89-60.32

    def test_foreign_edid_kept_and_limits_checked(self):
        e = bytearray(E.build(E.EdidConfig()))
        e[128 + 4 + 1] = 200                  # an unknown VIC: parse can't reproduce it
        e = E.normalize(bytes(e))
        _, notes, exact = E.parse(e)
        self.assertFalse(exact)
        self.assertTrue(any("VIC 200" in n for n in notes))
        self.assertIn("header", E.check_bytes(b"\x01" * 256))
        two_ext = bytearray(e)
        two_ext[126] = 2
        self.assertIn("extension", E.check_bytes(bytes(two_ext)))
        self.assertEqual(len(E.normalize(e[:128])), 256)


class LauncherTests(unittest.TestCase):
    def test_usb2_warning(self):
        self.assertEqual(launcher.link_warning({"usb_speed_mbps": 5000}), "")
        self.assertEqual(launcher.link_warning({"usb_speed_mbps": -1}), "")
        self.assertIn("USB 2.0 link (480 Mbps)", launcher.link_warning({"usb_speed_mbps": 480}))
        self.assertIn("640×480", launcher.link_warning({"usb_speed_mbps": 480, "open_ms2130": True}))

    def test_probe_reports_link_and_firmware(self):
        p = subprocess.run([str(BIN), "--probe"], env=dict(os.environ, SDL_AUDIODRIVER="dummy"),
                           capture_output=True, text=True, timeout=15)
        self.assertEqual(p.returncode, 0, p.stderr)
        for d in json.loads(p.stdout)["devices"]:
            self.assertIsInstance(d["usb_speed_mbps"], int)
            self.assertIsInstance(d["open_ms2130"], bool)
            self.assertIsInstance(d["usb_product"], str)

    def test_hid_passthrough_without_stick(self):
        p = subprocess.run([str(BIN), "--ms2130-hid", "/dev/llmon-missing-device"], input="300 a1 00\n",
                           capture_output=True, text=True, timeout=15)
        self.assertEqual(p.returncode, 1)
        self.assertTrue(p.stdout.startswith("ERR "), p.stdout)
        with self.assertRaises(S.StickError):
            S.Stick(BIN, "/dev/llmon-missing-device").status()

    def test_edid_upload_holds_one_session_until_verified(self):
        edid = bytes(range(256))
        for corrupt in (False, True):
            with self.subTest(corrupt=corrupt), patch.object(subprocess, "Popen") as popen:
                proc = popen.return_value.__enter__.return_value
                reads = [bytes([0xa3, 4, o]) + edid[o:o + 5] for o in range(0, 256, 5)]
                if corrupt:
                    reads[-1] = bytes([0xa3, 4, 255, 0])
                replies = [bytes([0xa3, 1])] * 52 + reads + [bytes([0xa3, 3, 0])]
                proc.stdout.readline.side_effect = ["OK " + r.ljust(8, b"\0").hex() for r in replies]
                stick = S.Stick("viewer", "device")
                if corrupt:
                    with self.assertRaisesRegex(S.StickError, "verify failed"):
                        stick.edid_apply(edid, True)
                else:
                    stick.edid_apply(edid, True)
                popen.assert_called_once()
                writes = [c.args[0] for c in proc.stdin.write.call_args_list]
                self.assertEqual([w for w in writes if " a303" in w], [] if corrupt else ["3000 a30302\n"])

    def test_status_description(self):
        s = {"proto": 10, "flags": 0x01 | 0x20 | 0x08, "in_w": 1920, "in_h": 1080, "cs": 0, "ticks": 400000,
             "clk_raw": 25344, "audio_rate": 48000, "mute": 0, "audio_alt": 0, "fmt": 1, "frame": 1,
             "interval": 166666, "uid_valid": 1, "low_latency": 1, "build_flags": 0, "edid_flags": 0x30,
             "cfg": {}, "avi_q": 1, "avi_vic": 16, "rgb_full": 0, "git": 0x1234abcd, "git_count": 9}
        rows = dict(S.describe(s))
        self.assertIn("1920×1080 @ 60.000 Hz", rows["HDMI input"])
        self.assertIn("RGB limited range (AVI Q=limited)", rows["HDMI input"])
        self.assertEqual(rows["Hot-plug (HPD)"], "high, only while streaming")
        self.assertIn("YUY2 1920×1080 @ 60.00 fps, streaming live", rows["UVC output"])
        self.assertIn("git 1234abcd", rows["Firmware"])
        self.assertNotIn("Input fit", rows)

    def test_status_1440p_and_monitor_edid(self):
        s = {"proto": 15, "flags": 0x20 | 0x08, "in_w": 0, "in_h": 0, "cs": 0, "ticks": 0, "clk_raw": 0,
             "audio_rate": 48000, "mute": 0, "audio_alt": 0, "fmt": 1, "frame": 15, "interval": 333333,
             "uid_valid": 1, "low_latency": 0, "build_flags": 0, "edid_flags": 0x23, "cfg": {}}
        rows = dict(S.describe(s))
        self.assertIn("YUY2 2560×1440 @ 30.00 fps", rows["UVC output"])
        self.assertEqual(rows["EDID"], "from the monitor on HDMI OUT")

    def test_poll_keeps_running_with_combobox_dropdown_open(self):
        window = S.SettingsWindow.__new__(S.SettingsWindow)
        window.tk = MagicMock()
        window.tk.call.return_value = ".live.popdown.f.l"
        window.closed = False
        window.after = MagicMock()
        window.results = S.queue.Queue()
        live, saved, other = MagicMock(), MagicMock(), MagicMock()
        live.__str__.return_value = ".live"
        saved.__str__.return_value = ".saved"
        other.__str__.return_value = ".other"
        choices = {1: "On", 0: "Off"}
        window.setting_widgets = {1: (live, saved, choices, 4, True),
                                  2: (other, MagicMock(), choices, 5, True)}
        window.hidden_rows = {}
        status = {"proto": 15, "cfg": {1: 1, 2: 0}}
        window.results.put((window._show_settings, status, None, False, None))
        window._poll()
        live.current.assert_not_called()
        other.current.assert_called_once_with(1)
        window.after.assert_called_once_with(100, window._poll)

    def test_unknown_settings_say_so(self):
        """The firmware of a card without a setting answers "unknown": no empty menus."""
        window = object.__new__(S.SettingsWindow)
        window.tk = MagicMock()
        window.tk.call.return_value = "."
        live, saved = MagicMock(), MagicMock()
        window.setting_widgets = {1: (live, saved, {1: "On", 0: "Off"}, 4, True)}
        window.hidden_rows = {}
        window._show_settings({"proto": 17, "cfg": {1: None, 1 | S.CFG_SAVED: None}})
        for w in (live, saved):
            w.set.assert_called_once_with(S.NOT_AVAILABLE)
            w.current.assert_not_called()
            w.configure.assert_called_once_with(state="disabled")

    def test_setting_choices(self):
        choices = {key: c for key, _label, c, *_ in S.SETTINGS}
        for key, c in choices.items():
            values = list(c)
            for i, v in enumerate(values):
                self.assertEqual(S.listed(c, v), i, (hex(key), v))
        level = choices[0x08]
        self.assertEqual([level[v] for v in (0x7F, 0x79, 0x65, 0x30, 0)], ["+6 dB", "0 dB", "-20 dB", "-73 dB", "Mute"])
        self.assertEqual(list(level.values())[S.listed(level, 0x2F)], "Mute")
        self.assertNotIn(0xFF, level)  # 0xFF = not saved

    def test_status_out_of_range(self):
        s = {"proto": 11, "flags": 0x01 | 0x20 | 0x08 | 0x10, "in_w": 0, "in_h": 0, "cs": 0, "ticks": 800000,
             "clk_raw": 40550, "audio_rate": 48000, "mute": 0, "audio_alt": 0, "fmt": 2, "frame": 1,
             "interval": 166666, "uid_valid": 1, "low_latency": 0, "build_flags": 0, "edid_flags": 0x20,
             "cfg": {}, "in_state": 3, "fit_flags": 0x03, "mem_w": 1920, "sdram_load": 0,
             "raw_w": 5120, "raw_h": 1440, "in_htot": 5280}
        rows = dict(S.describe(s))
        self.assertIn("5120×1440 @ 30.000 Hz", rows["HDMI input"])
        self.assertEqual(rows["Input fit"], "OUT OF RANGE: unsupported input size 5120×1440")
        self.assertIn("streaming the OUT OF RANGE screen", rows["UVC output"])
        s.update(in_w=1920, in_h=1080, in_state=2, fit_flags=0x01, mem_w=1654, sdram_load=290, flags=0x01 | 0x20 | 0x08)
        rows = dict(S.describe(s))
        self.assertIn("stored 1654 px wide", rows["Input fit"])
        self.assertIn("streaming live", rows["UVC output"])

    def test_viewer_keeps_extreme(self):
        with tempfile.TemporaryDirectory() as temp:
            binary = Path(temp) / "frc-test"
            subprocess.run(["c++", "-std=c++17", "-O1", "-Wall", "-Wextra", str(ROOT / "tests/ms2130_frc.cpp"), "-o", str(binary)],
                           check=True, timeout=60)
            p = subprocess.run([str(binary)], capture_output=True, text=True, timeout=15)
            self.assertEqual(p.returncode, 0, p.stderr)


class FakeCard:
    """What open-ms2130 answers on its HID interface (docs/registers.md), in place of Stick.xfer."""
    KEY_PROTO = {1: 4, 2: 5, 3: 5, 4: 10, 5: 11, 6: 15, 9: 16, 0x0C: 20}
    pages = {}  # further status pages: page -> its 6 bytes

    S_LACKS = (1, 5, 6, 9, 0x0C)  # keys an MS2130S build answers "unknown" for

    def __init__(self, proto=20, build=0x06, flags=0x20, saved=None, refuse=(0, 0), away=3, back=True, chip_s=False):
        self.proto, self.build, self.flags, self.chip_s = proto, build, flags, chip_s
        self.saved = dict(saved or {})      # boot defaults in the flash: key -> value
        self.refuse = refuse                # 0xA4 result for go = 0 and go = 1
        self.away, self.back = away, back   # clock ticks off USB after a restart, and whether it returns
        self.sdram, self.usb_clock = (3, 0) if chip_s else (1, 0)
        self.timeouts = {}                  # request -> timeout in ms, where the caller gave one
        self.on_boot = lambda: None
        self.on_away = lambda left: None
        self.sent = []                      # every request, as bytes
        self.boot()

    def boot(self):
        self.live = {k: self.saved.get(k, 1 if k in (2, 5, 6) else 0) for k, p in self.KEY_PROTO.items()
                     if self.proto >= p and not (self.chip_s and k in self.S_LACKS)}
        self.gone = 0
        self.on_boot()

    def xfer(self, reqs):
        self.timeouts.update((bytes(r[0]), r[1]) for r in reqs if isinstance(r, tuple))
        return [self.request(bytes(r[0]) if isinstance(r, tuple) else bytes(r)) for r in reqs]

    def tick(self):
        if self.gone:
            self.on_away(self.gone)
            self.gone -= self.back
            if self.gone == 0:
                self.boot()

    def request(self, req):
        req = req.ljust(8, b"\0")
        if self.gone:
            raise S.StickError("not an open-ms2130 stick")
        self.sent.append(req)
        op, a, b, c = req[:4]
        if op == S.OP_STATUS:
            latency = self.live.get(1, 0)
            page = {0: [self.flags], 4: [self.proto, 18, 1, (latency > 0) | (latency == 2) << 1, self.build],
                    9: [0, 0, 0, self.sdram, self.usb_clock], **self.pages}.get(a, [])
            return bytes([op, a, *page]).ljust(8, b"\0")
        if op == S.OP_CONFIG and a == S.CFG_RESET and self.proto >= 5:
            if b:
                self.saved.clear()
            return bytes([op, a, 1, 1]).ljust(8, b"\0")
        if op == S.OP_CONFIG:
            store, key = (self.saved, a & 0x7F) if a & S.CFG_SAVED else (self.live, a)
            if key not in self.live or a == 3 | S.CFG_SAVED and self.proto < 5:
                return bytes([op, a, 0, 0]).ljust(8, b"\0")
            if b and a != 3:
                if a & S.CFG_SAVED and c == 0xFF:
                    store.pop(key, None)
                else:  # firmware before protocol 20 only knows on and off
                    store[key] = c if self.proto >= 20 or key != 1 else int(c > 0)
            return bytes([op, a, store.get(key, 0xFF), 1]).ljust(8, b"\0")
        if op == S.OP_RELOAD and self.proto >= 19:
            result = 2 if a > 1 or req[2:4] != b"LD" else self.refuse[a]
            if a == 1 and result == 0:
                self.gone = self.away
            return bytes([op, a, result]).ljust(8, b"\0")
        return bytes(8)  # an op the firmware doesn't have

    def stick(self, device=None):
        stick = S.Stick("viewer", device or "/dev/llmon-fake-card")
        stick.xfer = self.xfer
        stick.clock = Clock(self)
        if device is None:  # tests without a sysfs tree
            stick._usb_instance = lambda: None if self.gone else "1"
        return stick

    def reloads(self):
        return [r[1] for r in self.sent if r[0] == S.OP_RELOAD]

    def writes(self):
        return [(r[1], r[3]) for r in self.sent if r[0] == S.OP_CONFIG and r[2]]


class FakeSysfs:
    """The sysfs entries the settings window reads: video nodes and the USB device on each port."""
    def __init__(self, root):
        self.root, self.v4l = Path(root), Path(root) / "video4linux"
        self.v4l.mkdir()
        self.devnum = 1

    def port(self, name):
        return self.root / "usb3" / name

    def plug(self, port, ids, nodes=()):
        """A USB device (vendor, product) on a port, with its video nodes: the first is the capture node."""
        device = self.port(port)
        (device / f"{port}:1.0").mkdir(parents=True)
        (device / "idVendor").write_text(ids[0] + "\n")
        (device / "idProduct").write_text(ids[1] + "\n")
        (device / "busnum").write_text("3\n")
        self.devnum += 1
        (device / "devnum").write_text(f"{self.devnum}\n")
        for index, name in enumerate(nodes):
            (self.v4l / name).mkdir()
            (self.v4l / name / "device").symlink_to(device / f"{port}:1.0")
            (self.v4l / name / "index").write_text(f"{index}\n")

    def unplug(self, port):
        for node in list(self.v4l.iterdir()):
            if self.port(port).resolve() in (node / "device").resolve().parents:
                shutil.rmtree(node)
        shutil.rmtree(self.port(port))


class Clock:
    """Time that only passes while the code under test sleeps."""
    def __init__(self, card):
        self.now = 0.0
        self.card = card

    def sleep(self, seconds):
        self.now += seconds
        self.card.tick()

    def __call__(self):
        return self.now


def restart(stick):
    clock = stick.clock
    return stick.restart(sleep=clock.sleep, clock=clock), clock.now


def bare_window(stick=None, proto=0):
    """A SettingsWindow without Tk: jobs run at once and their result is delivered."""
    window = object.__new__(S.SettingsWindow)
    window.tk = MagicMock()
    window.tk.call.return_value = "."
    window.stick, window.proto, window.restarting = stick, proto, False
    window.hidden_rows = {}
    window.message, window.setting_notes = MagicMock(), MagicMock()
    window.restart_button, window.restart_note = MagicMock(), MagicMock()
    window.streaming = False
    window.title = MagicMock()

    def run(fn, done=None, err=None, quiet=False):
        try:
            value = fn()
        except S.StickError as exc:
            err(exc) if err else window.message.set(f"Error: {exc}")
        else:
            done(value)
    window.run = run
    return window


class Protocol20Tests(unittest.TestCase):
    LATENCY = S.SETTINGS[0][2]

    def test_latency_has_three_values(self):
        for proto, value, low, extreme, text in ((20, 2, 1, 1, "extreme: low latency, every latency option on"),
                                                 (21, 2, 1, 1, "extreme: low latency, every latency option on"),
                                                 (21, 1, 1, 0, "low latency (can tear)"),
                                                 (20, 1, 1, 0, "low latency (can tear)"),
                                                 (20, 0, 0, 0, "tear-free (whole frames)"),
                                                 (19, 1, 1, 0, "low latency (can tear)")):
            with self.subTest(proto=proto, value=value):
                s = FakeCard(proto, saved={1: value}).stick().status()
                self.assertEqual((s["low_latency"], s["extreme"], s["cfg"][1], s["cfg"][1 | S.CFG_SAVED]), (low, extreme, value, value))
                self.assertEqual(dict(S.describe(s))["FRC mode"], text)
        # bit 1 of status page 4 d3 means nothing before protocol 20
        card = FakeCard(19)
        card.live[1] = 2
        self.assertEqual(card.stick().status()["extreme"], 0)

    def test_extreme_only_offered_to_firmware_that_has_it(self):
        self.assertEqual(list(S.offered(0x01, self.LATENCY, 20)), [2, 1, 0])
        self.assertEqual(list(S.offered(0x01, self.LATENCY, 19)), [1, 0])
        self.assertEqual(S.offered(0x02, {1: "On", 0: "Off"}, 4), {1: "On", 0: "Off"})
        for proto, value, live_at, saved_at, menu in ((20, 2, 0, 1, 3), (20, 1, 1, 2, 3), (20, 0, 2, 3, 3),
                                                      (19, 1, 0, 1, 2), (19, 0, 1, 2, 2)):
            with self.subTest(proto=proto, value=value):
                window = bare_window()
                live, saved = MagicMock(), MagicMock()
                window.setting_widgets = {1: (live, saved, self.LATENCY, 4, True)}
                window._show_settings(FakeCard(proto, saved={1: value}).stick().status())
                live.current.assert_called_once_with(live_at)
                saved.current.assert_called_once_with(saved_at)
                live.__setitem__.assert_called_once_with("values", list(self.LATENCY.values())[-menu:])
                self.assertEqual(len(saved.__setitem__.call_args.args[1]), menu + 1)

    def test_choosing_a_latency_writes_that_value(self):
        for proto, row, value in ((20, 0, 2), (20, 1, 1), (20, 2, 0), (19, 0, 1), (19, 1, 0)):
            with self.subTest(proto=proto, row=row):
                card = FakeCard(proto)
                stick = card.stick()
                window = bare_window(stick, stick.status()["proto"])
                live, saved = MagicMock(), MagicMock()
                window.setting_widgets = {1: (live, saved, self.LATENCY, 4, True)}
                live.current.return_value = row
                window._set_live(1)
                saved.current.return_value = row + 1
                window._set_saved(1)
                self.assertEqual(card.writes(), [(1, value), (1 | S.CFG_SAVED, value)])
                self.assertEqual((card.live[1], card.saved[1]), (value, value))
                saved.current.return_value = 0
                window._set_saved(1)
                self.assertNotIn(1, card.saved)
        # extreme read from the stick and shown again stays extreme: nothing writes it back as "on"
        card = FakeCard(20, saved={1: 2})
        stick = card.stick()
        for _ in range(3):
            self.assertEqual(stick.status()["cfg"][1], 2)
        self.assertEqual(card.writes(), [])

    def test_new_settings_are_never_written_to_older_firmware(self):
        card = FakeCard(19)
        stick = card.stick()
        stick.status()
        for key, value in ((0x0C, 1), (0x0C, 0), (0x0C | S.CFG_SAVED, 1), (0x0C | S.CFG_SAVED, 0xFF),
                           (0x01, 2), (0x01 | S.CFG_SAVED, 2)):
            with self.subTest(key=hex(key), value=value), self.assertRaisesRegex(S.StickError, "status protocol 19"):
                stick.config(key, value)
        self.assertEqual(card.writes(), [])
        self.assertEqual(stick.config(0x01, 1), 1)
        self.assertEqual(stick.config(S.CFG_RESET, 0), 1)
        card = FakeCard(20)
        stick = card.stick()
        stick.status()
        self.assertEqual([stick.config(0x0C, 1), stick.config(0x0C | S.CFG_SAVED, 1), stick.config(0x01, 2)], [1, 1, 2])
        self.assertEqual(S.needs_proto(0x0C, 1), 20)
        self.assertEqual(S.needs_proto(0x01 | S.CFG_SAVED, 2), 20)
        self.assertEqual(S.needs_proto(0x01, 1), 4)
        self.assertEqual(S.needs_proto(0x01 | S.CFG_SAVED, 0xFF), 4)

    def test_fast_usb_row_only_with_firmware_that_has_it(self):
        key = 0x0C
        _key, _label, choices, proto, live_ok = next(row for row in S.SETTINGS if row[0] == key)
        self.assertEqual((proto, live_ok), (20, True))
        self.assertIn(key, S.OPTIONAL_NOTES)
        for card_proto, shown in ((19, False), (16, False), (20, True)):
            with self.subTest(proto=card_proto):
                window = bare_window()
                window.setting_notes.get.return_value = "notes"
                name, live, saved = MagicMock(), MagicMock(), MagicMock()
                window.setting_widgets = {key: (live, saved, choices, proto, live_ok)}
                window.hidden_rows = {key: (name, live, saved)}
                window._show_settings(FakeCard(card_proto, saved={key: 1} if shown else None).stick().status())
                self.assertEqual(name.grid.called, shown)
                self.assertEqual(key in window.hidden_rows, not shown)
                live.configure.assert_called_once_with(state="readonly" if shown else "disabled")
                if shown:
                    live.current.assert_called_once_with(0)
                    saved.current.assert_called_once_with(1)
                    window.setting_notes.set.assert_called_once_with("notes\n" + S.OPTIONAL_NOTES[key])
                else:
                    live.set.assert_called_once_with(S.NOT_AVAILABLE)

    def test_fast_sdram_row_and_extreme_overrides(self):
        key = 0x09
        _key, label, choices, proto, live_ok = next(row for row in S.SETTINGS if row[0] == key)
        self.assertEqual((proto, live_ok, list(choices)), (16, True, [1, 0]))
        self.assertIn(key, S.OPTIONAL_NOTES)
        for card_proto, shown in ((15, False), (16, True), (20, True)):
            with self.subTest(proto=card_proto):
                window = bare_window()
                window.setting_notes.get.return_value = "notes"
                name, live, saved = MagicMock(), MagicMock(), MagicMock()
                window.setting_widgets = {key: (live, saved, choices, proto, live_ok)}
                window.hidden_rows = {key: (name, live, saved)}
                card = FakeCard(card_proto, saved={key: 1} if shown else None)
                stick = card.stick()
                window._show_settings(stick.status())
                self.assertEqual(name.grid.called, shown)
                live.configure.assert_called_once_with(state="readonly" if shown else "disabled")
                if shown:
                    saved.current.assert_called_once_with(1)
                    self.assertEqual([stick.config(key, 0), stick.config(key | S.CFG_SAVED, 1)], [0, 1])
                else:
                    with self.assertRaisesRegex(S.StickError, "status protocol 15"):
                        stick.config(key | S.CFG_SAVED, 1)
                    self.assertEqual(card.writes(), [])
        # extreme counts first-copy, fast SDRAM and fast USB as on: their rows say so, driven by the status
        self.assertEqual(S.EXTREME_OVERRIDES, (0x06, 0x09, 0x0C))
        labels = {k: text for k, text, *_ in S.SETTINGS}
        for latency, hint in ((2, True), (1, False), (0, False)):
            with self.subTest(latency=latency):
                window = bare_window()
                window.setting_names = {k: (MagicMock(), text) for k, text in labels.items()}
                window._show_overrides(FakeCard(20, saved={1: latency}).stick().status())
                for k, (name, text) in window.setting_names.items():
                    if k in S.EXTREME_OVERRIDES:
                        name.configure.assert_called_once_with(text=f"{text}\n({S.OVERRIDDEN})" if hint else text)
                    else:
                        name.configure.assert_not_called()
        self.assertIn("overridden", S.OVERRIDDEN)
        self.assertIn("extreme", S.OVERRIDDEN)

    def test_clocks_on_the_status_tab(self):
        untested, passed, failed = (" (not tested for 282 MHz: the fast SDRAM clock was off at boot)",
                                    " (passed the 282 MHz test at boot)", " (failed the 282 MHz test at boot, so never 282 MHz)")
        for proto, usb, sdram, text in ((20, 0, 1, "USB bus 250 MHz, SDRAM 210 MHz" + untested),
                                        (20, 1, 2 | 0xC0, "USB bus 320 MHz, SDRAM 282 MHz" + passed),
                                        (20, 0, 1 | 0x40, "USB bus 250 MHz, SDRAM 210 MHz" + failed),
                                        (21, 2, 4 | 0xC0, "USB bus 309 MHz, SDRAM 273 MHz" + passed),
                                        (21, 2, 4, "USB bus 309 MHz, SDRAM 273 MHz" + untested),  # 1440p60, both settings off
                                        (21, 0, 4 | 0x40, "USB bus 250 MHz, SDRAM 273 MHz" + failed),  # 50 Hz input
                                        (21, 1, 2 | 0xC0, "USB bus 320 MHz, SDRAM 282 MHz" + passed),
                                        (21, 0, 1, "USB bus 250 MHz, SDRAM 210 MHz" + untested),
                                        (21, 3, 5, "USB bus unknown (value 3), SDRAM unknown (value 5)" + untested),
                                        (20, 3, 3, "USB bus unknown (value 3), SDRAM unknown (value 3)" + untested),
                                        (19, 1, 0, "SDRAM 180 MHz" + untested), (16, 0, 2 | 0xC0, "SDRAM 282 MHz" + passed),
                                        (15, 1, 2, None)):
            with self.subTest(proto=proto, usb=usb, sdram=sdram):
                card = FakeCard(proto)
                card.usb_clock, card.sdram = usb, sdram
                s = card.stick().status()
                self.assertEqual("usb_clock" in s, proto >= 20)
                self.assertEqual("sdram_clock" in s, proto >= 16)
                self.assertEqual(dict(S.describe(s)).get("Clocks"), text)
        # an MS2130S has neither clock to choose (page 9 d3 = 3, d4 = 0) and neither setting: no Clocks row
        s = FakeCard(21, chip_s=True).stick().status()
        self.assertEqual((s["cfg"][0x09], s["cfg"][0x0C], "sdram_clock" in s, "usb_clock" in s), (None, None, False, False))
        self.assertNotIn("Clocks", dict(S.describe(s)))
        self.assertEqual((s["low_latency"], s["extreme"], S.restart_blocked(s)), (0, 0, ""))

    def test_timeouts_of_slow_requests(self):
        """A save may erase a flash sector, and the firmware reads the image before it answers a restart."""
        card = FakeCard(20)
        stick = card.stick()
        stick.status()
        stick.config(0x02, 1)
        stick.config(0x02 | S.CFG_SAVED, 1)
        stick.config(S.CFG_RESET, 0)
        restart(stick)
        self.assertEqual(card.timeouts, {bytes([S.OP_CONFIG, 0x02, 1, 1]): 300,
                                         bytes([S.OP_CONFIG, 0x02 | S.CFG_SAVED, 1, 1]): S.SAVE_TIMEOUT_MS,
                                         bytes([S.OP_CONFIG, S.CFG_RESET, 1, 0]): S.SAVE_TIMEOUT_MS,
                                         b"\xa4\x00LD": S.RELOAD_TIMEOUT_MS, b"\xa4\x01LD": S.RELOAD_TIMEOUT_MS})
        self.assertEqual((S.SAVE_TIMEOUT_MS, S.RELOAD_TIMEOUT_MS), (3000, 1000))

    def test_protocol_21_has_everything_of_20(self):
        card = FakeCard(21, saved={1: 2, 0x09: 1, 0x0C: 1})
        stick = card.stick()
        s = stick.status()
        self.assertEqual((s["proto"], s["extreme"], S.restart_blocked(s)), (21, 1, ""))
        self.assertEqual(list(S.offered(0x01, self.LATENCY, 21)), [2, 1, 0])
        self.assertEqual([stick.config(0x01, 2), stick.config(0x09 | S.CFG_SAVED, 0), stick.config(0x0C, 0)], [2, 0, 0])
        s, _seconds = restart(stick)
        self.assertEqual((card.reloads(), s["proto"], s["cfg"][0x09], s["cfg"][0x0C]), ([0, 1], 21, 0, 1))

    def test_restart(self):
        card = FakeCard(20, saved={1: 2})
        stick = card.stick()
        stick.config(0x01, 0)
        self.assertEqual(card.live[1], 0)
        s, seconds = restart(stick)
        self.assertEqual(card.reloads(), [0, 1])
        self.assertEqual([r[:4] for r in card.sent if r[0] == S.OP_RELOAD], [b"\xa4\x00LD", b"\xa4\x01LD"])
        self.assertEqual((s["proto"], s["extreme"], s["cfg"][1]), (20, 1, 2))  # read again: the boot default is live
        self.assertLess(seconds, 1)
        self.assertEqual(stick.device, "/dev/llmon-fake-card")

    def test_restart_not_asked_of_firmware_that_cannot(self):
        for name, card, why in (("protocol 18", FakeCard(18), "status protocol 18.*needs protocol 19.*Unplug and replug"),
                                ("protocol 4", FakeCard(4, build=0xFF), "status protocol 4"),
                                ("build without it", FakeCard(20, build=0x03), "build has no restart. Unplug and replug"),
                                ("MS2130S at 19", FakeCard(19, build=0x02), "build has no restart")):
            with self.subTest(name):
                with self.assertRaisesRegex(S.StickError, why):
                    restart(card.stick())
                self.assertEqual(card.reloads(), [])
                self.assertEqual(card.gone, 0)

    def test_restart_while_streaming(self):
        streaming = {"proto": 19, "build_flags": 0x04, "flags": 0x08 | 0x20 | 0x01}
        self.assertTrue(S.streaming(streaming))
        self.assertFalse(S.streaming(dict(streaming, flags=0x40 | 0x20 | 0x01)))  # audio alone isn't a capture
        self.assertEqual(S.restart_blocked(streaming), "")
        card = FakeCard(20, flags=0x29)
        s, _seconds = restart(card.stick())  # allowed: the capture reconnects as after a replug
        self.assertEqual((card.reloads(), s["proto"]), ([0, 1], 20))
        with patch.object(S, "RESTART_WHILE_STREAMING", False):  # the hard block, should hardware need it
            self.assertIn("streaming video. Close the viewer", S.restart_blocked(streaming))
            self.assertEqual(S.restart_blocked(dict(streaming, flags=0x21)), "")
            card = FakeCard(20, flags=0x29)
            with self.assertRaisesRegex(S.StickError, "streaming video"):
                restart(card.stick())
            self.assertEqual(card.reloads(), [])

    def test_restart_refused_by_the_firmware(self):
        for code, why in ((1, "build has no restart"), (2, "didn't accept the request"), (3, "holds no firmware image"),
                          (4, "lacks the hand-over code.*Unplug and replug the card to start it"),
                          (5, "chip isn't in the state"), (9, r"refused \(code 9\)")):
            with self.subTest(code=code):
                card = FakeCard(19, refuse=(code, 0))
                with self.assertRaisesRegex(S.StickError, why + ".*Nothing was restarted"):
                    restart(card.stick())
                self.assertEqual(card.reloads(), [0])  # go = 1 is never sent after a refused check
                self.assertEqual(card.gone, 0)
        card = FakeCard(19, refuse=(0, 5))              # the state changed between the check and the start
        with self.assertRaisesRegex(S.StickError, "chip isn't in the state.*Nothing was restarted"):
            restart(card.stick())
        self.assertEqual(card.reloads(), [0, 1])
        # an MS2130S answers 5 for the first seconds after a start: wait, not replug
        with tempfile.TemporaryDirectory() as temp, patch.object(S, "SYSFS_V4L", Path(temp) / "video4linux"):
            FakeSysfs(temp).plug("3-2", ("345f", "2132"), ("video0",))
            card = FakeCard(21, chip_s=True, refuse=(5, 0))
            stick = card.stick("/dev/video0")
            with self.assertRaisesRegex(S.StickError, "hasn't finished its own start.*try again. Nothing was restarted") as raised:
                restart(stick)
            self.assertNotIn("replug", str(raised.exception))
            self.assertEqual(card.reloads(), [0])
        card = FakeCard(19)
        card.request = lambda req, answer=card.request: bytes(8) if req[0] == S.OP_RELOAD else answer(req)
        with self.assertRaisesRegex(S.StickError, "bad answer.*Nothing was restarted"):
            restart(card.stick())

    def test_restart_that_does_not_happen_or_does_not_return(self):
        card = FakeCard(20, away=0)  # agrees, but keeps answering
        with self.assertRaisesRegex(S.StickError, "did not restart"):
            restart(card.stick())
        card = FakeCard(20, back=False)
        clock = Clock(card)
        with self.assertRaisesRegex(S.StickError, "did not come back within 10 s. Unplug and replug it"):
            card.stick().restart(sleep=clock.sleep, clock=clock)
        self.assertAlmostEqual(clock.now, 10.1, delta=0.15)
        card = FakeCard(20, away=60)  # silent, then off USB, for 6 s
        s, seconds = restart(card.stick())
        self.assertEqual(s["proto"], 20)
        self.assertAlmostEqual(seconds, 6.0, delta=0.15)

    def test_restart_windows_tracks_the_selected_capture_link(self):
        link = r"\\?\usb#vid_345f&pid_2132&mi_00#7&abc&0&0000#{guid}\global"
        instance = r"usb\vid_345f&pid_2132&mi_00\7&abc&0&0000"
        card = FakeCard(21, chip_s=True)
        stick = card.stick(link)
        with patch("ctypes.windll", create=True) as dlls:
            locate = dlls.cfgmgr32.CM_Locate_DevNodeW
            locate.side_effect = lambda node, name, flags: 0x0D if card.gone else 0
            status, _seconds = restart(stick)
            self.assertEqual((status["proto"], stick.device), (21, link))
            self.assertTrue(all(call.args[1:] == (instance, 0) for call in locate.call_args_list))
            card.refuse = (5, 0)
            with self.assertRaisesRegex(S.StickError, "try again"):
                restart(stick)
            locate.side_effect = [0, 0x33]  # an unrelated lookup failure cannot confirm a restart
            card.refuse = (0, 0)
            with self.assertRaisesRegex(S.StickError, "Config Manager error"):
                restart(stick)

    def test_restart_busy_hid_is_not_a_disconnect(self):
        with tempfile.TemporaryDirectory() as temp, patch.object(S, "SYSFS_V4L", Path(temp) / "video4linux"):
            sysfs = FakeSysfs(temp)
            sysfs.plug("3-2", ("345f", "2131"), ("video0",))
            card = FakeCard(away=0)
            stick = card.stick("/dev/video0")

            def busy_once(reqs):
                if card.reloads() == [0, 1]:
                    stick.xfer = card.xfer
                    raise S.StickError("HID interface busy")
                return card.xfer(reqs)

            stick.xfer = busy_once
            with self.assertRaisesRegex(S.StickError, "did not restart"):
                restart(stick)

    def test_restart_reconnects_between_polls(self):
        with tempfile.TemporaryDirectory() as temp, patch.object(S, "SYSFS_V4L", Path(temp) / "video4linux"):
            sysfs = FakeSysfs(temp)
            sysfs.plug("3-2", ("345f", "2131"), ("video0",))
            card = FakeCard(away=1)
            stick = card.stick("/dev/video0")
            card.on_away = lambda left: sysfs.unplug("3-2")
            card.on_boot = lambda: sysfs.plug("3-2", ("345f", "2131"), ("video0",))
            status, _seconds = restart(stick)
            self.assertEqual((status["proto"], stick.device), (20, "/dev/video0"))

    def test_restart_never_uses_a_reassigned_node(self):
        for returns in (True, False):
            with self.subTest(returns=returns), tempfile.TemporaryDirectory() as temp, \
                    patch.object(S, "SYSFS_V4L", Path(temp) / "video4linux"):
                sysfs = FakeSysfs(temp)
                ids = ("345f", "2131")
                sysfs.plug("3-2", ids, ("video0",))
                card, other = FakeCard(21, back=returns), FakeCard(20)
                stick = S.Stick("viewer", "/dev/video0")
                clock = Clock(card)

                def move(left):
                    if sysfs.port("3-2").exists():
                        sysfs.unplug("3-2")
                    elif not sysfs.port("3-1").exists():
                        sysfs.plug("3-1", ids, ("video0",))

                def send(args, input, **kwargs):
                    port = S.usb_port(args[-1])
                    if port is None:
                        return subprocess.CompletedProcess(args, 1, "ERR device gone\n")
                    target = card if port == sysfs.port("3-2") else other
                    replies = target.xfer([bytes.fromhex(line.split()[1]) for line in input.splitlines()])
                    return subprocess.CompletedProcess(args, 0, "".join(f"OK {r.hex()}\n" for r in replies))

                card.on_away = move
                card.on_boot = lambda: sysfs.plug("3-2", ids, ("video2",))
                with patch.object(subprocess, "run", side_effect=send), patch.object(subprocess, "Popen") as popen:
                    if returns:
                        status = stick.restart(sleep=clock.sleep, clock=clock)
                        self.assertEqual((status["proto"], stick.device), (21, "/dev/video2"))
                        stick.config(1 | S.CFG_SAVED, 1)
                        self.assertEqual(card.saved[1], 1)
                    else:
                        with self.assertRaisesRegex(S.StickError, "did not come back"):
                            stick.restart(sleep=clock.sleep, clock=clock)
                        # Background refreshes and queued writes must stay off the other card, too.
                        with self.assertRaises(S.StickError):
                            stick.status()
                        with self.assertRaises(S.StickError):
                            stick.config(1 | S.CFG_SAVED, 1)
                        with self.assertRaises(S.StickError):
                            stick.edid_apply(bytes(256), True)
                        popen.assert_not_called()
                    self.assertEqual(other.sent, [])

    def test_restart_follows_the_card_to_a_new_video_node(self):
        with tempfile.TemporaryDirectory() as temp, patch.object(S, "SYSFS_V4L", Path(temp) / "video4linux"):
            sysfs = FakeSysfs(temp)
            sysfs.plug("3-2", ("345f", "2131"), ("video0", "video1"))
            sysfs.plug("3-1", ("345f", "2130"), ("video4",))
            port = sysfs.port("3-2").resolve()
            self.assertEqual(S.usb_port("/dev/video0"), port)
            self.assertEqual(S.usb_port("/dev/video1", sysfs.v4l), port)
            self.assertIsNone(S.usb_port("/dev/video9"))
            self.assertEqual(S.usb_id(port), ("345f", "2131"))
            self.assertIsNone(S.usb_id(None))
            self.assertEqual(S.video_node(port), "/dev/video0")
            self.assertEqual(S.video_node(sysfs.port("3-1").resolve()), "/dev/video4")
            self.assertIsNone(S.video_node(None))
            card = FakeCard(20)
            stick = card.stick("/dev/video0")
            card.on_away = lambda left: left == 3 and sysfs.unplug("3-2")
            card.on_boot = lambda: sysfs.plug("3-2", ("345f", "2131"), ("video2", "video3"))  # the old numbers were still held
            s, _seconds = restart(stick)
            self.assertEqual((stick.device, s["proto"]), ("/dev/video2", 20))

    @unittest.skipUnless(sys.platform.startswith("linux"), "Linux root hub and /proc file descriptors")
    def test_restart_keeps_the_usb_controller_awake(self):
        """The root hub of the card's bus is open from before the request until the card is back."""
        with tempfile.TemporaryDirectory() as temp, patch.object(S, "SYSFS_V4L", Path(temp) / "video4linux"), \
                patch.object(S, "USBFS", Path(temp) / "usbfs"):
            sysfs = FakeSysfs(temp)
            sysfs.plug("3-2", ("345f", "2131"), ("video0",))
            hub = Path(temp) / "usbfs" / "003" / "001"
            hub.parent.mkdir(parents=True)
            hub.write_bytes(b"")
            held = lambda: sum(os.path.realpath(f"/proc/self/fd/{fd}") == str(hub.resolve())
                               for fd in map(int, os.listdir("/proc/self/fd")) if os.path.exists(f"/proc/self/fd/{fd}"))
            card = FakeCard(20)
            stick = card.stick("/dev/video0")
            seen = []

            def leave(left):
                seen.append(held())
                if left == 3:
                    sysfs.unplug("3-2")

            def back():
                seen.append(held())
                sysfs.plug("3-2", ("345f", "2131"), ("video0",))

            card.on_away, card.on_boot = leave, back
            self.assertEqual(held(), 0)
            restart(stick)
            self.assertTrue(seen and all(n == 1 for n in seen), seen)
            self.assertEqual(held(), 0)
            # also closed when the restart fails, and no hub to open is no error
            card.refuse = (5, 0)
            with self.assertRaises(S.StickError):
                restart(stick)
            self.assertEqual(held(), 0)
            hub.unlink()
            card.refuse = (0, 0)
            restart(stick)
            self.assertIsNone(S.host_awake(None))

    def test_restart_into_the_rom_loader(self):
        """A card whose loader doesn't accept the image comes back as 534d:2130 on the same port
        (an MS2130S as 345f:0001)."""
        def card_on(temp, product="2131", **options):
            sysfs = FakeSysfs(temp)
            sysfs.plug("3-2", ("345f", product), ("video0", "video1"))
            card = FakeCard(20, **options)
            stick = card.stick("/dev/video0")
            return sysfs, card, stick

        def scenario(name):
            return self.subTest(name), tempfile.TemporaryDirectory()
        rom, rom_s = ("534d", "2130"), ("345f", "0001")
        for product, loader, option in (("2131", rom, "-b ms2131 IMAGE;"), ("2130", rom, "-b ms2130 IMAGE;"),
                                        ("2132", rom_s, "-b ms2130s IMAGE;"), ("2133", rom_s, "-b ms2131s IMAGE;"),
                                        ("2199", rom, "-b ms2130 IMAGE or -b ms2131 IMAGE, whichever chip")):
            sub, tmp = scenario(f"loader on the card's port, card was 345f:{product}")
            with sub, tmp as temp, patch.object(S, "SYSFS_V4L", Path(temp) / "video4linux"):
                sysfs, card, stick = card_on(temp, product, back=False)

                def as_loader(left, sysfs=sysfs, loader=loader, seen=[]):
                    if not seen:
                        seen.append(sysfs.unplug("3-2"))
                        sysfs.plug("3-2", loader)
                card.on_away = as_loader
                clock = Clock(card)
                with self.assertRaisesRegex(S.StickError, f"recovery mode.*{':'.join(loader)}.*loader did not accept.*"
                                            "open-ms2130-flash " + option) as raised:
                    stick.restart(sleep=clock.sleep, clock=clock)
                self.assertNotIn("Unplug", str(raised.exception))
                self.assertLess(clock.now, 1)  # said at once, not after the 10 s
        sub, tmp = scenario("the other chip's loader ID on the card's port isn't its loader")
        with sub, tmp as temp, patch.object(S, "SYSFS_V4L", Path(temp) / "video4linux"):
            sysfs, card, stick = card_on(temp, "2131", back=False)
            card.on_away = lambda left: sysfs.port("3-2").exists() and (sysfs.unplug("3-2"), sysfs.plug("3-2", rom_s))
            with self.assertRaisesRegex(S.StickError, "did not come back within 10 s"):
                restart(stick)
        sub, tmp = scenario("a loader on another port is another card: nothing of ours back in 10 s")
        with sub, tmp as temp, patch.object(S, "SYSFS_V4L", Path(temp) / "video4linux"):
            sysfs, card, stick = card_on(temp, back=False)
            sysfs.plug("3-1", ("534d", "2130"))
            card.on_away = lambda left: sysfs.port("3-2").exists() and sysfs.unplug("3-2")
            clock = Clock(card)
            with self.assertRaisesRegex(S.StickError, "did not come back within 10 s. Unplug and replug it"):
                stick.restart(sleep=clock.sleep, clock=clock)
            self.assertAlmostEqual(clock.now, 10.1, delta=0.15)
        sub, tmp = scenario("a loader on another port, and the card back normally")
        with sub, tmp as temp, patch.object(S, "SYSFS_V4L", Path(temp) / "video4linux"):
            sysfs, card, stick = card_on(temp, away=12)
            sysfs.plug("3-1", ("534d", "2130"))
            card.on_away = lambda left: sysfs.port("3-2").exists() and sysfs.unplug("3-2")
            card.on_boot = lambda: sysfs.plug("3-2", ("345f", "2131"), ("video0", "video1"))
            s, seconds = restart(stick)
            self.assertEqual((s["proto"], stick.device), (20, "/dev/video0"))
            self.assertAlmostEqual(seconds, 1.2, delta=0.15)

    def test_restart_button(self):
        for name, s, state, note in (
                ("can", {"proto": 20, "build_flags": 0x06, "flags": 0x21}, "normal", "without a replug"),
                ("old", {"proto": 18, "build_flags": 0x06, "flags": 0x21}, "disabled", "This firmware (status protocol 18)"),
                ("no bit", {"proto": 20, "build_flags": 0x02, "flags": 0x21}, "disabled", "This firmware build has no restart"),
                ("streaming", {"proto": 20, "build_flags": 0x06, "flags": 0x29}, "normal", "Interrupts the running capture")):
            with self.subTest(name):
                window = bare_window()
                window._show_restart(s)
                window.restart_button.configure.assert_called_once_with(state=state)
                self.assertIn(note, window.restart_note.set.call_args.args[0])
                self.assertEqual(window.streaming, name == "streaming")
                self.assertEqual("Interrupts" in window.restart_note.set.call_args.args[0], name == "streaming")
        with patch.object(S, "RESTART_WHILE_STREAMING", False):
            window = bare_window()
            window._show_restart({"proto": 20, "build_flags": 0x06, "flags": 0x29})
            window.restart_button.configure.assert_called_once_with(state="disabled")
            self.assertIn("The card is streaming video", window.restart_note.set.call_args.args[0])
        window = bare_window()
        window.restarting = True
        window._show_restart({"proto": 20, "build_flags": 0x06, "flags": 0x21})
        window.restart_button.configure.assert_called_once_with(state="disabled")

    def test_restart_from_the_window(self):
        def window_for(card):
            stick = card.stick()
            clock = Clock(card)
            stick.restart = lambda restart=stick.restart: restart(sleep=clock.sleep, clock=clock)
            window = bare_window(stick, card.proto)
            window._got_status = MagicMock()
            return window
        card = FakeCard(20)
        window = window_for(card)
        with patch.object(S.messagebox, "askyesno", return_value=False) as ask:
            window._restart()
        self.assertEqual(card.sent, [])
        self.assertNotIn("capture", ask.call_args.args[1])
        window.streaming = True  # as the last status said
        with patch.object(S.messagebox, "askyesno", return_value=False) as ask:
            window._restart()
        self.assertRegex(ask.call_args.args[1], "running capture .*viewer, OBS.* interrupted for a couple of seconds.*reconnect")
        self.assertEqual(card.sent, [])
        window.streaming = False
        with patch.object(S.messagebox, "askyesno", return_value=True):
            window._restart()
        self.assertEqual(card.reloads(), [0, 1])
        self.assertEqual(window._got_status.call_args.args[0]["proto"], 20)
        self.assertIn("The card restarted", window.message.set.call_args.args[0])
        self.assertFalse(window.restarting)
        for card, why in ((FakeCard(20, refuse=(4, 0)), "Restart failed: the image in the flash can't be started this way"),
                          (FakeCard(20, back=False), "Restart failed: the card did not come back within 10 s. Unplug and replug it")):
            with self.subTest(why), patch.object(S.messagebox, "askyesno", return_value=True):
                window = window_for(card)
                window._restart()
                self.assertIn(why, window.message.set.call_args.args[0])
                window._got_status.assert_not_called()
                self.assertFalse(window.restarting)


class Protocol22Tests(unittest.TestCase):
    ASPECT = next(choices for key, _label, choices, *_ in S.SETTINGS if key == 0x02)

    def test_native_only_where_the_card_has_it(self):
        for proto, chip_s, has in ((22, False, True), (21, False, False), (22, True, False)):
            with self.subTest(proto=proto, chip_s=chip_s):
                card = FakeCard(proto, chip_s=chip_s)
                stick = card.stick()
                s = stick.status()
                self.assertEqual((s["chip_s"], stick.chip_s), (chip_s, chip_s))
                self.assertEqual(list(S.offered(0x02, self.ASPECT, proto, chip_s)), [1, 2, 0] if has else [1, 0])
                for key in (0x02, 0x02 | S.CFG_SAVED):
                    if has:
                        self.assertEqual(stick.config(key, 2), 2)
                    else:
                        with self.assertRaises(S.StickError):
                            stick.config(key, 2)
                self.assertEqual(card.writes(), [(0x02, 2), (0x82, 2)] if has else [])
                window = bare_window(stick, proto)
                window.chip_s = chip_s
                live, saved = MagicMock(), MagicMock()
                window.setting_widgets = {2: (live, saved, self.ASPECT, 5, True)}
                live.current.return_value = saved.current.return_value = 2 if has else 1  # stretch / its row
                window._set_live(2)
                self.assertEqual(card.live[2], 0)

    def test_picture_and_link_rows(self):
        card = FakeCard(22, flags=0x01 | 0x08 | 0x20 | 0x80)
        card.pages = {17: [0, 0, 5, 0, 0xFF, 0x7F], 18: [0x80, 2, 0xE0, 1, 3, 2], 14: [0, 0, 0, 1],
                      2: [0x00, 0x77, 0x01, 0], 3: [1, 1]}
        rows = dict(S.describe(card.stick().status()))
        self.assertEqual(rows["Picture"], "640×480, top left in the frame, 1:1 (pixel-exact)")
        self.assertTrue(rows["UVC output"].endswith(", native"), rows["UVC output"])
        self.assertIn("ch0 0, ch1 5, ch2 32767+", rows["HDMI link"])
        self.assertEqual(rows["HDMI audio"], "96000 Hz (resampled to 48 kHz), audio FIFO stuck")
        card.proto = 17
        rows = dict(S.describe(card.stick().status()))
        self.assertIn("unsupported: this firmware only takes ≤ 48 kHz", rows["HDMI audio"])
        self.assertNotIn("Picture", rows)
        self.assertIsNone(S.link_text([0xFFFF] * 3))
        self.assertEqual(S.link_text([0] * 3), "no errors since the last link setup")
        card.proto = 22
        card.pages = {15: [3, 4], 1: [0, 0, 0, 0, 0x00, 0x63]}
        rows = dict(S.describe(card.stick().status()))
        self.assertIn("148.50 MHz clock but no picture", rows["HDMI input"])

    def test_s_board_status(self):
        card = FakeCard(22, chip_s=True, flags=0x08 | 0x20)
        for fmt, size, text in ((2, 16, "MJPEG 3840×2160"), (3, 18, "NV12 2560×1080"), (4, 20, "RGB24 1280×800")):
            card.pages = {3: [fmt, size, 0x0A, 0x8B, 2, 0]}
            rows = dict(S.describe(card.stick().status()))
            self.assertIn(text + " @ 60.00 fps", rows["UVC output"])
            self.assertNotIn("FRC mode", rows)
            self.assertNotIn("Picture", rows)

    def test_1080p120_edid(self):
        self.assertNotIn("1080p120", E.EdidConfig().modes)
        e = E.build(E.PRESETS["1080p120 (consoles with a 120 Hz option)"])
        cfg, _notes, exact = E.parse(e)
        self.assertTrue(exact)
        self.assertEqual((cfg.preferred, cfg.modes), ("1080p60", {"640x480", "720p60", "1080p60", "1080p120"}))


if __name__ == "__main__":
    unittest.main()
