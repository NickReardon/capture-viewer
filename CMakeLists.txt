cmake_minimum_required(VERSION 3.25)

# The only place the version is set. Release tags are this version with a leading v.
project(capture_viewer VERSION 0.2.1 LANGUAGES C CXX)

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(CAPTURE_VIEWER_SANITIZER "" CACHE STRING "Sanitizer for GCC or Clang builds: address (with undefined) or thread")
# The profile presets turn this on together with the vcpkg manifest feature "tracy", which installs the client.
option(CAPTURE_VIEWER_TRACY "Build with the Tracy profiler client (src/profile.h)" OFF)
# Official releases and everything else keep their settings and logs in separate folders, so trying out a
# local build never touches the settings of the installed one. Only the windows-package preset turns this on.
option(CAPTURE_VIEWER_OFFICIAL_RELEASE "Use the official release's settings folder" OFF)
if(CAPTURE_VIEWER_OFFICIAL_RELEASE)
    set(preferences_folder capture-viewer)
else()
    set(preferences_folder capture-viewer-dev)
endif()

# Dependencies

find_package(SDL3 CONFIG REQUIRED)

# FFmpeg decodes MJPEG (ADR 0002). vcpkg provides it through its FindFFMPEG wrapper on Windows and with
# the linux-desktop manifest feature. Otherwise pkg-config is tried, and without either the build drops
# MJPEG modes.
add_library(capture_viewer_ffmpeg INTERFACE)
find_package(FFMPEG QUIET)
if(FFMPEG_FOUND)
    target_include_directories(capture_viewer_ffmpeg SYSTEM INTERFACE ${FFMPEG_INCLUDE_DIRS})
    target_link_directories(capture_viewer_ffmpeg INTERFACE ${FFMPEG_LIBRARY_DIRS})
    target_link_libraries(capture_viewer_ffmpeg INTERFACE ${FFMPEG_LIBRARIES})
    set(CAPTURE_VIEWER_HAS_FFMPEG ON)
else()
    find_package(PkgConfig QUIET)
    if(PKG_CONFIG_FOUND)
        pkg_check_modules(LIBAVCODEC QUIET IMPORTED_TARGET libavcodec libavutil)
    endif()
    if(LIBAVCODEC_FOUND)
        target_link_libraries(capture_viewer_ffmpeg INTERFACE PkgConfig::LIBAVCODEC)
        set(CAPTURE_VIEWER_HAS_FFMPEG ON)
    else()
        set(CAPTURE_VIEWER_HAS_FFMPEG OFF)
    endif()
endif()
message(STATUS "Capture Viewer: FFmpeg MJPEG decode ${CAPTURE_VIEWER_HAS_FFMPEG}")

# Settings file (ADR 0005).
find_package(cJSON CONFIG REQUIRED)

# Tracy profiler client, only for profile builds. Without the option the profile.h macros compile to nothing.
if(CAPTURE_VIEWER_TRACY)
    find_package(Tracy CONFIG REQUIRED)
endif()
message(STATUS "Capture Viewer: Tracy profiler ${CAPTURE_VIEWER_TRACY}")

# cimgui and the Dear ImGui revision it was generated against (its imgui submodule).
include(FetchContent)
FetchContent_Declare(cimgui
    GIT_REPOSITORY https://github.com/cimgui/cimgui.git
    GIT_TAG c4461a7eadbd17b6a6a8124a8abbf499aba6318d # master, Dear ImGui 1.93.0
    GIT_SUBMODULES imgui
    SOURCE_SUBDIR do-not-add-subdirectory
)
FetchContent_MakeAvailable(cimgui)

add_library(cimgui STATIC
    ${cimgui_SOURCE_DIR}/cimgui.cpp
    ${cimgui_SOURCE_DIR}/imgui/imgui.cpp
    ${cimgui_SOURCE_DIR}/imgui/imgui_demo.cpp
    ${cimgui_SOURCE_DIR}/imgui/imgui_draw.cpp
    ${cimgui_SOURCE_DIR}/imgui/imgui_tables.cpp
    ${cimgui_SOURCE_DIR}/imgui/imgui_widgets.cpp
    ${cimgui_SOURCE_DIR}/imgui/backends/imgui_impl_sdl3.cpp
    ${cimgui_SOURCE_DIR}/imgui/backends/imgui_impl_sdlgpu3.cpp
)
target_include_directories(cimgui SYSTEM PUBLIC
    ${cimgui_SOURCE_DIR}
    ${cimgui_SOURCE_DIR}/imgui
    ${cimgui_SOURCE_DIR}/imgui/backends
)
target_compile_definitions(cimgui PUBLIC IMGUI_DISABLE_OBSOLETE_FUNCTIONS=1)
target_link_libraries(cimgui PUBLIC SDL3::SDL3)
if(WIN32)
    target_link_libraries(cimgui PUBLIC imm32)
