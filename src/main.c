// Capture Viewer entry point: window, main loop, settings diff and diagnostics.
// The main thread owns events, UI, settings, GPU upload, render and present (ADR 0004).

#include "audio.h"
#include "build_commit.h"
#include "capture.h"
#include "diagnostics.h"
#include "embedded_files.h"
#if defined(_WIN32)
#include "install.h"
#endif
#include "log.h"
#include "profile.h"
#include "render.h"
#include "settings.h"
#if defined(_WIN32)
#include "taskbar.h"
#endif
#include "ui.h"
#include "ui_backend.h"
#include "update.h"

#if !defined(_WIN32)
#include "app_icon_pixels.h"
#endif

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <stdio.h>

typedef struct FrameStatistics
{
    Uint64 window_start_ns;
    Uint64 window_start_sequence;
    // Totals since the mode opened, for the command line summary.
    Uint64 total_first_ns;
    Uint64 total_first_sequence;
    Uint64 total_last_ns;
    Uint64 total_presented;
    double total_latency_sum_ms;
    double total_latency_max_ms;
    Uint64 mode_opened_ns;       // When the current mode started delivering, for the heartbeat.
    Uint64 next_heartbeat_ns;
    Uint32 presented_in_window;
    double latency_sum_ms;
    double latency_max_ms;
    Uint64 last_sequence;
    Uint64 skipped_frame_count;
    float frame_rate;
    float delivered_frame_rate;
    Uint32 under_delivering_seconds;
    float average_latency_ms;
    float maximum_latency_ms;
} FrameStatistics;

// Delivered rate check for Auto (ADR 0007). Runs on the main thread from presented frames, using the
// capture sequence numbers, so frames the display skipped still count as delivered.
typedef struct AutoModeProbe
{
    bool is_measuring;
    Uint64 start_ns;       // First frame seen after the open, 0 until it arrives.
    Uint64 start_sequence;
    Uint64 start_empty_packet_total;
    int demotion_count;    // Demotions since the last open the user caused.
} AutoModeProbe;

// Long enough to read, short enough not to sit over the game.
#define MODE_NOTICE_NS (4 * SDL_NS_PER_SECOND)

// After a failed update check. One that got an answer was the last of this launch.
#define UPDATE_RETRY_NS ((Uint64)3600 * SDL_NS_PER_SECOND)

// Long enough to average out a slow start, short enough that a bad pick is replaced quickly.
#define AUTO_MODE_PROBE_SECONDS 3u
// Packets, real and empty, before empty MJPEG packets give an early verdict. Half a second at 60 fps.
#define AUTO_MODE_EMPTY_PACKET_SAMPLE 30u

// Lost device and no-signal recovery (issue #9). Main thread only. Every reopen goes through the command
// flag like any other open (ADR 0004).
typedef struct DeviceRecovery
{
    bool is_active;
    bool is_close_pending;  // Close refused while another command was pending, asked again each loop.
    bool is_reopen_pending; // A reopen was requested, recovery ends at its first frame.
    char device_name[DEVICE_NAME_CAPACITY]; // A replugged device gets a new SDL id, so it is found by name.
    Uint64 lost_ns;
    Uint64 next_attempt_ns; // 0 while an attempt is in flight.
    Uint64 backoff_ns;
    Uint32 attempt_count;
    Uint32 recovered_count; // Whole run, for the test summary.
} DeviceRecovery;

// Under the 500 ms the "No signal" screen must appear within, counting the main loop's 100 ms wait.
#define NO_SIGNAL_NS SDL_MS_TO_NS(300)
// A device that is open but sends nothing this long is reopened. Longer than a slow device's first frame.
#define STALL_REOPEN_NS (2 * SDL_NS_PER_SECOND)
// Attempts logged at Info. Later ones, every 5 s at the backoff cap, go to Verbose.
#define RECOVERY_LOGGED_ATTEMPTS 8u

typedef struct App
{
    SDL_Window* window;
    RenderContext render;
    CaptureContext capture;
    CaptureReplaySource replay_source; // Loaded from --replay, read by the capture thread.
    bool has_replay_source;
    AudioContext audio;
    DeviceCatalog catalog;
    Settings settings;
    Settings settings_previous;
    SettingsStore store;          // store.path is empty when persistence is off for this launch.
    Notes notes;                  // Keeps its pins and recents in store.
    bool persistence_enabled;
    bool device_changed_by_app;   // Set when app_select_default_devices changed a device this frame.
    bool capture_reconfigure_pending;
    bool audio_reconfigure_pending;
    const char* capture_state;
    char active_mode[96];
    SDL_CameraSpec requested_spec;
    const CaptureFrame* pending_frame; // Main thread's pool slot, valid until the next take.
    // The newest taken frame, kept after it is presented for the eyedropper. Main's slot stays main's
    // until the next take, so reading its planes is safe. NULL once the video is cleared.
    const CaptureFrame* shown_frame;
    char eyedropper_message[128];
    SDL_Cursor* eyedropper_cursor;  // Crosshair, created at startup. NULL leaves the arrow.
    bool eyedropper_cursor_shown;
    // Copied from the last frame so color resolution never reads a slot the capture thread may own.
    ColorRange last_reported_range;
    ColorMatrix last_reported_matrix;
    int last_frame_height;
    ColorRange quirk_range;   // For the open device and format. UNKNOWN = no entry sets it.
    ColorMatrix quirk_matrix;
    SDL_CameraID range_switch_undone_id;          // Device whose automatic switch was undone this session.
    DeviceQuirks quirks;
    CaptureRangeDetector range_detector;          // Reset each time a mode opens.
    Uint64 range_switch_hint_until_ns;            // Hidden-overlay hint shows until then.
    FrameStatistics statistics;
    AutoModeProbe auto_probe;
    DeviceRecovery recovery;
    bool is_device_running;  // Between OPENED and the next CLOSED, DEVICE_LOST or OPEN_FAILED.
    bool is_device_closed;   // Nothing open and no open requested, so the camera subsystem may restart.
    bool is_signal_lost;     // The "No signal" screen shows. Also shows while recovery is active.
    bool keeps_windows_for_screenshot; // Draws the open windows once more without the controls.
    Uint64 signal_lost_ns;
    Uint64 last_frame_ns;    // When the newest frame was ready, or the open when none arrived since.
    // Corner notice after every mode open: resolution, frame rate and format.
    char mode_notice[112];
    Uint64 mode_notice_until_ns; // 0 = not shown.
    bool range_switched_by_detection;             // Range override is Full because detection set it.
    bool range_switch_hint_logged;
    bool window_needs_redraw;
    bool camera_catalog_dirty;
    bool audio_catalog_dirty;
    bool imgui_ready;
    bool running;
    bool is_newest_release_bad; // It was rolled back, so it is not offered.
    // Corner notice for screenshot results (issue #14).
    char screenshot_notice[COMMAND_LINE_PATH_CAPACITY + 64];
    Uint64 screenshot_notice_until_ns; // 0 = not shown.
    // Updates (issue #87).
    char update_error[256];
    char update_check_message[320];
    Uint64 next_update_check_ns; // SDL_MAX_UINT64 once a check got an answer.
    // Hover controls (issue #49): shown while the mouse moves, until then.
    Uint64 hover_controls_until_ns; // 0 = hidden.
    Uint64 mouse_ignored_until_ns;  // After "Hide", because the mouse is still moving then. Clicks and keys still work.
    Uint64 last_draw_ns;
    HoverControlsAction hover_controls_action;
#if defined(_WIN32)
    TaskbarMode taskbar_mode;
    float mouse_rest_x; // On the desktop. Follows the mouse in steps of MOUSE_REST_DISTANCE.
    float mouse_rest_y;
#endif
    UpdateState update_state;
    // UI scale (issue #63). The style before scaling, since ScaleAllSizes multiplies what is there.
    float ui_scale;      // Applied scale, 0 before the first apply.
    ImGuiStyle base_style;

    // Command line test run.
    const CommandLineOptions* options;
    bool command_line_applied;
    bool is_test_run;
    bool screenshot_done;
    bool window_screenshot_requested;
    bool window_screenshot_done;
    bool checked_for_updates_by_hand; // With the "Check now" button, since the launch.
    bool started_ok; // The main loop ran for INSTALL_TRIAL_NS. Windows only.
    bool restart_requested; // Start the installed update once everything is shut down.
    Uint64 started_ns;
    Uint64 capture_opened_ns;
    CaptureDeviceClaim device_claim; // The video device this instance has open, so others leave it alone.
    Uint64 claims_checked_ns;        // When CameraEntry.is_claimed_elsewhere was last refreshed.
    int exit_code;
    ReleaseVersion version; // This build's own.
} App;

// Helpers

static float app_display_refresh_hz(const App* app)
{
    const SDL_DisplayMode* display_mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(app->window));
    return display_mode != NULL ? display_mode->refresh_rate : 0.0f;
}

static CameraEntry* app_find_camera(App* app, SDL_CameraID camera_id)
{
    for (int camera_index = 0; camera_index < app->catalog.camera_count; ++camera_index)
    {
        if (app->catalog.cameras[camera_index].id == camera_id)
        {
            return &app->catalog.cameras[camera_index];
        }
    }
    return NULL;
}

// Instances (issue 64)

#define DEVICE_CLAIM_CHECK_INTERVAL_NS (2 * SDL_NS_PER_SECOND)

static void app_refresh_claimed_devices(App* app)
{
    app->claims_checked_ns = SDL_GetTicksNS();
    for (int camera_index = 0; camera_index < app->catalog.camera_count; ++camera_index)
    {
        CameraEntry* camera = &app->catalog.cameras[camera_index];
        const bool is_claimed_elsewhere = camera->claim_key != 0 && camera->claim_key != app->device_claim.key &&
                                          capture_is_device_claimed(camera->claim_key);
        if (is_claimed_elsewhere != camera->is_claimed_elsewhere)
        {
            camera->is_claimed_elsewhere = is_claimed_elsewhere;
            app->window_needs_redraw = true; // The device picker shows it.
        }
    }
}

static bool app_is_automatic_mode(const App* app)
{
    return app->settings.manual_mode.format == SDL_PIXELFORMAT_UNKNOWN;
}

static bool app_resolve_capture_spec(const App* app, SDL_CameraSpec* out_spec)
{
    const CameraEntry* camera = device_catalog_find_camera(&app->catalog, app->settings.camera_id);
    if (camera == NULL)
    {
        return false;
    }
    if (app->settings.manual_mode.format != SDL_PIXELFORMAT_UNKNOWN)
    {
        // ADR 0007: a manual choice is never replaced automatically, only used while the device offers it.
        for (int mode_index = 0; mode_index < camera->mode_count; ++mode_index)
        {
            if (SDL_memcmp(&camera->modes[mode_index], &app->settings.manual_mode, sizeof(SDL_CameraSpec)) == 0)
            {
                *out_spec = camera->modes[mode_index];
                return true;
            }
        }
        return false;
    }
    if (camera->preferred_mode_index < 0)
    {
        return false;
    }
    *out_spec = camera->modes[camera->preferred_mode_index];
    return true;
}

// True when the current camera's spec is NV12 the OS likely decodes from MJPEG, so its frames carry
// JPEG artifacts that deblocking can treat.
static bool app_is_spec_likely_decoded(const App* app, const SDL_CameraSpec* spec)
{
    const CameraEntry* camera = device_catalog_find_camera(&app->catalog, app->settings.camera_id);
    if (camera == NULL)
    {
        return false;
    }
    for (int mode_index = 0; mode_index < camera->mode_count; ++mode_index)
    {
        if (SDL_memcmp(&camera->modes[mode_index], spec, sizeof(SDL_CameraSpec)) == 0)
        {
            return camera_mode_is_likely_decoded(camera, mode_index);
        }
    }
    return false;
}

// The device to use after a catalog refresh: the current one while it is present and is the one the
// user saved, otherwise the saved one when present, otherwise the fallback. A change made in the overlay
// that the settings diff has not recorded yet (current differs from previous) is kept.
static SDL_AudioDeviceID app_restore_audio_device(const AudioDeviceEntry* entries, int count, SDL_AudioDeviceID current,
                                                  SDL_AudioDeviceID previous, const char* saved_name)
{
    const char* current_name = device_catalog_find_audio_name(entries, count, current);
    const SDL_AudioDeviceID saved = saved_name[0] != '\0' ? device_catalog_find_audio_id(entries, count, saved_name) : 0;
    if (current != 0 && current_name == NULL)
    {
        return saved;
    }
    if (saved != 0 && current != previous)
    {
        return current;
    }
    if (saved != 0 && (current_name == NULL || SDL_strcmp(current_name, saved_name) != 0))
    {
        return saved;
    }
    return current;
}

static void app_select_default_devices(App* app)
{
    Settings* settings = &app->settings;
    const Settings* previous = &app->settings_previous;
    const SettingsStore* store = &app->store;
    const Settings before = *settings;

    // Names, not IDs, because two identical units share a name and the user may have picked the second.
    // Devices another instance has open count as absent.
    const CameraEntry* current_camera = device_catalog_find_camera(&app->catalog, settings->camera_id);
    if (current_camera != NULL && current_camera->is_claimed_elsewhere)
    {
        current_camera = NULL;
    }
    const CameraEntry* saved_camera = device_catalog_find_free_camera_by_name(&app->catalog, store->video_device_name);
    const bool is_saved_camera = current_camera != NULL && SDL_strcmp(current_camera->name, store->video_device_name) == 0;
    if (current_camera == NULL && app->recovery.is_active)
    {
        // Wait for the lost device rather than switch to another one. A replugged device comes back under a
        // new id with the same name. It is the same device, so the id changes without a device switch and
        // its profile and manual mode stay (ADR 0007).
        const CameraEntry* returned_camera = device_catalog_find_free_camera_by_name(&app->catalog, app->recovery.device_name);
        if (returned_camera != NULL)
        {
            LOG_INFO(LOG_CHANNEL_DEVICE, "%s is back in the device list", returned_camera->name);
            settings->camera_id = returned_camera->id;
            app->settings_previous.camera_id = returned_camera->id;
            if (app->recovery.next_attempt_ns != 0)
            {
                app->recovery.next_attempt_ns = SDL_GetTicksNS();
            }
        }
    }
    else if (current_camera == NULL ||
        (saved_camera != NULL && !is_saved_camera && settings->camera_id == previous->camera_id))
    {
        SDL_CameraID fallback_id = 0;
        for (int camera_index = 0; camera_index < app->catalog.camera_count && fallback_id == 0; ++camera_index)
        {
            if (!app->catalog.cameras[camera_index].is_claimed_elsewhere)
            {
                fallback_id = app->catalog.cameras[camera_index].id;
            }
        }
        const SDL_CameraID camera_id = saved_camera != NULL ? saved_camera->id : fallback_id;
        if (camera_id != settings->camera_id)
        {
            settings->camera_id = camera_id;
            SDL_zero(settings->manual_mode);
        }
    }
    if (settings->audio_input_follows_camera)
    {
        const CameraEntry* camera = device_catalog_find_camera(&app->catalog, settings->camera_id);
        settings->audio_input_id = camera != NULL ? device_catalog_match_recording_device(&app->catalog, camera->name) : 0;
    }
    else
    {
        settings->audio_input_id =
            app_restore_audio_device(app->catalog.recording_devices, app->catalog.recording_device_count,
                                     settings->audio_input_id, previous->audio_input_id, store->audio_input_name);
    }
    settings->audio_output_id =
        app_restore_audio_device(app->catalog.playback_devices, app->catalog.playback_device_count,
                                 settings->audio_output_id, previous->audio_output_id, store->audio_output_name);

    if (settings->camera_id != before.camera_id || settings->audio_input_id != before.audio_input_id ||
        settings->audio_output_id != before.audio_output_id)
    {
        app->device_changed_by_app = true;
    }
}

