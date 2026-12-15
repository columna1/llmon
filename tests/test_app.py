import json
import os
from pathlib import Path
import shlex
import socket
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
import kvm_agent
BIN = ROOT / "build" / ("llmon.exe" if os.name == "nt" else "llmon")
ENV = dict(os.environ, SDL_VIDEODRIVER="dummy", SDL_AUDIODRIVER="dummy")


class AppTests(unittest.TestCase):
    def run_app(self, *args):
        return subprocess.run([str(BIN), *args], env=ENV, capture_output=True, text=True, timeout=15)

    def test_demo_presents_frames(self):
        p = self.run_app("--demo", "--frames", "65")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertIn("Presented 65 frames", p.stderr)
        self.assertIn("DEMO", p.stderr)

    def test_probe_is_json(self):
        p = self.run_app("--probe")
        self.assertEqual(p.returncode, 0, p.stderr)
        data = json.loads(p.stdout)
        self.assertIsInstance(data["devices"], list)
        self.assertIsInstance(data["audio_devices"], list)
        self.assertIsInstance(data["audio_output_devices"], list)
        self.assertIsInstance(data["serial_devices"], list)

    def test_missing_device_explained(self):
        p = self.run_app("--device", "/dev/llmon-missing-device")
        self.assertEqual(p.returncode, 1)
        self.assertIn("Cannot open", p.stderr)

    def test_invalid_options(self):
        for args in [("--unknown",), ("--mode",), ("--frames", "-1"), ("--mode", "1junk"), ("--volume", "101"), ("--volume", "-1"), ("--audio-device",), ("--audio-output",), ("--kvm",)]:
            with self.subTest(args=args):
                self.assertEqual(self.run_app(*args).returncode, 1)

    def test_kvm_agent_packet_decoding_and_udp_viewer(self):
        self.assertEqual(kvm_agent.decode_packet(b"LK\x01\x01\x00\x04\x01\x00\x00\x00"), ("key", 4, True))
        self.assertEqual(kvm_agent.decode_packet(struct.pack("!2sBBhhbb", b"LK", 1, 2, -12, 34, -1, 2)), ("mouse_rel", -12, 34, -1, 2))
        self.assertEqual(kvm_agent.decode_packet(b"LK\x01\x03\x01\x01\x00\x00\x00\x00"), ("mouse_btn", 1, True))
        self.assertEqual(kvm_agent.decode_packet(struct.pack("!2sBBHHHH", b"LK", 1, 4, 32768, 16384, 0, 0)[:10]), ("mouse_abs", 32768, 16384))
        self.assertEqual(kvm_agent.decode_packet(b"LK\x01\x05\x00\x00\x00\x00\x00\x00"), ("release_all",))
        self.assertIsNone(kvm_agent.decode_packet(b"bad"))
        self.assertIn(4, kvm_agent.HID_TO_LINUX)
        self.assertIn(4, kvm_agent.HID_TO_WIN_SCAN)
        # End-to-end: viewer connects to a local UDP listener and sends release_all on clean exit.
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.bind(("127.0.0.1", 0))
        sock.settimeout(2.0)
        port = sock.getsockname()[1]
        try:
            p = self.run_app("--demo", "--frames", "5", "--kvm", f"udp://127.0.0.1:{port}")
            self.assertEqual(p.returncode, 0, p.stderr)
            self.assertIn(f"KVM: udp://127.0.0.1:{port}", p.stderr)
            data, _ = sock.recvfrom(64)
            self.assertEqual(kvm_agent.decode_packet(data), ("release_all",))
        finally:
            sock.close()

    def test_live_audio_controls(self):
        p = subprocess.run([str(BIN), "--demo", "--frames", "10", "--control-stdin", "--volume", "30"],
                           input="volume 15\nmute 1\nvolume 40\nmute 0\n", env=ENV, capture_output=True, text=True, timeout=15)
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertIn("LLMON_AUDIO 30 0", p.stderr)
        self.assertIn("LLMON_AUDIO 15 1", p.stderr)
        self.assertIn("LLMON_AUDIO 40 0", p.stderr)

    def test_dummy_audio_callbacks_and_failure_fallback(self):
        probe = json.loads(self.run_app("--probe").stdout)
        self.assertTrue(probe["audio_devices"])
        self.assertTrue(probe["audio_output_devices"])
        p = self.run_app("--demo", "--frames", "20", "--audio-device", probe["audio_devices"][0], "--audio-output", probe["audio_output_devices"][0])
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertIn("48000 Hz stereo", p.stderr)
        self.assertIn(f"-> {probe['audio_output_devices'][0]}", p.stderr)
        p = self.run_app("--demo", "--frames", "2", "--audio-device", "llmon-missing-input")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertIn("Audio unavailable:", p.stderr)
        self.assertIn("Presented 2 frames", p.stderr)

    def test_raw_and_mjpeg_rendering(self):
        flags = shlex.split(subprocess.check_output(
            ["pkg-config", "--cflags", "--libs", "sdl2", "libavcodec", "libavutil", "libswscale"], text=True))
        with tempfile.TemporaryDirectory() as temp:
            binary, jpeg = Path(temp) / "render-test", Path(temp) / "red.jpg"
            subprocess.run(["c++", "-std=c++17", "-O1", "-Wall", "-Wextra", str(ROOT / "tests/render.cpp"), "-o", str(binary), *flags], check=True, timeout=60)
            for pixel_format in ("yuvj420p", "yuvj422p"):
                with self.subTest(pixel_format=pixel_format):
                    subprocess.run(["ffmpeg", "-v", "error", "-y", "-f", "lavfi", "-i", "color=c=red:s=64x48", "-frames:v", "1", "-pix_fmt", pixel_format, "-threads", "1", str(jpeg)], check=True, timeout=15)
                    p = subprocess.run([str(binary), str(jpeg)], env=ENV, capture_output=True, text=True, timeout=15)
                    self.assertEqual(p.returncode, 0, p.stderr)


if __name__ == "__main__":
    unittest.main()
