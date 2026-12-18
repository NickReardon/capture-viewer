# 0008: Color range and matrix handling

- **Status:** Proposed
- **Date:** 2026-12-14
- **Amended:** 2026-12-16 - range detection switches to full range itself, with Undo (#38)

## Context

Captured YUV frames must be converted to RGB with the right matrix (BT.601, BT.709, BT.2020) and range (limited 16-235 or full 0-255). A wrong matrix shifts hues, and a wrong range crushes or washes out blacks and whites. Devices often misreport or do not report these values, and some consoles send full range while flagging limited. Conversion already happens in the present shader (0007).

## Decision

**Resolution order** for each of range and matrix, first match wins:

1. User override for the device, from the Device settings.
2. Quirks file entry for the device.
3. Value reported by FFmpeg for compressed streams, or by the capture API for raw formats, when it is specified.
4. Fallback: limited range, BT.709 for HD and above, BT.601 for SD.

**Automatic range detection.** Runs only while Range is Auto and the order above resolves to limited. On the main thread, sample a sparse grid of luma values from frames already in the CPU-side pool slot, over a few seconds after a mode opens. If the samples clearly fall outside 16-235, switch that device to full range: set the Range override to Full, which the profile stores like any overlay edit, and show "Switched to full range" with an Undo button in the overlay, plus a short hint when the overlay is hidden. Once the override is set, detection stops for that device. Undo returns Range to Auto and turns detection off for that device for the rest of the session. The switch happens at most once per open and never switches back to limited on its own.

**HDR** (P010 with PQ or HLG transfer, BT.2020) is out of scope for now. Frames are converted as SDR, and HDR gets its own ADR when it is built.

## Alternatives considered

- **Always trust the reported values** - wrong on a known set of devices and consoles, with no recourse.
- **Silent, continuous automatic range switching** - flips visibly on dark or bright scenes and fights the user. The chosen switch is one-way and one-time, so scene content cannot flip it back, it is announced, and Undo reverses it.
- **Suggest full range and wait for the user to accept** (the original form of this decision) - leaves the wrong range on screen until the user notices and accepts, and the suggestion is easy to miss with the overlay hidden. Replaced by the owner on 2026-12-15 after testing on the Genki ShadowCast.
- **Detection on the GPU** - needs a readback, and the CPU-side pool slot already has the data.

## Consequences

- Correct output on well-behaved devices with no setup, and a fix that sticks for misbehaving ones.
- Sparse sampling adds a small fixed cost on the main thread for a few seconds per mode open, and none after.
- Ceiling: detection only covers range, not matrix. Upgrade: per-device quirks entries for matrix as devices are tested.