// Claims the device before it opens. When another instance holds it, marks it, picks another device
// the way a catalog refresh does and returns false.
// Ceiling: the claim moves to the new device when the open is requested, a few milliseconds before the
// capture thread closes the old one, so another instance picking the old device in that window opens it
// shared. Upgrade: release the old claim on CAPTURE_EVENT_OPENED for the new device.
static bool app_claim_camera(App* app, SDL_CameraID camera_id)
{
    CameraEntry* camera = app_find_camera(app, camera_id);
    if (camera == NULL || camera->claim_key == 0)
    {
        capture_release_device_claim(&app->device_claim); // The replay source needs no claim.
        return true;
    }
    if (camera->claim_key == app->device_claim.key)
    {
        return true;
    }
    if (capture_claim_device(&app->device_claim, camera->claim_key))
    {
        LOG_INFO(LOG_CHANNEL_DEVICE, "Claimed '%s' for this window", camera->name);
        return true;
    }
    LOG_WARNING(LOG_CHANNEL_DEVICE, "'%s' is in use by another window, choosing another device", camera->name);
    camera->is_claimed_elsewhere = true;
    app_select_default_devices(app);
    return false;
}

static void app_resolve_color(const App* app, ColorRange* out_range, ColorMatrix* out_matrix)
{
    // ADR 0008 order: user override, then quirks entry, then reported value, then limited range and
    // BT.709 for HD, BT.601 for SD.
    ColorRange range = app->settings.range_override;
    if (range == COLOR_RANGE_UNKNOWN)
    {
        range = app->quirk_range;
    }
    if (range == COLOR_RANGE_UNKNOWN)
    {
        range = app->last_reported_range;
    }
    if (range == COLOR_RANGE_UNKNOWN)
    {
        range = COLOR_RANGE_LIMITED;
    }
    ColorMatrix matrix = app->settings.matrix_override;
    if (matrix == COLOR_MATRIX_UNKNOWN)
    {
        matrix = app->quirk_matrix;
    }
    if (matrix == COLOR_MATRIX_UNKNOWN)
    {
        matrix = app->last_reported_matrix;
    }
    if (matrix == COLOR_MATRIX_UNKNOWN)
    {
        matrix = (app->last_frame_height > 0 && app->last_frame_height < 720) ? COLOR_MATRIX_BT601 : COLOR_MATRIX_BT709;
    }
    *out_range = range;
    *out_matrix = matrix;
}

// How long the hidden-overlay hint stays up after an automatic switch.
#define RANGE_SWITCH_HINT_NS (10 * SDL_NS_PER_SECOND)

// Automatic range detection (ADR 0008). Runs only while Range is Auto and resolves to limited. When it
// finds full range values it sets the Range override to Full, which the profile keeps, so detection
// stops for that device. Undo returns Range to Auto and stops detection for the device this session.
static void app_detect_range(App* app, const CaptureFrame* frame)
{
    CaptureRangeDetector* detector = &app->range_detector;
    if (detector->is_finished)
    {
        return;
    }
    ColorRange range;
    ColorMatrix matrix;
    app_resolve_color(app, &range, &matrix);
    const char* skip_reason = NULL;
    if (app->settings.range_override != COLOR_RANGE_UNKNOWN)
    {
        skip_reason = "Range is set by hand";
    }
    else if (app->settings.camera_id == app->range_switch_undone_id)
    {
        skip_reason = "the automatic switch was undone for this device";
    }
    else if (range != COLOR_RANGE_LIMITED)
    {
        skip_reason = app->quirk_range != COLOR_RANGE_UNKNOWN ? "the quirks file sets the range"
                                                              : "the device reports full range";
    }
    if (skip_reason != NULL)
    {
        detector->is_finished = true;
        LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Range detection skipped for %s: %s", app->active_mode, skip_reason);
        return;
    }
    if (detector->first_frame_ns == 0)
    {
        LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Range detection started for %s: range resolves to limited, sampling for %d s",
                 app->active_mode, (int)(CAPTURE_RANGE_DETECTION_NS / SDL_NS_PER_SECOND));
    }
    const Uint64 now_ns = SDL_GetTicksNS();
    if (capture_range_detector_add_frame(detector, frame, now_ns))
    {
        // Goes through settings_apply_changes like an overlay edit, so the profile records it.
        app->settings.range_override = COLOR_RANGE_FULL;
        app->range_switched_by_detection = true;
        app->range_switch_hint_until_ns = now_ns + RANGE_SWITCH_HINT_NS;
        app->range_switch_hint_logged = false;
        LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Range detection switched %s to full range", app->active_mode);
    }
}

static void app_load_quirks(App* app)
{
    const char* folder = SDL_GetBasePath();
    char path[SETTINGS_PATH_CAPACITY];
    SDL_snprintf(path, sizeof(path), "%s%s", folder != NULL ? folder : "", DEVICE_QUIRKS_FILE_NAME);
    if (folder != NULL && SDL_GetPathInfo(path, NULL))
    {
        device_quirks_load(&app->quirks, path);
    }
    else if (device_quirks_parse(&app->quirks, embedded_quirks, SDL_strlen(embedded_quirks)))
    {
        LOG_INFO(LOG_CHANNEL_DEVICE, "Loaded %d built-in quirks entries", app->quirks.count);
    }
}

// Windows takes the window icon from the executable's icon resource (src/app_resources.rc), which SDL loads for
// its window class and which carries every size from 16 to 256 px. Other platforms get the embedded 64x64
// image, which the window manager scales.
static void app_set_window_icon(SDL_Window* window)
{
#if defined(_WIN32)
    (void)window;
#else
    // SDL_SetWindowIcon copies the pixels, so the surface never writes through the cast.
    SDL_Surface* icon = SDL_CreateSurfaceFrom(APP_ICON_SIZE, APP_ICON_SIZE, SDL_PIXELFORMAT_RGBA32,
                                              (void*)app_icon_pixels, APP_ICON_SIZE * 4);
    if (icon == NULL)
    {
        LOG_WARNING(LOG_CHANNEL_RENDER, "No window icon, surface creation failed: %s", SDL_GetError());
        return;
    }
    if (!SDL_SetWindowIcon(window, icon))
    {
        LOG_WARNING(LOG_CHANNEL_RENDER, "No window icon: %s", SDL_GetError());
    }
    SDL_DestroySurface(icon);
#endif
}

static void app_end_recovery(App* app, const char* reason);

// Windowed, borderless fullscreen or exclusive fullscreen on the window's display (issue #42).
// Exclusive uses the desktop resolution and refresh, so ADR 0007's display-refresh rule sees the same rate in
// every mode. SDL_GPU presents through a flip-model swapchain in both fullscreen kinds, so on Windows exclusive
// differs from borderless only in owning the display mode and minimizing on focus loss.
// Ceiling: no refresh-rate matching to the capture rate. Upgrade: a mode picker, after an ADR 0009 revisit.
static void app_apply_window_mode(App* app)
{
    const Settings* settings = &app->settings;
    const SDL_DisplayMode* fullscreen_mode = NULL;
    SDL_DisplayMode closest_mode;
    if (settings->exclusive_fullscreen)
    {
        const SDL_DisplayID display = SDL_GetDisplayForWindow(app->window);
        const SDL_DisplayMode* desktop_mode = SDL_GetDesktopDisplayMode(display);
        if (desktop_mode != NULL && SDL_GetClosestFullscreenDisplayMode(display, desktop_mode->w, desktop_mode->h,
                                                                        desktop_mode->refresh_rate, true, &closest_mode))
        {
            fullscreen_mode = &closest_mode;
        }
        else
        {
            LOG_WARNING(LOG_CHANNEL_RENDER, "No exclusive fullscreen mode (%s), using borderless", SDL_GetError());
        }
    }
    if (!SDL_SetWindowFullscreenMode(app->window, fullscreen_mode))
    {
        LOG_WARNING(LOG_CHANNEL_RENDER, "SDL_SetWindowFullscreenMode failed: %s", SDL_GetError());
    }
    if (!SDL_SetWindowFullscreen(app->window, settings->fullscreen))
    {
        LOG_WARNING(LOG_CHANNEL_RENDER, "SDL_SetWindowFullscreen failed: %s", SDL_GetError());
    }
    if (!settings->fullscreen)
    {
        LOG_INFO(LOG_CHANNEL_RENDER, "Window mode: windowed");
    }
    else if (fullscreen_mode != NULL)
    {
        LOG_INFO(LOG_CHANNEL_RENDER, "Window mode: exclusive fullscreen %dx%d@%.2f Hz", fullscreen_mode->w,
                 fullscreen_mode->h, (double)fullscreen_mode->refresh_rate);
    }
    else
    {
        LOG_INFO(LOG_CHANNEL_RENDER, "Window mode: borderless fullscreen");
    }
}

// Sizes and text follow the display's content scale times the user's multiplier. Runs between frames
// only: at startup, on a settings change and on SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED.
static void app_apply_ui_scale(App* app)
{
    if (!app->imgui_ready)
    {
        return;
    }
    const float display_scale = SDL_GetWindowDisplayScale(app->window);
    const float pixel_density = SDL_GetWindowPixelDensity(app->window);
    const float scale = settings_effective_ui_scale(display_scale, pixel_density, app->settings.ui_scale);
    if (scale == app->ui_scale)
    {
        return;
    }
    ImGuiStyle* style = igGetStyle();
    *style = app->base_style;
    ImGuiStyle_ScaleAllSizes(style, scale);
    style->FontScaleDpi = scale;

    LOG_INFO(LOG_CHANNEL_RENDER, "UI scale %.2f (display %.2f, pixel density %.2f, user %.2f)", scale, display_scale,
             pixel_density, app->settings.ui_scale);
    app->ui_scale = scale;
    app->window_needs_redraw = true;
}

static void app_open_release_page(const App* app)
{
    char url[RELEASE_PAGE_URL_CAPACITY];
    update_release_page_url(&app->store.newest_release, url, sizeof(url));
    LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Opening %s", url);
    if (!SDL_OpenURL(url))
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "SDL_OpenURL failed: %s", SDL_GetError());
    }
}

static void app_install_update(App* app)
{
#if defined(_WIN32)
    app->update_error[0] = '\0';
    if (!install_start(&app->version, &app->store.newest_release))
    {
        SDL_snprintf(app->update_error, sizeof(app->update_error), "The install did not start: %s", SDL_GetError());
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "%s", app->update_error);
        return;
    }
    LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Installing version %d.%d.%d", app->store.newest_release.major, app->store.newest_release.minor,
             app->store.newest_release.patch);
    app->update_state = UPDATE_STATE_INSTALLING;
#else
    (void)app;
#endif
}

static void app_start_update_check(App* app)
{
    if (!update_check_start(app->settings.include_prereleases))
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Update check did not start: %s", SDL_GetError());
        SDL_strlcpy(app->update_check_message, "The check did not start.", sizeof(app->update_check_message));
        app->next_update_check_ns = SDL_GetTicksNS() + UPDATE_RETRY_NS;
    }
}

// Settings diff (ADR 0005). Every side effect of a settings change happens here.

