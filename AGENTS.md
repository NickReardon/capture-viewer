# Capture Viewer - Agent Instructions

These instructions apply to every contributor, human or agent (Claude Code, Codex, Copilot, Cursor and others). `CLAUDE.md` imports this file.

Agents are ephemeral. Everything needed to start or resume work lives in the repository: the design doc, the ADRs, the issue and its latest handoff comment, the branch and the draft PR. Never rely on memory from an earlier session.

## Read before working

1. `docs/design.md` - the spec: architecture, design principles, file layout and build plan. Read the sections your task touches.
2. `docs/adr/` - why major decisions were made. Read the ones your task touches.
3. The issue you are working on, and its latest `## Handoff` comment if there is one.

Each fact has one home:

| What | Where |
| --- | --- |
| What the system is, its principles, layout and build plan | `docs/design.md` |
| Why a major decision was made | `docs/adr/` |
| Status: who is on what, what is done, what is blocked | GitHub Issues and milestones |
| How to work in this repository | This file |

Do not copy facts between them. Link instead.

## Governance files

These files define how the project works. Only the owner or the coordinating session changes them, on a dedicated `governance/<slug>` branch:

- `AGENTS.md`, `CLAUDE.md`
- `docs/design.md`, `docs/adr/`
- `.github/` (issue forms, PR template, workflows)

Task and bug branches (`task/*`, `fix/*`) never edit them, and CI fails a pull request from those branches that does. If your task shows that one of them needs to change (a design decision does not hold, an ADR is wrong, a rule blocks correct work), stop that part of the work and open an issue labeled `type:decision` and `needs-owner` describing the change and why. Link it from your PR.

## Code rules

- Follow the design principles in `docs/design.md`. They are acceptance criteria, not suggestions.
- Do not add a dependency without the owner's approval.
- Every resource acquisition uses goto-cleanup on its error path.
- Deliberate simplifications carry a comment naming the ceiling and the upgrade path, for example:
  `// Ceiling: CPU copy costs ~1-2 ms at 4K. Upgrade: zero-copy decoder interop (late phase).`
- Log through the named channels: Capture, Decode, Render, Audio, Device, Diagnostics.
- Hyphens only, never em dashes, in code, comments and docs.
- Name things for what they are. No abbreviations beyond standard acronyms (GPU, UVC, HDR, FFI).
- Keep files few. Add a file only when an existing one clearly does not own the logic.

## Testing

- The replay backend plays recorded or synthetic frame files at their original timing. Use it for every format path.
- Generate synthetic test files with the FFmpeg command-line tool. Keep the generation commands in a script so files can be regenerated.
- Real devices confirm timing, quirks and audio delays. Note which device and platform each measurement came from.

## Definition of done for a task

A task is done only when all of these hold:

1. Its acceptance criteria in the design doc and the issue pass.
2. Debug build is clean under AddressSanitizer, UndefinedBehaviorSanitizer and ThreadSanitizer on Linux.
3. `-Wall -Wextra -Werror` passes with GCC or Clang, and MSVC builds warning-free at `/W4`.
4. clang-tidy passes.
5. CI is green on the pull request.
6. Any needed change to a governance file is raised as a `needs-owner` issue, not made in the PR.
7. One commit for the task, with a message naming the task number (for example `1.3: raw path - frame pool, NV12 and YUY2 upload`). Pull requests are squash merged with the PR title as the commit message, so the PR title carries this format.

If a task cannot meet its criteria, stop and report what failed and why. Do not weaken a criterion to make it pass.

## Work tracking and coordination

**Issues**

- One issue per design doc task, titled with the task number and name, for example `1.3: raw path - frame pool, NV12 and YUY2 upload`. Bugs and decisions get their own issues.
- Milestones are build phases (`Phase 1`, `Phase 2`, ...). Each milestone's description holds its work order.
- Ordering between issues uses GitHub's native issue dependencies ("Blocked by"). An issue is blocked while any issue it is blocked by is still open. Check with `gh api repos/NickReardon/capture-viewer/issues/<number>/dependencies/blocked_by --jq '.[] | select(.state == "open") | .number'`. Empty output means not blocked.
- Labels:
  - `type:task`, `type:bug`, `type:decision`
  - `area:capture`, `area:decode`, `area:render`, `area:audio`, `area:settings`, `area:timing`, `area:build`
  - `needs-owner` - blocked on an owner decision, do not start
  - `in-progress` - claimed, someone is working on it
  - `exploratory` - idea under evaluation, may not ship, kept out of milestones. Do not start without the owner

**Lifecycle**

1. **Pick.** Take the first issue in the current milestone's work order that is open, not blocked, and not labeled `needs-owner`, `exploratory` or `in-progress`, unless the owner assigned something else. The owner holds an issue back by adding `needs-owner`.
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
7. **Finish.** Mark the PR ready for review once every definition of done item passes. Report what was built, acceptance results with numbers, and anything uncertain. The owner reviews and squash merges.

Out-of-scope problems found along the way become new issues, not inline fixes.

## CI

- The `governance` job in `.github/workflows/ci.yml` fails `task/*` and `fix/*` pull requests that touch a governance file. It runs from the pull request's copy of the workflow, so editing the workflow in a task PR is itself a violation that review must catch.
- `.github/workflows/ci.yml` builds and tests every pull request. It is inactive until `CMakeLists.txt` exists, then runs the `ci-linux-asan`, `ci-linux-tsan` and `ci-windows` presets from `CMakePresets.json` (configure, build, test), using the vcpkg toolchain from `$env{VCPKG_ROOT}`. Task 1.1 creates the presets.
