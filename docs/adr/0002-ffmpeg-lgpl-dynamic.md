# 0002: FFmpeg libavcodec, LGPL build, dynamically linked

- **Status:** Proposed
- **Date:** 2026-12-13

## Context

Capture devices deliver raw (NV12, YUY2, P010) or compressed (MJPEG, H.264, HEVC) frames. Compressed decode must be fast at high resolutions and frame rates, using hardware decoders where available. The project's own license is not yet chosen (see 0006) and should stay open.

## Decision

Use FFmpeg libavcodec for all compressed decode, software and hardware. Build FFmpeg as LGPL, without GPL-only components, and link it dynamically.

## Alternatives considered

- **Platform decoders directly (Media Foundation, VA-API, VideoToolbox)** - three integrations to maintain.
- **Standalone codec libraries (libjpeg-turbo, OpenH264, ...)** - one dependency per codec, no common hardware path.
- **Static or GPL FFmpeg** - would force the project's license choice.

## Consequences

- One decode API for every format and backend.
- FFmpeg shared libraries ship with the app, and the LGPL notice and relinking rights must be honored in distribution.
- GPL-only encoders and filters stay out of the build, which costs nothing for a viewer.
