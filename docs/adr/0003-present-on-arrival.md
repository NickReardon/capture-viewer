# 0003: Present on frame arrival, never queue frames

- **Status:** Proposed
- **Date:** 2026-12-13

## Context

App-added latency, from frame delivered to scanout start, is the primary metric. Typical video players queue frames and present on a vsync clock, which smooths playback but adds one or more frames of latency.

## Decision

- Present each frame as soon as it arrives, not on a vsync clock.
- Never queue frames. Only the newest frame is presented, and older undisplayed frames are dropped.
- Keep one frame in flight on the GPU.
- Never wait on a GPU fence in the present path.
- Support VRR so arrival-timed presents are not quantized to the display's refresh.

## Alternatives considered

- **Vsync-paced presentation with a frame queue** - smoother on fixed-refresh displays, but adds latency, which is the metric the app exists to minimize.

## Consequences

- Lowest achievable latency, measured per frame by the timing ring buffer.
- On fixed-refresh displays without VRR, frame pacing judders or tears when capture and display rates differ.
- Any future smoothing option must be opt-in and must not affect the default path.
