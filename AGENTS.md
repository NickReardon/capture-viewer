# Capture Viewer - Agent Instructions

These instructions apply to every contributor, human or agent (Claude Code, Codex, Copilot, Cursor and others). `CLAUDE.md` imports this file. Edit this file, never a tool-specific copy.

## Source of truth

`docs/design.md` is the spec. Read the sections relevant to your task before writing code. If an implementation forces a change to a decision in the design doc, update the doc in the same commit and say so in the commit message. Never let the code and the doc disagree.

Each fact has one home:

| What | Where |
| --- | --- |
| What the system is and the build plan | `docs/design.md` |
| Why a major decision was made | `docs/adr/` |
| Status: who is on what, what is done, what is blocked | GitHub Issues and milestones |

Do not copy status into docs or docs into issues. Link instead.

The current phase and task are listed in the Build plan section of the design doc. Work one task at a time, in order, unless the owner says otherwise.

## Decisions (ADRs)

- Architecture decision records live in `docs/adr/NNNN-short-title.md`. Copy `0000-template.md`, take the next number.
- Write an ADR when a decision is hard to reverse, has a real alternative, or would surprise a new contributor. Routine choices do not need one.
- Accepted ADRs are never edited beyond typo fixes and status changes. To reverse a decision, write a new ADR that supersedes the old one, and set the old one's status to `Superseded by NNNN`.
- Changing a decision recorded in `docs/design.md` needs a new ADR in the same commit as the design doc edit.
- Agents may draft an ADR with status `Proposed`. Only the owner moves it to `Accepted`.

## Project in one paragraph

A low-latency viewer for USB and PCIe capture devices. Frames come from the capture API (or the replay backend), are decoded if compressed, placed in a three-slot frame pool, uploaded to the GPU, converted and scaled in shaders, and presented as soon as they arrive. Audio runs on its own path with a user-set delay and a drift controller. The app-added latency (frame delivered to scanout start) is the primary metric.

## Language and libraries

- C17. No C++.
- SDL3 for window, input, events, camera capture, audio, threads, atomics and GPU (SDL_GPU).
- FFmpeg libavcodec for all compressed decode, software and hardware. LGPL build, dynamic link.
- cimgui for the settings overlay and alert banners.
- cJSON for settings and quirks files.
- SDL_Log categories for logging.
- Shaders in HLSL, compiled offline with SDL_shadercross to DXIL, SPIR-V and MSL.

Do not add a dependency without the owner's approval.

## Design principles (acceptance criteria, not suggestions)

**Data-oriented layout**

- One `App` struct holds plain-data sub-structs: `DeviceState`, `VideoState`, `AudioState`, `WindowState`, `Settings`, `Diagnostics`.
- Functions are grouped by pipeline stage (`capture_poll`, `video_decode`, `video_upload`, `render_frame`, `audio_tick`, `diagnostics_update`) and take the state they need explicitly. No hidden state, no globals beyond the `App` instance.
- Fixed-capacity arrays for devices, quirks and alerts. Linear scans at these sizes.
- Frame pool, audio ring buffer and transfer buffers are preallocated when a mode opens.
- Two arenas: one for startup data, one reset on every device or mode change.
- No heap allocation in the per-frame path.

**Immediate-mode UI**

- The UI edits `Settings` directly. No callbacks, observers or widget objects.
- All side effects of a settings change happen in `settings_apply_changes`, which compares `settings` with `settings_prev` field by field each frame, then copies current into previous. Do not put reconfiguration logic anywhere else.
- Persistence serializes `Settings` to JSON. The UI and the save file never touch each other.

**Threads**

- Main thread: events, UI, settings diff, GPU upload, render, present, diagnostics.
- Capture thread: wait for a frame, decode if needed into a free pool slot, publish the slot index.
- Audio: SDL's audio thread, inside the playback stream callback.
- Exactly three cross-thread channels, nothing else is shared:
  1. Frame slot index (`SDL_AtomicInt`), capture to main.
  2. Command flag for reopen or close requests, main to capture.
  3. Drift target buffer size (atomic), main to audio.
- The capture and audio threads never read `Settings`.

**Latency**

- Never queue frames. Only the newest frame is presented.
- Present on frame arrival, not on a vsync clock.
- Frames in flight on the GPU: 1.
- Never wait on a GPU fence in the present path.

## Code rules

- Every resource acquisition uses goto-cleanup on its error path.
- Deliberate simplifications carry a comment naming the ceiling and the upgrade path, for example:
  `// Ceiling: CPU copy costs ~1-2 ms at 4K. Upgrade: zero-copy decoder interop (late phase).`
- Log through the named channels: Capture, Decode, Render, Audio, Device, Diagnostics.
- Hyphens only, never em dashes, in code, comments and docs.
- Name things for what they are. No abbreviations beyond standard acronyms (GPU, UVC, HDR, FFI).
- Keep files few. Add a file only when an existing one clearly does not own the logic.

## Definition of done for a task

A task is done only when all of these hold:

