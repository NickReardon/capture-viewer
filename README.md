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

Pre-code. Live status is in [milestones](https://github.com/NickReardon/capture-viewer/milestones) and [issues](https://github.com/NickReardon/capture-viewer/issues). See `docs/design.md` for the full design and build plan, and `docs/adr/` for the reasoning behind major decisions.

## Contributing

Humans and coding agents follow [AGENTS.md](AGENTS.md).

## Building

Build instructions land with task 1.1.

## License

To be decided. FFmpeg is built as LGPL and linked dynamically so the project's own license stays open.
