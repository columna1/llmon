# LLMon

A native Linux USB capture viewer built for a responsive live preview. The desktop launcher selects your capture card and video mode; the C++ viewer sends frames directly from V4L2 to SDL textures. Python handles only the launcher, never video frames.

## Run

```sh
./run.sh
```

The first launch compiles the viewer. Choose **USB3.0 UHD**, select a mode, and click **Open live view**. Audio defaults to matching the capture card's name and plays through your desktop's default speakers/headphones. Select a specific input under **Capture audio** if automatic matching cannot find it, or choose **Off**. **Try demo** runs without hardware and is silent. Refresh rescans devices after connecting a card.

The volume slider and **Mute** checkbox work while the viewer runs. They control only LLMon playback, not your system volume or the card's recording gain. Initial volume is 70%. In-viewer adjustments update the launcher's slider as well. Close and reopen the viewer to change the capture audio source.

Dependencies: a C++17 compiler, Make, pkg-config, SDL2 development files (2.0.18 or newer), FFmpeg development files (`libavcodec`, `libavutil`, `libswscale`), Python 3 and Tkinter. They are present in the development environment. On Debian/Ubuntu:

```sh
sudo apt install build-essential pkg-config libsdl2-dev libavcodec-dev libavutil-dev libswscale-dev python3-tk
```

For a direct launch without the selector:

```sh
./run.sh --device /dev/video0 --fullscreen
./run.sh --probe                     # JSON: accessible devices and enumerated modes
./run.sh --device /dev/video0 --mode 3
./run.sh --device /dev/video0 --volume 50
./run.sh --device /dev/video0 --audio-device 'USB3.0 UHD Analog Stereo'
./run.sh --device /dev/video0 --audio-output 'Headphones'
./run.sh --device /dev/video0 --no-audio
./run.sh --demo
```

Mode indices come from `--probe` and may change if device capabilities change. The viewer checks the format and frame rate negotiated by the driver and prints them to stderr. The automatic recommendation prioritizes frame rate (up to 120 fps for scoring), then 1080p (avoiding >1080p such as 4K by default), and prefers uncompressed formats at similar resolutions. You can choose another resolution in the launcher. Continuous size/interval devices show representative sizes and their fastest enumerated interval; unusual devices may require additional format support.

## Controls

| Key | Action |
| --- | --- |
| F or double click | Toggle fullscreen |
| V | Toggle VSync (off by default) |
| Up / Down, + / −, mouse wheel | Adjust playback volume by 5% |
| M | Toggle mute |
| L | open-ms2130 only: toggle the stick's FRC between low-latency single-buffer (default while LLMon runs) and tear-free double-buffer (+1 frame). LLMon restores the previous mode on exit. The title bar shows `LOW LATENCY` or `TEAR-FREE`. |
| Q or Esc | Close viewer |

The window preserves aspect ratio. Its title displays measured presentation rate, time spent uploading/decoding and submitting the most recent frame (`app`), cumulative skipped/bad frames, and VSync state. If the driver provides a monotonic timestamp, `capture age` includes the time from that timestamp through the render submission. These numbers **do not measure HDMI source-to-screen latency** or the monitor's scanout. The app reports a stalled stream after two seconds, and if the capture device transiently disconnects/resets on USB, the viewer stays open and automatically reconnects video and audio in the same mode.

If the capture device is on a USB 2.0 link (a USB 2.0 port, hub or cable), LLMon prints a warning and the title bar shows `USB 2.0 LINK`. A USB 2.0 link can't carry uncompressed 1080p or 720p, so the automatic choice falls back to MJPEG (open-ms2130 offers YUY2 640×480 and MJPEG up to 1080p60 there).

## Latency behavior