endif()

# Warnings and sanitizers for our own code only

add_library(capture_viewer_options INTERFACE)
if(MSVC)
    # C11 <stdatomic.h> for the cross-thread channels (ADR 0004) is still experimental in MSVC's C compiler.
    target_compile_options(capture_viewer_options INTERFACE /W4 /WX /external:W0 $<$<COMPILE_LANGUAGE:C>:/experimental:c11atomics>)
else()
    target_compile_options(capture_viewer_options INTERFACE -Wall -Wextra -Werror)
endif()

if(CAPTURE_VIEWER_SANITIZER STREQUAL "address")
    set(sanitizer_flags -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer)
elseif(CAPTURE_VIEWER_SANITIZER STREQUAL "thread")
    set(sanitizer_flags -fsanitize=thread)
elseif(NOT CAPTURE_VIEWER_SANITIZER STREQUAL "")
    message(FATAL_ERROR "Unknown CAPTURE_VIEWER_SANITIZER '${CAPTURE_VIEWER_SANITIZER}'")
endif()
if(sanitizer_flags)
    target_compile_options(capture_viewer_options INTERFACE ${sanitizer_flags})
    target_link_options(capture_viewer_options INTERFACE ${sanitizer_flags})
endif()

# Core: everything except the entry point and UI, so tests link the same code the app runs.

add_library(capture_viewer_core STATIC
    src/audio.c
    src/audio.h
    src/capture.c
    src/capture.h
    src/log.c
    src/log.h
    src/present_shaders.h
    src/present_shaders_dxil.h
    src/present_shaders_spirv.h
    src/profile.h
    src/render.c
    src/render.h
    src/update.c
    src/update.h
)
target_include_directories(capture_viewer_core PUBLIC src)
target_compile_definitions(capture_viewer_core PUBLIC CAPTURE_VIEWER_HAS_FFMPEG=$<BOOL:${CAPTURE_VIEWER_HAS_FFMPEG}>
    CAPTURE_VIEWER_HAS_TRACY=$<BOOL:${CAPTURE_VIEWER_TRACY}>
    CAPTURE_VIEWER_PREFERENCES_FOLDER="${preferences_folder}")
target_link_libraries(capture_viewer_core
    PUBLIC SDL3::SDL3
    PRIVATE capture_viewer_options capture_viewer_ffmpeg cjson
)
if(CAPTURE_VIEWER_TRACY)
    target_link_libraries(capture_viewer_core PUBLIC Tracy::TracyClient)
endif()
if(WIN32)
    # AvSetMmThreadCharacteristicsW for MMCSS in capture.c and WinHTTP in update.c. Part of Windows, not
    # third-party dependencies.
    target_link_libraries(capture_viewer_core PRIVATE avrt winhttp)
endif()

add_executable(capture_viewer
    src/diagnostics.c
    src/diagnostics.h
    src/app_icon_pixels.h
    src/main.c
    src/settings.c
    src/settings.h
    src/ui_backend.cpp
    src/ui_backend.h
)
target_link_libraries(capture_viewer PRIVATE capture_viewer_core cimgui cjson capture_viewer_options)
target_compile_definitions(capture_viewer PRIVATE CAPTURE_VIEWER_VERSION="${PROJECT_VERSION}"
    CAPTURE_VIEWER_VERSION_NUMBERS=${PROJECT_VERSION_MAJOR},${PROJECT_VERSION_MINOR},${PROJECT_VERSION_PATCH},0)
