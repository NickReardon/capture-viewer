// THROWAWAY PROTOTYPE, not for merging. Shows the page of the CEF browser helper (browser/) inside the viewer's own
// picture, to measure what that costs. Windows only, main thread only.
//
// F2 shows or hides the browser, F3 pins it: it stays visible and input goes to the viewer again.
// CAPTURE_VIEWER_BROWSER_TEST=smoke runs scripted checks in a small window.
// CAPTURE_VIEWER_BROWSER_TEST=latency runs the PresentMon cases in borderless fullscreen, about 4 minutes.
// CAPTURE_VIEWER_BROWSER_TEST=rehearsal runs the same cases shortened, in a small window.
// CAPTURE_VIEWER_BROWSER_DISPLAY=<n> picks the display of a test, counted from 0.
// CAPTURE_VIEWER_BROWSER_CLIP_PAGE=<address> is the page of the local clip case, which is skipped without it.
// CAPTURE_VIEWER_BROWSER_OUTPUT=<folder> gets the helper's logs and the screenshots.
#pragma once

#include "settings.h"

#include <SDL3/SDL_events.h>
#include <SDL3/SDL_gpu.h>
#include <SDL3/SDL_video.h>

#include <stdbool.h>

typedef struct BrowserTestStep
{
    // In: the viewer's running totals.
    Uint64 presented_count;
    Uint64 skipped_count;
    double latency_sum_ms;
    // Out.
    bool wants_fullscreen;
    bool is_finished;
    bool has_failed;
    const char* screenshot_path; // Not NULL when the script wants a picture of the window.
} BrowserTestStep;

bool browser_test_is_enabled(void);
// Places a test's window, which was created hidden, and shows it without giving it focus.
void browser_test_show_window(SDL_Window* window);
void browser_test_advance(BrowserTestStep* step);

void browser_prototype_init(SDL_Window* window, SDL_GPUDevice* device);
void browser_prototype_shutdown(void);
bool browser_prototype_is_visible(void);
bool browser_prototype_is_interactive(void);
// Returns true when the event belongs to the browser. overlay_has_input: the settings overlay wants it first.
bool browser_prototype_handle_event(const SDL_Event* event, bool overlay_has_input);
// Copies the newest finished page picture for the next draw, if there is one. Never waits. Called after a video frame
// was presented, so the copy does not delay that frame. Returns true when the window should be drawn again.
bool browser_prototype_take_frame(void);
// Adds the page to the current ImGui frame, below every ImGui window.
void browser_prototype_draw(void);
typedef struct AppsBarResult
{
    bool is_hovered;
    bool wants_screenshot;
} AppsBarResult;
// A column of icons at the right edge: settings, browser, log and screenshot, and the pin while the browser shows.
AppsBarResult browser_prototype_draw_apps_bar(Settings* settings, float scale);
// Outside a render pass, before the draw data is rendered.
void browser_prototype_upload(SDL_GPUCommandBuffer* command_buffer);
