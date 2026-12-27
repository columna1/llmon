"""open-ms2130 launcher support: EDID model, USB 2.0 warning, HID passthrough errors."""
import json
import os
from pathlib import Path
import random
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

BIN = ROOT / "build" / "llmon"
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


if __name__ == "__main__":
    unittest.main()