static void settings_apply_changes(App* app)
{
    Settings* settings = &app->settings;
    const Settings* previous = &app->settings_previous;

    // Before the profile diff, so the profile records Range going back to Auto.
    if (settings->range_switch_undone)
    {
        settings->range_switch_undone = false;
        settings->range_override = COLOR_RANGE_UNKNOWN;
        app->range_switched_by_detection = false;
        app->range_switch_undone_id = settings->camera_id;
        LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Automatic switch to full range undone, detection off for this device this session");
    }

    // Profiles first: a device switch or profile pick fills the per-device fields that the rest reads.
    if (app->store.path[0] != '\0')
    {
        settings_store_apply_changes(&app->store, settings, previous, &app->catalog, !app->device_changed_by_app,
                                     SDL_GetTicksNS());
    }
    app->device_changed_by_app = false;

    if (settings->audio_input_follows_camera &&
        (settings->camera_id != previous->camera_id || !previous->audio_input_follows_camera))
    {
        const CameraEntry* camera = device_catalog_find_camera(&app->catalog, settings->camera_id);
        settings->audio_input_id = camera != NULL ? device_catalog_match_recording_device(&app->catalog, camera->name) : 0;
    }

    if (settings->retest_slow_modes)
    {
        settings->retest_slow_modes = false;
        CameraEntry* camera = app_find_camera(app, settings->camera_id);
        if (camera != NULL && settings_store_forget_slow_modes(&app->store, camera->name))
        {
            LOG_INFO(LOG_CHANNEL_CAPTURE, "Auto: slow marks for '%s' cleared, re-testing", camera->name);
            settings_store_mark_dirty(&app->store, SDL_GetTicksNS());
            const int previous_pick = camera->preferred_mode_index;
            device_catalog_update_auto_mode(camera, &app->store, app_display_refresh_hz(app));
            app->auto_probe.demotion_count = 0;
            if (app_is_automatic_mode(app) && camera->preferred_mode_index != previous_pick)
            {
                app->capture_reconfigure_pending = true;
            }
        }
    }

    if (settings->include_prereleases != previous->include_prereleases)
    {
        LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Update checks %s pre-releases", settings->include_prereleases ? "include" : "leave out");
        if (!settings->include_prereleases)
        {
            // The version found so far may be a pre-release. The settings store saves this with the setting.
            app->store.newest_release = (ReleaseVersion){0};
            app->is_newest_release_bad = false;
            app->update_error[0] = '\0';
            settings->update_popup_visible = false;
        }
        app->update_check_message[0] = '\0';
        app->next_update_check_ns = 0; // Asks again right away if checks on launch are on.
    }
    if (settings->check_for_updates_now)
    {
        settings->check_for_updates_now = false;
        app->checked_for_updates_by_hand = true;
        app_start_update_check(app);
    }
    if (settings->open_release_page)
    {
        settings->open_release_page = false;
        app_open_release_page(app);
    }
    if (settings->install_update)
    {
        settings->install_update = false;
        app_install_update(app);
    }
    if (settings->restart_to_update)
    {
        settings->restart_to_update = false;
        LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Restarting to run the update");
        app->restart_requested = true;
        app->running = false;
    }

    if (settings->camera_id != previous->camera_id ||
        SDL_memcmp(&settings->manual_mode, &previous->manual_mode, sizeof(SDL_CameraSpec)) != 0)
    {
        app->capture_reconfigure_pending = true;
        app->auto_probe.demotion_count = 0; // A new open the user caused gets a fresh demotion budget.
        app_end_recovery(app, "the device or mode was changed");
    }
    if (app->capture_reconfigure_pending)
    {
        SDL_CameraSpec spec;
        if (settings->camera_id == 0 || !app_resolve_capture_spec(app, &spec))
        {
            if (capture_request_close(&app->capture))
            {
                capture_release_device_claim(&app->device_claim);
                app->capture_reconfigure_pending = false;
                app->capture_state = settings->camera_id == 0 ? "No device" : "No supported mode";
                app->active_mode[0] = '\0';
            }
        }
        else if (!app_claim_camera(app, settings->camera_id))
        {
            // app_claim_camera picked another device. The open stays pending for it.
        }
        else if (capture_request_open(&app->capture, settings->camera_id, &spec, app_is_spec_likely_decoded(app, &spec)))
        {
            app->capture_reconfigure_pending = false;
            app->is_device_closed = false;
            app->requested_spec = spec;
            app->capture_state = "Opening";
            app->active_mode[0] = '\0';
        }
    }

    if (settings->audio_input_id != previous->audio_input_id || settings->audio_output_id != previous->audio_output_id)
    {
        app->audio_reconfigure_pending = true;
    }
    if (app->audio_reconfigure_pending)
    {
        app->audio_reconfigure_pending = false;
        audio_open(&app->audio, settings->audio_input_id, settings->audio_output_id, settings->audio_delay_ms);
    }
    else if (settings->audio_delay_ms != previous->audio_delay_ms)
    {
        audio_set_delay_ms(&app->audio, settings->audio_delay_ms);
        LOG_INFO(LOG_CHANNEL_AUDIO, "Audio delay %d ms", settings->audio_delay_ms);
    }

    if (settings->fullscreen != previous->fullscreen ||
        (settings->fullscreen && settings->exclusive_fullscreen != previous->exclusive_fullscreen))
    {
        app_apply_window_mode(app);
    }

    if (settings->ui_scale != previous->ui_scale)
    {
        app_apply_ui_scale(app);
    }

    if (settings->overlay_visible != previous->overlay_visible || settings->log_panel_visible != previous->log_panel_visible ||
        settings->update_popup_visible != previous->update_popup_visible)
    {
        app->window_needs_redraw = true; // app_update_cursor follows the change.
    }

    if (!render_scaling_equals(&settings->scaling, &previous->scaling))
    {
        const RenderScaling* scaling = &settings->scaling;
        LOG_INFO(LOG_CHANNEL_RENDER,
                 "Picture filters: fit %s, upscale %s, sharpen %s, sharpness %.2f stops, deblock %s at %.2f, temporal denoise %s at %.2f",
                 render_fit_mode_name(scaling->fit_mode), render_filter_name(scaling->filter), scaling->sharpen ? "on" : "off",
                 (double)scaling->sharpness_stops,
                 render_deblock_name(scaling->deblock), (double)scaling->deblock_strength,
                 scaling->temporal_denoise ? "on" : "off", (double)scaling->temporal_strength);
        app->window_needs_redraw = true;
    }

    if (!picture_adjustments_equal(&settings->picture, &previous->picture))
    {
        // Verbose: a slider drag changes it every frame.
        LOG_VERBOSE(LOG_CHANNEL_RENDER, "Picture: gains %.3f %.3f %.3f, brightness %+.3f, contrast %.3f, saturation %.3f, gamma %.3f",
                    (double)settings->picture.red_gain, (double)settings->picture.green_gain, (double)settings->picture.blue_gain,
                    (double)settings->picture.brightness, (double)settings->picture.contrast,
                    (double)settings->picture.saturation, (double)settings->picture.gamma);
        app->window_needs_redraw = true;
    }
    if (settings->eyedropper_active != previous->eyedropper_active && settings->eyedropper_active)
    {
        app->eyedropper_message[0] = '\0';
    }

    if (settings->range_override != previous->range_override || settings->matrix_override != previous->matrix_override)
    {
        // Any other change to Range, or a device switch that loads a profile, ends the Undo offer.
        if (settings->range_override != COLOR_RANGE_FULL || previous->range_override != COLOR_RANGE_UNKNOWN ||
            settings->camera_id != previous->camera_id)
        {
            app->range_switched_by_detection = false;
        }
        LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Color override: range %s, matrix %s%s", settings_range_token(settings->range_override),
                 settings_matrix_token(settings->matrix_override),
                 app->range_switched_by_detection ? " (set by range detection)" : "");
        app->window_needs_redraw = true;
    }

    app->settings_previous = *settings;
}

// Events

// A manual choice is never demoted, only warned about, and a replay file has nothing to fall back to.
static void app_start_auto_probe(App* app)
{
    const CameraEntry* camera = device_catalog_find_camera(&app->catalog, app->settings.camera_id);
    app->auto_probe.is_measuring = app_is_automatic_mode(app) && camera != NULL && camera->mode_count > 1 &&
                                   camera->id != CAPTURE_REPLAY_SOURCE_ID;
    app->auto_probe.start_ns = 0;
    app->auto_probe.start_sequence = 0;
}

// The window starts at the first frame, not at the open, so a source with no signal yields no verdict
// rather than marking every mode slow.
static void app_probe_auto_mode(App* app, const CaptureFrame* frame)
{
    AutoModeProbe* probe = &app->auto_probe;
    if (!probe->is_measuring)
    {
        return;
    }
    const Uint64 now_ns = SDL_GetTicksNS();
    if (probe->start_ns == 0)
    {
        probe->start_ns = now_ns;
        probe->start_sequence = frame->sequence;
        probe->start_empty_packet_total = frame->empty_packet_total;
        return;
    }
    const Uint64 elapsed_ns = now_ns - probe->start_ns;
    const Uint64 real_frames = frame->sequence - probe->start_sequence;
    const Uint64 empty_packets = frame->empty_packet_total - probe->start_empty_packet_total;
    const Uint64 packets = real_frames + empty_packets;
    // A device that pads its real frames with empty packets states its real rate exactly, so a mode that
    // falls short is judged in half a second instead of the full window (issue #55).
    const float advertised_frame_rate = capture_spec_frame_rate(&app->requested_spec);
    const float real_share = packets > 0 ? (float)((double)real_frames / (double)packets) : 1.0f;
    const bool is_padded_short = empty_packets > 0 && packets >= AUTO_MODE_EMPTY_PACKET_SAMPLE &&
                                 advertised_frame_rate > 0.0f && real_share < CAPTURE_UNDER_DELIVERY_RATIO;
    if (!is_padded_short && elapsed_ns < AUTO_MODE_PROBE_SECONDS * SDL_NS_PER_SECOND)
    {
        return;
    }
    probe->is_measuring = false;
    const float delivered_frame_rate =
        is_padded_short ? advertised_frame_rate * real_share
                        : (float)((double)real_frames * 1.0e9 / (double)elapsed_ns);
    PROFILE_PLOT("Auto probe delivered fps", delivered_frame_rate);
    CameraEntry* camera = app_find_camera(app, app->settings.camera_id);
    if (camera == NULL || !app_is_automatic_mode(app))
    {
        return;
    }
    int mode_index = -1;
    for (int candidate = 0; candidate < camera->mode_count; ++candidate)
    {
        if (SDL_memcmp(&camera->modes[candidate], &app->requested_spec, sizeof(SDL_CameraSpec)) == 0)
        {
            mode_index = candidate;
            break;
        }
    }
    if (mode_index < 0)
    {
        return; // The catalog changed since the open, the next open probes again.
    }
    if (is_padded_short)
    {
        LOG_INFO(LOG_CHANNEL_CAPTURE, "Auto: %s delivered %.1f fps, %llu of %llu packets empty", app->active_mode,
                 (double)delivered_frame_rate, (unsigned long long)empty_packets, (unsigned long long)packets);
    }
    else
    {
        LOG_INFO(LOG_CHANNEL_CAPTURE, "Auto: %s delivered %.1f fps over %u s", app->active_mode, (double)delivered_frame_rate,
                 AUTO_MODE_PROBE_SECONDS);
    }
    const int slow_mode_count = app->store.slow_mode_count;
    if (settings_auto_mode_measured(&app->store, camera, mode_index, delivered_frame_rate, app_display_refresh_hz(app),
                                    &probe->demotion_count))
    {
        app->capture_reconfigure_pending = true;
    }
    if (app->store.slow_mode_count != slow_mode_count)
    {
        settings_store_mark_dirty(&app->store, now_ns);
    }
}

// Shown on every open: startup, a manual pick, an Auto demotion or a reopen. --screenshot renders the
// video alone, so it never appears there. F12 and --screenshot-window capture it like the overlay.
static void app_show_mode_notice(App* app)
{
    SDL_snprintf(app->mode_notice, sizeof(app->mode_notice), "%s%s", app->active_mode,
                 app_is_automatic_mode(app) ? "  (Auto)" : "");
    app->mode_notice_until_ns = SDL_GetTicksNS() + MODE_NOTICE_NS;
    app->window_needs_redraw = true;
    LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Mode notice shown: %s", app->mode_notice);
}

static void app_on_mode_opened(App* app)
{
    const CameraEntry* camera = device_catalog_find_camera(&app->catalog, app->settings.camera_id);
    app->quirk_range = COLOR_RANGE_UNKNOWN;
    app->quirk_matrix = COLOR_MATRIX_UNKNOWN;
    if (camera != NULL)
    {
        device_quirks_find_color(&app->quirks, camera->name, app->requested_spec.format, &app->quirk_range,
                                 &app->quirk_matrix);
    }
    if (app->quirk_range != COLOR_RANGE_UNKNOWN || app->quirk_matrix != COLOR_MATRIX_UNKNOWN)
    {
        LOG_INFO(LOG_CHANNEL_DEVICE, "Quirks for %s: range %s, matrix %s", app->active_mode,
                 settings_range_token(app->quirk_range), settings_matrix_token(app->quirk_matrix));
    }
    capture_range_detector_reset(&app->range_detector);
}

// Lost device and no-signal recovery (issue #9)

static void app_show_no_signal(App* app, const char* reason)
{
    if (!app->is_signal_lost)
    {
        app->is_signal_lost = true;
        app->signal_lost_ns = SDL_GetTicksNS();
        LOG_INFO(LOG_CHANNEL_DEVICE, "No signal: %s", reason);
    }
    // Never keep the last frame up as if it were live.
    app->pending_frame = NULL;
    app->shown_frame = NULL;
    render_clear_video(&app->render);
    // The Auto probe window restarts at the next frame, so the gap does not read as a slow mode.
    app->auto_probe.start_ns = 0;
    app->window_needs_redraw = true;
}

// Called for the device loss, a failed open, or a stall. A later call while active counts as a failed attempt.
static void app_begin_recovery(App* app, const char* reason)
{
    DeviceRecovery* recovery = &app->recovery;
    const Uint64 now_ns = SDL_GetTicksNS();
    if (!recovery->is_active)
    {
        const CameraEntry* camera = device_catalog_find_camera(&app->catalog, app->settings.camera_id);
        if (camera == NULL)
        {
            LOG_WARNING(LOG_CHANNEL_DEVICE, "Capture stopped (%s) on a device no longer listed, not reopening", reason);
            app_show_no_signal(app, reason);
            return;
        }
        const Uint32 recovered_count = recovery->recovered_count;
        SDL_zerop(recovery);
        recovery->recovered_count = recovered_count;
        recovery->is_active = true;
        recovery->lost_ns = now_ns;
        SDL_strlcpy(recovery->device_name, camera->name, sizeof(recovery->device_name));
        LOG_INFO(LOG_CHANNEL_DEVICE, "Lost %s: %s. Reopening with backoff", recovery->device_name, reason);
    }
    else if (recovery->attempt_count <= RECOVERY_LOGGED_ATTEMPTS)
    {
        LOG_INFO(LOG_CHANNEL_DEVICE, "Reopen attempt %u for %s failed: %s", recovery->attempt_count,
                 recovery->device_name, reason);
    }
    else
    {
        LOG_VERBOSE(LOG_CHANNEL_DEVICE, "Reopen attempt %u for %s failed: %s", recovery->attempt_count,
                    recovery->device_name, reason);
    }
    recovery->is_reopen_pending = false;
    recovery->backoff_ns = capture_next_reopen_backoff_ns(recovery->backoff_ns);
    recovery->next_attempt_ns = now_ns + recovery->backoff_ns;
    if (!app->is_device_closed)
    {
        recovery->is_close_pending = true;
    }
    app->is_device_running = false;
    app->capture_state = "No signal, reconnecting";
    app->active_mode[0] = '\0';
    app_show_no_signal(app, reason);
}

static void app_end_recovery(App* app, const char* reason)
{
    DeviceRecovery* recovery = &app->recovery;
    if (!recovery->is_active)
    {
        return;
    }
    LOG_INFO(LOG_CHANNEL_DEVICE, "Stopped reopening %s: %s", recovery->device_name, reason);
    const Uint32 recovered_count = recovery->recovered_count;
    SDL_zerop(recovery);
    recovery->recovered_count = recovered_count;
    app->is_signal_lost = false;
    app->window_needs_redraw = true;
}

