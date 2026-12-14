# Recordion

A lightweight game and desktop recorder for Windows 11 and Linux, in the spirit of ShadowPlay and Radeon ReLive.

- **Instant replay**: always-on buffer of the last X seconds/minutes, saved with a hotkey
- **Manual recording** to crash-safe "hybrid" MP4 (fragmented while recording, ordinary MP4 when done)
- **Automatic game detection** (Steam, Epic, GOG, Ubisoft, Xbox libraries and Windows' game list,
  plus fullscreen/GPU behaviour); clips go into a folder named after the game
- **Audio**: game-only (per-process) or system audio, optional microphone, optional separate tracks
- **Hardware encoding** with H.264, HEVC and AV1 (8/10-bit) on AMD AMF, NVIDIA NVENC and Intel Quick Sync
- **Zero-copy pipeline**: captured frames never touch the CPU; on AMD the encoder's fixed-function
  colour converter takes the captured image directly
- **Organised output**: `Videos\Recordion\<Game>\<Game> 2026-10-11 21-34-07 Replay.mp4`
- **Rebindable global hotkeys**, no process injection (anti-cheat safe)

Status: instant replay, recording, audio, game detection and the settings window work and are
tested on AMD (AMF). The NVENC and Quick Sync backends are implemented but not yet tested on
NVIDIA/Intel hardware.

## Build

Requirements: Windows 11 24H2+, Visual Studio 2026 Build Tools (C++ workload), CMake 3.28+, Ninja,
and [vcpkg](https://github.com/microsoft/vcpkg) with `VCPKG_ROOT` set.

```
scripts\build.cmd release test
```

The executable is `build\release\recordion.exe`.

## Use

Run `recordion.exe`; it lives in the system tray.

| Hotkey | Action |
|---|---|
| Alt+Shift+F10 | Instant replay on/off (games turn it on automatically) |
| Alt+F10 | Save the replay |
| Alt+F9 | Start/stop recording |

Hotkeys, codec, bitrate, replay length and the output folder are in
`%APPDATA%\Recordion\settings.json` (tray menu: *Edit settings file*, then *Reload settings*).

## Benchmarks

`recordion --bench` runs the capture/encode pipeline headlessly and prints CPU and GPU cost:

```
recordion --bench --synthetic --seconds 10 --codec hevc --bitrate 20000
recordion --bench --session --synthetic --seconds 10 --replay 5 --out-dir C:\temp\clips
```

To measure what Recordion costs a game (average fps, 1% lows, present mode, with Recordion off and
then on), run from an elevated terminal while the game is running:

```
powershell -ExecutionPolicy Bypass -File scripts\measure-overhead.ps1 -Process Haste.exe
```

## Linux

Recordion also runs on Linux (tested on KDE Plasma 6 on Wayland, with an AMD GPU).
The core (replay buffer, MP4 writer, AAC audio, saving and recording) is shared with Windows; the
platform layer is in `src/linux`:

- **Capture** through the desktop's screen-sharing portal (xdg-desktop-portal ScreenCast) and
  PipeWire. Frames arrive as DMA-BUFs and are imported by the GPU without a copy (shared memory is
  the fallback). The first start asks which screen to share; the choice is remembered.
- **Encoding** with VA-API: H.264, HEVC and AV1, 8/10-bit, colour conversion on the GPU's video
  processor. Tested with Mesa's radeonsi (AMD); Intel's iHD driver should work but is untested.
- **Audio** from PipeWire: system audio and the microphone. Game-only audio is not implemented
  yet; it falls back to system audio.
- **Tray icon** (StatusNotifierItem), **notifications**, and **hotkeys** through the GlobalShortcuts
  portal: the desktop asks once to confirm them, and you can change them in its shortcut settings.
  On desktops without that portal, bind the commands below to keys yourself.
- **Game detection** for Steam games (native, Flatpak and Snap Steam; names from the library) and
  for programs on the `detection.alwaysRecord` list (an executable name, path, game name or
  `steam:<app id>`).

NVIDIA's proprietary driver has no VA-API encoder, so NVIDIA GPUs are not supported on Linux yet.

### Build

Requirements: GCC 14+ or Clang 18+, CMake 3.28+, Ninja, pkg-config, and the development packages
for libva, libdrm, EGL, GBM, PipeWire, libsystemd, FFmpeg (libavcodec, libavutil), fdk-aac,
nlohmann-json and doctest. On Fedora (FFmpeg with VA-API encoders from RPM Fusion's `ffmpeg-devel`,
or negativo17's `libavcodec-devel libavutil-devel`):

```
sudo dnf install gcc-c++ cmake ninja-build pkgconf libva-devel libdrm-devel mesa-libEGL-devel \
    mesa-libgbm-devel pipewire-devel systemd-devel ffmpeg-devel fdk-aac-free-devel json-devel doctest-devel
cmake --preset linux-release && cmake --build --preset linux-release
ctest --preset linux-release
```

On an immutable system (Bazzite, Silverblue, SteamOS), build in a distrobox with the same Fedora
release as the host; the result runs on the host.

The executable is `build/linux-release/recordion`. On first run it installs its `.desktop` file
and icon into `~/.local/share` (the portals identify it by them). Settings are in
`~/.config/recordion/settings.json` (tray menu: *Settings…*; saved changes apply right away),
logs in `~/.local/state/recordion/logs`, and clips go to `~/Videos/Recordion`.

```
recordion                      # the tray app
recordion --save-replay        # commands for the running app, for your own key bindings
recordion --toggle-recording
recordion --toggle-replay
recordion --show
recordion --quit
recordion --bench --session --synthetic --seconds 10 --replay 5   # pipeline benchmark
```
