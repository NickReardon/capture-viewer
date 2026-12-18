# Runs the app on a replay file for a few seconds and checks its summary line.
# Usage: cmake -DAPP=<capture_viewer> -DREPLAY_FILE=<file.avi> -DFRAME_RATE=<fps> -DSECONDS=<s> -P run_replay.cmake
# With -DWINDOW_SCREENSHOT=<file.png> it instead runs with the overlay shown, saves a full-window
# screenshot SECONDS after the mode opens, and checks that the file was written at window size.
# With -DRECOVERIES=<n> it instead plays the file with --replay-end lost, so each end of the file acts as an
# unplugged device, and checks that the app reopened it <n> times (issue #9). SECONDS is unused then.
# With -DFILTER=fsr1 it runs with that upscale filter and also checks that FSR 1 switched on.
# -DEXTRA_ARGUMENTS="a;b" adds app arguments, and -DEXPECT_LOG=<regex> requires a match in the output.
# Frame rate is checked only in the summary mode.
# Prints the app's output, so CTest's SKIP_REGULAR_EXPRESSION can mark a machine without a GPU as skipped.

if(DEFINED WINDOW_SCREENSHOT)
    file(REMOVE "${WINDOW_SCREENSHOT}")
    set(app_arguments --screenshot-window "${WINDOW_SCREENSHOT}" --screenshot-after ${SECONDS})
elseif(DEFINED RECOVERIES)
    set(app_arguments --replay-end lost --run-recoveries ${RECOVERIES} --no-overlay)
else()
    set(app_arguments --run-seconds ${SECONDS} --no-overlay)
endif()

if(DEFINED FILTER)
    list(APPEND app_arguments --filter ${FILTER})
endif()
if(DEFINED EXTRA_ARGUMENTS)
    list(APPEND app_arguments ${EXTRA_ARGUMENTS})
endif()

execute_process(
    COMMAND "${APP}" --replay "${REPLAY_FILE}" ${app_arguments}
    OUTPUT_VARIABLE app_output
    ERROR_VARIABLE app_output
    RESULT_VARIABLE app_result
    TIMEOUT 120
)
message("${app_output}")

if(app_output MATCHES "SDL_CreateGPUDevice failed")
    message("No GPU device on this machine, skipping")
    return()
endif()
if(DEFINED WINDOW_SCREENSHOT)
    if(NOT app_result EQUAL 0)
        message(FATAL_ERROR "Window screenshot run failed with exit code ${app_result}")
    endif()
    if(NOT app_output MATCHES "Window screenshot saved: [^\n]* \\(([0-9]+)x([0-9]+)\\)" OR NOT EXISTS "${WINDOW_SCREENSHOT}")
        message(FATAL_ERROR "No window screenshot written to ${WINDOW_SCREENSHOT}")
    endif()
    set(width ${CMAKE_MATCH_1})
    set(height ${CMAKE_MATCH_2})
    # The window is 1280x720 in points. Display scaling can make it larger in pixels, never smaller.
    if(width LESS 1280 OR height LESS 720)
        message(FATAL_ERROR "Window screenshot is ${width}x${height}, expected at least 1280x720")
    endif()
    if(FILTER STREQUAL "fsr1" AND NOT app_output MATCHES "FSR 1 on: ")
        message(FATAL_ERROR "FSR 1 never switched on")
    endif()
    if(DEFINED EXPECT_LOG AND NOT app_output MATCHES "${EXPECT_LOG}")
        message(FATAL_ERROR "No log line matching '${EXPECT_LOG}'")
    endif()
    message("Window screenshot run passed: ${width}x${height} ${WINDOW_SCREENSHOT}")
    return()
endif()
if(NOT app_output MATCHES "summary [^\n]* frames=([0-9]+) [^\n]* skipped=([0-9]+) [^\n]* audio=([a-z]+) recoveries=([0-9]+) exit=([0-9]+)")
    message(FATAL_ERROR "No summary line (exit code ${app_result})")
endif()
set(frames ${CMAKE_MATCH_1})
set(skipped ${CMAKE_MATCH_2})
set(audio ${CMAKE_MATCH_3})
set(recoveries ${CMAKE_MATCH_4})
set(summary_exit ${CMAKE_MATCH_5})

if(DEFINED RECOVERIES)
    # The summary covers the last open, a few frames long, so its delivered rate is noise: exit 3 (under
    # 80% of the mode's rate) is accepted. A sanitizer report changes the process exit code, so it must
    # still match the summary's.
    if(NOT app_result EQUAL summary_exit OR NOT (summary_exit EQUAL 0 OR summary_exit EQUAL 3))
        message(FATAL_ERROR "Recovery run failed: exit code ${app_result}, summary exit=${summary_exit}")
    endif()
    if(recoveries LESS RECOVERIES)
        message(FATAL_ERROR "Recovery run failed: ${recoveries} recoveries, expected ${RECOVERIES}")
    endif()
    message("Recovery run passed: ${recoveries} lost and reopened cycles")
    return()
endif()

# The summary counts from the first presented frame, so allow one frame short of the full run, plus
# 10% for a loaded CI machine. Frames skipped by the main thread may happen while the GPU warms up.
math(EXPR expected_frames "${FRAME_RATE} * ${SECONDS}")
math(EXPR minimum_frames "${expected_frames} * 9 / 10 - 1")
math(EXPR maximum_skipped "${expected_frames} / 20")
set(failures "")
if(NOT app_result EQUAL 0 OR NOT summary_exit EQUAL 0)
    string(APPEND failures " exit code ${app_result}, summary exit=${summary_exit};")
endif()
if(frames LESS minimum_frames)
    string(APPEND failures " ${frames} frames presented, expected at least ${minimum_frames};")
endif()
if(skipped GREATER maximum_skipped)
    string(APPEND failures " ${skipped} frames skipped, expected at most ${maximum_skipped};")
endif()
# -DAUDIO=off for a file without an audio stream.
if(NOT DEFINED AUDIO)
    set(AUDIO on)
endif()
if(NOT audio STREQUAL AUDIO)
    string(APPEND failures " replay audio is ${audio}, expected ${AUDIO};")
endif()
if(FILTER STREQUAL "fsr1" AND NOT app_output MATCHES "FSR 1 on: ")
    string(APPEND failures " FSR 1 never switched on;")
endif()
if(DEFINED EXPECT_LOG AND NOT app_output MATCHES "${EXPECT_LOG}")
    string(APPEND failures " no log line matching '${EXPECT_LOG}';")
endif()
if(failures)
    message(FATAL_ERROR "Replay run failed:${failures}")
endif()
message("Replay run passed: ${frames} frames, ${skipped} skipped, audio ${audio}")