if(WIN32)
    # MiniDumpWriteDump for the crash dump in diagnostics.c, and hashes and signatures in install.c. Part of Windows,
    # not third-party dependencies.
    target_link_libraries(capture_viewer PRIVATE dbghelp bcrypt)
    target_sources(capture_viewer PRIVATE src/app_resources.rc src/install.c src/install.h src/install_layout.c
        src/install_layout.h src/update_keys.h)

    # The launcher at the root of an install (issue #89). It carries the app's name and icon, so it is built in a
    # folder of its own. Its C runtime is static, so it runs even when the app's DLLs are damaged.
    add_executable(capture_viewer_launcher WIN32 src/launcher.c src/install_layout.c src/install_layout.h src/app_resources.rc)
    target_link_libraries(capture_viewer_launcher PRIVATE capture_viewer_options)
    target_compile_definitions(capture_viewer_launcher PRIVATE CAPTURE_VIEWER_VERSION="${PROJECT_VERSION}"
        CAPTURE_VIEWER_VERSION_NUMBERS=${PROJECT_VERSION_MAJOR},${PROJECT_VERSION_MINOR},${PROJECT_VERSION_PATCH},0)
    set_target_properties(capture_viewer_launcher PROPERTIES
        OUTPUT_NAME capture_viewer
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/launcher
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
# The quirks file (ADR 0008) is read from the executable's folder. A target built after the app rather
# than a post-build step, so an edit to the file alone is copied on the next build.
add_custom_target(capture_viewer_quirks ALL
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_CURRENT_SOURCE_DIR}/data/quirks.json $<TARGET_FILE_DIR:capture_viewer>
    VERBATIM
)
add_dependencies(capture_viewer_quirks capture_viewer)
# A windowed app in every configuration: the log shows in the app's log panel and log file. Started from a
# terminal, log_init attaches to that terminal's console instead.
set_target_properties(capture_viewer PROPERTIES WIN32_EXECUTABLE TRUE)

# Tests

