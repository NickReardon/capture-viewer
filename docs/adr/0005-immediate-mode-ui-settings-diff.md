# 0005: Immediate-mode UI with a single settings diff

- **Status:** Proposed
- **Date:** 2026-12-13

## Context

The settings overlay changes device modes, scaling, color handling and audio delay. Retained-mode UI with callbacks scatters reconfiguration logic across handlers, which makes ordering bugs and partial reconfiguration hard to find.

## Decision

- Use cimgui. The UI edits `Settings` directly, with no callbacks, observers or widget objects.
- All side effects of a settings change happen in `settings_apply_changes`, which compares `settings` with `settings_prev` field by field each frame, then copies current into previous.
- Persistence serializes `Settings` to JSON with cJSON. The UI and the save file never touch each other.

## Alternatives considered

- **Retained-mode UI with change callbacks (Qt, custom widgets)** - reconfiguration spread across handlers.
- **Event or message bus for settings changes** - indirection with no benefit at this size.

## Consequences

- One function to read to know what any setting change does.
- A field-by-field diff every frame is cheap at this struct size. If `Settings` grows large, the diff can be split by sub-struct.
- Settings loaded from disk go through the same diff path as UI edits.
