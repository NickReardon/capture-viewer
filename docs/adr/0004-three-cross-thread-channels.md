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
  1. Frame slot index (`SDL_AtomicInt`), capture to main.
  2. Command flag for reopen or close requests, main to capture.
  3. Drift target buffer size (atomic), main to audio.
- The capture and audio threads never read `Settings`.

## Alternatives considered

- **Mutex-guarded shared state** - simpler to grow, but contention lands in the latency-critical path, and the set of shared fields grows without limit.
- **Lock-free message queues between threads** - general, but more machinery than three values need.

## Consequences

- Every cross-thread interaction can be audited by reading three variables.
- Adding a fourth channel needs a new ADR that supersedes this one.
- Capture-side configuration changes go through close-and-reopen, not live mutation.
