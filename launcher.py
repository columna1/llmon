#!/usr/bin/env python3
"""Desktop launcher for the native LLMon viewer (no frames pass through Python)."""
import json
import os
import pathlib
import queue
import subprocess
import sys
import threading
import tkinter as tk
from tkinter import ttk

ROOT = pathlib.Path(__file__).resolve().parent
WINDOWS = os.name == "nt"
BINARY = ROOT / "build" / ("llmon.exe" if WINDOWS else "llmon")
# Keep console windows from flashing up for the viewer and its helpers under pythonw on Windows.
NO_WINDOW = {"creationflags": subprocess.CREATE_NO_WINDOW} if WINDOWS else {}
UI_FONT = "Segoe UI" if WINDOWS else "Sans"


def device_label(device, devices):
    """Combobox text: name and /dev node on Linux; on Windows the path is a long symbolic link,
    so the name alone, numbered when several devices share it."""
    if not device["path"].startswith("\\\\?\\"):
        return f'{device["name"]}  ·  {device["path"]}'
    same = [d for d in devices if d["name"] == device["name"]]
    return device["name"] if len(same) < 2 else f'{device["name"]}  ·  #{same.index(device) + 1}'


def link_warning(device):
    """Warning text when the device sits on a USB 2.0 link, else ""."""
    mbps = device.get("usb_speed_mbps", -1)
    if not 0 < mbps < 5000:
        return ""
    fw = ("open-ms2130 offers YUY2 only up to 640×480 there; 1080p/720p use MJPEG."
          if device.get("open_ms2130") else "Uncompressed 1080p/720p won't fit, so MJPEG or low frame rates are used.")
    return (f"⚠ USB 2.0 link ({mbps} Mbps): {fw} Plug the card into a USB 3 port (often blue) "
            "with a USB 3 cable and hub for full-rate uncompressed video.")


class ControlPipe:
    """Writes the viewer's control commands from a background thread, so a stalled viewer can
    never block Tk (Windows pipes can't be made nonblocking). Only the newest command batch is
    kept; each one carries the full volume and mute state."""

    def __init__(self, stream):
        self.stream = stream
        self.cond = threading.Condition()
        self.pending = None
        self.closed = False
        threading.Thread(target=self.run, daemon=True).start()

    def send(self, text):
        with self.cond:
            # Never let a later volume update replace a pending quit.
            if self.pending is None or "quit" not in self.pending:
                self.pending = text
            self.cond.notify()

    def close(self):
        with self.cond:
            self.closed = True
            self.cond.notify()

    def run(self):
        while True:
            with self.cond:
                while self.pending is None and not self.closed:
                    self.cond.wait()
                if self.pending is None:
                    break
                text, self.pending = self.pending, None
            try:
                self.stream.write(text)
                self.stream.flush()
            except (OSError, ValueError):
                break
        try:
            self.stream.close()
        except (OSError, ValueError):
            pass