// Ceiling: SDL's Media Foundation backend (Windows) lists cameras only when the camera subsystem starts. It has
// no hotplug (FIXME in SDL_camera_mediafoundation.c), so a replugged device never shows up by itself.
// Restarting the subsystem lists devices again and gives every camera a new id. Safe only while no camera is
// open. Upgrade: hotplug through CM_Register_Notification in SDL, then restart only where hotplug is missing.
static void app_restart_camera_subsystem(App* app)
{
    const bool is_logged = app->recovery.attempt_count <= RECOVERY_LOGGED_ATTEMPTS;
    if (is_logged)
    {
        LOG_INFO(LOG_CHANNEL_DEVICE, "%s is not in the device list, restarting the camera subsystem to look again",
                 app->recovery.device_name);
    }
    SDL_QuitSubSystem(SDL_INIT_CAMERA);
    if (!SDL_InitSubSystem(SDL_INIT_CAMERA))
    {
        LOG_ERROR(LOG_CHANNEL_DEVICE, "Restarting the camera subsystem failed: %s", SDL_GetError());
    }
    // SDL also posts an added event per device, this covers a list that comes back empty.
    app->camera_catalog_dirty = true;
}

static void app_advance_recovery(App* app, Uint64 now_ns)
{
    DeviceRecovery* recovery = &app->recovery;
    if (!recovery->is_active)
    {
        return;
    }
    if (recovery->is_close_pending)
    {
        if (!capture_request_close(&app->capture))
        {
            return;
        }
        recovery->is_close_pending = false;
    }
    if (recovery->next_attempt_ns == 0 || now_ns < recovery->next_attempt_ns || !app->is_device_closed)
    {
        return;
    }
    ++recovery->attempt_count;
    const CameraEntry* camera = device_catalog_find_camera(&app->catalog, app->settings.camera_id);
    // The catalog can still list the lost id: it refreshed while the stand-in camera was open, and SDL lists
    // an open camera. SDL forgets the id once it is closed, which is what marks it gone.
    const bool is_known_to_sdl = app->settings.camera_id == CAPTURE_REPLAY_SOURCE_ID ||
                                 SDL_GetCameraName(app->settings.camera_id) != NULL;
    if (camera == NULL || !is_known_to_sdl)
    {
        app_restart_camera_subsystem(app);
        recovery->backoff_ns = capture_next_reopen_backoff_ns(recovery->backoff_ns);
        recovery->next_attempt_ns = now_ns + recovery->backoff_ns;
        return;
    }
    SDL_CameraSpec spec;
    if (!app_resolve_capture_spec(app, &spec))
    {
        // The manual mode is gone from the device. settings_apply_changes reports it.
        app_end_recovery(app, "the device no longer offers the mode");
        app->capture_reconfigure_pending = true;
        return;
    }
    if (recovery->attempt_count <= RECOVERY_LOGGED_ATTEMPTS)
    {
        LOG_INFO(LOG_CHANNEL_DEVICE, "Reopening %s, attempt %u", recovery->device_name, recovery->attempt_count);
    }
    recovery->next_attempt_ns = 0;
    recovery->is_reopen_pending = true;
    app->capture_reconfigure_pending = true;
}

// Runs once per loop after the newest frame was taken, so a main thread that was busy does not read as a stall.
static void app_watch_signal(App* app, Uint64 now_ns)
{
    if (!app->is_device_running || now_ns < app->last_frame_ns)
    {
        return;
    }
    const Uint64 gap_ns = now_ns - app->last_frame_ns;
    if (gap_ns >= STALL_REOPEN_NS)
    {
        app_begin_recovery(app, "no frame for 2 s");
    }
    else if (gap_ns >= NO_SIGNAL_NS && !app->is_signal_lost)
    {
        app_show_no_signal(app, "no frame for 300 ms");
    }
}

static void app_show_mode_notice(App* app);

static void app_on_frame_arrived(App* app, const CaptureFrame* frame)
{
    app->last_frame_ns = frame->ready_ticks_ns;
    if (app->is_signal_lost)
    {
        app->is_signal_lost = false;
        app->window_needs_redraw = true;
        LOG_INFO(LOG_CHANNEL_DEVICE, "Signal back after %.2f s",
                 (double)(frame->ready_ticks_ns - SDL_min(frame->ready_ticks_ns, app->signal_lost_ns)) / 1.0e9);
    }
    DeviceRecovery* recovery = &app->recovery;
    if (recovery->is_active && recovery->is_reopen_pending)
    {
        ++recovery->recovered_count;
        LOG_INFO(LOG_CHANNEL_DEVICE, "Recovered %s after %u attempts and %.2f s (%u this run)", recovery->device_name,
                 recovery->attempt_count, (double)(SDL_GetTicksNS() - recovery->lost_ns) / 1.0e9,
                 recovery->recovered_count);
        const Uint32 recovered_count = recovery->recovered_count;
        SDL_zerop(recovery);
        recovery->recovered_count = recovered_count;
        app->capture_state = "Running";
        // Held back at the open, so a reopen with no signal behind it does not flash the notice.
        app_show_mode_notice(app);
    }
}

static void app_handle_capture_event(App* app, Sint32 code)
{
    switch (code)
    {
    case CAPTURE_EVENT_FRAME_READY:
        break;
    case CAPTURE_EVENT_OPENED:
        app->is_device_running = true;
        app->last_frame_ns = SDL_GetTicksNS();
        app->capture_state = app->recovery.is_active ? "Reopened, waiting for a frame" : "Running";
        SDL_zero(app->statistics);
        capture_describe_mode(&app->requested_spec, app->active_mode, sizeof(app->active_mode));
        LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Mode running: %s", app->active_mode);
        if (app->capture_opened_ns == 0)
        {
            // Test runs time from the first open, so reopens do not restart them.
            app->capture_opened_ns = app->last_frame_ns;
        }
        app_start_auto_probe(app);
        if (!app->recovery.is_active)
        {
            app_show_mode_notice(app);
        }
        app_on_mode_opened(app);
        break;
    case CAPTURE_EVENT_OPEN_FAILED:
        app->is_device_running = false;
        app->is_device_closed = true;
        app->capture_state = "Open failed, see log";
        render_clear_video(&app->render);
        app->shown_frame = NULL;
        app->window_needs_redraw = true;
        if (app->is_test_run)
        {
            LOG_ERROR(LOG_CHANNEL_DIAGNOSTICS, "Test run: capture open failed");
            app->exit_code = 4;
            app->running = false;
            break;
        }
        app_begin_recovery(app, "open failed");
        break;
    case CAPTURE_EVENT_CLOSED:
        app->is_device_running = false;
        app->is_device_closed = true;
        render_clear_video(&app->render);
        app->shown_frame = NULL;
        app->window_needs_redraw = true;
        break;
    case CAPTURE_EVENT_DEVICE_LOST:
        app->is_device_running = false;
        app->is_device_closed = true;
        render_clear_video(&app->render);
        app->shown_frame = NULL;
        app->window_needs_redraw = true;
        app_begin_recovery(app, "device lost or permission denied");
        break;
    default:
        break;
    }
}

// Eyedropper white balance (issue #22)

// 5x5 source pixels around the click.
#define EYEDROPPER_PATCH_RADIUS 2

static void app_set_eyedropper_message(App* app, const char* text)
{
    SDL_strlcpy(app->eyedropper_message, text, sizeof(app->eyedropper_message));
    LOG_INFO(LOG_CHANNEL_RENDER, "Eyedropper: %s", text);
    app->window_needs_redraw = true;
}

// A click while the eyedropper is on. Clicks outside the picture are ignored and keep it on, as does a
// refused patch, so the user can pick again.
static void app_pick_white_balance(App* app, float window_x, float window_y)
{
    const CaptureFrame* frame = app->shown_frame;
    if (frame == NULL || frame->width <= 0 || frame->height <= 0)
    {
        app_set_eyedropper_message(app, "No picture to sample yet.");
        return;
    }
    int pixel_width = 0;
    int pixel_height = 0;
    SDL_GetWindowSizeInPixels(app->window, &pixel_width, &pixel_height);
    const float density = SDL_GetWindowPixelDensity(app->window);
    const float pixel_x = window_x * (density > 0.0f ? density : 1.0f);
    const float pixel_y = window_y * (density > 0.0f ? density : 1.0f);
    // The same layout the present pass draws. Fill and 1:1 can place it past the window's edges.
    const SDL_FRect fit_rect = render_compute_fit_rect(app->settings.scaling.fit_mode, frame->width, frame->height,
                                                       pixel_width, pixel_height);
    if (fit_rect.w <= 0.0f || fit_rect.h <= 0.0f || pixel_x < fit_rect.x || pixel_y < fit_rect.y ||
        pixel_x >= fit_rect.x + fit_rect.w || pixel_y >= fit_rect.y + fit_rect.h)
    {
        return;
    }
    const int center_x = (int)((pixel_x - fit_rect.x) * (float)frame->width / fit_rect.w);
    const int center_y = (int)((pixel_y - fit_rect.y) * (float)frame->height / fit_rect.h);

    int luma_sum = 0;
    int blue_difference_sum = 0;
    int red_difference_sum = 0;
    int sample_count = 0;
    for (int offset_y = -EYEDROPPER_PATCH_RADIUS; offset_y <= EYEDROPPER_PATCH_RADIUS; ++offset_y)
    {
        for (int offset_x = -EYEDROPPER_PATCH_RADIUS; offset_x <= EYEDROPPER_PATCH_RADIUS; ++offset_x)
        {
            // capture_frame_sample clamps at the frame edges.
            const CaptureSample sample = capture_frame_sample(frame, center_x + offset_x, center_y + offset_y);
            luma_sum += sample.luma;
            blue_difference_sum += sample.blue_difference;
            red_difference_sum += sample.red_difference;
            ++sample_count;
        }
    }
    // The colors the user sees before any picture adjustment.
    ColorRange range;
    ColorMatrix matrix;
    app_resolve_color(app, &range, &matrix);
    RenderColorConversion conversion;
    render_compute_color_conversion(matrix, range, &conversion);
    float patch_rgb[3];
    render_convert_sample(&conversion, (float)luma_sum / (float)sample_count, (float)blue_difference_sum / (float)sample_count,
                          (float)red_difference_sum / (float)sample_count, patch_rgb);

    float gains[3];
    char message[sizeof(app->eyedropper_message)];
    switch (picture_compute_neutral_gains(patch_rgb, matrix, gains))
    {
    case PICTURE_NEUTRAL_OK:
        app->settings.picture.red_gain = gains[0];
        app->settings.picture.green_gain = gains[1];
        app->settings.picture.blue_gain = gains[2];
        app->settings.eyedropper_active = false;
        SDL_snprintf(message, sizeof(message), "White balance from (%d, %d): gains %.3f %.3f %.3f.", center_x, center_y,
                     (double)gains[0], (double)gains[1], (double)gains[2]);
        break;
    case PICTURE_NEUTRAL_CLIPPED:
        SDL_snprintf(message, sizeof(message), "That spot is clipped (RGB %.0f %.0f %.0f). Pick a light gray instead.",
                     (double)(patch_rgb[0] * 255.0f), (double)(patch_rgb[1] * 255.0f), (double)(patch_rgb[2] * 255.0f));
        break;
    case PICTURE_NEUTRAL_TOO_DARK:
    default:
        SDL_snprintf(message, sizeof(message), "That spot is too dark (RGB %.0f %.0f %.0f). Pick a light gray instead.",
                     (double)(patch_rgb[0] * 255.0f), (double)(patch_rgb[1] * 255.0f), (double)(patch_rgb[2] * 255.0f));
        break;
    }
    app_set_eyedropper_message(app, message);
}

// Screenshots (issue #14)

#define SCREENSHOT_NOTICE_NS (4 * SDL_NS_PER_SECOND)

static void app_show_screenshot_notice(App* app, const char* text)
{
    SDL_strlcpy(app->screenshot_notice, text, sizeof(app->screenshot_notice));
    app->screenshot_notice_until_ns = SDL_GetTicksNS() + SCREENSHOT_NOTICE_NS;
    app->window_needs_redraw = true;
}

static void app_request_hotkey_screenshot(App* app)
{
    char folder[SCREENSHOT_FOLDER_CAPACITY];
    if (app->settings.screenshot_folder[0] != '\0')
    {
        SDL_strlcpy(folder, app->settings.screenshot_folder, sizeof(folder));
    }
    else if (!settings_default_screenshot_folder(folder, sizeof(folder)))
    {
        LOG_ERROR(LOG_CHANNEL_DIAGNOSTICS, "Screenshot: no default folder, set one in the overlay");
        app_show_screenshot_notice(app, "Screenshot failed: no folder, set one in the overlay");
        return;
    }
    // Creates missing parents too, and succeeds when the folder exists.
    if (!SDL_CreateDirectory(folder))
    {
        LOG_ERROR(LOG_CHANNEL_DIAGNOSTICS, "Screenshot: creating folder %s failed: %s", folder, SDL_GetError());
        app_show_screenshot_notice(app, "Screenshot failed: cannot create the folder, see log");
        return;
    }
    SDL_Time now = 0;
    SDL_DateTime local_time;
    char path[SCREENSHOT_FOLDER_CAPACITY + 64];
    if (!SDL_GetCurrentTime(&now) || !SDL_TimeToDateTime(now, &local_time, true) ||
        !settings_screenshot_file_path(folder, &local_time, path, sizeof(path)))
    {
        LOG_ERROR(LOG_CHANNEL_DIAGNOSTICS, "Screenshot: building the file name failed: %s", SDL_GetError());
        app_show_screenshot_notice(app, "Screenshot failed, see log");
        return;
    }
    if (render_request_window_screenshot(&app->render, path, app->settings.include_panels_in_screenshots))
    {
        LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Screenshot requested: %s", path);
        app->window_needs_redraw = true;
    }
}

// Reports a finished window screenshot, from F12 or --screenshot-window.
static void app_poll_window_screenshot(App* app)
{
    char path[COMMAND_LINE_PATH_CAPACITY + SCREENSHOT_FOLDER_CAPACITY];
    const RenderScreenshotStatus status = render_poll_window_screenshot(&app->render, path, sizeof(path));
    if (status != RENDER_SCREENSHOT_SAVED && status != RENDER_SCREENSHOT_FAILED)
    {
        return;
    }
    char notice[sizeof(app->screenshot_notice)];
    if (status == RENDER_SCREENSHOT_SAVED)
    {
        SDL_snprintf(notice, sizeof(notice), "Saved %s", path);
    }
    else
    {
        SDL_snprintf(notice, sizeof(notice), "Screenshot failed, see log (%s)", path);
    }
    app_show_screenshot_notice(app, notice);
    if (app->window_screenshot_requested && !app->window_screenshot_done &&
        SDL_strcmp(path, app->options->window_screenshot_path) == 0)
    {
        app->window_screenshot_done = true;
        if (status == RENDER_SCREENSHOT_FAILED)
        {
            app->exit_code = 4;
            app->running = false;
        }
    }
}