1. Its acceptance criteria in the design doc pass.
2. Debug build is clean under AddressSanitizer, UndefinedBehaviorSanitizer and ThreadSanitizer on Linux.
3. `-Wall -Wextra -Werror` passes with GCC or Clang, and MSVC builds warning-free at `/W4`.
4. clang-tidy passes.
5. The design doc reflects any decision that changed, with an ADR where one applies.
6. CI is green on the pull request.
7. One commit for the task, with a message naming the task number (for example `1.3: raw path - frame pool, NV12 and YUY2 upload`). Pull requests are squash merged with the PR title as the commit message, so the PR title carries this format.

If a task cannot meet its criteria, stop and report what failed and why. Do not weaken a criterion to make it pass.

## Testing

- The replay backend plays recorded or synthetic frame files at their original timing. Use it for every format path.
- Generate synthetic test files with the FFmpeg command-line tool (test patterns in MJPEG, NV12, YUY2, P010, RGB24, H.264, HEVC). Keep the generation commands in a script so files can be regenerated.
- Real devices confirm timing, quirks and audio delays. Note which device and platform each measurement came from.

## Owner workflow

The owner sets design and reviews. Before starting a task, state the plan in a few lines. After finishing, report: what was built, acceptance results with numbers, anything uncertain, and any doc changes.

## Work tracking and coordination

Several agents and tools may work on this repository. These rules keep them from colliding and let any of them resume another's work.

**Issues**

- One issue per design doc task, titled with the task number and name, for example `1.3: raw path - frame pool, NV12 and YUY2 upload`. Bugs and decisions get their own issues.
- Milestones are build phases (`Phase 1`, `Phase 2`, ...).
- Labels:
  - `type:task`, `type:bug`, `type:decision`
  - `area:capture`, `area:decode`, `area:render`, `area:audio`, `area:settings`, `area:timing`, `area:build` (these match the source files and log channels)
  - `agent-ready` - fully specified, any agent may pick it up
  - `needs-owner` - blocked on an owner decision, do not start
  - `in-progress` - claimed, someone is working on it
  - `exploratory` - idea under evaluation, may not ship, kept out of milestones. Do not start without the owner

**Lifecycle**

1. **Pick.** Take the lowest-numbered open task in the current milestone that is labeled `agent-ready` and not `in-progress`, unless the owner assigned something else.
2. **Claim.** Add `in-progress` and post a comment starting with `Claimed by <agent or tool name>.` followed by the plan in a few lines. Do not work an issue someone else has claimed.
3. **Branch.** `task/<task number>-<short-slug>` for tasks (for example `task/1.3-raw-path`), `fix/<issue number>-<short-slug>` for bugs.
4. **Draft PR early.** Open a draft pull request as soon as the first commit exists. The body includes `Closes #<issue>` and follows the PR template.
5. **Hand off.** If you stop before the task is done (session ending, blocked, out of scope), post an issue comment in exactly this shape and remove `in-progress`:

   ```
   ## Handoff
   **Done:** what is built and committed, with commit hashes
   **Next:** the next concrete step
   **Uncertain:** open questions, suspected problems, traps
   **Branch state:** branch name, whether it compiles, whether it is pushed
   ```

   The next agent starts from the latest handoff comment, not from scratch.
6. **Blocked on the owner.** Add `needs-owner`, remove `in-progress`, and comment with the one question that unblocks it.
7. **Finish.** Mark the PR ready for review once every definition of done item passes. The owner reviews and squash merges.

Out-of-scope problems found along the way become new issues, not inline fixes.

## Planned layout (Phase 1)

| Path | Owns |
| --- | --- |
| `src/app.h` | `App` and all state structs, the three cross-thread channels |
| `src/main.c` | Init, main loop, events, window modes |
| `src/capture.c` | Capture backends (SDL3 camera, replay), enumeration, mode policy, capture thread |
| `src/decode.c` | FFmpeg decode into pool slots, decoder timing test |
| `src/render.c` | SDL_GPU setup, upload, color-managed shaders, scaling, present |
| `src/audio.c` | Recording into playback, delay, drift controller, downmix |
| `src/settings.c` | Settings struct, diff, persistence, cimgui overlay |
| `src/timing.c` | Timestamp ring buffer, debug overlay numbers, CSV dump |
| `shaders/` | HLSL sources |
| `tools/` | Synthetic test file generation, benchmark scripts |
| `docs/design.md` | The design doc |
| `docs/adr/` | Architecture decision records |
| `CMakePresets.json` | Build presets, including the ones CI runs (see below) |
| `.github/` | Issue forms, PR template, CI workflow |

## CI

`.github/workflows/ci.yml` builds and tests every pull request. It stays inactive until `CMakeLists.txt` exists, then expects these configure, build and test presets in `CMakePresets.json`:

| Preset | Runner | Purpose |
| --- | --- | --- |
| `ci-linux-asan` | ubuntu-latest | Debug, Clang, AddressSanitizer + UndefinedBehaviorSanitizer, `-Wall -Wextra -Werror` |
| `ci-linux-tsan` | ubuntu-latest | Debug, Clang, ThreadSanitizer |
| `ci-windows` | windows-latest | Debug, MSVC, `/W4 /WX` |

Each preset uses the vcpkg toolchain from `$env{VCPKG_ROOT}`. Task 1.1 creates them. Renaming a preset means updating the workflow in the same commit.
