# LLMon

**A low-latency viewer for USB HDMI capture cards on Linux and Windows.**

LLMon shows what your capture card sees with as little delay as possible. A small C++ viewer moves frames straight from V4L2 (Linux) or Media Foundation (Windows) into SDL textures and always shows the newest frame, never a backlog. A Python/Tk launcher picks the card, mode and audio, but no video passes through it. LLMon also plays the card's audio, can forward your keyboard and mouse to the captured machine (KVM), and has a settings window for sticks that run the [open-ms2130](https://github.com/columna1/open-ms2130) firmware.

![LLMon showing a 1080p60 capture, with live stats in the title bar](docs/screenshots/viewer.jpg)

## Features

- **Latest frame only.** Two driver buffers, finished frames are drained, and the newest one is shown. The capture buffer goes back to the driver as soon as the texture upload is done.
- **No conversion step for raw video.** YUYV, UYVY and NV12 are uploaded as YUV textures. MJPEG is decoded on one thread, with no decoder queue.
- **VSync off by default**, with a toggle (`V`) when you'd rather avoid tearing.
- **Low-latency audio**: 48 kHz stereo through SDL with about 21 ms of buffering. Audio runs separately from video, and volume and mute work while the viewer runs.
- **Live stats in the title bar**: presentation rate, capture age, time spent in the app, skipped/bad frames.
- **Survives USB hiccups.** If the card resets or briefly disconnects, the viewer stays open and reconnects in the same mode.
- **KVM passthrough** over the LAN (Linux/Windows agent) or a CH9329 USB HID adapter.
- **open-ms2130 integration**: switch between low-latency and tear-free FRC, see the HDMI input status, change settings and edit the EDID.

## Quick start

```sh
./run.sh
```

![The LLMon launcher](docs/screenshots/launcher.png)