// Whether ImGui windows that take input are showing: the hover controls and every open window, which show and hide together.
// Panels kept on screen stay, but take input only with the rest, so the cursor hides over them (issue #112).
static bool app_is_ui_interactive(const App* app)
{
    return app->hover_controls_until_ns != 0;
}

#define HOVER_CONTROLS_NS ((Uint64)2500 * SDL_NS_PER_MS)

// Shows the hover controls and the open windows, or keeps them for longer.
static void app_show_hover_controls(App* app)
{
    if (app->hover_controls_until_ns == 0)
    {
        app->window_needs_redraw = true;
        if (app->imgui_ready && SDL_GetMouseFocus() == app->window)
        {
            // ImGui gets no events while hidden. With its old position, a click would press what the mouse was on before.
            float x = 0.0f;
            float y = 0.0f;
            SDL_GetMouseState(&x, &y);
            ImGuiIO_AddMousePosEvent(igGetIO_Nil(), x, y);
        }
    }
    app->hover_controls_until_ns = SDL_GetTicksNS() + HOVER_CONTROLS_NS;
    app->mouse_ignored_until_ns = 0;
}

// For a hotkey. A panel that is open but hidden shows, instead of closing unseen.
static void app_toggle_panel(App* app, PanelId panel, bool* is_open)
{
    *is_open = !settings_is_panel_shown(&app->settings, panel, app_is_ui_interactive(app));
    if (*is_open && !app->settings.panels[panel].is_kept_on_screen)
    {
        app_show_hover_controls(app);
    }
}

static void app_handle_key(App* app, const SDL_KeyboardEvent* key)
{
    if (key->repeat)
    {
        return;
    }
    if (key->key == SDLK_ESCAPE && app->settings.eyedropper_active)
    {
        app->settings.eyedropper_active = false;
    }
    else if (key->key == SDLK_F1)
    {
        app_toggle_panel(app, PANEL_SETTINGS, &app->settings.overlay_visible);
    }
    else if (key->scancode == SDL_SCANCODE_GRAVE && !(app->imgui_ready && igGetIO_Nil()->WantTextInput))
    {
        // By position, the key left of 1, as in games, whatever character the layout puts there.
        app_toggle_panel(app, PANEL_LOG, &app->settings.log_panel_visible);
    }
    else if (key->key == SDLK_F11 || (key->key == SDLK_RETURN && (key->mod & SDL_KMOD_ALT) != 0))
    {
        app->settings.fullscreen = !app->settings.fullscreen;
    }
    else if (key->key == SDLK_F12)
    {
        app_request_hotkey_screenshot(app);
    }
}

#define IDLE_PANEL_REDRAW_NS ((Uint64)250 * SDL_NS_PER_MS)

// The cursor shows only with the overlay or the hover controls, so it does not sit over the game.
static void app_update_cursor(App* app)
{
    const bool wants_cursor = app_is_ui_interactive(app);
    if (wants_cursor && !SDL_CursorVisible())
    {
        SDL_ShowCursor();
    }
    else if (!wants_cursor && SDL_CursorVisible())
    {
        SDL_HideCursor();
    }
    // The crosshair only on the switch, so ImGui's own cursors (text, resize) work the rest of the time.
    // ImGui's backend caches the cursor it set, so it neither overrides the crosshair nor restores the
    // arrow after it: both are done here.
    const bool wants_crosshair = app->settings.eyedropper_active && app->eyedropper_cursor != NULL;
    if (wants_crosshair != app->eyedropper_cursor_shown)
    {
        app->eyedropper_cursor_shown = wants_crosshair;
        SDL_SetCursor(wants_crosshair ? app->eyedropper_cursor : SDL_GetDefaultCursor());
    }
    if (app->imgui_ready)
    {
        // The backend shows the cursor on every ImGui frame, also over an idle panel that is kept on screen.
        ImGuiIO* io = igGetIO_Nil();
        if (wants_crosshair || !wants_cursor)
        {
            io->ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
        }
        else
        {
            io->ConfigFlags &= ~ImGuiConfigFlags_NoMouseCursorChange;
        }
    }
}

#if defined(_WIN32)
// The only kind of window that the taskbar can cover a part of.
static bool app_is_borderless_fullscreen(const App* app)
{
    return (SDL_GetWindowFlags(app->window) & SDL_WINDOW_FULLSCREEN) != 0 && !app->settings.exclusive_fullscreen;
}

// The taskbar shows over borderless fullscreen together with the hover controls (issue #106).
// Ceiling: Windows only. Upgrade: a Linux desktop's own way to raise its panel, if one turns up.
static void app_update_taskbar(App* app)
{
    TaskbarMode mode = app->taskbar_mode;
    if (!app_is_borderless_fullscreen(app))
    {
        mode = TASKBAR_MODE_AUTOMATIC;
    }
    else if ((SDL_GetWindowFlags(app->window) & SDL_WINDOW_INPUT_FOCUS) == 0)
    {
        // Another window or the taskbar itself has focus. Windows would not cover the taskbar now, and covering it
        // would be wrong over another app, so the mode waits for focus.
    }
    else if (app->hover_controls_until_ns != 0)
    {
        mode = TASKBAR_MODE_SHOWN;
    }
    else if (mode == TASKBAR_MODE_SHOWN)
    {
        mode = TASKBAR_MODE_COVERED;
    }
    if (mode != app->taskbar_mode)
    {
        app->taskbar_mode = mode; // Also after a failure, which would otherwise repeat every loop.
        taskbar_set_mode(app->window, mode);
    }
}

// Less movement than this is a mouse that rests, in pixels of the desktop.
#define MOUSE_REST_DISTANCE 12.0f

// Whether the mouse is away from its resting place, which becomes the place where it is now.
static bool app_take_mouse_movement(App* app)
{
    float x = 0.0f;
    float y = 0.0f;
    SDL_GetGlobalMouseState(&x, &y);
    if (SDL_fabsf(x - app->mouse_rest_x) < MOUSE_REST_DISTANCE && SDL_fabsf(y - app->mouse_rest_y) < MOUSE_REST_DISTANCE)
    {
        return false;
    }
    app->mouse_rest_x = x;
    app->mouse_rest_y = y;
    return true;
}

// The window gets no mouse events from the taskbar, so this keeps the controls up while the mouse moves there. A mouse
// that rests there lets them hide with the taskbar. Runs in every loop.
static void app_follow_mouse_on_taskbar(App* app)
{
    if (app->hover_controls_until_ns != 0 && app_take_mouse_movement(app) && app_is_borderless_fullscreen(app) &&
        taskbar_is_mouse_over(app->window))
    {
        app_show_hover_controls(app);
    }
}
#endif

// Whether a mouse event may show the controls. While they are hidden, a nudge does not. Neither does the event that
// Windows sends without any movement when the window covers the taskbar under the mouse.
static bool app_is_mouse_moving(App* app)
{
#if defined(_WIN32)
    return app->hover_controls_until_ns != 0 || app_take_mouse_movement(app);
#else
    (void)app;
    return true;
#endif
}

static void app_handle_event(App* app, const SDL_Event* event)
{
    // Alt+Enter toggles fullscreen, and a text field would take it as a new line.
    const bool is_fullscreen_key =
        event->type == SDL_EVENT_KEY_DOWN && event->key.key == SDLK_RETURN && (event->key.mod & SDL_KMOD_ALT) != 0;
    if (app->imgui_ready && app_is_ui_interactive(app) && !is_fullscreen_key)
    {
        ui_backend_process_event(event);
    }
    if (event->type == app->capture.wake_event_type)
    {
        app_handle_capture_event(app, event->user.code);
        return;
    }
    switch (event->type)
    {
    case SDL_EVENT_QUIT:
        LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Quit requested (window closed, Alt+F4 or OS signal)");
        app->running = false;
        break;
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
        LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Window close requested");
        break;
    case SDL_EVENT_TERMINATING:
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "OS is terminating the app");
        break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
    case SDL_EVENT_WINDOW_MINIMIZED:
        LOG_VERBOSE(LOG_CHANNEL_DIAGNOSTICS, "Window event 0x%x", (unsigned)event->type);
        break;
    case SDL_EVENT_KEY_DOWN:
        if (app_is_ui_interactive(app))
        {
            app_show_hover_controls(app); // For using the windows with the keyboard alone.
        }
        app_handle_key(app, &event->key);
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
        app_show_hover_controls(app);
        if (app->settings.eyedropper_active && event->button.button == SDL_BUTTON_LEFT)
        {
            const bool imgui_has_input = app->imgui_ready && app_is_ui_interactive(app);
            if (!imgui_has_input || !igGetIO_Nil()->WantCaptureMouse)
            {
                app_pick_white_balance(app, event->button.x, event->button.y);
            }
        }
        break;
    case SDL_EVENT_MOUSE_MOTION:
        if (SDL_GetTicksNS() >= app->mouse_ignored_until_ns && app_is_mouse_moving(app))
        {
            app_show_hover_controls(app);
        }
        break;
    case SDL_EVENT_WINDOW_MOUSE_LEAVE:
#if defined(_WIN32)
        // Still over the window's place, and the taskbar goes together with the controls.
        if (app_is_borderless_fullscreen(app) && taskbar_is_mouse_over(app->window))
        {
            break;
        }
#endif
        // The windows go with the controls, but not from under someone who types or drags.
        if (app->hover_controls_until_ns != 0 && !(app->imgui_ready && settings_is_ui_busy(&app->settings)))
        {
            app->hover_controls_until_ns = 1; // Expires on the next check.
        }
        break;
    case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
        // Moved to another monitor, or the OS scaling setting changed.
        app_apply_ui_scale(app);
        break;
    case SDL_EVENT_WINDOW_EXPOSED:
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
    case SDL_EVENT_WINDOW_RESTORED:
        app->window_needs_redraw = true;
        break;
    case SDL_EVENT_WINDOW_ENTER_FULLSCREEN:
    case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN:
        // Keep the setting in step when the OS changes the state.
        app->settings.fullscreen = event->type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN;
        app->settings_previous.fullscreen = app->settings.fullscreen;
        app->window_needs_redraw = true;
        break;
    case SDL_EVENT_CAMERA_DEVICE_ADDED:
    case SDL_EVENT_CAMERA_DEVICE_REMOVED:
        LOG_VERBOSE(LOG_CHANNEL_DEVICE, "Video device %u %s", (unsigned)event->cdevice.which,
                    event->type == SDL_EVENT_CAMERA_DEVICE_ADDED ? "added" : "removed");
        // SDL keeps a lost camera open as a stand-in that sends black frames, so this event, not a frame
        // stall, is what reports an unplug. Before the catalog refresh, so recovery still finds the name.
        if (event->type == SDL_EVENT_CAMERA_DEVICE_REMOVED && event->cdevice.which == app->settings.camera_id &&
            !app->is_device_closed)
        {
            app_begin_recovery(app, "device removed");
        }
        app->camera_catalog_dirty = true;
        break;
    case SDL_EVENT_CAMERA_DEVICE_DENIED:
        app->capture_state = "Permission denied by the OS";
        break;
    case SDL_EVENT_AUDIO_DEVICE_ADDED:
    case SDL_EVENT_AUDIO_DEVICE_REMOVED:
        // SDL announces every existing device at startup. The flag folds a burst into one refresh.
        app->audio_catalog_dirty = true;
        break;
    default:
        break;
    }
}

static void app_refresh_dirty_catalogs(App* app)
{
    if (!app->camera_catalog_dirty && !app->audio_catalog_dirty)
    {
        return;
    }
    if (app->camera_catalog_dirty)
    {
        device_catalog_refresh_cameras(&app->catalog, app_display_refresh_hz(app), &app->store);
        if (app->has_replay_source && !device_catalog_add_replay_source(&app->catalog, &app->replay_source))
        {
            LOG_ERROR(LOG_CHANNEL_DEVICE, "Adding the replay file to the device list failed");
        }
    }
    if (app->audio_catalog_dirty)
    {
        device_catalog_refresh_audio(&app->catalog);
        if (app->has_replay_source && !device_catalog_add_replay_audio(&app->catalog, &app->replay_source))
        {
            LOG_ERROR(LOG_CHANNEL_DEVICE, "Adding the replay audio to the device list failed");
        }
    }
    app->camera_catalog_dirty = false;
    app->audio_catalog_dirty = false;
    app_refresh_claimed_devices(app);
    app_select_default_devices(app);
}

// Diagnostics

#define UNDER_DELIVERY_WARNING_SECONDS 3u
#define HEARTBEAT_INTERVAL_SECONDS 10u

