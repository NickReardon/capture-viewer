# 0004: Three threads, exactly three cross-thread channels

- **Status:** Proposed
- **Date:** 2026-12-13

## Context

Capture, rendering and audio run at different cadences. Shared mutable state between threads is the main source of races and of latency spikes from lock contention. The code is checked under ThreadSanitizer.

## Decision

- Main thread: events, UI, settings diff, GPU upload, render, present, diagnostics.
- Capture thread: wait for a frame, decode if needed into a free pool slot, publish the slot index.
- Audio: SDL's audio thread, inside the playback stream callback.
- Exactly three channels cross threads, and nothing else is shared:
  1. Frame slot index, capture to main.
  2. Command flag for reopen or close requests, main to capture.
  3. Drift target buffer size, main to audio.
- The channels are C11 `<stdatomic.h>` atomics, not SDL atomics. SDL's atomics live in the uninstrumented SDL library, so ThreadSanitizer cannot see the ordering they create and reports false races. C11 atomics are compiled into our own code and instrumented.
- **Wake and status events are notifications, not a channel.** The capture thread posts an SDL user event, with no pointer to shared state, after it publishes a frame and when a device opens, fails to open, closes or is lost. The frame event carries nothing and only ends the main thread's `SDL_WaitEventTimeout`, so frames are presented on arrival (0003) without polling. Status events carry a status code by value for the overlay. Frame data still travels only through channel 1.
- The capture and audio threads never read `Settings`.

## Alternatives considered

- **Mutex-guarded shared state** - simpler to grow, but contention lands in the latency-critical path, and the set of shared fields grows without limit.
- **Lock-free message queues between threads** - general, but more machinery than three values need.

## Consequences

- Every cross-thread interaction can be audited by reading three variables.
- Adding a fourth channel needs a new ADR that supersedes this one.
- Capture-side configuration changes go through close-and-reopen, not live mutation.
- MSVC needs `/experimental:c11atomics` (Visual Studio 2022 17.5 or later) for `<stdatomic.h>` in C. Verify on the CI image when switching.
- An event that carried a pointer to shared data would be a fourth channel and needs a new ADR.
