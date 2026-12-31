# Capture Viewer

A cross-platform desktop app that displays a capture device's video and audio on the PC with the lowest latency the device allows. Plug in a console, launch, play.

It is a viewer, not a recorder. No recording, streaming or scene composition.

## Targets

- Any standard UVC/UAC capture device on Windows, Linux and macOS.
- From USB 2.0 dongles at 720p60 up to HDMI 2.1 devices at 4K144 and 8K60.
- HDR (10-bit) capture shown correctly on HDR and SDR displays.
- High frame rates (1080p120 to 1080p240) with presentation timed to frame arrival and VRR support.
- Audio in sync with video, with no drift over long sessions.
- Windowed, borderless and exclusive fullscreen.

## Stack

C17 · SDL3 (window, input, camera capture, audio, GPU) · FFmpeg libavcodec (MJPEG, H.264, HEVC decode, software and hardware) · cimgui (settings overlay) · cJSON · CMake + vcpkg

## Status

Usable on Windows, with ready-made [downloads](#download). Linux works when [built from source](#building). macOS is untested. HDR (10-bit) capture is not supported yet, and the targets above describe where the project is going.

Planned work is in [milestones](https://github.com/NickReardon/capture-viewer/milestones) and [issues](https://github.com/NickReardon/capture-viewer/issues). `docs/adr/` holds the reasoning behind major decisions.

## Contributing

Humans and coding agents follow [AGENTS.md](AGENTS.md).

## Download

Windows 10 or later, 64-bit: get `capture_viewer.exe` from [Releases](https://github.com/NickReardon/capture-viewer/releases), put it in a folder of its own and run it. Nothing else needs installing. The symbols zip is only for reading crash dumps. The app is not code signed yet ([#15](https://github.com/NickReardon/capture-viewer/issues/15)), so Windows may warn on the first start. When a newer release is out, the overlay offers to install it (see [Using it](#using-it)). Your settings carry over.

## Building

Needs CMake 3.25 or later, Ninja and [vcpkg](https://github.com/microsoft/vcpkg) with `VCPKG_ROOT` set. vcpkg builds SDL3, FFmpeg and cJSON from `vcpkg.json` on the first configure, which takes a while. Dear ImGui and cimgui are fetched by CMake.

**Windows, one step:** run `build.cmd` (double-click works) or `.\build.ps1` from any PowerShell. It enters the x64 developer environment of the newest Visual Studio (2022 or later), sets `VCPKG_ROOT` after it (the developer environment points it at the Visual Studio bundled vcpkg), then configures and builds `windows-debug`.

```
.\build.ps1                                      # Debug build
.\build.ps1 -Run                                 # build, then launch
.\build.ps1 -Config Release -Run --no-overlay    # Release; unknown arguments go to the app
.\build.ps1 -VcpkgRoot D:\tools\vcpkg            # vcpkg somewhere the script does not look
```

vcpkg is found from `-VcpkgRoot`, then `CAPTURE_VIEWER_VCPKG_ROOT`, then `VCPKG_ROOT` as set before the script ran, then a `vcpkg.exe` on `PATH`, then `D:\vcpkg`, `C:\vcpkg`, `C:\src\vcpkg` and `%USERPROFILE%\vcpkg`.

**Windows, by hand** (from a Developer PowerShell or "x64 Native Tools" prompt for Visual Studio 2022, with `VCPKG_ROOT` set after the prompt opens):

```
cmake --preset windows-release
cmake --build --preset windows-release
build\windows-release\capture_viewer.exe
```

Use `windows-debug` for a build with a console window that shows the log.

**Release package:** the `windows-package` preset builds the one `capture_viewer.exe` that releases ship, with every library built in. `cmake --preset windows-package`, then `cmake --build --preset windows-package` writes it to `build\windows-package`, and `tools\check_release.ps1` checks it. The version is set only in `CMakeLists.txt`. This is the only preset that uses the release's settings folder.

**Linux** (desktop build with X11, ALSA, PulseAudio and MJPEG):

```
sudo apt install nasm libx11-dev libxext-dev libxcursor-dev libxi-dev libxfixes-dev libxrandr-dev libxrender-dev libxtst-dev
cmake --preset linux-debug
cmake --build --preset linux-debug
```

The `ci-*` presets build without the Linux desktop feature, so their SDL has no window or audio backend. They exist for compiling and unit tests.

**Shaders** are compiled offline. After editing a file in `shaders/`, run `tools/compile_shaders.sh spirv` with a DXC that has SPIR-V codegen and `tools/compile_shaders.sh dxil` with one that signs DXIL (the Windows SDK's, from Git Bash), then commit the regenerated `src/present_shaders_spirv.h` and `src/present_shaders_dxil.h`. See the script's header for details.

## Using it

The settings open on start as one page, and the list on the left jumps to a section. Pick the video device under **Video** and, if the audio input was not matched automatically, the capture card's audio input under **Audio**. Raise **Audio delay** there until sound lines up with the picture. **F1** shows or closes the settings, **F11** or **Alt+Enter** toggles fullscreen. **Window mode** under **Window** picks windowed, borderless fullscreen or exclusive fullscreen, and the choice is saved. Exclusive fullscreen keeps the desktop resolution and refresh rate and minimizes when another app takes focus. In borderless fullscreen on Windows, the taskbar shows and hides together with the buttons that appear when the mouse moves, also while the mouse rests on it. Icons on the right edge appear with those buttons and open or close **Settings**, the **Log** and **Notes**. Open windows hide with the buttons too, and come back when the mouse moves. They stay while the mouse is over one, or while you type, drag or have a list open. **Hide** at the bottom right hides the buttons and windows at once and ignores mouse movement for 3.5 seconds, though a click or a shortcut still brings them back. `hide_button_ignores_mouse_seconds` in `settings.json` changes that time (0 to 60). Edit the file while the app is closed. Each has a close button at the top right and a pin at the top left. **Esc** closes the front one that is not pinned. The pin (**Keep on screen**) leaves it over the video while you play, ignoring the mouse and keyboard, with the video showing through its background at the opacity beside it. Move the mouse to use it again.

**F12** or **Screenshot** saves the picture as a PNG, without the settings window or any other panel. **Include panels in screenshots** under **Screenshots** adds them.

**Notes** holds Markdown pages in sections you name. **Checklist** shows lines like `- [ ] item` as checkboxes and adds new ones. Other Markdown shows as typed. Right-click a section or page, or use its **...** button, to pin it to the top of its list, rename it or delete it. Text saves by itself a second after you stop typing. Each section is a folder and each page a `.md` file in `Documents/Capture Viewer/Notes`, so other editors can open them too. Deleted notes move to the `Deleted` folder there. If a page changes somewhere else while you edit it, your version is saved beside it as a copy.

The key left of **1** (or the **Log** icon) opens the log panel, with a level and text filter. The log is also written to `capture_viewer.log` beside `settings.json`, and the previous run's log is kept as `capture_viewer.previous.log`. Launches with command line options write no log file. Started from a terminal, the app prints its log there too.

On launch the app asks GitHub for the newest release and opens a small popup when there is one. The request carries no settings or device details. **Check for updates on launch**, in the popup and under **Updates**, turns it off. **Check now** there checks at any time. **Include pre-releases**, off by default, also offers versions that are still being tested. Turning it off again does not go back a version: the app stays on the pre-release until a newer full release is out. On Linux it needs the `curl` command, and the popup only links to the release. Launches with command line options never check by themselves.

On Windows, **Update** in the popup or the settings downloads the new `capture_viewer.exe`, checks its signature and puts it in place while you keep playing. It runs from the next start, or right away with **Restart now**. Nothing installs without a click, and an update that is not signed with a key this app trusts is refused. The version before stays beside it as `capture_viewer.previous.exe`. If a new version fails to start twice in a row, the next start goes back to that one. Should a new version not start at all, run `capture_viewer.previous.exe` yourself.

Mode, color and audio delay are saved in a **profile**. The first change on a device creates one named after it, and switching to a device applies the profile last used with it. With several profiles, pick one under **Profile**: green marks profiles used with this device, yellow ones from a device with a similar name. Settings are saved to `settings.json` in `%APPDATA%\capture-viewer\` for a downloaded release and `%APPDATA%\capture-viewer-dev\` for a build of your own, so the two never change each other's settings. Copy the file across to start a local build with the release's settings. On Linux the folder is under `~/.local/share/`. A damaged file is kept as `settings.json.bak` and the app starts with defaults. Launches with command line options neither read nor write it.

## Command line testing

Options preset the same settings the overlay changes. Run `capture_viewer --help` for the full list.

```
capture_viewer --list-modes
capture_viewer --device ShadowCast --mode 1280x720@60:MJPEG --run-seconds 10 --no-overlay
capture_viewer --mode 1920x1080@60:NV12 --range limited --screenshot nv12_limited.png --dump-yuv nv12_limited
```

`--run-seconds` prints one `summary key=value` line on stdout with delivered and presented fps, latency, skipped frames, and the range and matrix in use. `--screenshot` saves one frame at source resolution with no scaling or overlay. `--dump-yuv` also writes the raw luma and CbCr planes. Exit codes: 0 ok, 2 bad arguments or no matching device or mode, 3 the mode delivered under 80% of its frame rate, 4 no frames or the screenshot failed. On Windows the app is a windowed program, so a terminal returns to its prompt without waiting and the output lands after it. Pipe it (`capture_viewer --list-modes | more`) or use `start /wait capture_viewer ...` in cmd to wait for it and get the exit code.

### Replaying one captured frame

`--input-frame <file>` replaces the device with a still source that loops one frame at 60 fps through the normal decode, upload and render path. With identical input, color comparisons are not disturbed by a moving scene.

```
# Grab one raw MJPEG packet from the card (Windows, DirectShow), then render it several ways.
# "ffmpeg -list_devices true -f dshow -i dummy" prints the exact device name.
ffmpeg -f dshow -video_size 1920x1080 -framerate 60 -vcodec mjpeg -i video="<device name>" -frames:v 1 -c copy -f mjpeg frame.mjpg
capture_viewer --input-frame frame.mjpg --screenshot auto.png
capture_viewer --input-frame frame.mjpg --range limited --matrix 709 --screenshot limited_709.png

# Replay planes saved by --dump-yuv: pass the luma file, the CbCr file beside it is found by name.
capture_viewer --input-frame nv12_limited_luma_1920x1080.raw --range full --matrix 601 --screenshot replay.png
```

An MJPEG packet is decoded on every tick, like a device frame. Dumped planes carry no color metadata, so pass `--range` and `--matrix` to match the original run. Without them, Auto falls back to the ADR 0008 defaults. The source shows in the device list as `File: <name>`.

## Profiling

The `windows-profile` and `linux-profile` presets build an optimized app with debug info and the [Tracy](https://github.com/wolfpld/tracy) profiler client (vcpkg feature `tracy`, CMake option `CAPTURE_VIEWER_TRACY`). Other builds compile the hooks in `src/profile.h` to nothing.

```
cmake --preset windows-profile
cmake --build --preset windows-profile
```

Connect the Tracy viewer of the same version as the client (0.15.0, from the Tracy releases page) while the app runs, or record headless with `tracy-capture -o run.tracy` and open the file later. The trace has zones for the main loop, decode, upload, render passes, submit and the audio callback, a frame per present plus a `Capture` frame per delivered frame, plots for latency, frame rates and audio queue depth, and every log line. Data buffers from startup until something connects, so a profile build left running without a viewer keeps growing in memory. Run as administrator on Windows for CPU sampling and context switches.

GPU time is not traced: SDL_GPU exposes no timestamp queries. The acquire and submit zones show when the GPU or the display holds a frame back. Use PIX or RenderDoc for per-pass GPU timings.

## License

MIT, see [LICENSE](LICENSE). Third-party code keeps its own license: the fonts Inter and JetBrains Mono in `data/fonts` are under the SIL Open Font License 1.1, the FSR 1 headers in `shaders/third_party/ffx` are MIT, and FFmpeg is built as LGPL. The **Licenses** button under **Updates** shows every license text.