static void app_record_presented_frame(App* app, const CaptureFrame* frame)
{
    FrameStatistics* statistics = &app->statistics;
    const Uint64 now_ns = SDL_GetTicksNS();
    const double latency_ms = (double)(now_ns - frame->acquired_ticks_ns) / 1.0e6;

    if (statistics->last_sequence != 0 && frame->sequence > statistics->last_sequence + 1)
    {
        statistics->skipped_frame_count += frame->sequence - statistics->last_sequence - 1;
    }
    statistics->last_sequence = frame->sequence;
    PROFILE_PLOT("Capture to present latency (ms)", latency_ms);
    PROFILE_PLOT("Skipped frames", statistics->skipped_frame_count);

    if (statistics->window_start_ns == 0)
    {
        statistics->window_start_ns = now_ns;
        statistics->window_start_sequence = frame->sequence;
    }
    if (statistics->total_first_ns == 0)
    {
        statistics->total_first_ns = now_ns;
        statistics->total_first_sequence = frame->sequence;
    }
    statistics->total_last_ns = now_ns;
    ++statistics->total_presented;
    statistics->total_latency_sum_ms += latency_ms;
    if (latency_ms > statistics->total_latency_max_ms)
    {
        statistics->total_latency_max_ms = latency_ms;
    }
    ++statistics->presented_in_window;
    statistics->latency_sum_ms += latency_ms;
    if (latency_ms > statistics->latency_max_ms)
    {
        statistics->latency_max_ms = latency_ms;
    }

    const Uint64 elapsed_ns = now_ns - statistics->window_start_ns;
    if (elapsed_ns < SDL_NS_PER_SECOND)
    {
        return;
    }
    // Presented counts what reached the screen, delivered counts what the device produced (sequence numbers).
    statistics->frame_rate = (float)((double)statistics->presented_in_window * 1.0e9 / (double)elapsed_ns);
    statistics->delivered_frame_rate =
        (float)((double)(frame->sequence - statistics->window_start_sequence) * 1.0e9 / (double)elapsed_ns);
    statistics->average_latency_ms = (float)(statistics->latency_sum_ms / statistics->presented_in_window);
    statistics->maximum_latency_ms = (float)statistics->latency_max_ms;
    PROFILE_PLOT("Presented fps", statistics->frame_rate);
    PROFILE_PLOT("Delivered fps", statistics->delivered_frame_rate);

    // Some devices advertise modes faster than they deliver, for example 1080p60 that arrives at 30 fps.
    const float requested_frame_rate = capture_spec_frame_rate(&app->requested_spec);
    if (requested_frame_rate > 0.0f && statistics->delivered_frame_rate < requested_frame_rate * CAPTURE_UNDER_DELIVERY_RATIO)
    {
        ++statistics->under_delivering_seconds;
        if (statistics->under_delivering_seconds == UNDER_DELIVERY_WARNING_SECONDS)
        {
            LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Device delivers %.1f fps of the %.2f fps requested by mode %s",
                        (double)statistics->delivered_frame_rate, (double)requested_frame_rate, app->active_mode);
        }
    }
    else
    {
        statistics->under_delivering_seconds = 0;
    }

    LOG_VERBOSE(LOG_CHANNEL_DIAGNOSTICS, "%.1f fps presented, %.1f fps delivered, latency %.2f ms avg %.2f ms max, %llu skipped",
                (double)statistics->frame_rate, (double)statistics->delivered_frame_rate,
                (double)statistics->average_latency_ms, (double)statistics->maximum_latency_ms,
                (unsigned long long)statistics->skipped_frame_count);
    // Time-based so it fires on every mode, whatever the frame rate or window boundaries.
    if (statistics->mode_opened_ns == 0)
    {
        statistics->mode_opened_ns = statistics->window_start_ns;
        statistics->next_heartbeat_ns = statistics->mode_opened_ns + HEARTBEAT_INTERVAL_SECONDS * SDL_NS_PER_SECOND;
    }
    if (now_ns >= statistics->next_heartbeat_ns)
    {
        statistics->next_heartbeat_ns = now_ns + HEARTBEAT_INTERVAL_SECONDS * SDL_NS_PER_SECOND;
        LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Running %u s on %s: %.1f fps delivered, %.2f ms avg latency, %llu skipped",
                 (unsigned)((now_ns - statistics->mode_opened_ns) / SDL_NS_PER_SECOND), app->active_mode,
                 (double)statistics->delivered_frame_rate,
                 (double)statistics->average_latency_ms, (unsigned long long)statistics->skipped_frame_count);
    }
    statistics->window_start_ns = now_ns;
    statistics->window_start_sequence = frame->sequence;
    statistics->presented_in_window = 0;
    statistics->latency_sum_ms = 0.0;
    statistics->latency_max_ms = 0.0;
}

// Frame

static void app_overlay_prepare(SDL_GPUCommandBuffer* command_buffer)
{
    ui_backend_prepare_draw_data(command_buffer);
}

static void app_overlay_draw(SDL_GPUCommandBuffer* command_buffer, SDL_GPURenderPass* render_pass)
{
    ui_backend_render_draw_data(command_buffer, render_pass);
}

// Returns true when the frame needs another attempt soon because the swapchain was busy.
// Update check (issue #87)

static bool app_is_update_available(const App* app)
{
    // With the check off, only what the user asked for shows, and a popup that is already open.
    const bool is_wanted = app->settings.check_for_updates || app->checked_for_updates_by_hand ||
                           app->settings.update_popup_visible || app->update_state == UPDATE_STATE_INSTALLING ||
                           app->update_state == UPDATE_STATE_INSTALLED;
    return is_wanted && !app->is_newest_release_bad && update_compare_versions(&app->store.newest_release, &app->version) > 0;
}

// Call when store.newest_release changes.
static void app_check_newest_release(App* app)
{
#if defined(_WIN32)
    app->is_newest_release_bad = install_is_bad_version(&app->store.newest_release);
    if (app->is_newest_release_bad)
    {
        LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "The newest release failed to start here before, so it is not offered");
    }
    if (app->update_state == UPDATE_STATE_LINK_ONLY && install_is_available())
    {
        app->update_state = UPDATE_STATE_INSTALLABLE;
    }
#else
    (void)app;
#endif
}

// Takes the result of a check that ended and opens the popup when it found a newer version.
static void app_finish_update_check(App* app, const UpdateCheckResult* result)
{
    app->window_needs_redraw = true;
    app->update_check_message[0] = '\0';
    if (!result->succeeded)
    {
        LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Update check failed: %s", result->error);
        SDL_snprintf(app->update_check_message, sizeof(app->update_check_message), "The check failed: %s.", result->error);
        app->next_update_check_ns = SDL_GetTicksNS() + UPDATE_RETRY_NS;
        return;
    }
    app->next_update_check_ns = SDL_MAX_UINT64;
    if (app->update_state == UPDATE_STATE_INSTALLING || app->update_state == UPDATE_STATE_INSTALLED)
    {
        return; // The notice is about the version being installed. The next start asks again.
    }
    if (update_compare_versions(&app->store.newest_release, &result->newest) != 0)
    {
        app->store.newest_release = result->newest;
        settings_store_mark_dirty(&app->store, SDL_GetTicksNS());
    }
    app_check_newest_release(app);
    if (!app_is_update_available(app))
    {
        LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Update check: no newer release than %s", CAPTURE_VIEWER_VERSION);
        SDL_strlcpy(app->update_check_message,
                    app->is_newest_release_bad ? "The newest version failed to start here before, so it is not offered."
                                               : "There is no newer version.",
                    sizeof(app->update_check_message));
        return;
    }
    char newest[RELEASE_VERSION_TEXT_CAPACITY];
    update_format_version(&app->store.newest_release, newest, sizeof(newest));
    LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Version %s is available, this is %s", newest, CAPTURE_VIEWER_VERSION);
    SDL_snprintf(app->update_check_message, sizeof(app->update_check_message), "Version %s is available.", newest);
    app->settings.update_popup_visible = true;
    app_show_hover_controls(app); // Seen once, even if nobody moves the mouse.
}

static void app_advance_update_check(App* app)
{
    UpdateCheckResult result;
    if (update_check_take_result(&result))
    {
        app_finish_update_check(app, &result);
    }
#if defined(_WIN32)
    bool is_installed = false;
    if (install_take_result(&is_installed, app->update_error, sizeof(app->update_error)))
    {
        app->update_state = is_installed ? UPDATE_STATE_INSTALLED : UPDATE_STATE_INSTALLABLE;
        app->window_needs_redraw = true;
        if (is_installed)
        {
            LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Update installed, it runs from the next start");
        }
        else
        {
            LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Update not installed: %s", app->update_error);
        }
    }
#endif
    // Without a settings file, such as in scripted launches, only the button checks.
    if (app->store.path[0] != '\0' && app->settings.check_for_updates && !update_check_is_running() &&
        SDL_GetTicksNS() >= app->next_update_check_ns)
    {
        app_start_update_check(app);
    }
}

// The height that the taskbar covers at the bottom of the window while the hover controls show, in window units.
static float app_get_taskbar_height(const App* app)
{
#if defined(_WIN32)
    SDL_Rect bounds;
    SDL_Rect usable_bounds;
    const SDL_DisplayID display = SDL_GetDisplayForWindow(app->window);
    if (app_is_borderless_fullscreen(app) && SDL_GetDisplayBounds(display, &bounds) &&
        SDL_GetDisplayUsableBounds(display, &usable_bounds))
    {
        return (float)SDL_max(bounds.y + bounds.h - usable_bounds.y - usable_bounds.h, 0);
    }
#else
    (void)app;
#endif
    return 0.0f;
}

static bool app_draw(App* app)
{
    ColorRange range;
    ColorMatrix matrix;
    app_resolve_color(app, &range, &matrix);

    const RenderOverlay overlay = {app_overlay_prepare, app_overlay_draw};
    const bool draw_mode_notice = app->mode_notice_until_ns != 0 && SDL_GetTicksNS() < app->mode_notice_until_ns;
    // Kept out of scripted screenshots so they show only the picture.
    const bool draw_hover_controls = app->hover_controls_until_ns != 0;
    // A scripted window screenshot shows the open windows, but not the controls.
    const bool shows_windows =
        draw_hover_controls || app->keeps_windows_for_screenshot || app->options->window_screenshot_path[0] != '\0';
    const bool draw_settings = settings_is_panel_shown(&app->settings, PANEL_SETTINGS, shows_windows);
    const bool draw_log = settings_is_panel_shown(&app->settings, PANEL_LOG, shows_windows);
    const bool draw_notes = settings_is_panel_shown(&app->settings, PANEL_NOTES, shows_windows);
    const bool draw_update_popup = app->settings.update_popup_visible && shows_windows;
    const bool draw_range_hint = !draw_settings && app->range_switched_by_detection &&
                                 SDL_GetTicksNS() < app->range_switch_hint_until_ns && app->options->screenshot_path[0] == '\0';
    if (draw_range_hint && !app->range_switch_hint_logged)
    {
        app->range_switch_hint_logged = true;
        LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Range switch hint shown while the overlay is hidden");
    }
    const bool draw_screenshot_notice = app->screenshot_notice_until_ns != 0;
    char available_version[RELEASE_VERSION_TEXT_CAPACITY] = "";
    if (app_is_update_available(app))
    {
        update_format_version(&app->store.newest_release, available_version, sizeof(available_version));
    }
    const bool draw_no_signal = app->is_signal_lost || app->recovery.is_active;
    const bool draw_overlay = draw_settings || draw_log || draw_notes || draw_update_popup || draw_range_hint ||
                              draw_screenshot_notice || draw_mode_notice || draw_no_signal || draw_hover_controls;
    app->last_draw_ns = SDL_GetTicksNS();
    PROFILE_ZONE_BEGIN(overlay_zone, "Build overlay");
    const float taskbar_height = draw_hover_controls ? app_get_taskbar_height(app) : 0.0f;
    if (draw_overlay)
    {
        ui_backend_new_frame();
        igNewFrame();
    }
    if (draw_no_signal)
    {
        // Drawn first, so the settings overlay and notices stay on top of it.
        char detail[DEVICE_NAME_CAPACITY + 32];
        if (app->recovery.is_active)
        {
            SDL_snprintf(detail, sizeof(detail), "Reconnecting to %s", app->recovery.device_name);
        }
        else
        {
            SDL_strlcpy(detail, "Waiting for frames", sizeof(detail));
        }
        settings_draw_no_signal(detail);
    }
    if (draw_settings || draw_update_popup)
    {
        OverlayStatus status;
        SDL_zero(status);
        status.capture_state = app->capture_state;
        SDL_strlcpy(status.active_mode, app->active_mode, sizeof(status.active_mode));
        status.measured_frame_rate = app->statistics.frame_rate;
        status.delivered_frame_rate = app->statistics.delivered_frame_rate;
        status.requested_frame_rate = capture_spec_frame_rate(&app->requested_spec);
        status.is_under_delivering = app->statistics.under_delivering_seconds >= UNDER_DELIVERY_WARNING_SECONDS;
        status.is_automatic = app_is_automatic_mode(app);
        const CameraEntry* camera = device_catalog_find_camera(&app->catalog, app->settings.camera_id);
        for (int slow_index = 0; camera != NULL && slow_index < app->store.slow_mode_count; ++slow_index)
        {
            status.slow_mode_count += SDL_strcmp(app->store.slow_modes[slow_index].device_name, camera->name) == 0 ? 1 : 0;
        }
        status.average_latency_ms = app->statistics.average_latency_ms;
        status.maximum_latency_ms = app->statistics.maximum_latency_ms;
        status.skipped_frame_count = app->statistics.skipped_frame_count;
        status.present_mode = app->render.present_mode;
        status.gpu_driver = SDL_GetGPUDeviceDriver(app->render.device);
        status.audio_state = audio_is_open(&app->audio) ? "Playing" : "Off (no input selected or open failed)";
        status.effective_range = range;
        status.effective_matrix = matrix;
        status.range_switched_by_detection = app->range_switched_by_detection;
        status.eyedropper_message = app->eyedropper_message;
        status.app_version = CAPTURE_VIEWER_VERSION;
        status.app_commit = CAPTURE_VIEWER_COMMIT;
        status.available_version = available_version;
        status.update_state = app->update_state;
        status.update_error = app->update_error;
        status.is_checking_for_updates = update_check_is_running();
        status.update_check_message = app->update_check_message;
        if (draw_settings)
        {
            settings_draw_overlay(&app->settings, &app->catalog, app->store.path[0] != '\0' ? &app->store : NULL, &status,
                                  shows_windows);
        }
        if (draw_update_popup)
        {
            settings_draw_update_popup(&app->settings, &status, taskbar_height);
        }
    }
    if (draw_log)
    {
        settings_draw_log_panel(&app->settings, shows_windows);
    }
    if (draw_notes)
    {
        settings_draw_notes_panel(&app->settings, &app->notes, shows_windows);
    }
    if (draw_range_hint)
    {
        settings_draw_range_hint();
    }
    float top_right_offset = 0.0f;
    float bottom_right_offset = 0.0f;
    if (draw_hover_controls)
    {
        const HoverControlsResult result = settings_draw_hover_controls(&app->settings, taskbar_height);
        if (result.action != HOVER_CONTROLS_ACTION_NONE)
        {
            app->hover_controls_action = result.action;
        }
        top_right_offset = result.top_height;
        bottom_right_offset = result.bottom_height;
    }
    if (draw_mode_notice)
    {
        settings_draw_corner_notice("Mode notice", app->mode_notice, false, top_right_offset);
    }
    if (draw_screenshot_notice)
    {
        settings_draw_corner_notice("Screenshot notice", app->screenshot_notice, true, bottom_right_offset);
    }
    if (draw_overlay)
    {
        const bool is_in_use = settings_end_windows(&app->settings);
        // Without a video device there is no picture to clear, and an empty window would tell nothing.
        const bool is_waiting_for_device = app->settings.overlay_visible && app->settings.camera_id == 0;
        if (draw_hover_controls && (is_in_use || is_waiting_for_device))
        {
            app_show_hover_controls(app);
        }
        igRender();
    }
    PROFILE_ZONE_END(overlay_zone);

    RenderColorConversion color;
    render_compute_color_conversion(matrix, range, &color);
    render_apply_picture_adjustments(&app->settings.picture, matrix, &color);
    const RenderResult result =
        render_frame(&app->render, app->pending_frame, &color, &app->settings.scaling, draw_overlay ? &overlay : NULL);
    if (result == RENDER_RESULT_SWAPCHAIN_BUSY)
    {
        return true;
    }
    app->keeps_windows_for_screenshot = false;
    if (result == RENDER_RESULT_PRESENTED)
    {
        PROFILE_FRAME_MARK();
    }
    if (app->pending_frame != NULL)
    {
        if (result == RENDER_RESULT_PRESENTED)
        {
            app_record_presented_frame(app, app->pending_frame);
            app_probe_auto_mode(app, app->pending_frame);
        }
        app->pending_frame = NULL;
    }
    app->window_needs_redraw = false;
    return false;
}

