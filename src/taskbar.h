// The Windows taskbar over a borderless fullscreen window (issue #106). Windows only, main thread only.
#pragma once

#include <SDL3/SDL_video.h>

#include <stdbool.h>

typedef enum TaskbarMode
{
    TASKBAR_MODE_AUTOMATIC, // Windows decides: covered by a fullscreen window, shown otherwise.
    TASKBAR_MODE_SHOWN,     // Over the fullscreen window.
    TASKBAR_MODE_COVERED    // Under the fullscreen window.
} TaskbarMode;

// The window keeps its size. Windows does not cover a taskbar that has focus, so call this with the window focused.
bool taskbar_set_mode(SDL_Window* window, TaskbarMode mode);
// Whether the mouse is on the taskbar of the window's display, or on a preview the taskbar opened.
bool taskbar_is_mouse_over(SDL_Window* window);
// Logs what is at the mouse if that is where the taskbar shows. For the case that the controls hide and the taskbar stays.
void taskbar_log_mouse(SDL_Window* window, TaskbarMode mode);
void taskbar_shutdown(void);
