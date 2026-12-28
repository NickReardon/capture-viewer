// THROWAWAY PROTOTYPE, not for merging. One WebView2 page in its own floating window over the video, to find out
// which hosting mode the planned overlay can rely on. Windows only.
//
// F2 shows or hides the browser, F3 pins it (stays visible, mouse and keys go to the viewer), F4 cycles the opacity.
// CAPTURE_VIEWER_BROWSER_TEST=1 runs the scripted checks instead, about 7 minutes, and exits. The script sends a few
// clicks and key presses, only while the viewer or the browser has focus.
// CAPTURE_VIEWER_BROWSER_TEST=latency runs about 2 minutes of borderless and exclusive for PresentMon, with no input.
#pragma once

#include <SDL3/SDL_events.h>
#include <SDL3/SDL_video.h>

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct BrowserTestStep
{
    // In: the viewer's running totals.
    Uint64 presented_count;
    Uint64 skipped_count;
    double latency_sum_ms;
    // Out: the window mode the script wants, and whether it has finished.
    bool wants_fullscreen;
    bool wants_exclusive;
    bool is_finished;
} BrowserTestStep;

bool browser_prototype_init(SDL_Window* viewer);
// Returns true when the key belongs to the prototype.
bool browser_prototype_handle_key(SDL_Keycode key);
void browser_prototype_shutdown(void);

bool browser_test_is_enabled(void);
void browser_test_count_viewer_event(const SDL_Event* event);
// Once per main loop. Main thread only.
void browser_test_advance(BrowserTestStep* step);

#ifdef __cplusplus
}
#endif
