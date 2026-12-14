// Capture Viewer entry point: window, main loop, settings diff and diagnostics.
// The main thread owns events, UI, settings, GPU upload, render and present (ADR 0004).

#include "audio.h"
#include "capture.h"
#include "diagnostics.h"
#include "log.h"
#include "render.h"
#include "settings.h"
#include "ui_backend.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>


#define CIMGUI_DEFINE_ENUMS_AND_STRUCTS
#include "cimgui.h"

typedef struct FrameStatistics
{
    Uint64 window_start_ns;
    Uint64 window_start_sequence;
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

typedef struct App
{
    SDL_Window* window;
    RenderContext render;
    CaptureContext capture;
    AudioContext audio;
    DeviceCatalog catalog;
    Settings settings;
    Settings settings_previous;
    bool capture_reconfigure_pending;
    bool audio_reconfigure_pending;
    const char* capture_state;
    char active_mode[96];
    SDL_CameraSpec requested_spec;
    const CaptureFrame* pending_frame; // Main thread's pool slot, valid until the next take.
    // Copied from the last frame so color resolution never reads a slot the capture thread may own.
    ColorRange last_reported_range;
    ColorMatrix last_reported_matrix;
    int last_frame_height;
    FrameStatistics statistics;
    bool window_needs_redraw;
    bool camera_catalog_dirty;
    bool audio_catalog_dirty;
    bool imgui_ready;
    bool running;
} App;

// Logging

static const char* log_channel_name(int category)
{
    switch (category)
    {
    case LOG_CHANNEL_CAPTURE:
        return "Capture";
    case LOG_CHANNEL_DECODE:
        return "Decode";
    case LOG_CHANNEL_RENDER:
        return "Render";
    case LOG_CHANNEL_AUDIO:
        return "Audio";
    case LOG_CHANNEL_DEVICE:
        return "Device";
    case LOG_CHANNEL_DIAGNOSTICS:
        return "Diagnostics";
    default:
        return "SDL";
    }
}

static void SDLCALL log_output(void* user_data, int category, SDL_LogPriority priority, const char* message)
{
    (void)user_data;
    char prefixed[1024];
    SDL_snprintf(prefixed, sizeof(prefixed), "[%s] %s", log_channel_name(category), message);
    SDL_GetDefaultLogOutputFunction()(NULL, category, priority, prefixed);
}

void log_init(void)
{
#ifdef NDEBUG
    const SDL_LogPriority priority = SDL_LOG_PRIORITY_INFO;
#else
    const SDL_LogPriority priority = SDL_LOG_PRIORITY_VERBOSE;
#endif
    for (int channel = LOG_CHANNEL_CAPTURE; channel < LOG_CHANNEL_END; ++channel)
    {
        SDL_SetLogPriority(channel, priority);
    }
    SDL_SetLogOutputFunction(log_output, NULL);
}

// Helpers

static float app_display_refresh_hz(const App* app)
{
    const SDL_DisplayMode* display_mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(app->window));
    return display_mode != NULL ? display_mode->refresh_rate : 0.0f;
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

static void app_select_default_devices(App* app)
{
    Settings* settings = &app->settings;
    if (device_catalog_find_camera(&app->catalog, settings->camera_id) == NULL)
    {
        settings->camera_id = app->catalog.camera_count > 0 ? app->catalog.cameras[0].id : 0;
        SDL_zero(settings->manual_mode);
    }
    if (settings->audio_input_follows_camera)
    {
        const CameraEntry* camera = device_catalog_find_camera(&app->catalog, settings->camera_id);
        settings->audio_input_id = camera != NULL ? device_catalog_match_recording_device(&app->catalog, camera->name) : 0;
    }
    else if (!device_catalog_has_recording_device(&app->catalog, settings->audio_input_id))
    {
        settings->audio_input_id = 0;
    }
    if (!device_catalog_has_playback_device(&app->catalog, settings->audio_output_id))
    {
        settings->audio_output_id = 0;
    }
}

static void app_resolve_color(const App* app, ColorRange* out_range, ColorMatrix* out_matrix)
{
    // ADR 0008 order: user override, then reported value, then limited range and BT.709 for HD, BT.601 for SD.
    // Ceiling: no quirks file yet. Upgrade: per-device quirks entries between override and reported value.
    ColorRange range = app->settings.range_override;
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
        matrix = app->last_reported_matrix;
    }
    if (matrix == COLOR_MATRIX_UNKNOWN)
    {
        matrix = (app->last_frame_height > 0 && app->last_frame_height < 720) ? COLOR_MATRIX_BT601 : COLOR_MATRIX_BT709;
    }
    *out_range = range;
    *out_matrix = matrix;
}

