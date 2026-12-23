// The app's side of the Windows install layout (issue #89), which src/launcher.c describes. Windows only.
#pragma once

#include "update.h"

#include <SDL3/SDL_video.h>

// A new version is on trial until its main loop has run this long.
#define INSTALL_TRIAL_NS (5 * SDL_NS_PER_SECOND)

// Finds the install this process runs from. Outside one, such as in a build folder, the other calls do nothing.
void install_init(void);
// Makes a taskbar pin of this window start the launcher rather than the exe in "current".
void install_set_window_relaunch(SDL_Window* window);
// Ends the trial, so the launcher no longer rolls this version back.
void install_record_started_ok(const ReleaseVersion* version);