// Setup and loop

static bool app_init_imgui(App* app)
{
    igCreateContext(NULL);
    ImGuiIO* io = igGetIO_Nil();
    io->IniFilename = NULL;
    io->ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    ui_apply_theme(igGetStyle());
    app->base_style = *igGetStyle();
    ui_load_fonts();
    if (!ui_backend_init(app->window, app->render.device, render_swapchain_format(&app->render)))
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "ImGui backend init failed");
        igDestroyContext(NULL);
        return false;
    }
    app->imgui_ready = true;
    return true;
}

static void app_apply_notes_marks(App* app)
{
    if (app->notes.marks_changed)
    {
        app->notes.marks_changed = false;
        settings_store_mark_dirty(&app->store, SDL_GetTicksNS());
    }
}

// Reads and saves notes (issue #115). Closing the panel saves at once.
static void app_advance_notes(App* app)
{
    const Uint64 now_ns = SDL_GetTicksNS();
    const bool is_visible = app->settings.notes_panel_visible;
    // A kept panel polls only while it is usable, so notes cause no disk access during play. The first poll fills it.
    if (is_visible && (app->notes.next_poll_ns == 0 || app_is_ui_interactive(app)))
    {
        notes_poll(&app->notes, now_ns);
    }
    notes_save_if_due(&app->notes, now_ns, !is_visible);
    app_apply_notes_marks(app);
}

static void app_shutdown(App* app)
{
    LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Shutting down");
    notes_save(&app->notes); // Logs a failure. Before the settings, because it can change the recent notes.
    app_apply_notes_marks(app);
    notes_free(&app->notes);
    if (app->store.path[0] != '\0' && app->store.is_dirty)
    {
        settings_store_save(&app->store, &app->settings);
    }
    settings_store_free(&app->store);
    device_quirks_free(&app->quirks);
    audio_close(&app->audio);
    capture_stop(&app->capture);
    capture_release_device_claim(&app->device_claim);
    // After audio_close and capture_stop, so neither thread still uses its audio stream.
    capture_replay_source_free(&app->replay_source);
    app->has_replay_source = false;
    if (app->imgui_ready)
    {
        ui_backend_shutdown();
        igDestroyContext(NULL);
        app->imgui_ready = false;
    }
    render_shutdown(&app->render);
    device_catalog_free(&app->catalog);
    if (app->eyedropper_cursor != NULL)
    {
        SDL_DestroyCursor(app->eyedropper_cursor);
        app->eyedropper_cursor = NULL;
    }
    if (app->window != NULL)
    {
        SDL_DestroyWindow(app->window);
        app->window = NULL;
    }
    update_check_abandon();
#if defined(_WIN32)
    taskbar_shutdown();
    install_abandon();
#endif
    SDL_Quit();
}

static bool app_init(App* app)
{
    SDL_SetAppMetadata("Capture Viewer", CAPTURE_VIEWER_VERSION, "com.capture-viewer.app");
    LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Capture Viewer %s, settings folder '%s', commit %s", CAPTURE_VIEWER_VERSION,
             CAPTURE_VIEWER_PREFERENCES_FOLDER, CAPTURE_VIEWER_COMMIT);
    // Ask for 10 ms audio device buffers. SDL treats this as a request, the driver may round it.
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "480");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_CAMERA))
    {
        LOG_ERROR(LOG_CHANNEL_DIAGNOSTICS, "SDL_Init failed: %s", SDL_GetError());
        return false;
    }
    LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "SDL %d.%d.%d, video driver %s", SDL_VERSIONNUM_MAJOR(SDL_GetVersion()),
             SDL_VERSIONNUM_MINOR(SDL_GetVersion()), SDL_VERSIONNUM_MICRO(SDL_GetVersion()), SDL_GetCurrentVideoDriver());

    app->window = SDL_CreateWindow("Capture Viewer", 1280, 720, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (app->window == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "SDL_CreateWindow failed: %s", SDL_GetError());
        goto failed;
    }
    app_set_window_icon(app->window);
    if (!render_init(&app->render, app->window))
    {
        goto failed;
    }
    if (!app_init_imgui(app))
    {
        goto failed;
    }
    app->eyedropper_cursor = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_CROSSHAIR);
    if (app->eyedropper_cursor == NULL)
    {
        LOG_WARNING(LOG_CHANNEL_RENDER, "No crosshair cursor (%s), the eyedropper keeps the arrow", SDL_GetError());
    }
    const Uint32 wake_event_type = SDL_RegisterEvents(1);
    const CaptureReplaySource* replay_source = app->has_replay_source ? &app->replay_source : NULL;
    audio_set_replay_input(&app->audio, app->replay_source.audio_stream);
    if (wake_event_type == 0 || !capture_start(&app->capture, wake_event_type, replay_source))
    {
        LOG_ERROR(LOG_CHANNEL_CAPTURE, "Capture thread start failed");
        goto failed;
    }

    app_load_quirks(app);
    settings_set_defaults(&app->settings);
    if (!app->persistence_enabled)
    {
        LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Command line options given, saved settings are not read or written");
    }
    else
    {
        char* folder = SDL_GetPrefPath(NULL, CAPTURE_VIEWER_PREFERENCES_FOLDER);
        if (folder == NULL)
        {
            LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "No settings folder (%s), settings will not be saved", SDL_GetError());
        }
        else
        {
            char path[SETTINGS_PATH_CAPACITY];
            SDL_snprintf(path, sizeof(path), "%ssettings.json", folder);
            SDL_free(folder);
            settings_store_init(&app->store, path);
            settings_store_load(&app->store, &app->settings);
        }
    }
    char notes_folder[NOTES_PATH_CAPACITY];
    if (!notes_default_folder(notes_folder, sizeof(notes_folder)))
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "No folder for notes: %s", SDL_GetError());
    }
    notes_init(&app->notes, notes_folder, &app->store.notes_marks);
    app_check_newest_release(app);
    if (app->settings.fullscreen)
    {
        app_apply_window_mode(app); // Restores a saved fullscreen state.
    }
    app_apply_ui_scale(app); // Before the first ImGui frame, so it starts at the right size.
    app->settings_previous = app->settings;
    app->capture_state = "No device";
    // The first loop iteration loads both catalogs, after SDL's startup burst of device-added events.
    app->camera_catalog_dirty = true;
    app->audio_catalog_dirty = true;
    app->window_needs_redraw = true;
    if (settings_is_panel_shown(&app->settings, PANEL_SETTINGS, true) && !app->settings.panels[PANEL_SETTINGS].is_kept_on_screen)
    {
        app_show_hover_controls(app); // The settings open on start.
    }
    app->running = true;
    return true;

failed:
    app_shutdown(app);
    return false;
}

// Command line

static void app_apply_command_line(App* app)
{
    const CommandLineOptions* options = app->options;
    app->command_line_applied = true;
    Settings* settings = &app->settings;

    if (options->device_name[0] != '\0')
    {
        // The first match no other instance has open, else the first match.
        const CameraEntry* match = NULL;
        for (int camera_index = 0; camera_index < app->catalog.camera_count; ++camera_index)
        {
            const CameraEntry* camera = &app->catalog.cameras[camera_index];
            if (SDL_strcasestr(camera->name, options->device_name) != NULL &&
                (match == NULL || (match->is_claimed_elsewhere && !camera->is_claimed_elsewhere)))
            {
                match = camera;
            }
        }
        if (match == NULL)
        {
            LOG_ERROR(LOG_CHANNEL_DEVICE, "No video device matches '%s'. Run with --list-modes to see them.", options->device_name);
            app->exit_code = 2;
            app->running = false;
            return;
        }
        if (match->is_claimed_elsewhere)
        {
            LOG_ERROR(LOG_CHANNEL_DEVICE, "Video device '%s' is in use by another window", match->name);
            app->exit_code = 2;
            app->running = false;
            return;
        }
        settings->camera_id = match->id;
    }
    if (app->has_replay_source)
    {
        settings->camera_id = CAPTURE_REPLAY_SOURCE_ID;
    }
    if (options->has_mode)
    {
        const CameraEntry* camera = device_catalog_find_camera(&app->catalog, settings->camera_id);
        const int mode_index = camera != NULL ? settings_match_mode_request(camera, &options->mode) : -1;
        if (mode_index < 0)
        {
            LOG_ERROR(LOG_CHANNEL_DEVICE, "No mode on '%s' matches the --mode request. Run with --list-modes to see them.",
                      camera != NULL ? camera->name : "no device");
            app->exit_code = 2;
            app->running = false;
            return;
        }
        settings->manual_mode = camera->modes[mode_index];
    }
    settings->range_override = options->range;
    settings->matrix_override = options->matrix;
    if (options->audio_delay_ms >= 0)
    {
        settings->audio_delay_ms = options->audio_delay_ms;
    }
    if (options->hide_overlay)
    {
        settings->overlay_visible = false;
    }
    if (options->has_filter)
    {
        settings->scaling.filter = options->filter;
    }
    if (options->has_fit_mode)
    {
        settings->scaling.fit_mode = options->fit_mode;
    }
    if (options->has_deblock)
    {
        settings->scaling.deblock = options->deblock;
    }
    if (options->deblock_strength > 0.0f)
    {
        settings->scaling.deblock_strength = options->deblock_strength;
    }
    if (options->temporal_strength > 0.0f)
    {
        settings->scaling.temporal_denoise = true;
        settings->scaling.temporal_strength = options->temporal_strength;
    }
    if (options->sharpen_stops >= 0.0f)
    {
        settings->scaling.sharpen = true;
        settings->scaling.sharpness_stops = options->sharpen_stops;
    }
    if (update_compare_versions(&options->assumed_release, &(ReleaseVersion){0}) > 0)
    {
        const UpdateCheckResult result = {.succeeded = true, .newest = options->assumed_release};
        app_finish_update_check(app, &result);
    }
}

static bool app_write_plane(const char* path, const Uint8* data, size_t size)
{
    SDL_IOStream* stream = SDL_IOFromFile(path, "wb");
    if (stream == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_DIAGNOSTICS, "Opening %s failed: %s", path, SDL_GetError());
        return false;
    }
    const bool written = SDL_WriteIO(stream, data, size) == size;
    SDL_CloseIO(stream);
    if (written)
    {
        LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Wrote %s", path);
    }
    return written;
}

// Raw planes as the shader receives them: 8-bit luma, then interleaved Cb and Cr at chroma resolution.
static bool app_dump_frame_planes(const CaptureFrame* frame, const char* prefix)
{
    char path[COMMAND_LINE_PATH_CAPACITY + 64];
    SDL_snprintf(path, sizeof(path), "%s_luma_%dx%d.raw", prefix, frame->width, frame->height);
    bool succeeded = app_write_plane(path, frame->luma_plane, (size_t)frame->width * (size_t)frame->height);
    SDL_snprintf(path, sizeof(path), "%s_cbcr_%dx%d.raw", prefix, frame->chroma_width, frame->chroma_height);
    succeeded &= app_write_plane(path, frame->chroma_plane, (size_t)frame->chroma_width * (size_t)frame->chroma_height * 2);
    return succeeded;
}

static void app_advance_test_run(App* app, const CaptureFrame* presented_frame)
{
    const CommandLineOptions* options = app->options;
    const Uint64 now_ns = SDL_GetTicksNS();
    const Uint64 longest_wait_ns =
        (Uint64)((double)SDL_max(options->run_seconds, options->screenshot_after_seconds) * 1.0e9) + 15 * SDL_NS_PER_SECOND;

    if (app->capture_opened_ns == 0 || app->statistics.total_presented == 0)
    {
        // The time between a reopen and its first frame is not a failure. Recovery keeps its own timing.
        const bool has_delivered = app->recovery.is_active || app->recovery.recovered_count > 0;
        if (!has_delivered && now_ns - app->started_ns > longest_wait_ns)
        {
            LOG_ERROR(LOG_CHANNEL_DIAGNOSTICS, "Test run: no frames arrived");
            app->exit_code = 4;
            app->running = false;
        }
        return;
    }
    const double seconds_since_open = (double)(now_ns - app->capture_opened_ns) / 1.0e9;
    if (options->run_recovery_count > 0)
    {
        // Two frames after the last reopen, so the summary has a frame interval to report.
        if (app->recovery.recovered_count >= (Uint32)options->run_recovery_count && app->statistics.total_presented >= 2)
        {
            app->running = false;
        }
        return;
    }

    if (options->screenshot_path[0] != '\0' && !app->screenshot_done && presented_frame != NULL &&
        seconds_since_open >= (double)options->screenshot_after_seconds)
    {
        app->screenshot_done = true;
        ColorRange range;
        ColorMatrix matrix;
        app_resolve_color(app, &range, &matrix);
        RenderColorConversion color;
        render_compute_color_conversion(matrix, range, &color);
        render_apply_picture_adjustments(&app->settings.picture, matrix, &color);
        bool succeeded = render_save_screenshot(&app->render, &color, app->settings.scaling.filter, options->screenshot_path);
        if (options->dump_yuv_path[0] != '\0')
        {
            succeeded &= app_dump_frame_planes(presented_frame, options->dump_yuv_path);
        }
        if (!succeeded)
        {
            app->exit_code = 4;
            app->running = false;
            return;
        }
    }
    if (options->window_screenshot_path[0] != '\0' && !app->window_screenshot_requested &&
        seconds_since_open >= (double)options->screenshot_after_seconds)
    {
        // Refused only while an F12 screenshot is in progress. The next iteration asks again.
        // With the UI whatever the setting says, because this option exists to check it.
        app->window_screenshot_requested =
            render_request_window_screenshot(&app->render, options->window_screenshot_path, true);
        app->window_needs_redraw = true;
    }

    const bool wants_screenshot = options->screenshot_path[0] != '\0' || options->window_screenshot_path[0] != '\0';
    const bool screenshots_finished = (options->screenshot_path[0] == '\0' || app->screenshot_done) &&
                                      (options->window_screenshot_path[0] == '\0' || app->window_screenshot_done);
    if (wants_screenshot && screenshots_finished && options->run_seconds <= options->screenshot_after_seconds)
    {
        app->running = false;
        return;
    }
    // A run that ends before its window screenshot is saved waits for it.
    if (options->run_seconds > 0.0f && seconds_since_open >= (double)options->run_seconds && screenshots_finished)
    {
        app->running = false;
    }
}

