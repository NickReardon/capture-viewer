# 0002: FFmpeg libavcodec, LGPL build

- **Status:** Proposed
- **Date:** 2026-12-13, linking changed 2026-12-22

## Context

Capture devices deliver raw (NV12, YUY2, P010) or compressed (MJPEG, H.264, HEVC) frames. Compressed decode must be fast at high resolutions and frame rates, using hardware decoders where available. The project's own code is MIT (see 0006) and public. The owner wants a Windows release to be one executable.

## Decision

Use FFmpeg libavcodec for all compressed decode, software and hardware. Build FFmpeg as LGPL, without GPL-only components. Windows releases link it statically, other builds as the platform provides it.

## Alternatives considered

- **Platform decoders directly (Media Foundation, VA-API, VideoToolbox)** - three integrations to maintain.
- **Standalone codec libraries (libjpeg-turbo, OpenH264, ...)** - one dependency per codec, no common hardware path.
- **GPL FFmpeg** - would put distributed binaries under the GPL.
- **FFmpeg as DLLs beside the app** - the first decision, which kept the project's license open. The LGPL also allows static linking when people can rebuild the app with their own FFmpeg. The public MIT source gives them that.

## Consequences

- One decode API for every format and backend.
- Every release needs its full source public under its tag, FFmpeg's exact source on a release of its own, and the LGPL text and notice in the app. A closed-source version of the app would have to offer its object files, or go back to DLLs.
- GPL-only encoders and filters stay out of the build, which costs nothing for a viewer.