include(CTest)
if(BUILD_TESTING)
    add_executable(capture_viewer_tests tests/test_core.c src/settings.c)
    target_link_libraries(capture_viewer_tests PRIVATE capture_viewer_core cimgui cjson capture_viewer_options)
    target_compile_definitions(capture_viewer_tests PRIVATE CAPTURE_VIEWER_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data"
        CAPTURE_VIEWER_QUIRKS_FILE="${CMAKE_CURRENT_SOURCE_DIR}/data/quirks.json")
    if(FFMPEG_FOUND)
        # vcpkg's FFmpeg is the one releases ship, so it must stay an LGPL build (ADR 0002). A system FFmpeg
        # is often GPL, which is fine for a local build.
        target_link_libraries(capture_viewer_tests PRIVATE capture_viewer_ffmpeg)
        target_compile_definitions(capture_viewer_tests PRIVATE CAPTURE_VIEWER_REQUIRE_LGPL_FFMPEG=1)
    endif()
    add_test(NAME capture_viewer_tests COMMAND capture_viewer_tests)

    if(WIN32)
        # The real launcher on installs broken on purpose, with a stand-in for the app.
        add_executable(launcher_test_app WIN32 tests/launcher_test_app.c)
        add_executable(launcher_tests tests/test_launcher.c)
        foreach(target IN ITEMS launcher_test_app launcher_tests)
            target_link_libraries(${target} PRIVATE capture_viewer_options)
            target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
        endforeach()
        add_test(NAME capture_viewer_launcher_tests
            COMMAND launcher_tests $<TARGET_FILE:capture_viewer_launcher> $<TARGET_FILE:launcher_test_app>)
        # Updates from a made-up release signed with keys made for the run, interrupted at every step. No network.
        add_executable(install_tests tests/test_install.c src/install.c src/install_layout.c)
        target_link_libraries(install_tests PRIVATE capture_viewer_core capture_viewer_options bcrypt)
        add_test(NAME capture_viewer_install_tests
            COMMAND install_tests $<TARGET_FILE:capture_viewer_launcher> $<TARGET_FILE:launcher_test_app>)
    endif()

    # The whole app on a replay file: capture thread, upload, render, present and replay audio through
    # the dummy audio driver. Skipped on machines where SDL finds no GPU device.
    # Sanitizer builds run longer, for more thread interleavings and because the frames skipped while
    # the GPU warms up are a fixed count that a 3 s allowance does not cover at sanitizer speed on a
    # software Vulkan driver. Any sanitizer report makes the app exit non-zero, which fails the test.
    set(replay_run_seconds 3)
    set(replay_run_environment SDL_AUDIO_DRIVER=dummy)
    if(NOT WIN32)
        # Runs without a display server. SDL's offscreen driver still presents through Vulkan. The
        # Vulkan loader keeps the driver loaded at exit so leak reports name its module.
        list(APPEND replay_run_environment SDL_VIDEO_DRIVER=offscreen VK_LOADER_DISABLE_DYNAMIC_LIBRARY_UNLOADING=1)
    endif()
    if(CAPTURE_VIEWER_SANITIZER STREQUAL "address")
        set(replay_run_seconds 10)
        list(APPEND replay_run_environment "LSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/tests/lsan_suppressions.txt")
    elseif(CAPTURE_VIEWER_SANITIZER STREQUAL "thread")
        set(replay_run_seconds 10)
        list(APPEND replay_run_environment "TSAN_OPTIONS=suppressions=${CMAKE_CURRENT_SOURCE_DIR}/tests/tsan_suppressions.txt")
    endif()
    add_test(NAME capture_viewer_replay_run
        COMMAND ${CMAKE_COMMAND} -DAPP=$<TARGET_FILE:capture_viewer>
            -DREPLAY_FILE=${CMAKE_CURRENT_SOURCE_DIR}/tests/data/replay_nv12_64x36_30fps_tone.avi
            -DFRAME_RATE=30 -DSECONDS=${replay_run_seconds}
            "-DEXPECT_LOG=Capture Viewer ${PROJECT_VERSION}, settings folder '${preferences_folder}'" -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_replay.cmake)
    set_tests_properties(capture_viewer_replay_run PROPERTIES
        ENVIRONMENT "${replay_run_environment}"
        SKIP_REGULAR_EXPRESSION "No GPU device on this machine"
    )
    # Unplug and replug (issue #9): each end of a short MJPEG file acts as a lost device, and the app reopens
    # it after the backoff. 50 cycles, opening and closing the source each time, under the sanitizers. Raw YUY2,
    # because the Linux CI builds have no FFmpeg for MJPEG.
    add_test(NAME capture_viewer_recovery_run
        COMMAND ${CMAKE_COMMAND} -DAPP=$<TARGET_FILE:capture_viewer>
            -DREPLAY_FILE=${CMAKE_CURRENT_SOURCE_DIR}/tests/data/replay_yuy2_64x36_60fps_short.avi
            -DRECOVERIES=50 -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_replay.cmake)
    set_tests_properties(capture_viewer_recovery_run PROPERTIES
        ENVIRONMENT "${replay_run_environment}"
        SKIP_REGULAR_EXPRESSION "No GPU device on this machine"
    )
    # Full-window screenshot with the overlay shown (issue #14): second draw, download, save thread.
    add_test(NAME capture_viewer_window_screenshot
        COMMAND ${CMAKE_COMMAND} -DAPP=$<TARGET_FILE:capture_viewer>
            -DREPLAY_FILE=${CMAKE_CURRENT_SOURCE_DIR}/tests/data/replay_nv12_64x36_30fps_tone.avi
            -DSECONDS=2 -DWINDOW_SCREENSHOT=${CMAKE_CURRENT_BINARY_DIR}/window_screenshot.png
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_replay.cmake)
    set_tests_properties(capture_viewer_window_screenshot PROPERTIES
        ENVIRONMENT "${replay_run_environment}"
        SKIP_REGULAR_EXPRESSION "No GPU device on this machine"
    )
    # The update notice (issue #87) in the overlay, for a made-up newer release. No network.
    add_test(NAME capture_viewer_update_notice
        COMMAND ${CMAKE_COMMAND} -DAPP=$<TARGET_FILE:capture_viewer>
            -DREPLAY_FILE=${CMAKE_CURRENT_SOURCE_DIR}/tests/data/replay_nv12_64x36_30fps_tone.avi
            -DSECONDS=1 -DWINDOW_SCREENSHOT=${CMAKE_CURRENT_BINARY_DIR}/update_notice.png
            "-DEXTRA_ARGUMENTS=--assume-release;65535.0.0"
            "-DEXPECT_LOG=Version 65535.0.0 is available, this is ${PROJECT_VERSION}"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_replay.cmake)
    set_tests_properties(capture_viewer_update_notice PROPERTIES
        ENVIRONMENT "${replay_run_environment}"
        SKIP_REGULAR_EXPRESSION "No GPU device on this machine"
    )
    # The same with FSR 1 (issue #50): the 64x36 replay enlarged into the window runs the RGB, EASU and
    # RCAS passes, and the screenshot's second draw reuses the EASU output. It checks that FSR 1 switched
    # on and the run succeeded, not the frame rate: the Windows runner has no GPU, and its software
    # D3D12 driver takes ~17 ms per 1280x720 FSR 1 frame.
    add_test(NAME capture_viewer_window_screenshot_fsr1
        COMMAND ${CMAKE_COMMAND} -DAPP=$<TARGET_FILE:capture_viewer>
            -DREPLAY_FILE=${CMAKE_CURRENT_SOURCE_DIR}/tests/data/replay_nv12_64x36_30fps_tone.avi
            -DSECONDS=2 -DWINDOW_SCREENSHOT=${CMAKE_CURRENT_BINARY_DIR}/window_screenshot_fsr1.png -DFILTER=fsr1
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_replay.cmake)
    set_tests_properties(capture_viewer_window_screenshot_fsr1 PROPERTIES
        ENVIRONMENT "${replay_run_environment}"
        SKIP_REGULAR_EXPRESSION "No GPU device on this machine"
    )
    # Fit modes and filters (issue #23): Lanczos with Fill, which reaches past the window's edges.
    add_test(NAME capture_viewer_window_screenshot_lanczos
        COMMAND ${CMAKE_COMMAND} -DAPP=$<TARGET_FILE:capture_viewer>
            -DREPLAY_FILE=${CMAKE_CURRENT_SOURCE_DIR}/tests/data/replay_nv12_64x36_30fps_tone.avi
            -DSECONDS=2 -DWINDOW_SCREENSHOT=${CMAKE_CURRENT_BINARY_DIR}/window_screenshot_lanczos.png
            "-DEXTRA_ARGUMENTS=--filter;lanczos;--fit;fill"
            "-DEXPECT_LOG=Picture filters: fit Fill, upscale Lanczos"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_replay.cmake)
    set_tests_properties(capture_viewer_window_screenshot_lanczos PROPERTIES
        ENVIRONMENT "${replay_run_environment}"
        SKIP_REGULAR_EXPRESSION "No GPU device on this machine"
    )
    # Cleanup filters (issue #56). On the NV12 replay, an uncompressed source, deblock stays off while
    # temporal denoise and sharpen run, in every build. On the MJPEG replay, whose frames carry JPEG
    # tables, the DCT deblock with temporal denoise and sharpen in a window screenshot, and edge deblock
    # with temporal denoise at full frame rate; those need FFmpeg. All check the Render channel's line.
    add_test(NAME capture_viewer_replay_run_cleanup_uncompressed
        COMMAND ${CMAKE_COMMAND} -DAPP=$<TARGET_FILE:capture_viewer>
            -DREPLAY_FILE=${CMAKE_CURRENT_SOURCE_DIR}/tests/data/replay_nv12_64x36_30fps_tone.avi
            -DFRAME_RATE=30 -DSECONDS=${replay_run_seconds}
            "-DEXTRA_ARGUMENTS=--deblock;dct-high;--temporal-denoise;0.5;--sharpen;0.3"
            "-DEXPECT_LOG=Cleanup: deblock off \\(uncompressed source, not needed\\), temporal denoise on"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_replay.cmake)
    set_tests_properties(capture_viewer_replay_run_cleanup_uncompressed PROPERTIES
        ENVIRONMENT "${replay_run_environment}"
        SKIP_REGULAR_EXPRESSION "No GPU device on this machine"
    )
    if(CAPTURE_VIEWER_HAS_FFMPEG)
        add_test(NAME capture_viewer_window_screenshot_cleanup
            COMMAND ${CMAKE_COMMAND} -DAPP=$<TARGET_FILE:capture_viewer>
                -DREPLAY_FILE=${CMAKE_CURRENT_SOURCE_DIR}/tests/data/replay_mjpeg_64x36_60fps.avi
                -DSECONDS=2 -DWINDOW_SCREENSHOT=${CMAKE_CURRENT_BINARY_DIR}/window_screenshot_cleanup.png
                "-DEXTRA_ARGUMENTS=--deblock;dct-high;--temporal-denoise;0.5;--sharpen;0.3"
                "-DEXPECT_LOG=Cleanup: deblock DCT high quality \\(the frame's JPEG tables\\), temporal denoise on"
                -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_replay.cmake)
        set_tests_properties(capture_viewer_window_screenshot_cleanup PROPERTIES
            ENVIRONMENT "${replay_run_environment}"
            SKIP_REGULAR_EXPRESSION "No GPU device on this machine"
        )
        # 30 fps like the other frame-rate checks: Windows CI renders through WARP, which presents only
        # 51-61 fps in the 1280x720 window with or without cleanup, so a 60 fps skip budget fails (#62).
        add_test(NAME capture_viewer_replay_run_cleanup
            COMMAND ${CMAKE_COMMAND} -DAPP=$<TARGET_FILE:capture_viewer>
                -DREPLAY_FILE=${CMAKE_CURRENT_SOURCE_DIR}/tests/data/replay_mjpeg_64x36_30fps.avi
                -DFRAME_RATE=30 -DSECONDS=${replay_run_seconds} -DAUDIO=off
                "-DEXTRA_ARGUMENTS=--deblock;edge;--temporal-denoise;0.5"
                "-DEXPECT_LOG=Cleanup: deblock Edge \\(the frame's JPEG tables\\), temporal denoise on"
                -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_replay.cmake)
        set_tests_properties(capture_viewer_replay_run_cleanup PROPERTIES
            ENVIRONMENT "${replay_run_environment}"
            SKIP_REGULAR_EXPRESSION "No GPU device on this machine"
        )
    endif()