// One line on stdout, key=value, for scripts. Sets exit code 3 or 4 when the run did not deliver.
static void app_print_test_summary(App* app)
{
    const FrameStatistics* statistics = &app->statistics;
    const CameraEntry* camera = device_catalog_find_camera(&app->catalog, app->settings.camera_id);
    const double elapsed_seconds = (double)(statistics->total_last_ns - statistics->total_first_ns) / 1.0e9;
    const double delivered_frame_rate =
        elapsed_seconds > 0.0 ? (double)(statistics->last_sequence - statistics->total_first_sequence) / elapsed_seconds : 0.0;
    const double presented_frame_rate =
        elapsed_seconds > 0.0 ? (double)(statistics->total_presented - 1) / elapsed_seconds : 0.0;
    const double requested_frame_rate = (double)capture_spec_frame_rate(&app->requested_spec);
    const bool is_under_delivering =
        requested_frame_rate > 0.0 && delivered_frame_rate < requested_frame_rate * (double)CAPTURE_UNDER_DELIVERY_RATIO;
    ColorRange range;
    ColorMatrix matrix;
    app_resolve_color(app, &range, &matrix);

    if (app->exit_code == 0 && statistics->total_presented < 2)
    {
        app->exit_code = 4;
    }
    else if (app->exit_code == 0 && is_under_delivering)
    {
        app->exit_code = 3;
    }
    printf("summary device=\"%s\" mode=\"%s\" seconds=%.1f requested_fps=%.2f delivered_fps=%.2f presented_fps=%.2f "
           "frames=%llu latency_avg_ms=%.2f latency_max_ms=%.2f skipped=%llu range=%s matrix=%s present=%s audio=%s "
           "recoveries=%u exit=%d\n",
           camera != NULL ? camera->name : "none", app->active_mode, elapsed_seconds, requested_frame_rate,
           delivered_frame_rate, presented_frame_rate, (unsigned long long)statistics->total_presented,
           statistics->total_presented > 0 ? statistics->total_latency_sum_ms / (double)statistics->total_presented : 0.0,
           statistics->total_latency_max_ms, (unsigned long long)statistics->skipped_frame_count, settings_range_token(range),
           settings_matrix_token(matrix), render_present_mode_name(app->render.present_mode),
           audio_is_open(&app->audio) ? "on" : "off", app->recovery.recovered_count, app->exit_code);
    fflush(stdout);
}

static void app_list_modes(void)
{
    if (!SDL_Init(SDL_INIT_AUDIO | SDL_INIT_CAMERA))
    {
        fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        return;
    }
    DeviceCatalog catalog;
    SDL_zero(catalog);
    device_catalog_refresh_cameras(&catalog, 0.0f, NULL);
    device_catalog_refresh_audio(&catalog);
    for (int camera_index = 0; camera_index < catalog.camera_count; ++camera_index)
    {
        const CameraEntry* camera = &catalog.cameras[camera_index];
        printf("video \"%s\" (%d supported modes, * = Auto pick for a 60 Hz display)\n", camera->name, camera->mode_count);
        for (int mode_index = 0; mode_index < camera->mode_count; ++mode_index)
        {
            const SDL_CameraSpec* mode = &camera->modes[mode_index];
            const char* format = mode->format == SDL_PIXELFORMAT_MJPG ? "MJPEG"
                                 : mode->format == SDL_PIXELFORMAT_NV12 ? "NV12"
                                 : mode->format == SDL_PIXELFORMAT_YUY2 ? "YUY2"
                                                                        : "UYVY";
            printf("  %c --mode %dx%d@%.2f:%s%s\n", mode_index == camera->preferred_mode_index ? '*' : ' ', mode->width,
                   mode->height, (double)capture_spec_frame_rate(mode), format,
                   camera_mode_is_likely_decoded(camera, mode_index) ? "  (likely decoded by the OS)" : "");
        }
    }
    for (int device_index = 0; device_index < catalog.recording_device_count; ++device_index)
    {
        printf("audio input \"%s\"\n", catalog.recording_devices[device_index].name);
    }
    for (int device_index = 0; device_index < catalog.playback_device_count; ++device_index)
    {
        printf("audio output \"%s\"\n", catalog.playback_devices[device_index].name);
    }
    fflush(stdout);
    device_catalog_free(&catalog);
    SDL_Quit();
}

// Actions from the hover controls run after the draw, outside the ImGui frame.
static void app_run_hover_controls_action(App* app)
{
    const HoverControlsAction action = app->hover_controls_action;
    app->hover_controls_action = HOVER_CONTROLS_ACTION_NONE;
    switch (action)
    {
    case HOVER_CONTROLS_ACTION_SCREENSHOT:
        // Hide the controls first, so a screenshot with panels does not show the button that took it.
        app->hover_controls_until_ns = 0;
        app->keeps_windows_for_screenshot = app->settings.include_panels_in_screenshots;
        app->window_needs_redraw = true;
        app_request_hotkey_screenshot(app);
        break;
    case HOVER_CONTROLS_ACTION_HIDE:
        app->hover_controls_until_ns = 0;
        app->mouse_ignored_until_ns =
            SDL_GetTicksNS() + (Uint64)((double)app->settings.hide_button_ignores_mouse_seconds * (double)SDL_NS_PER_SECOND);
        app->window_needs_redraw = true;
        break;
    case HOVER_CONTROLS_ACTION_MINIMIZE:
        app->hover_controls_until_ns = 0;
        if (!SDL_MinimizeWindow(app->window))
        {
            LOG_WARNING(LOG_CHANNEL_RENDER, "SDL_MinimizeWindow failed: %s", SDL_GetError());
        }
        break;
    case HOVER_CONTROLS_ACTION_QUIT:
        LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Quit requested from the hover controls");
        app->running = false;
        break;
    case HOVER_CONTROLS_ACTION_NONE:
        break;
    }
}

static void app_run(App* app)
{
    bool retry_soon = false;
    while (app->running)
    {
        // Present on arrival (ADR 0003): the capture thread's wake event ends this wait as soon as a
        // frame is published. The timeout only paces overlay animation and swapchain retries.
        const bool is_minimized = (SDL_GetWindowFlags(app->window) & SDL_WINDOW_MINIMIZED) != 0;
        Sint32 timeout_ms = 100;
        if (retry_soon && !is_minimized)
        {
            timeout_ms = 1;
        }
        else if (app->render.window_screenshot != NULL)
        {
            // Polls the screenshot's download fence and save thread.
            timeout_ms = 5;
        }
        else if (app_is_ui_interactive(app) && !is_minimized)
        {
            timeout_ms = 16;
        }

        SDL_Event event;
        PROFILE_ZONE_BEGIN(wait_zone, "Wait for events");
        bool has_event = SDL_WaitEventTimeout(&event, timeout_ms);
        PROFILE_ZONE_END(wait_zone);
        PROFILE_ZONE_BEGIN(events_zone, "Handle events");
        while (has_event)
        {
            app_handle_event(app, &event);
            has_event = SDL_PollEvent(&event);
        }
        PROFILE_ZONE_END(events_zone);

        app_refresh_dirty_catalogs(app);
        if (SDL_GetTicksNS() - app->claims_checked_ns >= DEVICE_CLAIM_CHECK_INTERVAL_NS)
        {
            app_refresh_claimed_devices(app);
        }
        if (!app->command_line_applied)
        {
            app_apply_command_line(app);
        }

        const CaptureFrame* latest_frame = capture_take_latest_frame(&app->capture);
        if (latest_frame != NULL && app->recovery.is_active && !app->recovery.is_reopen_pending)
        {
            // From the lost device before its close: SDL's black stand-in frames or a stale picture.
            latest_frame = NULL;
        }
        if (latest_frame != NULL)
        {
            app_on_frame_arrived(app, latest_frame);
            // An unpresented pending frame is simply replaced. The sequence gap counts it as skipped.
            app->pending_frame = latest_frame;
            app->shown_frame = latest_frame;
            app->last_reported_range = latest_frame->reported_range;
            app->last_reported_matrix = latest_frame->reported_matrix;
            app->last_frame_height = latest_frame->height;
            app_detect_range(app, latest_frame);
        }
        if (app->options->undo_range_switch && app->range_switched_by_detection &&
            SDL_GetTicksNS() + RANGE_SWITCH_HINT_NS >= app->range_switch_hint_until_ns + SDL_NS_PER_SECOND)
        {
            // Same path as the overlay's Undo button.
            app->settings.range_switch_undone = true;
        }

        app_watch_signal(app, SDL_GetTicksNS());
        app_advance_recovery(app, SDL_GetTicksNS());
        PROFILE_ZONE_BEGIN(settings_zone, "Apply settings");
        settings_apply_changes(app);
        app_advance_notes(app);
        settings_store_save_if_due(&app->store, &app->settings, SDL_GetTicksNS());
        PROFILE_ZONE_END(settings_zone);
        app_poll_window_screenshot(app);
        app_advance_update_check(app);
#if defined(_WIN32)
        if (!app->started_ok && SDL_GetTicksNS() - app->started_ns >= INSTALL_TRIAL_NS)
        {
            app->started_ok = true;
            install_record_started_ok(&app->version);
        }
#endif
        if (app->mode_notice_until_ns != 0 && SDL_GetTicksNS() >= app->mode_notice_until_ns)
        {
            // One more draw takes the notice off, even when no frames arrive.
            app->mode_notice_until_ns = 0;
            app->window_needs_redraw = true;
        }
        if (app->screenshot_notice_until_ns != 0 && SDL_GetTicksNS() >= app->screenshot_notice_until_ns)
        {
            // One more draw takes the notice off, even when no frames arrive.
            app->screenshot_notice_until_ns = 0;
            app->window_needs_redraw = true;
        }

#if defined(_WIN32)
        app_follow_mouse_on_taskbar(app);
#endif
        if (app->hover_controls_until_ns != 0 && SDL_GetTicksNS() >= app->hover_controls_until_ns)
        {
            // One more draw takes the controls off, even when no frames arrive.
            app->hover_controls_until_ns = 0;
            app->window_needs_redraw = true;
        }
        app_update_cursor(app);
#if defined(_WIN32)
        app_update_taskbar(app);
#endif

        if (is_minimized)
        {
            // Drop frames while minimized, there is nothing to present to.
            app->pending_frame = NULL;
            retry_soon = false;
            continue;
        }
        // Keeps an idle panel's text current when no frames arrive to draw it with.
        if ((settings_is_panel_shown(&app->settings, PANEL_SETTINGS, false) ||
             settings_is_panel_shown(&app->settings, PANEL_LOG, false) ||
             settings_is_panel_shown(&app->settings, PANEL_NOTES, false)) &&
            SDL_GetTicksNS() - app->last_draw_ns >= IDLE_PANEL_REDRAW_NS)
        {
            app->window_needs_redraw = true;
        }
        const CaptureFrame* presented_frame = NULL;
        if (app->pending_frame != NULL || app->window_needs_redraw || app_is_ui_interactive(app) || retry_soon)
        {
            const CaptureFrame* drawn_frame = app->pending_frame;
            PROFILE_ZONE_BEGIN(draw_zone, "Draw");
            retry_soon = app_draw(app);
            PROFILE_ZONE_END(draw_zone);
            if (drawn_frame != NULL && app->pending_frame == NULL)
            {
                presented_frame = drawn_frame;
            }
        }
        app_run_hover_controls_action(app);
        if (app->is_test_run)
        {
            app_advance_test_run(app, presented_frame);
        }
    }
}

int main(int argc, char* argv[])
{
    log_init();
    diagnostics_install_exit_handlers();

    static CommandLineOptions options;
    char error_message[256];
    if (!settings_parse_command_line(argc, argv, &options, error_message, sizeof(error_message)))
    {
        fprintf(stderr, "%s\n\n%s", error_message, command_line_usage);
        diagnostics_mark_clean_exit();
        return 2;
    }
    if (options.show_help)
    {
        printf("%s", command_line_usage);
        diagnostics_mark_clean_exit();
        return 0;
    }
    if (options.list_modes)
    {
        app_list_modes();
        diagnostics_mark_clean_exit();
        return 0;
    }

    App app;
    SDL_zero(app);
    app.options = &options;
    app.is_device_closed = true;
    update_parse_version(CAPTURE_VIEWER_VERSION, &app.version);
    // A launch with options is scripted or a test, and must neither depend on nor change what the user saved.
    // Ceiling: any option turns persistence off, including future ones that should not. Upgrade: a list of
    // options that preset Settings, checked here.
    app.persistence_enabled = argc <= 1;
    if (app.persistence_enabled)
    {
        // Command-line runs leave no file: their caller reads stdout and stderr.
        log_open_file();
    }
    app.is_test_run =
        options.run_seconds > 0.0f || options.run_recovery_count > 0 || options.screenshot_path[0] != '\0' || options.window_screenshot_path[0] != '\0';
    if (options.replay_path[0] != '\0')
    {
        if (!capture_replay_source_load(options.replay_path, options.replay_end, &app.replay_source))
        {
            diagnostics_mark_clean_exit();
            return 2;
        }
        app.has_replay_source = true;
    }
#if defined(_WIN32)
    if (install_init() && !install_begin_start(&app.version))
    {
        diagnostics_mark_clean_exit();
        return 0; // The previous version is starting.
    }
#endif
    if (!app_init(&app))
    {
        diagnostics_mark_clean_exit();
        return 1;
    }
    app.started_ns = SDL_GetTicksNS();
    app_run(&app);
    if (app.is_test_run)
    {
        app_print_test_summary(&app);
    }
    const int exit_code = app.exit_code;
    app_shutdown(&app);
#if defined(_WIN32)
    install_record_closed();
    // Last, because the new window reads the settings this one saved and opens the device it had.
    if (app.restart_requested && !install_restart())
    {
        diagnostics_write_raw("[Diagnostics] The new version did not start, open the app by hand to run it\n");
    }
#endif
    diagnostics_mark_clean_exit();
    diagnostics_write_raw("[Diagnostics] Exited normally\n");
    return exit_code;
}
