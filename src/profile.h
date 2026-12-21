// Tracy profiler hooks. They compile to nothing unless the CAPTURE_VIEWER_TRACY CMake option is on, which
// only the profile presets turn on. This is the only file that includes Tracy, so a change of Tracy API
// (GPU zones, the C++ client) lands here and not at every call site.
//
// Tracy keys zone, plot and frame mark names by pointer, so each name is a string literal used at one site.
// Threads need no naming call: Tracy reads the names SDL_CreateThread gives them.
#pragma once

#if CAPTURE_VIEWER_HAS_TRACY

#include <tracy/TracyC.h>

// Declares the zone's context variable, so a zone opens and closes in one block with no jump past its end.
#define PROFILE_ZONE_BEGIN(zone, name) TracyCZoneN(zone, name, 1)
#define PROFILE_ZONE_END(zone) TracyCZoneEnd(zone)
#define PROFILE_FRAME_MARK() TracyCFrameMark
#define PROFILE_FRAME_MARK_NAMED(name) TracyCFrameMarkNamed(name)
#define PROFILE_PLOT(name, value) TracyCPlot(name, (double)(value))
#define PROFILE_MESSAGE(text, length) TracyCMessage(text, length)
#define PROFILE_MESSAGE_LITERAL(text) TracyCMessageL(text)

#else

#define PROFILE_ZONE_BEGIN(zone, name) ((void)0)
#define PROFILE_ZONE_END(zone) ((void)0)
#define PROFILE_FRAME_MARK() ((void)0)
#define PROFILE_FRAME_MARK_NAMED(name) ((void)0)
#define PROFILE_PLOT(name, value) ((void)0)
#define PROFILE_MESSAGE(text, length) ((void)0)
#define PROFILE_MESSAGE_LITERAL(text) ((void)0)

#endif