// Settings diff (ADR 0005). Every side effect of a settings change happens here.

static void settings_apply_changes(App* app)
{
    Settings* settings = &app->settings;
    const Settings* previous = &app->settings_previous;

    if (settings->audio_input_follows_camera &&
        (settings->camera_id != previous->camera_id || !previous->audio_input_follows_camera))
    {
        const CameraEntry* camera = device_catalog_find_camera(&app->catalog, settings->camera_id);
        settings->audio_input_id = camera != NULL ? device_catalog_match_recording_device(&app->catalog, camera->name) : 0;
    }

    if (settings->camera_id != previous->camera_id ||
        SDL_memcmp(&settings->manual_mode, &previous->manual_mode, sizeof(SDL_CameraSpec)) != 0)
    {
        app->capture_reconfigure_pending = true;
    }
    if (app->capture_reconfigure_pending)
    {
        SDL_CameraSpec spec;
        if (settings->camera_id == 0 || !app_resolve_capture_spec(app, &spec))
        {
            if (capture_request_close(&app->capture))
            {
                app->capture_reconfigure_pending = false;
                app->capture_state = settings->camera_id == 0 ? "No device" : "No supported mode";
                app->active_mode[0] = '\0';
            }
        }
        else if (capture_request_open(&app->capture, settings->camera_id, &spec))
        {
            app->capture_reconfigure_pending = false;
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

    if (settings->fullscreen != previous->fullscreen)
    {
        // Borderless fullscreen on the window's display. Exclusive fullscreen is a later ADR (0009).
        if (!SDL_SetWindowFullscreen(app->window, settings->fullscreen))
        {
            LOG_WARNING(LOG_CHANNEL_RENDER, "SDL_SetWindowFullscreen failed: %s", SDL_GetError());
        }
    }

    if (settings->overlay_visible != previous->overlay_visible)
    {
        // A hidden overlay hides the cursor too, so it does not sit over the game.
        if (settings->overlay_visible)
        {
            SDL_ShowCursor();
        }
        else
        {
            SDL_HideCursor();
        }
        app->window_needs_redraw = true;
    }

    if (settings->range_override != previous->range_override || settings->matrix_override != previous->matrix_override)
    {
        app->window_needs_redraw = true;
    }

    app->settings_previous = *settings;
}

// Events

static void app_handle_capture_event(App* app, Sint32 code)
{
    switch (code)
    {
    case CAPTURE_EVENT_FRAME_READY:
        break;
    case CAPTURE_EVENT_OPENED:
        app->capture_state = "Running";
        SDL_zero(app->statistics);
        capture_describe_mode(&app->requested_spec, app->active_mode, sizeof(app->active_mode));
        LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Mode running: %s", app->active_mode);
        break;
    case CAPTURE_EVENT_OPEN_FAILED:
        app->capture_state = "Open failed, see log";
        render_clear_video(&app->render);
        app->window_needs_redraw = true;
        break;
    case CAPTURE_EVENT_CLOSED:
        render_clear_video(&app->render);
        app->window_needs_redraw = true;
        break;
    case CAPTURE_EVENT_DEVICE_LOST:
        app->capture_state = "Device lost or permission denied";
        render_clear_video(&app->render);
        app->window_needs_redraw = true;
        break;
    default:
        break;
    }
}

static void app_handle_key(App* app, const SDL_KeyboardEvent* key)
{
    if (key->repeat)
    {
        return;
    }
    if (key->key == SDLK_F1)
    {
        app->settings.overlay_visible = !app->settings.overlay_visible;
    }
    else if (key->key == SDLK_F11 || (key->key == SDLK_RETURN && (key->mod & SDL_KMOD_ALT) != 0))
    {
        app->settings.fullscreen = !app->settings.fullscreen;
    }
}

static void app_handle_event(App* app, const SDL_Event* event)
{
    if (app->imgui_ready && app->settings.overlay_visible)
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
        app_handle_key(app, &event->key);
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
        // Ceiling: replugging reopens from scratch with no no-signal handling. Upgrade: #9.
        LOG_VERBOSE(LOG_CHANNEL_DEVICE, "Video device %u %s", (unsigned)event->cdevice.which,
                    event->type == SDL_EVENT_CAMERA_DEVICE_ADDED ? "added" : "removed");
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
        device_catalog_refresh_cameras(&app->catalog, app_display_refresh_hz(app));
    }
    if (app->audio_catalog_dirty)
    {
        device_catalog_refresh_audio(&app->catalog);
    }
    app->camera_catalog_dirty = false;
    app->audio_catalog_dirty = false;
    app_select_default_devices(app);
}

// Diagnostics

// Delivered below this share of the requested rate counts as under-delivering.
#define UNDER_DELIVERY_RATIO 0.8f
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

    if (statistics->window_start_ns == 0)
    {
        statistics->window_start_ns = now_ns;
        statistics->window_start_sequence = frame->sequence;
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

    // Some devices advertise modes faster than they deliver, for example 1080p60 that arrives at 30 fps.
    const float requested_frame_rate = capture_spec_frame_rate(&app->requested_spec);
    if (requested_frame_rate > 0.0f && statistics->delivered_frame_rate < requested_frame_rate * UNDER_DELIVERY_RATIO)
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
static bool app_draw(App* app)
{
    ColorRange range;
    ColorMatrix matrix;
    app_resolve_color(app, &range, &matrix);

    const RenderOverlay overlay = {app_overlay_prepare, app_overlay_draw};
    const bool draw_overlay = app->settings.overlay_visible;
    if (draw_overlay)
    {
        OverlayStatus status;
        SDL_zero(status);
        status.capture_state = app->capture_state;
        SDL_strlcpy(status.active_mode, app->active_mode, sizeof(status.active_mode));
        status.measured_frame_rate = app->statistics.frame_rate;
        status.delivered_frame_rate = app->statistics.delivered_frame_rate;
        status.requested_frame_rate = capture_spec_frame_rate(&app->requested_spec);
        status.is_under_delivering = app->statistics.under_delivering_seconds >= UNDER_DELIVERY_WARNING_SECONDS;
        status.average_latency_ms = app->statistics.average_latency_ms;
        status.maximum_latency_ms = app->statistics.maximum_latency_ms;
        status.skipped_frame_count = app->statistics.skipped_frame_count;
        status.present_mode = app->render.present_mode;
        status.gpu_driver = SDL_GetGPUDeviceDriver(app->render.device);
        status.audio_state = audio_is_open(&app->audio) ? "Playing" : "Off (no input selected or open failed)";
        status.effective_range = range;
        status.effective_matrix = matrix;

        ui_backend_new_frame();
        igNewFrame();
        settings_draw_overlay(&app->settings, &app->catalog, &status);
        igRender();
    }

    RenderColorConversion color;
    render_compute_color_conversion(matrix, range, &color);
    const RenderResult result = render_frame(&app->render, app->pending_frame, &color, draw_overlay ? &overlay : NULL);
    if (result == RENDER_RESULT_SWAPCHAIN_BUSY)
    {
        return true;
    }
    if (app->pending_frame != NULL)
    {
        if (result == RENDER_RESULT_PRESENTED)
        {
            app_record_presented_frame(app, app->pending_frame);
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
    igStyleColorsDark(NULL);
    ImGuiStyle* style = igGetStyle();
    style->WindowRounding = 6.0f;
    style->FrameRounding = 4.0f;
    style->WindowBorderSize = 0.0f;
    if (!ui_backend_init(app->window, app->render.device, render_swapchain_format(&app->render)))
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "ImGui backend init failed");
        igDestroyContext(NULL);
        return false;
    }
    app->imgui_ready = true;
    return true;
}

static void app_shutdown(App* app)
{
    LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Shutting down");
    audio_close(&app->audio);
    capture_stop(&app->capture);
    if (app->imgui_ready)
    {
        ui_backend_shutdown();
        igDestroyContext(NULL);
        app->imgui_ready = false;
    }
    render_shutdown(&app->render);
    device_catalog_free(&app->catalog);
    if (app->window != NULL)
    {
        SDL_DestroyWindow(app->window);
        app->window = NULL;
    }
    SDL_Quit();
}

static bool app_init(App* app)
{
    SDL_SetAppMetadata("Capture Viewer", "0.1.0", "com.capture-viewer.app");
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
    if (!render_init(&app->render, app->window))
    {
        goto failed;
    }
    if (!app_init_imgui(app))
    {
        goto failed;
    }
    const Uint32 wake_event_type = SDL_RegisterEvents(1);
    if (wake_event_type == 0 || !capture_start(&app->capture, wake_event_type))
    {
        LOG_ERROR(LOG_CHANNEL_CAPTURE, "Capture thread start failed");
        goto failed;
    }

    settings_set_defaults(&app->settings);
    app->settings_previous = app->settings;
    app->capture_state = "No device";
    // The first loop iteration loads both catalogs, after SDL's startup burst of device-added events.
    app->camera_catalog_dirty = true;
    app->audio_catalog_dirty = true;
    app->window_needs_redraw = true;
    app->running = true;
    return true;

failed:
    app_shutdown(app);
    return false;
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
        else if (app->settings.overlay_visible && !is_minimized)
        {
            timeout_ms = 16;
        }

        SDL_Event event;
        bool has_event = SDL_WaitEventTimeout(&event, timeout_ms);
        while (has_event)
        {
            app_handle_event(app, &event);
            has_event = SDL_PollEvent(&event);
        }

        app_refresh_dirty_catalogs(app);

        const CaptureFrame* latest_frame = capture_take_latest_frame(&app->capture);
        if (latest_frame != NULL)
        {
            // An unpresented pending frame is simply replaced. The sequence gap counts it as skipped.
            app->pending_frame = latest_frame;
            app->last_reported_range = latest_frame->reported_range;
            app->last_reported_matrix = latest_frame->reported_matrix;
            app->last_frame_height = latest_frame->height;
        }

        settings_apply_changes(app);

        if (is_minimized)
        {
            // Drop frames while minimized, there is nothing to present to.
            app->pending_frame = NULL;
            retry_soon = false;
            continue;
        }
        if (app->pending_frame != NULL || app->window_needs_redraw || app->settings.overlay_visible || retry_soon)
        {
            retry_soon = app_draw(app);
        }
    }
}

int main(int argc, char* argv[])
{
    (void)argc;
    (void)argv;
    log_init();
    diagnostics_install_exit_handlers();
    App app;
    SDL_zero(app);
    if (!app_init(&app))
    {
        diagnostics_mark_clean_exit();
        return 1;
    }
    app_run(&app);
    app_shutdown(&app);
    diagnostics_mark_clean_exit();
    diagnostics_write_raw("[Diagnostics] Exited normally\n");
    return 0;
}