endif()

# Portable Windows zip: cpack --preset windows-package (issue #81)

if(WIN32)
    # Dependency paths are compared with forward slashes (CMake 3.31 and later).
    if(POLICY CMP0207)
        cmake_policy(SET CMP0207 NEW)
    endif()
    # The launcher is at the root, the app and everything it needs are in "current" (issue #89). That folder
    # is flat, because an update unpacks it without folders (install_unpack in install.c).
    install(TARGETS capture_viewer_launcher RUNTIME DESTINATION .)
    # Every DLL the app loads at startup, found by reading the import tables. An unresolved one fails the install.
    install(TARGETS capture_viewer
        RUNTIME_DEPENDENCIES
            DIRECTORIES $<TARGET_FILE_DIR:capture_viewer>
            PRE_EXCLUDE_REGEXES "^api-ms-" "^ext-ms-"
            POST_EXCLUDE_REGEXES "[/\\\\][Ss][Yy][Ss][Tt][Ee][Mm]32[/\\\\]"
        RUNTIME DESTINATION current
    )
    # The Visual C++ runtime goes beside the executable, so the zip runs without the redistributable installed.
    set(CMAKE_INSTALL_SYSTEM_RUNTIME_DESTINATION current)
    include(InstallRequiredSystemLibraries)

    # Reads this build's crash dumps. Outside "current", so an update leaves it out.
    install(FILES $<TARGET_PDB_FILE:capture_viewer> DESTINATION symbols OPTIONAL)
    install(FILES data/quirks.json LICENSE data/THIRD_PARTY_NOTICES.txt DESTINATION current)
    install(FILES ${cimgui_SOURCE_DIR}/LICENSE DESTINATION current RENAME license_cimgui.txt)
    install(FILES ${cimgui_SOURCE_DIR}/imgui/LICENSE.txt DESTINATION current RENAME license_imgui.txt)
    install(FILES shaders/third_party/ffx/LICENSE.txt DESTINATION current RENAME license_fsr1.txt)
    foreach(port IN ITEMS cjson ffmpeg sdl3)
        install(FILES ${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/share/${port}/copyright
            DESTINATION current RENAME license_${port}.txt)
    endforeach()

    set(CPACK_GENERATOR ZIP)
    # Also the name of the zip's one top-level folder.
    set(CPACK_PACKAGE_FILE_NAME capture-viewer-${PROJECT_VERSION}-windows-x64)
    include(CPack)
endif()