The first launch compiles the viewer. On Windows, see [Windows](#windows): unzip the ready-made build and double-click `run.cmd`. Pick your capture device, check the recommended video mode and click **Open live view**. **Try demo** shows a test pattern (no sound) and needs no hardware. **Refresh** rescans after you plug in a card.

- **Video mode**: the recommendation favors frame rate (scored up to 120 fps), then 1080p (it avoids anything above 1080p, such as 4K, by default), then uncompressed formats over MJPEG at similar sizes. You can pick any other mode.
- **Capture audio**: by default LLMon uses the audio input whose name matches the capture card. It never falls back to an unrelated microphone. Pick an input yourself if matching fails, or choose **Off**.
- **Audio output** is your desktop's default device unless you choose another.
- **Volume / Mute** set LLMon's playback only, not your system volume or the card's recording gain. They work while the viewer runs and follow changes made in the viewer. The starting volume is 70%. To change the capture audio source, close and reopen the viewer.

### Dependencies

A C++17 compiler, Make, pkg-config, SDL2 (2.0.18 or newer), FFmpeg (`libavcodec`, `libavutil`, `libswscale`), libusb 1.0, Python 3 and Tkinter. On Debian/Ubuntu:

```sh
sudo apt install build-essential pkg-config libsdl2-dev libavcodec-dev libavutil-dev \
                 libswscale-dev libusb-1.0-0-dev python3-tk
```

`make` builds `build/llmon`, and `run.sh` runs `make` for you.

### Windows

LLMon runs on Windows 10 and 11. Capture uses Media Foundation, and the open-ms2130 controls use Windows' own HID driver, so you don't need libusb, Zadig or a driver swap.

**Running LLMon (no compiler needed):**

1. Install [Python 3](https://www.python.org/downloads/windows/) for the launcher, with the installer's defaults (they include Tk). Or run `winget install Python.Python.3.13` in a terminal.
2. Download `llmon-windows.zip` from the [releases page](https://github.com/columna1/llmon/releases) (or build it yourself, below).
3. Unzip it to a folder **on a local disk**, for example `C:\llmon`. Windows won't open cameras for a program on a network drive or share. The launcher then says *Cannot open this device: … Element not found*.
4. Double-click `run.cmd`. If SmartScreen says "Windows protected your PC", click **More info › Run anyway** (LLMon isn't code-signed).
5. If no device opens, allow camera access for desktop apps: **Settings › Privacy & security › Camera**, turn on **Camera access** and **Let desktop apps access your camera**.

The folder has `run.cmd` and the launcher at the top, and `build\llmon.exe` with the DLLs it needs. Keep that layout: the launcher runs `build\llmon.exe`.

**Command line:** in a terminal in the LLMon folder, `build\llmon.exe --probe` lists devices, modes, audio inputs and COM ports. `build\llmon.exe --help` lists the options, which work as they do on Linux. Devices are named by the path `--probe` lists (a long `\\?\usb#vid_…` link), and `--device` also takes the device name, for example `build\llmon.exe --device open-ms2130`. KVM serial adapters are COM ports: `--kvm serial://COM3@9600`. The title bar shows capture age only when the driver timestamps frames, which needs Windows 10 version 1803 or newer.

**Building on Windows** with [MSYS2](https://www.msys2.org/):

1. Install MSYS2, then open **MSYS2 UCRT64** from the Start menu. It must be the UCRT64 shell, not "MSYS2 MSYS".
2. Install the tools and libraries, then get and build LLMon:
   ```sh
   pacman -S --needed git make mingw-w64-ucrt-x86_64-{gcc,pkgconf,SDL2,ffmpeg,python,tk}
   git clone https://github.com/columna1/llmon.git
   cd llmon
   make
   ./run.sh
   ```
3. `make` copies the DLLs the viewer needs into `build/`, so `run.cmd` also works from Explorer. It uses MSYS2's Python or a python.org one.
4. `make dist` builds `dist/llmon-windows/` and `dist/llmon-windows.zip`: `run.cmd`, the launcher and `build\llmon.exe` with every DLL it needs, ready to copy to a PC without MSYS2.

MSYS2's `SDL2` package is sdl2-compat, which runs SDL2 programs on SDL3. It loads `SDL3.dll` at run time, so `make` and `make dist` copy that DLL too.

**Cross-compiling from Linux:** use [llvm-mingw](https://github.com/mstorsjo/llvm-mingw/releases) (the `ucrt` build) and a sysroot made by extracting the MSYS2 `mingw-w64-ucrt-x86_64-SDL2` and `mingw-w64-ucrt-x86_64-ffmpeg` packages, with their dependencies, from [the UCRT64 repository](https://mirror.msys2.org/mingw/ucrt64/) into one folder (`$MSYS` below). With llvm-mingw's `bin` on `PATH`:

```sh
make dist OS=Windows_NT CXX=x86_64-w64-mingw32-clang++ OBJDUMP=llvm-objdump \
     PKG_CONFIG_LIBDIR=$MSYS/ucrt64/lib/pkgconfig PKG_CONFIG_SYSROOT_DIR=$MSYS \
     DLL_DIRS="$MSYS/ucrt64/bin $LLVM_MINGW/x86_64-w64-mingw32/bin"
```

`DLL_DIRS` are the folders `make dist` takes DLLs from: the sysroot's, and llvm-mingw's runtime (`libc++.dll`, `libunwind.dll`).

## Command line

You can skip the launcher and run the viewer directly:

```sh
./run.sh --probe                     # JSON: devices, their modes, audio inputs and serial ports
./run.sh --device /dev/video0 --fullscreen
./run.sh --device /dev/video0 --mode 3
./run.sh --device /dev/video0 --volume 50 --mute
./run.sh --device /dev/video0 --audio-device 'USB3.0 UHD Analog Stereo'
./run.sh --device /dev/video0 --audio-output 'Headphones'
./run.sh --device /dev/video0 --no-audio
./run.sh --device /dev/video0 --vsync
./run.sh --demo
```

Mode indices come from `--probe` and can change if the device's capabilities change. The viewer prints the format and frame rate the driver actually agreed to on stderr. For devices that report a continuous range of sizes and intervals, LLMon offers a few representative sizes, each at the fastest interval the device lists. Unusual devices may need more format support.

`--probe` lists the exact audio device names in `audio_devices`. Use those names with `--audio-device`.

## Controls

| Key | Action |
| --- | --- |
| `F` or double click | Toggle fullscreen |
| `V` | Toggle VSync (off by default) |
| `Up` / `Down`, `+` / `−`, mouse wheel | Playback volume ±5% |
| `M` | Toggle mute |
| `P` | open-ms2130: pillarbox → native 1:1 → stretch (native: MS2130 and MS2131 with status protocol 22) |
| `L` | open-ms2130: switch the stick's FRC between low latency (the default while LLMon runs) and tear-free (up to +1 frame). LLMon restores the previous mode when it exits. A stick set to extreme stays in it, and `L` switches between extreme and tear-free. The title bar shows `LOW LATENCY`, `EXTREME` or `TEAR-FREE`. |
| `Right Ctrl` or `Ctrl+Alt+G` | Grab / release keyboard and mouse for KVM |
| `Q` or `Esc` | Close the viewer |

The window opens at the video mode's size (one screen pixel per video pixel, scaled down if that does not fit the screen) and keeps the video's aspect ratio. The title bar shows:

```
LLMon | 1920x1080 | 60.9 fps | capture age 17.3 ms | app 1.2 ms | skipped 1 | bad 0 | VSync off | LOW LATENCY | audio off
```

- **fps** is the measured presentation rate.
- **capture age** is the time from the driver's monotonic timestamp to the render submission, shown when the driver provides that timestamp.
- **app** is the time spent uploading or decoding and submitting the last frame.
- **skipped / bad** are running totals of dropped and corrupt frames.

These numbers **don't measure HDMI-source-to-screen latency** or your monitor's scanout. After two seconds without frames, the viewer reports a stalled stream.

### USB 2.0 links

If the card is on a USB 2.0 link (USB 2.0 port, hub or cable), the launcher shows a warning, the viewer prints one, and the title bar shows `USB 2.0 LINK`. USB 2.0 can't carry uncompressed 720p or 1080p, so the automatic choice falls back to MJPEG. On USB 2.0, open-ms2130 offers YUY2 at 640×480 and MJPEG up to 1080p60.

## open-ms2130 settings

If the selected card runs the [open-ms213x](https://github.com/columna1/open-ms213x) firmware (formerly open-ms2130, and still `open-ms2130` in its USB manufacturer string), the launcher's **open-ms2130 settings…** button opens a window with three tabs. The window works while the viewer is running.

| Status | Settings |
| --- | --- |
| ![Status tab](docs/screenshots/settings-status.png) | ![Settings tab](docs/screenshots/settings-settings.png) |

- **Status** refreshes every 1.5 s. It shows the HDMI input mode with its exact refresh rate and RGB range, and the input fit: full width, fitted, or OUT OF RANGE and why. Newer firmware adds the TMDS errors of the HDMI link (status protocol 17) and the size and place of the picture in the frame (22). It also shows the HDMI audio rate, hot-plug state, UVC output, FRC mode, the SDRAM and USB bus clocks (newer firmware, MS2130 and MS2131), UAC state, EDID source, USB link speed and firmware build.
- **Settings** has the FRC buffer mode (low latency / tear-free, and with status protocol 20 extreme: low latency with every latency option on) and the aspect ratio: pillarbox, stretch or, with status protocol 22 on the MS2130 and MS2131, native (an input that fits the frame is shown 1:1 in its top-left corner). It also has the HDMI hot-plug policy (always connected, or only while streaming) and what to do with inputs too fast for the output mode (fit them narrower, or show OUT OF RANGE). The first-copy search (less delay for 30 fps games in a 30 fps output) can be turned off. Newer firmware adds the two overclocks for 1440p with low latency: the fast SDRAM clock (282 MHz, status protocol 16; it needs its test at boot, so save it and restart) and the fast USB bus clock (320 MHz, protocol 20). With protocol 21 the firmware raises both clocks by itself for 2560×1440 at 60 fps (273 and 309 MHz), whatever these settings say; the Status tab shows the clocks in use. While extreme is set, their rows and the first-copy row say that it overrides them. The last setting forces a USB 2.0 link for testing. MS2131 cards also get HDR support of the monitor on HDMI OUT and, if they have the audio chip for it, the level of the 3.5 mm output; the MS2131S also has its line-in jack. Each setting has a live value and a boot default stored in the stick's flash. **Reset all boot defaults** clears the saved defaults. **Restart card** starts the firmware again without a replug (status protocol 19), for example to boot with new boot defaults. It asks the firmware first whether the image in the flash can be started this way, waits up to 10 s for the card to come back and reads its status again. A running capture (LLMon's viewer, OBS) is interrupted for a couple of seconds and should reconnect; the window says so before it restarts. If the chip's loader doesn't accept the image in the flash, the card comes back in recovery mode (USB `534d:2130`, an MS2130S or MS2131S as `345f:0001`), and on Linux the window tells you to write the firmware again with `open-ms2130-flash -b ms2130`, `-b ms2131`, `-b ms2130s` or `-b ms2131s`. An MS2130S or MS2131S refuses a restart in the first seconds after it started; the window then says to try again. Settings the connected firmware doesn't support are greyed out or hidden, and never written to it.

![EDID tab](docs/screenshots/settings-edid.png)

- **EDID** edits the EDID the stick shows to the HDMI source. Start from a preset, the stick's live EDID, or a `.bin` file (for example one dumped from your monitor). Then set the monitor name, preferred mode, offered modes, audio rates, YCbCr and HDR. Only timings the firmware can capture are offered, from 480p up to 4K30 and 1080p120. The editor writes the same structure as the firmware's built-in EDID, which always includes 640×480 and a selectable RGB range. If `edid-decode` is installed, each change is checked with `edid-decode --check`, and you see the decoded text and a hex dump. An EDID loaded from a file that the form can't represent is used byte for byte until you edit a field.
  - **Apply to stick** loads the EDID live and pulses hot-plug so the source renegotiates.
  - **Apply and save for boot** also keeps it across replugs.
  - **Built-in EDID** goes back to the firmware's own EDID.

The window talks to the stick through `llmon --ms2130-hid /dev/videoN`, which passes 8-byte HID requests and responses over stdin/stdout. It uses the same HID access as the viewer: libusb on Linux, the Windows HID driver on Windows. It holds the HID interface only for each short batch of requests, so the viewer, `open-ms2130-ctl` and `ms2130_reg` keep working alongside it.

While it runs, the viewer switches an open-ms2130 stick from tear-free to low-latency FRC and restores the previous mode when it exits. `--no-ms2130-tune` turns this off.

## KVM input passthrough

LLMon can forward your keyboard and mouse to the captured machine, through either of two backends:

1. **LAN UDP agent (`kvm_agent.py`)**: needs no extra hardware. It works on **Linux** (`/dev/uinput`) and **Windows** (`SendInput` with hardware scan codes, so games see real keys).
   ```sh
   # On the target machine (Linux needs /dev/uinput permission or sudo):
   python3 kvm_agent.py --port 5909

   # On the machine running LLMon:
   ./run.sh --device /dev/video0 --kvm udp://192.168.1.50:5909
   ```
2. **USB HID adapter (CH9329)**: works at BIOS/UEFI level and needs no software on the target.
   ```sh
   ./run.sh --device /dev/video0 --kvm serial:///dev/ttyUSB0@9600   # Windows: serial://COM3@9600
   ```

Add `--kvm-abs` for absolute mouse positioning (feels like a desktop or VNC). Leave it off for a grabbed relative mouse (3D games). Click the viewer or press **Right Ctrl** (or **Ctrl+Alt+G**) to grab or release the keyboard and mouse. `--kvm-grab` starts with them grabbed. Releasing sends `release_all`, so keys never get stuck. You can also choose the KVM target in the launcher.

## How it keeps latency low

- Requests two memory-mapped driver buffers. Drivers may allocate more, and the viewer logs the actual count.
- Drains frames that have already finished and shows the newest, rather than replaying a backlog.
- Uploads YUYV/UYVY/NV12 directly as YUV textures and respects driver row strides.
- Decodes each MJPEG frame on a single decoder thread, so frames don't wait in a decoder queue. JPEGs with other pixel layouts are converted to YUV420.
- Returns the capture buffer to the driver after the texture upload, before presenting.
- Leaves application VSync off. Your compositor or graphics driver may still sync presentation.
- Runs audio on SDL's callback threads, separate from video. It asks for 256-frame callbacks (about 5.3 ms) with a fixed bridge of about 21 ms. If the backend picks larger callbacks, the bridge grows to hold at least one, and the viewer logs the actual callback sizes. On overflow, old samples are dropped. Missing samples play as silence. While muted, audio is still consumed, so unmuting resumes live sound.
- On Windows, uses Media Foundation's asynchronous source reader in low-latency mode with the camera's native formats and no converters. The reader callback keeps only the newest sample and counts replaced ones as skipped.
- Has no recording, network transport or video playback queue.

The card's own HDMI processing, the USB transfer, your compositor and your monitor still add latency. No fixed millisecond figure holds without measuring your physical setup. Uncompressed formats skip JPEG decoding but use more USB bandwidth. MJPEG can be faster on cards with limited bandwidth, so compare modes on your own device. Audio devices, the desktop audio server and the output hardware add their own buffering. LLMon doesn't delay video to keep audio and video in sync.

References: [V4L2 buffers and timestamps](https://www.kernel.org/doc/html/v4.11/media/uapi/v4l/buffer.html), [SDL VSync](https://wiki.libsdl.org/SDL2/SDL_RenderSetVSync), [SDL audio devices](https://wiki.libsdl.org/SDL2/SDL_OpenAudioDevice).

## Troubleshooting

- **No device in the launcher**: the card may be disconnected, your user may not have permission for `/dev/video*`, or the node may be hidden by a container or sandbox. LLMon doesn't change permissions or need root. Metadata-only V4L2 nodes are skipped on purpose. On Windows, check that camera access for desktop apps is allowed in the privacy settings.
- **Windows: "Cannot open this device: … Element not found"**: LLMon is running from a network drive or share. Copy the folder to a local disk.
- **Windows: "access denied"**: allow camera access for desktop apps in Settings › Privacy & security › Camera.
- **Device busy**: close OBS, the Camera app, browser camera previews, or anything else using the card.
- **No sound**: check the device names with `--probe` and pass one with `--audio-device`. If audio can't open, the viewer reports why and keeps showing video.
- **Black screen, stalls or garbled MJPEG on an open-ms2130 stick**: check the **Status** tab first. These are often firmware or HDMI-source issues, not viewer issues.

## Tests

```sh
make check
```

The tests need the FFmpeg command-line tool as well as the build dependencies. They run with SDL's dummy video and audio drivers and don't need a card. They cover:

- **Video**: real SDL uploads of all three raw formats with padded row strides, JPEG decoding and recovery from a corrupt frame, rendered pixel colors, and the demo.
- **CLI and discovery**: command-line errors and the device discovery JSON.
- **Audio**: sample gain, muting, silence on underrun, bounded overflow, card-name matching, and live volume and mute commands. They also open the capture and playback callbacks and check that video keeps running when audio can't open.