- Requests two memory-mapped driver buffers. Drivers may allocate more; the actual count is logged.
- Drains already completed frames and displays the newest, rather than replaying a backlog.
- Uploads YUYV/UYVY/NV12 directly as YUV textures. Respects driver row strides.
- Decodes independent MJPEG frames with one decoder thread, avoiding a decoder thread queue. Other JPEG pixel layouts are converted to YUV420.
- Returns the capture buffer after texture upload, before presentation.
- Disables application VSync by default. The desktop compositor or graphics driver may still synchronize presentation. VSync can reduce tearing at the cost of waiting for refresh.
- Captures and plays 48 kHz stereo audio on SDL's audio callback threads, independently of video processing. Requests 256-frame callbacks (about 5.3 ms each), with a fixed audio bridge of about 21 ms. If a backend negotiates larger callbacks, the bridge accommodates at least one full callback. The actual callback sizes are logged. Old samples are discarded on overflow; missing samples play as silence. Muting keeps consuming audio so unmuting resumes live sound.
- No recording, network transport or video playback queue.

The capture card's internal HDMI processing, USB transfer, desktop compositor and monitor still contribute latency. There is no defensible fixed millisecond guarantee without measuring the physical setup. Uncompressed formats avoid JPEG decoding but consume more USB bandwidth; MJPEG can be faster on bandwidth-limited cards. Compare modes on your actual device. Audio devices, the desktop audio server and output hardware add their own buffering. Audio and video run independently to minimize delay; this app does not delay video to enforce audio/video synchronization.

Audio discovery uses the audio devices available to SDL in your desktop session. `--probe` includes their exact names in `audio_devices`; use those names with `--audio-device`. Automatic matching does not fall back to an unrelated microphone. If audio cannot open, the viewer reports the error and continues displaying video. There are no additional build dependencies for audio.

Implementation references: [Linux V4L2 buffer/timestamp documentation](https://www.kernel.org/doc/html/v4.11/media/uapi/v4l/buffer.html), [SDL VSync control](https://wiki.libsdl.org/SDL2/SDL_RenderSetVSync), and [SDL audio callback/device configuration](https://wiki.libsdl.org/SDL2/SDL_OpenAudioDevice).

## Device access

Run the app in your Linux desktop session with access to `/dev/video*`. Close OBS, browser camera previews, or other software using the card. A launcher that finds no device can mean the node is hidden in a container/sandbox, insufficient device permissions, or a disconnected card. A metadata-only V4L2 node is intentionally excluded. The launcher does not modify permissions or require root.

The development workspace can see the card's sysfs identity and ALSA audio identity (`USB3.0 UHD`) but does not expose its device nodes or desktop display/audio sockets. Live hardware capture and listening therefore require verification in the host desktop session.

## KVM input passthrough

LLMon can forward keyboard and mouse input to the captured machine with two pluggable backends:

1. **LAN UDP agent (`kvm_agent.py`)** — zero extra hardware, works on **Linux** (`/dev/uinput`) and **Windows** (`SendInput` hardware scan codes for games):
   ```sh
   # On the target machine (Linux needs /dev/uinput permission or sudo):
   python3 kvm_agent.py --port 5909

   # On your host machine:
   ./run.sh --device /dev/video0 --kvm udp://192.168.1.50:5909
   ```
2. **Hardware USB HID adapter (CH9329)** — BIOS/UEFI-level KVM with zero target software:
   ```sh
   ./run.sh --device /dev/video0 --kvm serial:///dev/ttyUSB0@9600
   ```

Add `--kvm-abs` for absolute mouse positioning (desktop/VNC feel) or omit it for relative mouse grab (3D games). Click the viewer or press **Right Ctrl** (or **Ctrl+Alt+G**) to grab/release keyboard & mouse; releasing automatically sends `release_all` so keys never stick.

## Verification

```sh
make check
```

Tests need FFmpeg's CLI in addition to the build dependencies. They exercise real SDL uploads for all three raw formats with padded row strides, JPEG decoding and recovery from a corrupt frame, rendered pixel colors, demo presentation, CLI errors and device discovery JSON. Audio checks cover sample gain, muting, underrun silence, bounded overflow, card-name matching, live volume/mute commands, opening capture/playback callbacks, and video continuation when audio cannot open. Tests run with SDL's dummy video/audio drivers and do not require a card.
