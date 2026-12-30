cmake_minimum_required(VERSION 3.25)

# The only place the version is set. Release tags are this version with a leading v.
project(capture_viewer VERSION 0.2.4 LANGUAGES C CXX)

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

# Files built into the executable: the quirks file (ADR 0008) and the license texts, because a release is only the exe.

# In the order the Licenses window shows them.
set(license_files
    "Capture Viewer|${CMAKE_CURRENT_SOURCE_DIR}/LICENSE"
    "Third-party notices|${CMAKE_CURRENT_SOURCE_DIR}/data/THIRD_PARTY_NOTICES.txt"
    "FFmpeg|${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/share/ffmpeg/copyright"
    "SDL 3|${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/share/sdl3/copyright"
    "cJSON|${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/share/cjson/copyright"
    "Dear ImGui|${cimgui_SOURCE_DIR}/imgui/LICENSE.txt"
    "cimgui|${cimgui_SOURCE_DIR}/LICENSE"
    "FSR 1|${CMAKE_CURRENT_SOURCE_DIR}/shaders/third_party/ffx/LICENSE.txt"
    "Inter|${CMAKE_CURRENT_SOURCE_DIR}/data/fonts/Inter-LICENSE.txt"
    "JetBrains Mono|${CMAKE_CURRENT_SOURCE_DIR}/data/fonts/JetBrainsMono-LICENSE.txt"
)

# vcpkg's copyright file for SDL 3 holds whole headers whose license is a comment inside them, each after a
# "<file name>:" line. Reduces one of them to that comment, which starts with comment_start. next_heading is the
# line after the header, empty for the last one. Text that does not look like this stays as it is, so no license
# gets lost, and test_core.c fails on the code left in it.
function(keep_only_license_comment text_variable header comment_start next_heading)
    set(text "${${text_variable}}")
    string(FIND "${text}" "\n${header}:\n\n" header_start)
    if(header_start EQUAL -1)
        return()
    endif()
    string(LENGTH "\n${header}:\n\n" heading_length)
    math(EXPR header_start "${header_start} + ${heading_length}")
    string(SUBSTRING "${text}" 0 ${header_start} before)
    string(SUBSTRING "${text}" ${header_start} -1 header_text)
    set(after "")
    if(NOT next_heading STREQUAL "")
        string(FIND "${header_text}" "\n${next_heading}:\n\n" header_end)
        if(header_end EQUAL -1)
            return()
        endif()
        string(SUBSTRING "${header_text}" ${header_end} -1 after)
        string(SUBSTRING "${header_text}" 0 ${header_end} header_text)
    endif()
    string(FIND "${header_text}" "${comment_start}" comment_begin)
    if(comment_begin EQUAL -1)
        return()
    endif()
    string(SUBSTRING "${header_text}" ${comment_begin} -1 comment)
    string(FIND "${comment}" "*/" comment_length)
    if(comment_length EQUAL -1)
        return()
    endif()
    math(EXPR comment_length "${comment_length} + 2")
    string(SUBSTRING "${comment}" 0 ${comment_length} comment)
    set(${text_variable} "${before}${comment}\n\n${after}" PARENT_SCOPE)
endfunction()

# storage is "static " or empty.
function(append_embedded_file out_source storage variable path)
    file(READ ${path} bytes HEX)
    # Characters rather than a string literal, whose length MSVC limits. 32 on a line.
    string(REGEX REPLACE "([0-9a-f][0-9a-f])" "'\\\\x\\1'," bytes "${bytes}")
    string(REPEAT "[^,]*," 32 one_line)
    string(REGEX REPLACE "(${one_line})" "\\1\n" bytes "${bytes}")
    set(${out_source} "${${out_source}}\n${storage}const char ${variable}[] = {\n${bytes}'\\0'};\n" PARENT_SCOPE)
endfunction()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS data/quirks.json data/THIRD_PARTY_NOTICES.txt LICENSE)
set(embedded_source "// Written by CMakeLists.txt.\n#include \"embedded_files.h\"\n")
append_embedded_file(embedded_source "" embedded_quirks ${CMAKE_CURRENT_SOURCE_DIR}/data/quirks.json)
set(license_entries "")
set(license_index 0)
foreach(entry IN LISTS license_files)
    string(REPLACE "|" ";" entry "${entry}")
    list(GET entry 0 license_name)
    list(GET entry 1 license_path)
    if(EXISTS ${license_path})
        file(READ ${license_path} license_text)
        keep_only_license_comment(license_text stb_image.h
            "/*\n------------------------------------------------------------------------------\nThis software is available under 2 licenses"
            LICENSE)
        keep_only_license_comment(license_text SDL_opengles2_gl2.h "/*\n** Copyright" SDL_opengles2_gl2platform.h)
        keep_only_license_comment(license_text SDL_opengles2_gl2platform.h "/*\n** Copyright" "")
        set(shown_path ${CMAKE_CURRENT_BINARY_DIR}/licenses/${license_index}.txt)
        file(WRITE ${shown_path} "${license_text}")
        append_embedded_file(embedded_source "static " license_${license_index} ${shown_path})
        string(APPEND license_entries "    {\"${license_name}\", license_${license_index}},\n")
        math(EXPR license_index "${license_index} + 1")
    elseif(CAPTURE_VIEWER_OFFICIAL_RELEASE)
        message(FATAL_ERROR "The license of ${license_name} is missing: ${license_path}")
    endif()
