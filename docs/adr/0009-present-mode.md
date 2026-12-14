# 0009: Present mode for windowed play

- **Status:** Proposed
- **Date:** 2026-12-14

## Context

The primary use case is windowed desktop gaming: the game runs in a window on the desktop beside other apps. In a window the desktop compositor (DWM on Windows, the Wayland or X11 compositor on Linux) sits between the app and the display. 0003 requires presenting on frame arrival without waiting on a fence. SDL_GPU offers `VSYNC`, `MAILBOX` and `IMMEDIATE` present modes, and support varies by backend and driver.

## Decision

- Default to `MAILBOX` (flip-model presentation under DWM). The newest frame replaces any pending one, with no tearing and no queue.
- Use VRR wherever the OS and display allow it in windowed mode (for example Windows 11's windowed VRR), so arrival-timed presents are not quantized to the refresh rate.
- Fall back to `VSYNC` where `MAILBOX` is not supported, checked with `SDL_WindowSupportsGPUPresentMode`. Log the fallback on the Render channel and show it in the diagnostics overlay.
- Do not offer `IMMEDIATE` for windowed use. Under a compositor it barely lowers latency, and tearing is often blocked anyway.

## Alternatives considered

- **`IMMEDIATE` as an opt-in** - little latency gain in a window and visible tearing where it does work.
- **`VSYNC` by default** - queues behind vblank and adds up to a frame of latency, against 0003.

## Consequences

- Lowest tear-free latency the compositor allows, with the same behavior on Windows and Linux where `MAILBOX` exists.
- The `VSYNC` fallback adds latency on platforms without `MAILBOX`. The overlay makes that visible.
- Exclusive fullscreen (a README target) bypasses the compositor, so `IMMEDIATE` could matter there. Revisit with a new ADR when exclusive fullscreen is built.
