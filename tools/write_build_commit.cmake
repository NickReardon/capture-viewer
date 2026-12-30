# Writes the commit of a build into HEADER. Runs with every build (cmake -P), so the commit stays right without
# configuring again. A + after the commit means that tracked files had changes. Only a new value touches the file.

set(commit "")
# A pull request build on GitHub checks out a temporary merge commit. The event names the commit that was pushed.
if(DEFINED ENV{GITHUB_EVENT_PATH} AND EXISTS "$ENV{GITHUB_EVENT_PATH}")
    file(READ "$ENV{GITHUB_EVENT_PATH}" event)
    string(JSON pushed_commit ERROR_VARIABLE json_error GET "${event}" pull_request head sha)
    if(NOT json_error)
        string(SUBSTRING "${pushed_commit}" 0 7 commit)
    endif()
endif()
if(commit STREQUAL "")
    # --exclude leaves out the tags, so this is always the hash. Without Git it stays empty.
    execute_process(COMMAND git describe --always --abbrev=7 --exclude=* --dirty=+
        WORKING_DIRECTORY ${SOURCE_DIR} OUTPUT_VARIABLE commit OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
endif()
if(commit STREQUAL "")
    set(commit "unknown")
endif()
file(CONFIGURE OUTPUT ${HEADER} CONTENT "// Written by tools/write_build_commit.cmake.\n#define CAPTURE_VIEWER_COMMIT \"${commit}\"\n" @ONLY)