endforeach()
string(APPEND embedded_source "\nconst EmbeddedLicense embedded_licenses[] = {\n${license_entries}};\n"
    "const int embedded_license_count = ${license_index};\n")
file(CONFIGURE OUTPUT embedded_files.c CONTENT "${embedded_source}" @ONLY)

# The fonts of the user interface, in a file of their own because they are large and hardly ever change.
set(font_files
    "embedded_font_text|Inter-Regular.ttf"
    "embedded_font_title|Inter-SemiBold.ttf"
    "embedded_font_monospace|JetBrainsMono-Regular.ttf"
)
set(embedded_font_source "// Written by CMakeLists.txt.\n#include \"embedded_files.h\"\n")
foreach(entry IN LISTS font_files)
    string(REPLACE "|" ";" entry "${entry}")
    list(GET entry 0 font_variable)
    list(GET entry 1 font_file)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS data/fonts/${font_file})
    append_embedded_file(embedded_font_source "static " ${font_variable}_data ${CMAKE_CURRENT_SOURCE_DIR}/data/fonts/${font_file})
    string(APPEND embedded_font_source "const EmbeddedFont ${font_variable} = "
        "{\"${font_file}\", ${font_variable}_data, (int)sizeof(${font_variable}_data) - 1};\n")
endforeach()
file(CONFIGURE OUTPUT embedded_fonts.c CONTENT "${embedded_font_source}" @ONLY)

# Core: everything except the entry point and UI, so tests link the same code the app runs.

add_library(capture_viewer_core STATIC
    src/audio.c
    src/audio.h
    src/capture.c
    src/capture.h
    ${CMAKE_CURRENT_BINARY_DIR}/embedded_files.c
    ${CMAKE_CURRENT_BINARY_DIR}/embedded_fonts.c
    src/embedded_files.h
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
    src/notes.c
    src/notes.h
    src/settings.c
    src/settings.h
    src/ui.c
    src/ui.h
    src/ui_backend.cpp
    src/ui_backend.h
)
target_link_libraries(capture_viewer PRIVATE capture_viewer_core cimgui cjson capture_viewer_options)
target_compile_definitions(capture_viewer PRIVATE CAPTURE_VIEWER_VERSION="${PROJECT_VERSION}"
    CAPTURE_VIEWER_VERSION_NUMBERS=${PROJECT_VERSION_MAJOR},${PROJECT_VERSION_MINOR},${PROJECT_VERSION_PATCH},0)
set(build_commit_header ${CMAKE_CURRENT_BINARY_DIR}/generated/build_commit.h)
add_custom_target(capture_viewer_build_commit
    COMMAND ${CMAKE_COMMAND} -DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR} -DHEADER=${build_commit_header}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/write_build_commit.cmake
    BYPRODUCTS ${build_commit_header}
    VERBATIM)
add_dependencies(capture_viewer capture_viewer_build_commit)
target_include_directories(capture_viewer PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)
if(WIN32)
    # MiniDumpWriteDump for the crash dump in diagnostics.c, and hashes and signatures in install.c. Part of Windows,
    # not third-party dependencies.
    target_link_libraries(capture_viewer PRIVATE dbghelp bcrypt)
    if(CAPTURE_VIEWER_OFFICIAL_RELEASE)
        target_compile_definitions(capture_viewer PRIVATE CAPTURE_VIEWER_CAN_UPDATE=1)
    endif()
    target_sources(capture_viewer PRIVATE src/app_resources.rc src/install.c src/install.h src/taskbar.c src/taskbar.h
        src/update_keys.h)
endif()
# A windowed app in every configuration: the log shows in the app's log panel and log file. Started from a
# terminal, log_init attaches to that terminal's console instead.
set_target_properties(capture_viewer PROPERTIES WIN32_EXECUTABLE TRUE)

# Tests

include(CTest)
if(BUILD_TESTING)
    add_executable(capture_viewer_tests tests/test_core.c src/notes.c src/settings.c src/ui.c)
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
        # Updates of a stand-in app from a made-up release signed with keys made for the run, interrupted at every step,
        # and versions that fail to start. No network.
        add_executable(install_test_app tests/install_test_app.c src/install.c)
        add_executable(install_tests tests/test_install.c src/install.c)
        foreach(target IN ITEMS install_test_app install_tests)
            target_link_libraries(${target} PRIVATE capture_viewer_core capture_viewer_options bcrypt)
        endforeach()
        add_test(NAME capture_viewer_install_tests COMMAND install_tests $<TARGET_FILE:install_test_app>)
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
    # The update popup (issue #87) over the overlay, for a made-up newer release. No network.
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
