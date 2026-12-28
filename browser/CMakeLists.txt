# THROWAWAY PROTOTYPE, not for merging. The CEF browser helper, in its own folder next to the viewer. Only added with
# CAPTURE_VIEWER_CEF_PROTOTYPE=ON, so a normal build never downloads or sees CEF.

# The SHA-256 is of the file whose SHA-1 matches the one published at cef-builds.spotifycdn.com.
FetchContent_Declare(cef
    URL https://cef-builds.spotifycdn.com/cef_binary_158.0.7%2Bg8900448%2Bchromium-158.0.8127.108_windows64_minimal.tar.bz2
    URL_HASH SHA256=023833365c59078555fc083642083dfdd047213bc91f2fbf54074089bfc3e9af
    DOWNLOAD_NAME cef.tar.bz2
    SOURCE_SUBDIR do-not-add-subdirectory
)
FetchContent_MakeAvailable(cef)

# CEF's own settings, which stay in this folder's scope. The runtime comes from CMake instead of a second /M flag.
set(CEF_ROOT ${cef_SOURCE_DIR})
set(CMAKE_CXX_STANDARD 20) # What CEF asks for, so its own flag does not override another one.
set(CEF_RUNTIME_LIBRARY_FLAG "" CACHE STRING "" FORCE)
set(USE_ATL OFF CACHE BOOL "" FORCE)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
list(APPEND CMAKE_MODULE_PATH ${CEF_ROOT}/cmake)
find_package(CEF REQUIRED)
add_subdirectory(${CEF_LIBCEF_DLL_WRAPPER_PATH} libcef_dll_wrapper)

add_library(capture_viewer_browser SHARED browser_helper.cpp browser_shared.h)
SET_LIBRARY_TARGET_PROPERTIES(capture_viewer_browser)
target_link_libraries(capture_viewer_browser PRIVATE libcef_dll_wrapper ${CEF_LIB_RELEASE} ${CEF_STANDARD_LIBS})

set(helper_folder ${CMAKE_BINARY_DIR}/browser_helper)
set_target_properties(capture_viewer_browser PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${helper_folder})
# The minimal package has no debug binaries, and CEF's C interface works from either configuration.
COPY_FILES(capture_viewer_browser "${CEF_BINARY_FILES}" ${CEF_BINARY_DIR_RELEASE} ${helper_folder})
COPY_FILES(capture_viewer_browser "${CEF_RESOURCE_FILES}" ${CEF_RESOURCE_DIR} ${helper_folder})
# CEF's signed starter: it sets up the sandbox and loads the DLL that has its own name.
COPY_SINGLE_FILE(capture_viewer_browser ${CEF_BINARY_DIR_RELEASE}/bootstrap.exe ${helper_folder}/capture_viewer_browser.exe)

if(BUILD_TESTING)
    add_executable(browser_shared_tests test_browser_shared.c)
    target_link_libraries(browser_shared_tests PRIVATE capture_viewer_options)
    add_test(NAME browser_shared_tests COMMAND browser_shared_tests)
endif()