class Launcher:
    def __init__(self, root):
        self.root = root
        self.devices = []
        self.probe_log = []
        self.process = None
        self.control = None
        self.messages = queue.Queue()
        self.scan_id = 0
        self.closing = False
        self.updating_audio = False
        self.audio_pending = False
        root.title("LLMon · USB capture viewer & KVM")
        # No taller than the screen: on a 1366x768 laptop the two buttons at the bottom were off screen
        height = min(900, root.winfo_screenheight() - 80)
        short = height < 880
        root.geometry(f"710x{height}")
        root.minsize(650, min(880, height))
        root.configure(bg="#11151c")
        style = ttk.Style()
        style.theme_use("clam")
        style.configure("TFrame", background="#11151c")
        style.configure("TLabel", background="#11151c", foreground="#e9eef7", font=(UI_FONT, 11))
        style.configure("Title.TLabel", font=(UI_FONT, 26, "bold"))
        style.configure("Muted.TLabel", foreground="#a1adbe", font=(UI_FONT, 10))
        style.configure("Warn.TLabel", foreground="#ffc46b", font=(UI_FONT, 10))
        style.configure("TNotebook", background="#11151c", borderwidth=0)
        style.configure("TNotebook.Tab", padding=(14, 6))
        style.configure("TCheckbutton", background="#11151c", foreground="#e9eef7")
        style.map("TCheckbutton", background=[("active", "#11151c")])
        style.configure("TButton", padding=(14, 10), font=(UI_FONT, 11))
        style.configure("Go.TButton", background="#91efbd", foreground="#10251b", font=(UI_FONT, 12, "bold"))
        style.map("Go.TButton", background=[("active", "#b7ffd6")])
        panel = ttk.Frame(root, padding=(28, 10) if short else 28)
        panel.pack(fill="both", expand=True)
        # Packed first, so that the buttons keep their place when the window is short and the rest is cut instead
        foot = ttk.Frame(panel)
        foot.pack(side="bottom", fill="x")
        if not short:
            ttk.Label(panel, text="LLMon", style="Title.TLabel").pack(anchor="w")
        ttk.Label(panel, text="A direct line from your capture card to your screen.", style="Muted.TLabel").pack(
            anchor="w", pady=(3, 8 if short else 24))
        row = ttk.Frame(panel)
        row.pack(fill="x")
        ttk.Label(row, text="CAPTURE DEVICE", style="Muted.TLabel").pack(side="left")
        self.refresh = ttk.Button(row, text="Refresh", command=self.scan)
        self.refresh.pack(side="right")
        self.fw_settings = ttk.Button(row, text="open-ms2130 settings…", command=self.open_settings, state="disabled")
        self.fw_settings.pack(side="right", padx=8)
        self.settings_window = None
        self.device = ttk.Combobox(panel, state="readonly", font=(UI_FONT, 11))
        self.device.pack(fill="x", pady=(8, 16))
        self.link_warning = tk.StringVar(value="")
        # Packed below the device list only while there is a warning
        self.link_warning_label = ttk.Label(panel, textvariable=self.link_warning, style="Warn.TLabel", wraplength=640)
        self.device.bind("<<ComboboxSelected>>", self.select_device)
        ttk.Label(panel, text="VIDEO MODE", style="Muted.TLabel").pack(anchor="w")
        self.mode = ttk.Combobox(panel, state="readonly", font=(UI_FONT, 11))
        self.mode.pack(fill="x", pady=(8, 15))
        ttk.Label(panel, text="CAPTURE AUDIO", style="Muted.TLabel").pack(anchor="w")
        self.audio = ttk.Combobox(panel, state="readonly", font=(UI_FONT, 11), values=["Automatic · match capture card", "Off"])
        self.audio.current(0)
        self.audio.pack(fill="x", pady=(8, 12))
        ttk.Label(panel, text="AUDIO OUTPUT", style="Muted.TLabel").pack(anchor="w")
        self.audio_output = ttk.Combobox(panel, state="readonly", font=(UI_FONT, 11), values=["System default"])
        self.audio_output.current(0)
        self.audio_output.pack(fill="x", pady=(8, 12))
        volume_row = ttk.Frame(panel)
        volume_row.pack(fill="x", pady=(0, 16))
        self.volume = tk.DoubleVar(value=70)
        self.volume_label = tk.StringVar(value="Volume 70%")
        self.muted = tk.BooleanVar(value=False)
        ttk.Label(volume_row, textvariable=self.volume_label, width=13).pack(side="left")
        ttk.Scale(volume_row, from_=0, to=100, variable=self.volume, command=self.volume_changed).pack(side="left", fill="x", expand=True, padx=10)
        ttk.Checkbutton(volume_row, text="Mute", variable=self.muted, command=self.audio_changed).pack(side="right")
        self.fullscreen = tk.BooleanVar(value=False)
        ttk.Checkbutton(panel, text="Open fullscreen", variable=self.fullscreen).pack(anchor="w")
        ttk.Label(panel, text="KVM INPUT PASSTHROUGH (UDP host or serial HID)", style="Muted.TLabel").pack(anchor="w", pady=(14, 0))
        self.kvm = ttk.Combobox(panel, state="normal", font=(UI_FONT, 11), values=["Off"])
        self.kvm.set("Off")
        self.kvm.pack(fill="x", pady=(6, 8))
        self.kvm_abs = tk.BooleanVar(value=False)
        ttk.Checkbutton(panel, text="Absolute mouse (desktop/VNC mode; leave unchecked for 3D games)", variable=self.kvm_abs).pack(anchor="w")
        ttk.Label(panel, text="Latest frame only  ·  VSync off  ·  Small audio buffer", style="Muted.TLabel").pack(anchor="w", pady=(14, 4))
        ttk.Label(panel, text="F: fullscreen   V: VSync   ↑ / ↓: volume   M: mute   Right Ctrl: KVM grab   Q: quit", style="Muted.TLabel").pack(anchor="w")
        actions = ttk.Frame(foot)
        actions.pack(fill="x", pady=(8, 6) if short else (20, 12))
        self.start = ttk.Button(actions, text="Open live view  →", style="Go.TButton", command=self.launch)
        self.start.pack(side="left")
        self.demo = ttk.Button(actions, text="Try demo", command=lambda: self.launch(True))
        self.demo.pack(side="left", padx=10)
        self.status = tk.StringVar(value="Looking for capture devices…")
        ttk.Label(foot, textvariable=self.status, style="Muted.TLabel", wraplength=610).pack(anchor="w", fill="x")
        self.scan()
        root.after(100, self.tick)
        root.protocol("WM_DELETE_WINDOW", self.close)

    def scan(self):
        self.scan_id += 1
        scan_id = self.scan_id
        self.refresh.configure(state="disabled")
        self.start.configure(state="disabled")
        self.status.set("Looking for capture devices…")

        def worker():
            try:
                result = subprocess.run([str(BINARY), "--probe"], capture_output=True, text=True, encoding="utf-8",
                                        errors="replace", timeout=20, **NO_WINDOW)
                if result.returncode:
                    raise RuntimeError(result.stderr.strip())
                data = json.loads(result.stdout)
                data["probe_log"] = result.stderr.splitlines()
                self.messages.put(("scan", (scan_id, data)))
            except Exception as exc:
                self.messages.put(("scan_error", (scan_id, str(exc))))

        threading.Thread(target=worker, daemon=True).start()

    def volume_changed(self, _value=None):
        self.volume_label.set(f"Volume {round(self.volume.get())}%")
        self.audio_changed()

    def audio_changed(self):
        if not self.updating_audio:
            self.audio_pending = True

    def send_audio(self):
        if not self.audio_pending or self.control is None:
            return
        self.control.send(f"volume {round(self.volume.get())}\nmute {int(self.muted.get())}\n")
        self.audio_pending = False

    def select_device(self, _event=None):
        i = self.device.current()
        if i < 0 or i >= len(self.devices):
            return
        device = self.devices[i]
        warning = link_warning(device)
        self.show_link_warning(warning)
        self.fw_settings.configure(state="normal" if device.get("open_ms2130") else "disabled")
        labels = []
        for m in device["modes"]:
            recommended = "  · recommended" if m["index"] == device["recommended"] else ""
            labels.append(f'{m["width"]} × {m["height"]}  /  {m["fps"]:g} fps  /  {m["format"]}{recommended}')
        self.mode["values"] = labels
        if labels:
            self.mode.current(max(0, device["recommended"]))
            self.start.configure(state="normal" if self.process is None else "disabled")
            self.status.set("Ready. Higher frame rates usually give a more responsive view."
                            + (" (USB 2.0 link: see the warning above.)" if warning else ""))
        else:
            self.mode.set("")
            self.start.configure(state="disabled")
            why = next((line[len(device["name"]) + 2:] for line in self.probe_log
                        if line.startswith(device["name"] + ": ") and "cannot open" in line), "")
            self.status.set(f"Cannot open this device: {why}" if why else
                            "This device offers no supported YUYV, UYVY, NV12 or MJPEG modes.")

    def show_link_warning(self, text):
        self.link_warning.set(text)
        if text:
            self.device.pack_configure(pady=(8, 4))
            self.link_warning_label.pack(after=self.device, anchor="w", fill="x", pady=(0, 12))
        else:
            self.link_warning_label.pack_forget()
            self.device.pack_configure(pady=(8, 16))

    def open_settings(self):
        i = self.device.current()
        if i < 0 or i >= len(self.devices) or not self.devices[i].get("open_ms2130"):
            return
        if self.settings_window is not None and self.settings_window.winfo_exists():
            self.settings_window.lift()
            return
        import ms2130_settings
        self.settings_window = ms2130_settings.SettingsWindow(self.root, BINARY, self.devices[i]["path"],
                                                              self.devices[i]["name"])

    def launch(self, demo=False):
        if self.process is not None:
            return
        args = [str(BINARY)]
        if demo:
            args.append("--demo")
        else:
            i, m = self.device.current(), self.mode.current()
            if i < 0 or m < 0:
                return
            args += ["--device", self.devices[i]["path"], "--mode", str(self.devices[i]["modes"][m]["index"])]
        if self.fullscreen.get():
            args.append("--fullscreen")
        args += ["--volume", str(round(self.volume.get())), "--control-stdin"]
        if self.muted.get():
            args.append("--mute")
        source = self.audio.current()
        if demo or source == 1:
            args.append("--no-audio")
        else:
            if source >= 2:
                args += ["--audio-device", self.audio.get()]
            if self.audio_output.current() >= 1:
                args += ["--audio-output", self.audio_output.get()]
        kvm_target = self.kvm.get().strip()
        if kvm_target and kvm_target.lower() != "off":
            args += ["--kvm", kvm_target]
            if self.kvm_abs.get():
                args.append("--kvm-abs")
        try:
            self.process = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
                                            text=True, encoding="utf-8", errors="replace", **NO_WINDOW)
            self.control = ControlPipe(self.process.stdin)
        except OSError as exc:
            self.status.set(str(exc))
            return
        self.start.configure(state="disabled")
        self.demo.configure(state="disabled")
        self.refresh.configure(state="disabled")
        self.audio.configure(state="disabled")
        self.audio_output.configure(state="disabled")
        self.kvm.configure(state="disabled")
        self.audio_pending = False
        self.status.set("Viewer running. Close its window to choose another mode.")
        process = self.process

        def wait():
            # Drain stderr continuously so telemetry cannot block the capture loop.
            tail = []
            for line in process.stderr:
                if line.startswith("LLMON_AUDIO "):
                    parts = line.split()
                    if len(parts) == 3:
                        self.messages.put(("audio_state", (int(parts[1]), int(parts[2]))))
                    continue
                if line.startswith("Audio unavailable:"):
                    self.messages.put(("audio_error", line.strip()))
                elif line.startswith("open-ms2130") or line.startswith("MS2130 "):
                    self.messages.put(("tune_info", line.strip()))
                    # pythonw (run.cmd on Windows) has no console: sys.stderr is None there. An
                    # exception here would end this loop, the viewer would then block once its
                    # stderr pipe filled, and the launcher would never see it exit.
                    if sys.stderr is not None:
                        try:
                            sys.stderr.write(line)
                            sys.stderr.flush()
                        except (OSError, ValueError):
                            pass
                tail.append(line.strip())
                tail = tail[-8:]
            process.stderr.close()
            code = process.wait()
            self.messages.put(("exit", (code, tail)))

        threading.Thread(target=wait, daemon=True).start()

    def tick(self):
        try:
            while True:
                kind, value = self.messages.get_nowait()
                if kind in ("scan", "scan_error"):
                    scan_id, value = value
                    if scan_id != self.scan_id:
                        continue
                    self.refresh.configure(state="normal")
                    if kind == "scan_error":
                        self.status.set("Device scan failed: " + value)
                        continue
                    previous_audio = self.audio.get()
                    self.audio["values"] = ["Automatic · match capture card", "Off", *value.get("audio_devices", [])]
                    if previous_audio in self.audio["values"]:
                        self.audio.set(previous_audio)
                    else:
                        self.audio.current(0)
                    previous_output = self.audio_output.get()
                    self.audio_output["values"] = ["System default", *value.get("audio_output_devices", [])]
                    if previous_output in self.audio_output["values"]:
                        self.audio_output.set(previous_output)
                    else:
                        self.audio_output.current(0)
                    previous_kvm = self.kvm.get()
                    serial_opts = [f"serial://{p}@9600" for p in value.get("serial_devices", [])]
                    self.kvm["values"] = ["Off", *serial_opts]
                    if previous_kvm:
                        self.kvm.set(previous_kvm)
                    else:
                        self.kvm.set("Off")
                    self.probe_log = value.get("probe_log", [])
                    value = value["devices"]
                    self.devices = value
                    self.device["values"] = [device_label(d, value) for d in value]
                    if value:
                        preferred = next((i for i, d in enumerate(value) if any(s in d["name"].lower() for s in ("ms2130", "hdmi", "capture", "uhd"))), 0)
                        self.device.current(preferred)
                        self.select_device()
                    else:
                        self.device.set("")
                        self.show_link_warning("")
                        self.fw_settings.configure(state="disabled")
                        self.mode.set("")
                        self.mode["values"] = []
                        self.status.set("No accessible capture device. Check USB, close other capture apps"
                                        + (", and allow camera access for desktop apps in Windows privacy settings." if WINDOWS
                                           else ", and ensure your user can access /dev/video*.")
                                        + " You can still try the demo.")
                elif kind == "exit":
                    code, tail = value
                    self.process = None
                    if self.control is not None:
                        self.control.close()
                        self.control = None
                    self.demo.configure(state="normal")
                    self.refresh.configure(state="normal")
                    self.audio.configure(state="readonly")
                    self.audio_output.configure(state="readonly")
                    self.kvm.configure(state="normal")
                    self.select_device()
                    self.status.set("Viewer closed. Ready to reconnect." if code == 0 else next((s for s in reversed(tail) if s.startswith("LLMon:")), "Viewer exited: " + " ".join(tail[-2:])))
                elif kind == "audio_state":
                    # Do not replace a slider adjustment still waiting to be sent.
                    if not self.audio_pending:
                        self.updating_audio = True
                        self.volume.set(value[0])
                        self.volume_label.set(f"Volume {value[0]}%")
                        self.muted.set(bool(value[1]))
                        self.updating_audio = False
                elif kind == "audio_error":
                    self.status.set(value + " Video continues; close the viewer to choose another audio input.")
                elif kind == "tune_info":
                    self.status.set(value)
        except queue.Empty:
            pass
        self.send_audio()
        if self.closing:
            if self.process is None:
                self.root.destroy()
                return
        self.root.after(100, self.tick)

    def close(self):
        if self.closing:
            return
        self.closing = True
        if self.process is not None:
            process = self.process
            # Ask the viewer to quit so it can restore the stick's FRC mode; Windows has no SIGTERM
            # (terminate() there is a hard kill).
            if self.control is not None:
                self.control.send("quit\n")
            if not WINDOWS:
                process.terminate()
            def force_close():
                if process.poll() is None:
                    process.kill()
            self.root.after(1500, force_close)
        else:
            self.root.destroy()


if __name__ == "__main__":
    Launcher(tk.Tk()).root.mainloop()
