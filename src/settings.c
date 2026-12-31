#include "settings.h"

#include "audio.h"
#include "embedded_files.h"
#include "log.h"
#include "render.h"
#include "ui.h"

#include <SDL3/SDL.h>

#if defined(__clang_analyzer__) && !defined(_WIN32)
#include <strings.h> // SDL maps SDL_strcasecmp to strcasecmp for static analyzers.
#endif

#include <cjson/cJSON.h>

void settings_set_defaults(Settings* settings)
{
    SDL_zerop(settings);
    settings->audio_input_follows_camera = true;
    settings->overlay_visible = true;
    settings->scaling.filter = RENDER_FILTER_BILINEAR;
    settings->scaling.sharpness_stops = RENDER_FSR_SHARPNESS_DEFAULT_STOPS;
    settings->scaling.deblock = RENDER_DEBLOCK_OFF;
    settings->scaling.deblock_strength = RENDER_DEBLOCK_STRENGTH_DEFAULT;
    settings->scaling.temporal_strength = RENDER_TEMPORAL_STRENGTH_DEFAULT;
    for (int panel_index = 0; panel_index < PANEL_COUNT; ++panel_index)
    {
        settings->panels[panel_index].opacity_percent = 70;
    }
    settings->ui_scale = 1.0f;
    settings->hide_button_ignores_mouse_seconds = 3.5f;
    settings->check_for_updates = true;
    picture_adjustments_set_defaults(&settings->picture);
    settings->active_profile_index = -1;
}

bool settings_is_panel_open(const Settings* settings, PanelId panel)
{
    switch (panel)
    {
    case PANEL_SETTINGS:
        return settings->overlay_visible;
    case PANEL_LOG:
        return settings->log_panel_visible;
    case PANEL_NOTES:
        return settings->notes_panel_visible;
    default:
        return false;
    }
}

bool settings_is_panel_shown(const Settings* settings, PanelId panel, bool controls_are_shown)
{
    return settings_is_panel_open(settings, panel) && (settings->panels[panel].is_kept_on_screen || controls_are_shown);
}

static bool settings_panels_equal(const Settings* first, const Settings* second)
{
    for (int panel_index = 0; panel_index < PANEL_COUNT; ++panel_index)
    {
        const PanelLayout* a = &first->panels[panel_index];
        const PanelLayout* b = &second->panels[panel_index];
        if (a->is_kept_on_screen != b->is_kept_on_screen || a->opacity_percent != b->opacity_percent ||
            a->has_place != b->has_place || a->anchor_x != b->anchor_x || a->anchor_y != b->anchor_y ||
            a->width != b->width || a->height != b->height)
        {
            return false;
        }
    }
    return true;
}

float settings_effective_ui_scale(float display_scale, float pixel_density, float user_scale)
{
    const float content_scale = display_scale > 0.0f && pixel_density > 0.0f ? display_scale / pixel_density : 1.0f;
    const float user = user_scale >= UI_SCALE_MIN && user_scale <= UI_SCALE_MAX ? user_scale : 1.0f;
    return SDL_clamp(content_scale * user, UI_SCALE_MIN, 4.0f * UI_SCALE_MAX);
}

bool settings_default_screenshot_folder(char* out_folder, size_t out_folder_size)
{
    // Resolved once: the overlay asks every frame and SDL_GetPrefPath creates its folder on each call.
    static char default_folder[SCREENSHOT_FOLDER_CAPACITY];
    static bool is_resolved = false;
    if (!is_resolved)
    {
        is_resolved = true;
        const char* pictures = SDL_GetUserFolder(SDL_FOLDER_PICTURES);
        char* preferences = pictures == NULL ? SDL_GetPrefPath(NULL, CAPTURE_VIEWER_PREFERENCES_FOLDER) : NULL;
        // SDL ends both folders with a separator.
        const int length = pictures != NULL      ? SDL_snprintf(default_folder, sizeof(default_folder), "%sCapture Viewer", pictures)
                           : preferences != NULL ? SDL_snprintf(default_folder, sizeof(default_folder), "%sscreenshots", preferences)
                                                 : -1;
        SDL_free(preferences);
        if (length <= 0 || (size_t)length >= sizeof(default_folder))
        {
            default_folder[0] = '\0';
        }
    }
    return SDL_strlcpy(out_folder, default_folder, out_folder_size) < out_folder_size && default_folder[0] != '\0';
}

bool settings_screenshot_file_path(const char* folder, const SDL_DateTime* time, char* out_path, size_t out_path_size)
{
    const size_t folder_length = SDL_strlen(folder);
    const bool has_separator = folder_length > 0 && (folder[folder_length - 1] == '/' || folder[folder_length - 1] == '\\');
#ifdef SDL_PLATFORM_WINDOWS
    const char* separator = has_separator ? "" : "\\";
#else
    const char* separator = has_separator ? "" : "/";
#endif
    const int length = SDL_snprintf(out_path, out_path_size, "%s%scapture-viewer_%04d-%02d-%02d_%02d-%02d-%02d-%03d.png",
                                    folder, separator, time->year, time->month, time->day, time->hour, time->minute,
                                    time->second, time->nanosecond / 1000000);
    return length > 0 && (size_t)length < out_path_size;
}

// Device catalog

static void device_catalog_free_cameras(DeviceCatalog* catalog)
{
    for (int camera_index = 0; camera_index < catalog->camera_count; ++camera_index)
    {
        SDL_free(catalog->cameras[camera_index].modes);
    }
    SDL_free(catalog->cameras);
    catalog->cameras = NULL;
    catalog->camera_count = 0;
}

// Highest resolution first, then highest frame rate, then format preference order of the enum.
static int SDLCALL device_catalog_compare_modes(const void* left_pointer, const void* right_pointer)
{
    const SDL_CameraSpec* left = (const SDL_CameraSpec*)left_pointer;
    const SDL_CameraSpec* right = (const SDL_CameraSpec*)right_pointer;
    const Sint64 left_pixels = (Sint64)left->width * left->height;
    const Sint64 right_pixels = (Sint64)right->width * right->height;
    if (left_pixels != right_pixels)
    {
        return left_pixels > right_pixels ? -1 : 1;
    }
    const float left_rate = capture_spec_frame_rate(left);
    const float right_rate = capture_spec_frame_rate(right);
    if (left_rate != right_rate)
    {
        return left_rate > right_rate ? -1 : 1;
    }
    const bool left_uncompressed = capture_is_format_uncompressed(left->format);
    const bool right_uncompressed = capture_is_format_uncompressed(right->format);
    if (left_uncompressed != right_uncompressed)
    {
        return left_uncompressed ? -1 : 1;
    }
    return (int)left->format - (int)right->format;
}

bool camera_mode_is_likely_decoded(const CameraEntry* camera, int mode_index)
{
    return camera->os_may_decode_mjpeg && capture_is_mode_likely_decoded(camera->modes, camera->mode_count, mode_index);
}

// The slow mode that delivered the most, or -1 when none is marked. Twins share one measurement, so ties
// go to the mode Auto ranks higher.
static int device_catalog_best_measured_mode(const CameraEntry* camera, const SettingsStore* store,
                                             float display_refresh_hz)
{
    float best_rate = -1.0f;
    for (int mode_index = 0; mode_index < camera->mode_count; ++mode_index)
    {
        const SlowMode* slow_mode = settings_store_find_slow_mode(store, camera->name, &camera->modes[mode_index]);
        if (slow_mode != NULL && capture_is_format_supported(camera->modes[mode_index].format) &&
            slow_mode->delivered_frame_rate > best_rate)
        {
            best_rate = slow_mode->delivered_frame_rate;
        }
    }
    if (best_rate < 0.0f)
    {
        return -1;
    }
    bool* excluded = (bool*)SDL_calloc((size_t)camera->mode_count, sizeof(bool));
    if (excluded == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_DEVICE, "Out of memory ranking modes for '%s'", camera->name);
        return -1;
    }
    for (int mode_index = 0; mode_index < camera->mode_count; ++mode_index)
    {
        const SlowMode* slow_mode = settings_store_find_slow_mode(store, camera->name, &camera->modes[mode_index]);
        excluded[mode_index] = slow_mode == NULL || slow_mode->delivered_frame_rate < best_rate;
    }
    const int best_index = capture_select_preferred_mode(camera->modes, camera->mode_count, display_refresh_hz,
                                                         camera->os_may_decode_mjpeg, excluded);
    SDL_free(excluded);
    return best_index;
}

void device_catalog_update_auto_mode(CameraEntry* camera, const SettingsStore* store, float display_refresh_hz)
{
    camera->preferred_mode_index = -1;
    if (camera->mode_count <= 0)
    {
        return;
    }
    bool* excluded = NULL;
    if (store != NULL && store->slow_mode_count > 0)
    {
        excluded = (bool*)SDL_calloc((size_t)camera->mode_count, sizeof(bool));
        if (excluded == NULL)
        {
            LOG_ERROR(LOG_CHANNEL_DEVICE, "Out of memory ranking modes for '%s', ignoring slow marks", camera->name);
        }
        else
        {
            for (int mode_index = 0; mode_index < camera->mode_count; ++mode_index)
            {
                const SDL_CameraSpec* mode = &camera->modes[mode_index];
                excluded[mode_index] = settings_store_find_slow_mode(store, camera->name, mode) != NULL ||
                                       settings_store_predicts_slow(store, camera->name, mode);
            }
        }
    }
    camera->preferred_mode_index = capture_select_preferred_mode(camera->modes, camera->mode_count, display_refresh_hz,
                                                                 camera->os_may_decode_mjpeg, excluded);
    SDL_free(excluded);
    if (camera->preferred_mode_index < 0 && store != NULL)
    {
        // Every supported mode is slow: settle on the one that delivered the most.
        camera->preferred_mode_index = device_catalog_best_measured_mode(camera, store, display_refresh_hz);
    }
}

static bool device_catalog_load_camera(CameraEntry* entry, SDL_CameraID camera_id, float display_refresh_hz,
                                       const SettingsStore* store)
{
    SDL_zerop(entry);
    entry->id = camera_id;
    entry->preferred_mode_index = -1;
    entry->os_may_decode_mjpeg = CAPTURE_OS_MAY_DECODE_MJPEG;
    const char* name = SDL_GetCameraName(camera_id);
    SDL_strlcpy(entry->name, name != NULL ? name : "Unnamed device", sizeof(entry->name));

    int spec_count = 0;
    SDL_CameraSpec** specs = SDL_GetCameraSupportedFormats(camera_id, &spec_count);
    if (specs == NULL)
    {
        LOG_WARNING(LOG_CHANNEL_DEVICE, "No formats for camera '%s': %s", entry->name, SDL_GetError());
        return true;
    }
    entry->modes = (SDL_CameraSpec*)SDL_calloc((size_t)(spec_count > 0 ? spec_count : 1), sizeof(SDL_CameraSpec));
    if (entry->modes == NULL)
    {
        SDL_free((void*)specs);
        return false;
    }
    for (int spec_index = 0; spec_index < spec_count; ++spec_index)
    {
        char description[96];
        capture_describe_mode(specs[spec_index], description, sizeof(description));
        const bool supported = capture_is_format_supported(specs[spec_index]->format);
        LOG_VERBOSE(LOG_CHANNEL_DEVICE, "  %s%s", description, supported ? "" : " (unsupported)");
        if (supported)
        {
            entry->modes[entry->mode_count++] = *specs[spec_index];
        }
    }
    SDL_free((void*)specs);

    SDL_qsort(entry->modes, (size_t)entry->mode_count, sizeof(SDL_CameraSpec), device_catalog_compare_modes);
    device_catalog_update_auto_mode(entry, store, display_refresh_hz);

    if (entry->preferred_mode_index >= 0)
    {
        int decoded_count = 0;
        for (int mode_index = 0; mode_index < entry->mode_count; ++mode_index)
        {
            decoded_count += camera_mode_is_likely_decoded(entry, mode_index) ? 1 : 0;
        }
        char description[96];
        capture_describe_mode(&entry->modes[entry->preferred_mode_index], description, sizeof(description));
        LOG_INFO(LOG_CHANNEL_DEVICE, "Camera '%s': %d supported modes (%d NV12 likely decoded by the OS), preferred %s",
                 entry->name, entry->mode_count, decoded_count, description);
    }
    else
    {
        LOG_WARNING(LOG_CHANNEL_DEVICE, "Camera '%s': no supported modes", entry->name);
    }
    return true;
}

void device_catalog_refresh_cameras(DeviceCatalog* catalog, float display_refresh_hz, const SettingsStore* store)
{
    device_catalog_free_cameras(catalog);
    int camera_count = 0;
    SDL_CameraID* camera_ids = SDL_GetCameras(&camera_count);
    if (camera_ids == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_DEVICE, "SDL_GetCameras failed: %s", SDL_GetError());
        return;
    }
    if (camera_count > 0)
    {
        catalog->cameras = (CameraEntry*)SDL_calloc((size_t)camera_count, sizeof(CameraEntry));
        if (catalog->cameras != NULL)
        {
            for (int camera_index = 0; camera_index < camera_count; ++camera_index)
            {
                if (device_catalog_load_camera(&catalog->cameras[catalog->camera_count], camera_ids[camera_index],
                                               display_refresh_hz, store))
                {
                    CameraEntry* camera = &catalog->cameras[catalog->camera_count];
                    int same_name_index = 0;
                    for (int earlier_index = 0; earlier_index < catalog->camera_count; ++earlier_index)
                    {
                        same_name_index += SDL_strcmp(catalog->cameras[earlier_index].name, camera->name) == 0 ? 1 : 0;
                    }
                    camera->claim_key = capture_device_claim_key(camera->name, same_name_index);
                    ++catalog->camera_count;
                }
            }
        }
    }
    SDL_free(camera_ids);
    LOG_INFO(LOG_CHANNEL_DEVICE, "%d video devices (camera driver %s)", catalog->camera_count,
             SDL_GetCurrentCameraDriver() != NULL ? SDL_GetCurrentCameraDriver() : "none");
}

static void device_catalog_load_audio_list(AudioDeviceEntry** out_entries, int* out_count, bool is_recording)
{
    SDL_free(*out_entries);
    *out_entries = NULL;
    *out_count = 0;
    int device_count = 0;
    SDL_AudioDeviceID* device_ids = is_recording ? SDL_GetAudioRecordingDevices(&device_count)
                                                 : SDL_GetAudioPlaybackDevices(&device_count);
    if (device_ids == NULL)
    {
        return;
    }
    if (device_count > 0)
    {
        *out_entries = (AudioDeviceEntry*)SDL_calloc((size_t)device_count, sizeof(AudioDeviceEntry));
        if (*out_entries != NULL)
        {
            for (int device_index = 0; device_index < device_count; ++device_index)
            {
                AudioDeviceEntry* entry = &(*out_entries)[device_index];
                const char* name = SDL_GetAudioDeviceName(device_ids[device_index]);
                entry->id = device_ids[device_index];
                SDL_strlcpy(entry->name, name != NULL ? name : "Unnamed device", sizeof(entry->name));
            }
            *out_count = device_count;
        }
    }
    SDL_free(device_ids);
}

static void device_catalog_replay_name(const CaptureReplaySource* source, char* buffer, size_t buffer_size)
{
    SDL_snprintf(buffer, buffer_size, "File: %s", source->name);
}

bool device_catalog_add_replay_source(DeviceCatalog* catalog, const CaptureReplaySource* source)
{
    CameraEntry* cameras = (CameraEntry*)SDL_realloc(catalog->cameras, (size_t)(catalog->camera_count + 1) * sizeof(CameraEntry));
    if (cameras == NULL)
    {
        return false;
    }
    catalog->cameras = cameras;
    SDL_CameraSpec* modes = (SDL_CameraSpec*)SDL_malloc(sizeof(SDL_CameraSpec));
    if (modes == NULL)
    {
        return false;
    }
    *modes = source->spec;
    // First, so it is the default pick.
    SDL_memmove(&cameras[1], &cameras[0], (size_t)catalog->camera_count * sizeof(CameraEntry));
    SDL_zero(cameras[0]);
    cameras[0].id = CAPTURE_REPLAY_SOURCE_ID;
    device_catalog_replay_name(source, cameras[0].name, sizeof(cameras[0].name));
    cameras[0].modes = modes;
    cameras[0].mode_count = 1;
    cameras[0].preferred_mode_index = 0;
    ++catalog->camera_count;
    return true;
}

bool device_catalog_add_replay_audio(DeviceCatalog* catalog, const CaptureReplaySource* source)
{
    if (source->audio_stream == NULL)
    {
        return true;
    }
    AudioDeviceEntry* devices = (AudioDeviceEntry*)SDL_realloc(
        catalog->recording_devices, (size_t)(catalog->recording_device_count + 1) * sizeof(AudioDeviceEntry));
    if (devices == NULL)
    {
        return false;
    }
    catalog->recording_devices = devices;
    SDL_memmove(&devices[1], &devices[0], (size_t)catalog->recording_device_count * sizeof(AudioDeviceEntry));
    SDL_zero(devices[0]);
    devices[0].id = AUDIO_REPLAY_INPUT_ID;
    device_catalog_replay_name(source, devices[0].name, sizeof(devices[0].name));
    ++catalog->recording_device_count;
    return true;
}

void device_catalog_refresh_audio(DeviceCatalog* catalog)
{
    device_catalog_load_audio_list(&catalog->recording_devices, &catalog->recording_device_count, true);
    device_catalog_load_audio_list(&catalog->playback_devices, &catalog->playback_device_count, false);
    LOG_INFO(LOG_CHANNEL_DEVICE, "%d audio inputs, %d audio outputs (audio driver %s)", catalog->recording_device_count,
             catalog->playback_device_count, SDL_GetCurrentAudioDriver() != NULL ? SDL_GetCurrentAudioDriver() : "none");
}

void device_catalog_free(DeviceCatalog* catalog)
{
    device_catalog_free_cameras(catalog);
    SDL_free(catalog->recording_devices);
    SDL_free(catalog->playback_devices);
    SDL_zerop(catalog);
}

const CameraEntry* device_catalog_find_camera(const DeviceCatalog* catalog, SDL_CameraID camera_id)
{
    for (int camera_index = 0; camera_index < catalog->camera_count; ++camera_index)
    {
        if (catalog->cameras[camera_index].id == camera_id)
        {
            return &catalog->cameras[camera_index];
        }
    }
    return NULL;
}

static bool device_catalog_has_audio_device(const AudioDeviceEntry* entries, int count, SDL_AudioDeviceID device_id)
{
    for (int device_index = 0; device_index < count; ++device_index)
    {
        if (entries[device_index].id == device_id)
        {
            return true;
        }
    }
    return false;
}

bool device_catalog_has_recording_device(const DeviceCatalog* catalog, SDL_AudioDeviceID device_id)
{
    return device_catalog_has_audio_device(catalog->recording_devices, catalog->recording_device_count, device_id);
}

bool device_catalog_has_playback_device(const DeviceCatalog* catalog, SDL_AudioDeviceID device_id)
{
    return device_catalog_has_audio_device(catalog->playback_devices, catalog->playback_device_count, device_id);
}

const CameraEntry* device_catalog_find_free_camera_by_name(const DeviceCatalog* catalog, const char* name)
{
    for (int camera_index = 0; camera_index < catalog->camera_count; ++camera_index)
    {
        if (!catalog->cameras[camera_index].is_claimed_elsewhere && SDL_strcmp(catalog->cameras[camera_index].name, name) == 0)
        {
            return &catalog->cameras[camera_index];
        }
    }
    return NULL;
}

SDL_AudioDeviceID device_catalog_find_audio_id(const AudioDeviceEntry* entries, int count, const char* name)
{
    for (int device_index = 0; device_index < count; ++device_index)
    {
        if (SDL_strcmp(entries[device_index].name, name) == 0)
        {
            return entries[device_index].id;
        }
    }
    return 0;
}

const char* device_catalog_find_audio_name(const AudioDeviceEntry* entries, int count, SDL_AudioDeviceID device_id)
{
    for (int device_index = 0; device_index < count; ++device_index)
    {
        if (entries[device_index].id == device_id)
        {
            return entries[device_index].name;
        }
    }
    return NULL;
}

static bool device_name_contains(const char* haystack, const char* needle)
{
    return needle[0] != '\0' && SDL_strcasestr(haystack, needle) != NULL;
}

bool device_names_match(const char* camera_name, const char* audio_name)
{
    // Capture cards usually expose the same product name on both interfaces, often wrapped by the OS,
    // for example "Game Capture HD60 X" and "Digital Audio Interface (Game Capture HD60 X)".
    // Ceiling: name matching misses cards whose interfaces are named differently. Upgrade: match on the
    // shared USB container ID through a platform API.
    return device_name_contains(audio_name, camera_name) || device_name_contains(camera_name, audio_name);
}

SDL_AudioDeviceID device_catalog_match_recording_device(const DeviceCatalog* catalog, const char* camera_name)
{
    for (int device_index = 0; device_index < catalog->recording_device_count; ++device_index)
    {
        if (device_names_match(camera_name, catalog->recording_devices[device_index].name))
        {
            return catalog->recording_devices[device_index].id;
        }
    }
    return 0;
}

// Command line

const char* const command_line_usage =
    "Usage: capture_viewer [options]\n"
    "  --list-modes                 Print video devices, their modes and audio devices, then exit\n"
    "  --replay <file>              Play a file in place of a device: an AVI (NV12, YUY2, UYVY or MJPEG video,\n"
    "                               PCM audio) at its frame rate, or one frame repeated at 60 fps (a raw\n"
    "                               MJPEG packet, or the luma file written by --dump-yuv)\n"
    "  --replay-end loop|lost       At the end of the file, start over (default) or act as an unplugged device\n"
    "  --input-frame <file>         Same as --replay\n"
    "  --device <name>              Video device whose name contains <name> (case-insensitive)\n"
    "  --mode <WxH@fps:FORMAT>      Any part may be left out, for example 1280x720, @60, :MJPEG\n"
    "                               Formats: NV12, YUY2, UYVY, MJPEG\n"
    "  --range auto|limited|full    Color range override\n"
    "  --matrix auto|601|709|2020   Color matrix override\n"
    "  --audio-delay <ms>           Audio delay, 0-500\n"
    "  --filter bilinear|nearest|lanczos|fsr1\n"
    "                               Scaling filter. FSR 1 applies only when the window enlarges the frame\n"
    "  --fit fit|fill|stretch|integer|1:1\n"
    "                               Where the frame goes in the window (default fit)\n"
    "  --deblock off|edge|dct-fast|dct-high\n"
    "                               Remove JPEG blocking from MJPEG and OS-decoded modes\n"
    "  --deblock-strength <x>       Deblock strength, 0.25-3 (default 1)\n"
    "  --temporal-denoise <x>       Blend still areas with earlier frames, strength 0.01-1\n"
    "  --sharpen <stops>            Sharpen (RCAS) without FSR 1 enlarging, 0 = sharpest, up to 2\n"
    "  --no-overlay                 Start with the overlay hidden\n"
    "  --undo-range-switch          Test: undo an automatic switch to full range 1 s after it happens\n"
    "  --run-seconds <s>            Run for <s> seconds after the mode opens, print a summary line, exit\n"
    "  --run-recoveries <n>         Test: run until the device was lost and reopened <n> times (with\n"
    "                               --replay-end lost), print a summary line, exit\n"
    "  --screenshot <file.png>      Save one frame at source resolution, then exit unless --run-seconds is longer\n"
    "  --screenshot-window <file.png> Save what the window shows, video and overlay, at window size, then exit\n"
    "                               unless --run-seconds is longer\n"
    "  --screenshot-after <s>       Seconds after the mode opens before either screenshot (default 3)\n"
    "  --dump-yuv <prefix>          With --screenshot, also write the raw luma and CbCr planes\n"
    "  --assume-release <x.y.z>     Test: act as if this version were the newest release\n"
    "  --help                       Show this text\n"
    "Exit codes: 0 ok, 1 startup failure, 2 bad arguments or no matching device or mode,\n"
    "            3 mode delivered under 80% of its frame rate, 4 no frames or screenshot failed\n";

static const char* const settings_deblock_tokens[RENDER_DEBLOCK_COUNT] = {"off", "edge", "dct-fast", "dct-high"};

const char* settings_deblock_token(RenderDeblock deblock)
{
    return deblock >= RENDER_DEBLOCK_OFF && deblock < RENDER_DEBLOCK_COUNT ? settings_deblock_tokens[deblock] : "off";
}

bool settings_parse_deblock_token(const char* text, RenderDeblock* out_deblock)
{
    for (int deblock = 0; deblock < RENDER_DEBLOCK_COUNT; ++deblock)
    {
        if (SDL_strcasecmp(text, settings_deblock_tokens[deblock]) == 0)
        {
            *out_deblock = (RenderDeblock)deblock;
            return true;
        }
    }
    return false;
}

static const char* const settings_filter_tokens[RENDER_FILTER_COUNT] = {"bilinear", "nearest", "lanczos", "fsr1"};

const char* settings_filter_token(RenderFilter filter)
{
    return filter >= RENDER_FILTER_BILINEAR && filter < RENDER_FILTER_COUNT ? settings_filter_tokens[filter] : "bilinear";
}

bool settings_parse_filter_token(const char* text, RenderFilter* out_filter)
{
    for (int filter = 0; filter < RENDER_FILTER_COUNT; ++filter)
    {
        if (SDL_strcasecmp(text, settings_filter_tokens[filter]) == 0)
        {
            *out_filter = (RenderFilter)filter;
            return true;
        }
    }
    return false;
}

static const char* const settings_fit_mode_tokens[RENDER_FIT_MODE_COUNT] = {"fit", "fill", "stretch", "integer", "1:1"};

const char* settings_fit_mode_token(RenderFitMode fit_mode)
{
    return fit_mode >= RENDER_FIT_MODE_FIT && fit_mode < RENDER_FIT_MODE_COUNT ? settings_fit_mode_tokens[fit_mode] : "fit";
}

bool settings_parse_fit_mode_token(const char* text, RenderFitMode* out_fit_mode)
{
    for (int fit_mode = 0; fit_mode < RENDER_FIT_MODE_COUNT; ++fit_mode)
    {
        if (SDL_strcasecmp(text, settings_fit_mode_tokens[fit_mode]) == 0)
        {
            *out_fit_mode = (RenderFitMode)fit_mode;
            return true;
        }
    }
    return false;
}

static bool settings_parse_float(const char* text, float minimum, float maximum, float* out_value)
{
    char* end = NULL;
    const double value = SDL_strtod(text, &end);
    if (end == text || *end != '\0' || value < (double)minimum || value > (double)maximum)
    {
        return false;
    }
    *out_value = (float)value;
    return true;
}

static bool settings_parse_format(const char* text, SDL_PixelFormat* out_format)
{
    if (SDL_strcasecmp(text, "NV12") == 0)
    {
        *out_format = SDL_PIXELFORMAT_NV12;
    }
    else if (SDL_strcasecmp(text, "YUY2") == 0 || SDL_strcasecmp(text, "YUYV") == 0)
    {
        *out_format = SDL_PIXELFORMAT_YUY2;
    }
    else if (SDL_strcasecmp(text, "UYVY") == 0)
    {
        *out_format = SDL_PIXELFORMAT_UYVY;
    }
    else if (SDL_strcasecmp(text, "MJPEG") == 0 || SDL_strcasecmp(text, "MJPG") == 0)
    {
        *out_format = SDL_PIXELFORMAT_MJPG;
    }
    else
    {
        return false;
    }
    return true;
}

bool settings_parse_mode_request(const char* text, ModeRequest* out_request)
{
    SDL_zerop(out_request);
    char buffer[64];
    if (SDL_strlcpy(buffer, text, sizeof(buffer)) >= sizeof(buffer) || buffer[0] == '\0')
    {
        return false;
    }

    char* format_part = SDL_strchr(buffer, ':');
    if (format_part != NULL)
    {
        *format_part++ = '\0';
        if (!settings_parse_format(format_part, &out_request->format))
        {
            return false;
        }
    }
    char* rate_part = SDL_strchr(buffer, '@');
    if (rate_part != NULL)
    {
        *rate_part++ = '\0';
        if (!settings_parse_float(rate_part, 1.0f, 1000.0f, &out_request->frame_rate))
        {
            return false;
        }
    }
    if (buffer[0] != '\0')
    {
        char* separator = SDL_strchr(buffer, 'x');
        if (separator == NULL)
        {
            return false;
        }
        *separator++ = '\0';
        char* width_end = NULL;
        char* height_end = NULL;
        const long width = SDL_strtol(buffer, &width_end, 10);
        const long height = SDL_strtol(separator, &height_end, 10);
        if (width_end == buffer || *width_end != '\0' || height_end == separator || *height_end != '\0' ||
            width <= 0 || height <= 0 || width > 16384 || height > 16384)
        {
            return false;
        }
        out_request->width = (int)width;
        out_request->height = (int)height;
    }
    return true;
}

int settings_match_mode_request(const CameraEntry* camera, const ModeRequest* request)
{
    // Close enough for "59.94" to name 60000/1001 and "60" to name 60/1, but not each other.
    const float frame_rate_tolerance = 0.02f;
    for (int mode_index = 0; mode_index < camera->mode_count; ++mode_index)
    {
        const SDL_CameraSpec* mode = &camera->modes[mode_index];
        if (request->width != 0 && (mode->width != request->width || mode->height != request->height))
        {
            continue;
        }
        if (request->frame_rate > 0.0f && SDL_fabsf(capture_spec_frame_rate(mode) - request->frame_rate) > frame_rate_tolerance)
        {
            continue;
        }
        if (request->format != SDL_PIXELFORMAT_UNKNOWN && mode->format != request->format)
        {
            continue;
        }
        return mode_index;
    }
    return -1;
}

const char* settings_range_token(ColorRange range)
{
    switch (range)
    {
    case COLOR_RANGE_LIMITED:
        return "limited";
    case COLOR_RANGE_FULL:
        return "full";
    default:
        return "auto";
    }
}

const char* settings_matrix_token(ColorMatrix matrix)
{
    switch (matrix)
    {
    case COLOR_MATRIX_BT601:
        return "601";
    case COLOR_MATRIX_BT709:
        return "709";
    case COLOR_MATRIX_BT2020:
        return "2020";
    default:
        return "auto";
    }
}

static bool settings_option_takes_value(const char* argument)
{
    static const char* const options_with_values[] = {
        "--device", "--mode", "--range", "--matrix", "--audio-delay", "--filter", "--fit", "--deblock", "--deblock-strength",
        "--temporal-denoise", "--sharpen", "--run-seconds", "--run-recoveries",
        "--screenshot", "--screenshot-window", "--screenshot-after", "--dump-yuv", "--input-frame", "--replay", "--replay-end",
        "--assume-release",
    };
    for (size_t option_index = 0; option_index < SDL_arraysize(options_with_values); ++option_index)
    {
        if (SDL_strcmp(argument, options_with_values[option_index]) == 0)
        {
            return true;
        }
    }
    return false;
}

bool settings_parse_command_line(int argc, char** argv, CommandLineOptions* out_options, char* error_message,
                                 size_t error_message_size)
{
    SDL_zerop(out_options);
    out_options->audio_delay_ms = -1;
    out_options->sharpen_stops = -1.0f;
    out_options->screenshot_after_seconds = 3.0f;
    error_message[0] = '\0';

    for (int argument_index = 1; argument_index < argc; ++argument_index)
    {
        const char* argument = argv[argument_index];
        const bool takes_value = settings_option_takes_value(argument);
        if (takes_value && argument_index + 1 >= argc)
        {
            SDL_snprintf(error_message, error_message_size, "%s needs a value", argument);
            return false;
        }
        const char* value = takes_value ? argv[argument_index + 1] : "";
        bool is_valid = true;

        if (SDL_strcmp(argument, "--help") == 0 || SDL_strcmp(argument, "-h") == 0)
        {
            out_options->show_help = true;
        }
        else if (SDL_strcmp(argument, "--list-modes") == 0)
        {
            out_options->list_modes = true;
        }
        else if (SDL_strcmp(argument, "--no-overlay") == 0)
        {
            out_options->hide_overlay = true;
        }
        else if (SDL_strcmp(argument, "--undo-range-switch") == 0)
        {
            out_options->undo_range_switch = true;
        }
        else if (SDL_strcmp(argument, "--device") == 0)
        {
            SDL_strlcpy(out_options->device_name, value, sizeof(out_options->device_name));
        }
        else if (SDL_strcmp(argument, "--mode") == 0)
        {
            out_options->has_mode = true;
            is_valid = settings_parse_mode_request(value, &out_options->mode);
        }
        else if (SDL_strcmp(argument, "--range") == 0)
        {
            if (SDL_strcasecmp(value, "limited") == 0)
            {
                out_options->range = COLOR_RANGE_LIMITED;
            }
            else if (SDL_strcasecmp(value, "full") == 0)
            {
                out_options->range = COLOR_RANGE_FULL;
            }
            else
            {
                is_valid = SDL_strcasecmp(value, "auto") == 0;
            }
        }
        else if (SDL_strcmp(argument, "--matrix") == 0)
        {
            if (SDL_strcmp(value, "601") == 0)
            {
                out_options->matrix = COLOR_MATRIX_BT601;
            }
            else if (SDL_strcmp(value, "709") == 0)
            {
                out_options->matrix = COLOR_MATRIX_BT709;
            }
            else if (SDL_strcmp(value, "2020") == 0)
            {
                out_options->matrix = COLOR_MATRIX_BT2020;
            }
            else
            {
                is_valid = SDL_strcasecmp(value, "auto") == 0;
            }
        }
        else if (SDL_strcmp(argument, "--audio-delay") == 0)
        {
            float delay_ms = 0.0f;
            is_valid = settings_parse_float(value, 0.0f, (float)AUDIO_MAX_DELAY_MS, &delay_ms);
            out_options->audio_delay_ms = (int)delay_ms;
        }
        else if (SDL_strcmp(argument, "--filter") == 0)
        {
            is_valid = settings_parse_filter_token(value, &out_options->filter);
            out_options->has_filter = is_valid;
        }
        else if (SDL_strcmp(argument, "--fit") == 0)
        {
            is_valid = settings_parse_fit_mode_token(value, &out_options->fit_mode);
            out_options->has_fit_mode = is_valid;
        }
        else if (SDL_strcmp(argument, "--deblock") == 0)
        {
            is_valid = settings_parse_deblock_token(value, &out_options->deblock);
            out_options->has_deblock = is_valid;
        }
        else if (SDL_strcmp(argument, "--deblock-strength") == 0)
        {
            is_valid = settings_parse_float(value, RENDER_DEBLOCK_STRENGTH_MIN, RENDER_DEBLOCK_STRENGTH_MAX,
                                            &out_options->deblock_strength);
        }
        else if (SDL_strcmp(argument, "--temporal-denoise") == 0)
        {
            is_valid = settings_parse_float(value, 0.01f, 1.0f, &out_options->temporal_strength);
        }
        else if (SDL_strcmp(argument, "--sharpen") == 0)
        {
            is_valid = settings_parse_float(value, 0.0f, RENDER_FSR_SHARPNESS_MAX_STOPS, &out_options->sharpen_stops);
        }
        else if (SDL_strcmp(argument, "--run-seconds") == 0)
        {
            is_valid = settings_parse_float(value, 0.1f, 86400.0f, &out_options->run_seconds);
        }
        else if (SDL_strcmp(argument, "--run-recoveries") == 0)
        {
            float recovery_count = 0.0f;
            is_valid = settings_parse_float(value, 1.0f, 100000.0f, &recovery_count) &&
                       recovery_count == SDL_floorf(recovery_count);
            out_options->run_recovery_count = (int)recovery_count;
        }
        else if (SDL_strcmp(argument, "--screenshot") == 0)
        {
            is_valid = SDL_strlcpy(out_options->screenshot_path, value, sizeof(out_options->screenshot_path)) <
                       sizeof(out_options->screenshot_path);
        }
        else if (SDL_strcmp(argument, "--screenshot-window") == 0)
        {
            is_valid = SDL_strlcpy(out_options->window_screenshot_path, value, sizeof(out_options->window_screenshot_path)) <
                       sizeof(out_options->window_screenshot_path);
        }
        else if (SDL_strcmp(argument, "--screenshot-after") == 0)
        {
            is_valid = settings_parse_float(value, 0.0f, 3600.0f, &out_options->screenshot_after_seconds);
        }
        else if (SDL_strcmp(argument, "--dump-yuv") == 0)
        {
            is_valid = SDL_strlcpy(out_options->dump_yuv_path, value, sizeof(out_options->dump_yuv_path)) <
                       sizeof(out_options->dump_yuv_path);
        }
        else if (SDL_strcmp(argument, "--replay") == 0 || SDL_strcmp(argument, "--input-frame") == 0)
        {
            is_valid = SDL_strlcpy(out_options->replay_path, value, sizeof(out_options->replay_path)) <
                       sizeof(out_options->replay_path);
        }
        else if (SDL_strcmp(argument, "--assume-release") == 0)
        {
            is_valid = update_parse_version(value, &out_options->assumed_release);
        }
        else if (SDL_strcmp(argument, "--replay-end") == 0)
        {
            if (SDL_strcasecmp(value, "lost") == 0)
            {
                out_options->replay_end = CAPTURE_REPLAY_END_DEVICE_LOST;
            }
            else
            {
                is_valid = SDL_strcasecmp(value, "loop") == 0;
            }
        }
        else
        {
            SDL_snprintf(error_message, error_message_size, "Unknown argument %s", argument);
            return false;
        }

        if (!is_valid)
        {
            SDL_snprintf(error_message, error_message_size, "Bad value for %s: %s", argument, value);
            return false;
        }
        if (takes_value)
        {
            ++argument_index;
        }
    }
    if (out_options->dump_yuv_path[0] != '\0' && out_options->screenshot_path[0] == '\0')
    {
        SDL_snprintf(error_message, error_message_size, "--dump-yuv needs --screenshot");
        return false;
    }
    if (out_options->replay_path[0] != '\0' && out_options->device_name[0] != '\0')
    {
        SDL_snprintf(error_message, error_message_size, "--replay replaces the device, leave out --device");
        return false;
    }
    return true;
}

// Persistence and profiles (issue #11)

void settings_store_init(SettingsStore* store, const char* path)
{
    SDL_zerop(store);
    if (path != NULL)
    {
        SDL_strlcpy(store->path, path, sizeof(store->path));
    }
}

void settings_store_free(SettingsStore* store)
{
    SDL_free(store->profiles);
    store->profiles = NULL;
    store->profile_count = 0;
    store->profile_capacity = 0;
    SDL_free(store->slow_modes);
    store->slow_modes = NULL;
    store->slow_mode_count = 0;
    store->slow_mode_capacity = 0;
    cJSON_Delete(store->saved_tree);
    store->saved_tree = NULL;
}

void settings_store_mark_dirty(SettingsStore* store, Uint64 now_ns)
{
    store->is_dirty = true;
    store->last_change_ns = now_ns;
}

// Slow modes (ADR 0007 delivered rate check)

static bool settings_modes_equal(const SDL_CameraSpec* left, const SDL_CameraSpec* right)
{
    return left->format == right->format && left->width == right->width && left->height == right->height &&
           capture_frame_rates_equal(left, right);
}

const SlowMode* settings_store_find_slow_mode(const SettingsStore* store, const char* device_name,
                                              const SDL_CameraSpec* mode)
{
    for (int slow_index = 0; slow_index < store->slow_mode_count; ++slow_index)
    {
        const SlowMode* slow_mode = &store->slow_modes[slow_index];
        if (SDL_strcmp(slow_mode->device_name, device_name) == 0 && settings_modes_equal(&slow_mode->mode, mode))
        {
            return slow_mode;
        }
    }
    return NULL;
}

static bool settings_store_append_slow_mode(SettingsStore* store, const char* device_name, const SDL_CameraSpec* mode,
                                            float delivered_frame_rate)
{
    if (store->slow_mode_count == store->slow_mode_capacity)
    {
        const int capacity = store->slow_mode_capacity > 0 ? store->slow_mode_capacity * 2 : 8;
        SlowMode* slow_modes = (SlowMode*)SDL_realloc(store->slow_modes, sizeof(SlowMode) * (size_t)capacity);
        if (slow_modes == NULL)
        {
            LOG_ERROR(LOG_CHANNEL_DIAGNOSTICS, "Out of memory recording a slow mode");
            return false;
        }
        store->slow_modes = slow_modes;
        store->slow_mode_capacity = capacity;
    }
    SlowMode* slow_mode = &store->slow_modes[store->slow_mode_count++];
    SDL_zerop(slow_mode);
    SDL_strlcpy(slow_mode->device_name, device_name, sizeof(slow_mode->device_name));
    // Only the fields that identify a mode, so a saved mark matches the device's spec whatever its colorspace.
    slow_mode->mode.format = mode->format;
    slow_mode->mode.width = mode->width;
    slow_mode->mode.height = mode->height;
    slow_mode->mode.framerate_numerator = mode->framerate_numerator;
    slow_mode->mode.framerate_denominator = mode->framerate_denominator;
    slow_mode->delivered_frame_rate = delivered_frame_rate;
    return true;
}

bool settings_store_mark_slow_mode(SettingsStore* store, const CameraEntry* camera, int mode_index,
                                   float delivered_frame_rate)
{
    const SDL_CameraSpec* mode = &camera->modes[mode_index];
    bool marked = true;
    for (int other_index = 0; other_index < camera->mode_count; ++other_index)
    {
        const SDL_CameraSpec* other = &camera->modes[other_index];
        const bool is_twin = other_index != mode_index && other->width == mode->width && other->height == mode->height &&
                             capture_frame_rates_equal(other, mode) &&
                             (camera_mode_is_likely_decoded(camera, other_index) ||
                              camera_mode_is_likely_decoded(camera, mode_index));
        if ((other_index == mode_index || is_twin) && settings_store_find_slow_mode(store, camera->name, other) == NULL)
        {
            marked = settings_store_append_slow_mode(store, camera->name, other, delivered_frame_rate) && marked;
        }
    }
    return marked;
}

bool settings_store_predicts_slow(const SettingsStore* store, const char* device_name, const SDL_CameraSpec* mode)
{
    // Ceiling: assumes a card's limit for one format is a pixel rate. A card that limits by resolution or
    // frame rate instead can have a good mode skipped. Upgrade: per-device quirks entries (ADR 0007).
    double ceiling = -1.0;
    for (int slow_index = 0; slow_index < store->slow_mode_count; ++slow_index)
    {
        const SlowMode* slow_mode = &store->slow_modes[slow_index];
        if (slow_mode->mode.format == mode->format && SDL_strcmp(slow_mode->device_name, device_name) == 0)
        {
            const double delivered = (double)slow_mode->mode.width * slow_mode->mode.height * slow_mode->delivered_frame_rate;
            ceiling = SDL_max(ceiling, delivered);
        }
    }
    const double needed = (double)mode->width * mode->height * capture_spec_frame_rate(mode) * CAPTURE_UNDER_DELIVERY_RATIO;
    return ceiling >= 0.0 && ceiling < needed;
}

bool settings_store_forget_slow_modes(SettingsStore* store, const char* device_name)
{
    int kept_count = 0;
    for (int slow_index = 0; slow_index < store->slow_mode_count; ++slow_index)
    {
        if (SDL_strcmp(store->slow_modes[slow_index].device_name, device_name) != 0)
        {
            store->slow_modes[kept_count++] = store->slow_modes[slow_index];
        }
    }
    const bool removed = kept_count != store->slow_mode_count;
    store->slow_mode_count = kept_count;
    return removed;
}

bool settings_auto_mode_measured(SettingsStore* store, CameraEntry* camera, int mode_index, float delivered_frame_rate,
                                 float display_refresh_hz, int* demotion_count)
{
    const SDL_CameraSpec* mode = &camera->modes[mode_index];
    const float advertised_frame_rate = capture_spec_frame_rate(mode);
    if (advertised_frame_rate <= 0.0f || delivered_frame_rate >= advertised_frame_rate * CAPTURE_UNDER_DELIVERY_RATIO)
    {
        return false;
    }
    char description[96];
    capture_describe_mode(mode, description, sizeof(description));
    if (!settings_store_mark_slow_mode(store, camera, mode_index, delivered_frame_rate))
    {
        return false; // Without the mark Auto would pick this mode again, so stay on it.
    }
    if (*demotion_count < AUTO_MODE_MAX_DEMOTIONS)
    {
        ++*demotion_count;
        device_catalog_update_auto_mode(camera, store, display_refresh_hz);
        LOG_WARNING(LOG_CHANNEL_CAPTURE, "Auto: '%s' delivers %.1f fps of %s, demotion %d of %d", camera->name,
                    (double)delivered_frame_rate, description, *demotion_count, AUTO_MODE_MAX_DEMOTIONS);
    }
    else
    {
        // Ceiling: the settled pick lasts until the catalog is rebuilt, which then resumes probing the
        // remaining modes on the next open. Upgrade: keep a per-device settled flag beside the marks.
        camera->preferred_mode_index = device_catalog_best_measured_mode(camera, store, display_refresh_hz);
        LOG_WARNING(LOG_CHANNEL_CAPTURE, "Auto: '%s' delivers %.1f fps of %s, out of demotions, settling", camera->name,
                    (double)delivered_frame_rate, description);
    }
    if (camera->preferred_mode_index >= 0)
    {
        capture_describe_mode(&camera->modes[camera->preferred_mode_index], description, sizeof(description));
        LOG_INFO(LOG_CHANNEL_CAPTURE, "Auto: picks %s", description);
    }
    return camera->preferred_mode_index >= 0 && camera->preferred_mode_index != mode_index;
}

int settings_store_pick_profile(const SettingsStore* store, const char* device_name)
{
    int picked = -1;
    for (int profile_index = 0; profile_index < store->profile_count; ++profile_index)
    {
        const DeviceProfile* profile = &store->profiles[profile_index];
        if (SDL_strcmp(profile->device_name, device_name) == 0 &&
            (picked < 0 || profile->last_used > store->profiles[picked].last_used))
        {
            picked = profile_index;
        }
    }
    return picked;
}

static bool settings_store_has_profile_name(const SettingsStore* store, const char* name)
{
    for (int profile_index = 0; profile_index < store->profile_count; ++profile_index)
    {
        if (SDL_strcmp(store->profiles[profile_index].name, name) == 0)
        {
            return true;
        }
    }
    return false;
}

// Appends a profile with a name not yet taken: base, then "base 2", "base 3" and so on.
// Returns its index, or -1 when out of memory.
static int settings_store_add_profile(SettingsStore* store, const char* base_name)
{
    if (store->profile_count == store->profile_capacity)
    {
        const int capacity = store->profile_capacity > 0 ? store->profile_capacity * 2 : 4;
        DeviceProfile* profiles = (DeviceProfile*)SDL_realloc(store->profiles, sizeof(DeviceProfile) * (size_t)capacity);
        if (profiles == NULL)
        {
            LOG_ERROR(LOG_CHANNEL_DIAGNOSTICS, "Out of memory adding a settings profile");
            return -1;
        }
        store->profiles = profiles;
        store->profile_capacity = capacity;
    }
    DeviceProfile* profile = &store->profiles[store->profile_count];
    SDL_zerop(profile);
    picture_adjustments_set_defaults(&profile->picture);
    const char* base = base_name[0] != '\0' ? base_name : "Profile";
    SDL_strlcpy(profile->name, base, sizeof(profile->name));
    for (int suffix = 2; settings_store_has_profile_name(store, profile->name); ++suffix)
    {
        SDL_snprintf(profile->name, sizeof(profile->name), "%s %d", base, suffix);
    }
    return store->profile_count++;
}

static void settings_store_remove_profile(SettingsStore* store, int profile_index)
{
    SDL_memmove(&store->profiles[profile_index], &store->profiles[profile_index + 1],
                sizeof(DeviceProfile) * (size_t)(store->profile_count - profile_index - 1));
    --store->profile_count;
}

static void settings_store_copy_to_profile(DeviceProfile* profile, const Settings* settings)
{
    profile->manual_mode = settings->manual_mode;
    profile->range_override = settings->range_override;
    profile->matrix_override = settings->matrix_override;
    profile->audio_delay_ms = settings->audio_delay_ms;
    profile->picture = settings->picture;
}

static void settings_store_mark_used(SettingsStore* store, DeviceProfile* profile, const char* device_name)
{
    profile->last_used = ++store->use_counter;
    SDL_strlcpy(profile->device_name, device_name, sizeof(profile->device_name));
}

static void settings_reset_device_values(Settings* settings)
{
    SDL_zero(settings->manual_mode);
    settings->range_override = COLOR_RANGE_UNKNOWN;
    settings->matrix_override = COLOR_MATRIX_UNKNOWN;
    settings->audio_delay_ms = 0;
    picture_adjustments_set_defaults(&settings->picture);
}

static void settings_store_load_profile(SettingsStore* store, Settings* settings, const CameraEntry* camera)
{
    DeviceProfile* profile = &store->profiles[settings->active_profile_index];
    settings->manual_mode = profile->manual_mode;
    settings->range_override = profile->range_override;
    settings->matrix_override = profile->matrix_override;
    settings->audio_delay_ms = profile->audio_delay_ms;
    settings->picture = profile->picture;
    SDL_strlcpy(settings->profile_name, profile->name, sizeof(settings->profile_name));
    // The file does not store the colorspace SDL reports, so match on the rest and take the device's spec.
    const SDL_CameraSpec* wanted = &profile->manual_mode;
    bool is_mode_offered = wanted->format == SDL_PIXELFORMAT_UNKNOWN;
    for (int mode_index = 0; mode_index < camera->mode_count && !is_mode_offered; ++mode_index)
    {
        const SDL_CameraSpec* mode = &camera->modes[mode_index];
        if (mode->format == wanted->format && mode->width == wanted->width && mode->height == wanted->height &&
            mode->framerate_numerator == wanted->framerate_numerator &&
            mode->framerate_denominator == wanted->framerate_denominator)
        {
            settings->manual_mode = *mode;
            is_mode_offered = true;
        }
    }
    if (!is_mode_offered)
    {
        // The profile keeps its mode until the next edit, in case the device offers it again later.
        LOG_WARNING(LOG_CHANNEL_DEVICE, "Profile '%s' mode %dx%d is not offered by '%s', using Auto", profile->name,
                    settings->manual_mode.width, settings->manual_mode.height, camera->name);
        SDL_zero(settings->manual_mode);
    }
    settings_store_mark_used(store, profile, camera->name);
    LOG_INFO(LOG_CHANNEL_DEVICE, "Profile '%s' applied to '%s'", profile->name, camera->name);
}

static bool settings_device_values_differ(const Settings* left, const Settings* right)
{
    return SDL_memcmp(&left->manual_mode, &right->manual_mode, sizeof(SDL_CameraSpec)) != 0 ||
           left->range_override != right->range_override || left->matrix_override != right->matrix_override ||
           left->audio_delay_ms != right->audio_delay_ms ||
           !picture_adjustments_equal(&left->picture, &right->picture);
}

// Empty for none, system default or a device no longer present.
static const char* settings_audio_device_name(const AudioDeviceEntry* entries, int count, SDL_AudioDeviceID device_id)
{
    const char* name = device_catalog_find_audio_name(entries, count, device_id);
    return name != NULL ? name : "";
}

static void settings_store_record_device_names(SettingsStore* store, const Settings* settings, const Settings* previous,
                                               const DeviceCatalog* catalog, const CameraEntry* camera, Uint64 now_ns)
{
    if (settings->camera_id != previous->camera_id && camera != NULL &&
        SDL_strcmp(store->video_device_name, camera->name) != 0)
    {
        SDL_strlcpy(store->video_device_name, camera->name, sizeof(store->video_device_name));
        settings_store_mark_dirty(store, now_ns);
    }
    if (!settings->audio_input_follows_camera &&
        (settings->audio_input_id != previous->audio_input_id || previous->audio_input_follows_camera))
    {
        SDL_strlcpy(store->audio_input_name,
                    settings_audio_device_name(catalog->recording_devices, catalog->recording_device_count,
                                               settings->audio_input_id),
                    sizeof(store->audio_input_name));
        settings_store_mark_dirty(store, now_ns);
    }
    if (settings->audio_output_id != previous->audio_output_id)
    {
        SDL_strlcpy(store->audio_output_name,
                    settings_audio_device_name(catalog->playback_devices, catalog->playback_device_count,
                                               settings->audio_output_id),
                    sizeof(store->audio_output_name));
        settings_store_mark_dirty(store, now_ns);
    }
}

void settings_store_apply_changes(SettingsStore* store, Settings* settings, const Settings* previous,
                                  const DeviceCatalog* catalog, bool record_device_names, Uint64 now_ns)
{
    const CameraEntry* camera = device_catalog_find_camera(catalog, settings->camera_id);
    if (record_device_names)
    {
        settings_store_record_device_names(store, settings, previous, catalog, camera, now_ns);
    }
    if (settings->audio_input_follows_camera != previous->audio_input_follows_camera ||
        settings->overlay_visible != previous->overlay_visible || settings->fullscreen != previous->fullscreen ||
        settings->exclusive_fullscreen != previous->exclusive_fullscreen || settings->ui_scale != previous->ui_scale ||
        settings->check_for_updates != previous->check_for_updates ||
        settings->include_prereleases != previous->include_prereleases ||
        !render_scaling_equals(&settings->scaling, &previous->scaling) ||
        settings->include_panels_in_screenshots != previous->include_panels_in_screenshots ||
        !settings_panels_equal(settings, previous) ||
        (settings->log_panel_visible != previous->log_panel_visible && settings->panels[PANEL_LOG].is_kept_on_screen) ||
        (settings->notes_panel_visible != previous->notes_panel_visible && settings->panels[PANEL_NOTES].is_kept_on_screen) ||
        SDL_strcmp(settings->screenshot_folder, previous->screenshot_folder) != 0)
    {
        settings_store_mark_dirty(store, now_ns);
    }

    const ProfileRequest request = settings->profile_request;
    settings->profile_request = PROFILE_REQUEST_NONE;

    if (settings->camera_id != previous->camera_id)
    {
        // Whatever the overlay edited for the old device this frame is dropped with the switch.
        settings->active_profile_index = camera != NULL ? settings_store_pick_profile(store, camera->name) : -1;
        if (settings->active_profile_index >= 0)
        {
            settings_store_load_profile(store, settings, camera);
            settings_store_mark_dirty(store, now_ns);
        }
        else
        {
            settings_reset_device_values(settings);
            settings->profile_name[0] = '\0';
        }
        return;
    }
    if (camera == NULL)
    {
        return;
    }

    if (request == PROFILE_REQUEST_DELETE && settings->active_profile_index >= 0)
    {
        LOG_INFO(LOG_CHANNEL_DEVICE, "Profile '%s' deleted", store->profiles[settings->active_profile_index].name);
        settings_store_remove_profile(store, settings->active_profile_index);
        settings->active_profile_index = -1;
        settings->profile_name[0] = '\0';
        settings_store_mark_dirty(store, now_ns);
        return;
    }
    if (request == PROFILE_REQUEST_SAVE_AS_NEW)
    {
        const int profile_index =
            settings_store_add_profile(store, settings->profile_name[0] != '\0' ? settings->profile_name : camera->name);
        if (profile_index >= 0)
        {
            DeviceProfile* profile = &store->profiles[profile_index];
            settings_store_copy_to_profile(profile, settings);
            settings_store_mark_used(store, profile, camera->name);
            settings->active_profile_index = profile_index;
            SDL_strlcpy(settings->profile_name, profile->name, sizeof(settings->profile_name));
            settings_store_mark_dirty(store, now_ns);
            LOG_INFO(LOG_CHANNEL_DEVICE, "Profile '%s' saved", profile->name);
        }
        return;
    }
    if (settings->active_profile_index != previous->active_profile_index)
    {
        if (settings->active_profile_index >= 0)
        {
            settings_store_load_profile(store, settings, camera);
        }
        else
        {
            settings->profile_name[0] = '\0';
        }
        settings_store_mark_dirty(store, now_ns);
        return;
    }

    const bool values_changed = settings_device_values_differ(settings, previous);
    if (values_changed && settings->active_profile_index < 0)
    {
        // The first edit on a device with no profile creates one, so nothing set is lost at exit.
        const int profile_index = settings_store_add_profile(store, camera->name);
        if (profile_index < 0)
        {
            return;
        }
        settings_store_mark_used(store, &store->profiles[profile_index], camera->name);
        settings->active_profile_index = profile_index;
        SDL_strlcpy(settings->profile_name, store->profiles[profile_index].name, sizeof(settings->profile_name));
        LOG_INFO(LOG_CHANNEL_DEVICE, "Profile '%s' created for '%s'", settings->profile_name, camera->name);
    }
    DeviceProfile* profile = settings->active_profile_index >= 0 ? &store->profiles[settings->active_profile_index] : NULL;
    if (profile == NULL)
    {
        return;
    }
    if (values_changed)
    {
        settings_store_copy_to_profile(profile, settings);
        settings_store_mark_dirty(store, now_ns);
    }
    if (SDL_strcmp(settings->profile_name, profile->name) != 0)
    {
        SDL_strlcpy(profile->name, settings->profile_name, sizeof(profile->name));
        settings_store_mark_dirty(store, now_ns);
    }
}

// JSON

#define SETTINGS_FILE_VERSION 1

static const char* settings_format_token(SDL_PixelFormat format)
{
    switch (format)
    {
    case SDL_PIXELFORMAT_NV12:
        return "NV12";
    case SDL_PIXELFORMAT_YUY2:
        return "YUY2";
    case SDL_PIXELFORMAT_UYVY:
        return "UYVY";
    case SDL_PIXELFORMAT_MJPG:
        return "MJPEG";
    default:
        return NULL;
    }
}

static bool settings_parse_range_token(const char* text, ColorRange* out_range)
{
    const ColorRange ranges[] = {COLOR_RANGE_UNKNOWN, COLOR_RANGE_LIMITED, COLOR_RANGE_FULL};
    for (size_t range_index = 0; range_index < SDL_arraysize(ranges); ++range_index)
    {
        if (SDL_strcmp(text, settings_range_token(ranges[range_index])) == 0)
        {
            *out_range = ranges[range_index];
            return true;
        }
    }
    return false;
}

static bool settings_parse_matrix_token(const char* text, ColorMatrix* out_matrix)
{
    const ColorMatrix matrices[] = {COLOR_MATRIX_UNKNOWN, COLOR_MATRIX_BT601, COLOR_MATRIX_BT709, COLOR_MATRIX_BT2020};
    for (size_t matrix_index = 0; matrix_index < SDL_arraysize(matrices); ++matrix_index)
    {
        if (SDL_strcmp(text, settings_matrix_token(matrices[matrix_index])) == 0)
        {
            *out_matrix = matrices[matrix_index];
            return true;
        }
    }
    return false;
}

// Adds mode as a "mode" object. False when out of memory or the format has no token.
static bool settings_add_mode_to_object(cJSON* object, const SDL_CameraSpec* spec)
{
    const char* format = settings_format_token(spec->format);
    if (format == NULL)
    {
        return false;
    }
    cJSON* mode = cJSON_AddObjectToObject(object, "mode");
    return mode != NULL && cJSON_AddNumberToObject(mode, "width", spec->width) != NULL &&
           cJSON_AddNumberToObject(mode, "height", spec->height) != NULL &&
           cJSON_AddNumberToObject(mode, "frame_rate_numerator", spec->framerate_numerator) != NULL &&
           cJSON_AddNumberToObject(mode, "frame_rate_denominator", spec->framerate_denominator) != NULL &&
           cJSON_AddStringToObject(mode, "format", format) != NULL;
}

static cJSON* settings_slow_mode_to_json(const SlowMode* slow_mode)
{
    cJSON* object = cJSON_CreateObject();
    if (object == NULL)
    {
        return NULL;
    }
    const bool built = cJSON_AddStringToObject(object, "device", slow_mode->device_name) != NULL &&
                       settings_add_mode_to_object(object, &slow_mode->mode) &&
                       cJSON_AddNumberToObject(object, "delivered_fps", (double)slow_mode->delivered_frame_rate) != NULL;
    if (!built)
    {
        cJSON_Delete(object);
        return NULL;
    }
    return object;
}

// Picture adjustment fields as the settings file names them, in PictureAdjustments order.
static const char* const picture_field_keys[] = {"red_gain", "green_gain", "blue_gain", "brightness",
                                                 "contrast", "saturation", "gamma"};
#define PICTURE_FIELD_COUNT 7
SDL_COMPILE_TIME_ASSERT(picture_field_keys, SDL_arraysize(picture_field_keys) == PICTURE_FIELD_COUNT);

static void settings_picture_fields(PictureAdjustments* picture, float* out_fields[PICTURE_FIELD_COUNT])
{
    out_fields[0] = &picture->red_gain;
    out_fields[1] = &picture->green_gain;
    out_fields[2] = &picture->blue_gain;
    out_fields[3] = &picture->brightness;
    out_fields[4] = &picture->contrast;
    out_fields[5] = &picture->saturation;
    out_fields[6] = &picture->gamma;
}

static bool settings_add_picture_to_object(cJSON* object, const PictureAdjustments* picture)
{
    cJSON* picture_object = cJSON_AddObjectToObject(object, "picture");
    if (picture_object == NULL)
    {
        return false;
    }
    PictureAdjustments copy = *picture;
    float* fields[PICTURE_FIELD_COUNT];
    settings_picture_fields(&copy, fields);
    for (int field_index = 0; field_index < PICTURE_FIELD_COUNT; ++field_index)
    {
        if (cJSON_AddNumberToObject(picture_object, picture_field_keys[field_index], (double)*fields[field_index]) == NULL)
        {
            return false;
        }
    }
    return true;
}

static cJSON* settings_profile_to_json(const DeviceProfile* profile)
{
    cJSON* object = cJSON_CreateObject();
    if (object == NULL)
    {
        return NULL;
    }
    bool built = cJSON_AddStringToObject(object, "name", profile->name) != NULL &&
                 cJSON_AddStringToObject(object, "device", profile->device_name) != NULL &&
                 cJSON_AddNumberToObject(object, "last_used", (double)profile->last_used) != NULL &&
                 cJSON_AddStringToObject(object, "range", settings_range_token(profile->range_override)) != NULL &&
                 cJSON_AddStringToObject(object, "matrix", settings_matrix_token(profile->matrix_override)) != NULL &&
                 cJSON_AddNumberToObject(object, "audio_delay_ms", profile->audio_delay_ms) != NULL &&
                 settings_add_picture_to_object(object, &profile->picture);
    if (built && profile->manual_mode.format == SDL_PIXELFORMAT_UNKNOWN)
    {
        built = cJSON_AddNullToObject(object, "mode") != NULL; // Auto.
    }
    else if (built)
    {
        built = settings_add_mode_to_object(object, &profile->manual_mode);
    }
    if (!built)
    {
        cJSON_Delete(object);
        return NULL;
    }
    return object;
}

// One field per panel, so instances that change different panels do not undo each other.
static const char* const panel_field_keys[PANEL_COUNT] = {"settings_panel", "log_panel", "notes_panel"};

static bool settings_panels_to_json(cJSON* root, const Settings* settings)
{
    for (int panel_index = 0; panel_index < PANEL_COUNT; ++panel_index)
    {
        const PanelLayout* panel = &settings->panels[panel_index];
        cJSON* object = cJSON_AddObjectToObject(root, panel_field_keys[panel_index]);
        if (object == NULL || cJSON_AddBoolToObject(object, "keep_on_screen", panel->is_kept_on_screen) == NULL ||
            cJSON_AddNumberToObject(object, "opacity_percent", (double)panel->opacity_percent) == NULL)
        {
            return false;
        }
        // overlay_visible already holds this for the settings panel.
        if (panel_index != PANEL_SETTINGS &&
            cJSON_AddBoolToObject(object, "open", panel->is_kept_on_screen && settings_is_panel_open(settings, (PanelId)panel_index)) == NULL)
        {
            return false;
        }
        if (panel->has_place && (cJSON_AddNumberToObject(object, "anchor_x", (double)panel->anchor_x) == NULL ||
                                 cJSON_AddNumberToObject(object, "anchor_y", (double)panel->anchor_y) == NULL ||
                                 cJSON_AddNumberToObject(object, "width", (double)panel->width) == NULL ||
                                 cJSON_AddNumberToObject(object, "height", (double)panel->height) == NULL))
        {
            return false;
        }
    }
    return true;
}

// Ceiling: merged as one field, so when two instances pin different notes, the last save's pins win. Upgrade: merge per
// entry, like profiles.
static bool settings_notes_keys_to_json(cJSON* root, const char* field, const NotesKey* keys, int count)
{
    cJSON* array = cJSON_AddArrayToObject(root, field);
    for (int index = 0; array != NULL && index < count; ++index)
    {
        cJSON* object = cJSON_CreateObject();
        if (object == NULL || !cJSON_AddItemToArray(array, object))
        {
            cJSON_Delete(object);
            return false;
        }
        if (cJSON_AddStringToObject(object, "section", keys[index].section) == NULL ||
            (keys[index].page[0] != '\0' && cJSON_AddStringToObject(object, "page", keys[index].page) == NULL))
        {
            return false;
        }
    }
    return array != NULL;
}

// Returns the file contents as a tree, freed with cJSON_Delete, or NULL when out of memory.
static cJSON* settings_store_to_tree(const SettingsStore* store, const Settings* settings)
{
    char newest_release[RELEASE_VERSION_TEXT_CAPACITY];
    update_format_version(&store->newest_release, newest_release, sizeof(newest_release));
    cJSON* root = cJSON_CreateObject();
    if (root == NULL)
    {
        goto cleanup;
    }
    const bool built =
        cJSON_AddNumberToObject(root, "version", SETTINGS_FILE_VERSION) != NULL &&
        cJSON_AddStringToObject(root, "video_device", store->video_device_name) != NULL &&
        cJSON_AddBoolToObject(root, "audio_input_follows_video", settings->audio_input_follows_camera) != NULL &&
        cJSON_AddStringToObject(root, "audio_input", store->audio_input_name) != NULL &&
        cJSON_AddStringToObject(root, "audio_output", store->audio_output_name) != NULL &&
        cJSON_AddBoolToObject(root, "overlay_visible", settings->overlay_visible) != NULL &&
        cJSON_AddBoolToObject(root, "fullscreen", settings->fullscreen) != NULL &&
        cJSON_AddBoolToObject(root, "exclusive_fullscreen", settings->exclusive_fullscreen) != NULL &&
        cJSON_AddNumberToObject(root, "ui_scale", (double)settings->ui_scale) != NULL &&
        cJSON_AddNumberToObject(root, "hide_button_ignores_mouse_seconds", (double)settings->hide_button_ignores_mouse_seconds) !=
            NULL &&
        cJSON_AddStringToObject(root, "screenshot_folder", settings->screenshot_folder) != NULL &&
        cJSON_AddBoolToObject(root, "include_panels_in_screenshots", settings->include_panels_in_screenshots) != NULL &&
        cJSON_AddStringToObject(root, "fit_mode", settings_fit_mode_token(settings->scaling.fit_mode)) != NULL &&
        cJSON_AddStringToObject(root, "upscale_filter", settings_filter_token(settings->scaling.filter)) != NULL &&
        cJSON_AddNumberToObject(root, "fsr_sharpness_stops", (double)settings->scaling.sharpness_stops) != NULL &&
        cJSON_AddBoolToObject(root, "sharpen", settings->scaling.sharpen) != NULL &&
        cJSON_AddStringToObject(root, "deblock", settings_deblock_token(settings->scaling.deblock)) != NULL &&
        cJSON_AddNumberToObject(root, "deblock_strength", (double)settings->scaling.deblock_strength) != NULL &&
        cJSON_AddBoolToObject(root, "temporal_denoise", settings->scaling.temporal_denoise) != NULL &&
        cJSON_AddNumberToObject(root, "temporal_strength", (double)settings->scaling.temporal_strength) != NULL &&
        cJSON_AddBoolToObject(root, "check_for_updates", settings->check_for_updates) != NULL &&
        cJSON_AddBoolToObject(root, "include_prereleases", settings->include_prereleases) != NULL &&
        cJSON_AddStringToObject(root, "newest_release", newest_release) != NULL &&
        cJSON_AddNumberToObject(root, "profile_use_counter", (double)store->use_counter) != NULL;
    if (!built || !settings_panels_to_json(root, settings) ||
        !settings_notes_keys_to_json(root, "pinned_notes", store->notes_marks.pins, store->notes_marks.pin_count) ||
        !settings_notes_keys_to_json(root, "recent_notes", store->notes_marks.recents, store->notes_marks.recent_count))
    {
        goto cleanup;
    }
    cJSON* profiles = cJSON_AddArrayToObject(root, "profiles");
    if (profiles == NULL)
    {
        goto cleanup;
    }
    for (int profile_index = 0; profile_index < store->profile_count; ++profile_index)
    {
        cJSON* profile = settings_profile_to_json(&store->profiles[profile_index]);
        if (profile == NULL || !cJSON_AddItemToArray(profiles, profile))
        {
            cJSON_Delete(profile);
            goto cleanup;
        }
    }
    cJSON* slow_modes = cJSON_AddArrayToObject(root, "slow_modes");
    if (slow_modes == NULL)
    {
        goto cleanup;
    }
    for (int slow_index = 0; slow_index < store->slow_mode_count; ++slow_index)
    {
        cJSON* slow_mode = settings_slow_mode_to_json(&store->slow_modes[slow_index]);
        if (slow_mode == NULL || !cJSON_AddItemToArray(slow_modes, slow_mode))
        {
            cJSON_Delete(slow_mode);
            goto cleanup;
        }
    }
    return root;

cleanup:
    cJSON_Delete(root);
    return NULL;
}

// Field readers keep the default and log a warning when a field is present with the wrong type or value.
// A missing field is not an error, so files from older versions load.

static void settings_json_read_string(const cJSON* object, const char* key, char* buffer, size_t buffer_size)
{
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
    if (item == NULL)
    {
        return;
    }
    if (!cJSON_IsString(item))
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Settings field '%s' is not a string, ignored", key);
        return;
    }
    SDL_strlcpy(buffer, item->valuestring, buffer_size);
}

static void settings_json_read_bool(const cJSON* object, const char* key, bool* out_value)
{
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
    if (item == NULL)
    {
        return;
    }
    if (!cJSON_IsBool(item))
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Settings field '%s' is not true or false, ignored", key);
        return;
    }
    *out_value = cJSON_IsTrue(item);
}

static bool settings_json_read_number(const cJSON* object, const char* key, double minimum, double maximum,
                                      double* out_value)
{
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
    if (item == NULL)
    {
        return false;
    }
    if (!cJSON_IsNumber(item) || item->valuedouble < minimum || item->valuedouble > maximum)
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Settings field '%s' is not a number from %g to %g, ignored", key, minimum,
                    maximum);
        return false;
    }
    *out_value = item->valuedouble;
    return true;
}

static void settings_json_read_notes_keys(const cJSON* root, const char* field, NotesKey* keys, int* count, int capacity)
{
    const cJSON* object = NULL;
    cJSON_ArrayForEach(object, cJSON_GetObjectItemCaseSensitive(root, field))
    {
        NotesKey key;
        SDL_zero(key);
        settings_json_read_string(object, "section", key.section, sizeof(key.section));
        settings_json_read_string(object, "page", key.page, sizeof(key.page));
        if (key.section[0] != '\0' && *count < capacity)
        {
            keys[(*count)++] = key;
        }
    }
}

static void settings_json_read_panels(const cJSON* root, Settings* settings)
{
    for (int panel_index = 0; panel_index < PANEL_COUNT; ++panel_index)
    {
        const cJSON* object = cJSON_GetObjectItemCaseSensitive(root, panel_field_keys[panel_index]);
        if (object == NULL)
        {
            continue;
        }
        if (!cJSON_IsObject(object))
        {
            LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Settings field '%s' is not an object, ignored", panel_field_keys[panel_index]);
            continue;
        }
        PanelLayout* panel = &settings->panels[panel_index];
        settings_json_read_bool(object, "keep_on_screen", &panel->is_kept_on_screen);
        double opacity_percent = 0.0;
        if (settings_json_read_number(object, "opacity_percent", (double)PANEL_OPACITY_MIN_PERCENT, 100.0, &opacity_percent))
        {
            panel->opacity_percent = (int)opacity_percent;
        }
        if (panel_index != PANEL_SETTINGS)
        {
            bool is_open = false;
            settings_json_read_bool(object, "open", &is_open);
            bool* is_visible = panel_index == PANEL_LOG ? &settings->log_panel_visible : &settings->notes_panel_visible;
            *is_visible = is_open && panel->is_kept_on_screen;
        }
        double anchor_x = 0.0;
        double anchor_y = 0.0;
        if (settings_json_read_number(object, "anchor_x", 0.0, 1.0, &anchor_x) &&
            settings_json_read_number(object, "anchor_y", 0.0, 1.0, &anchor_y))
        {
            double width = 0.0;
            double height = 0.0;
            settings_json_read_number(object, "width", 0.0, 100000.0, &width);
            settings_json_read_number(object, "height", 0.0, 100000.0, &height);
            panel->has_place = true;
            panel->anchor_x = (float)anchor_x;
            panel->anchor_y = (float)anchor_y;
            panel->width = (float)width;
            panel->height = (float)height;
        }
    }
}

// Missing fields keep their defaults, out-of-range values are clamped.
static void settings_json_read_picture(const cJSON* object, PictureAdjustments* out_picture)
{
    const cJSON* picture_object = cJSON_GetObjectItemCaseSensitive(object, "picture");
    if (picture_object == NULL)
    {
        return;
    }
    if (!cJSON_IsObject(picture_object))
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Settings field 'picture' is not an object, ignored");
        return;
    }
    float* fields[PICTURE_FIELD_COUNT];
    settings_picture_fields(out_picture, fields);
    for (int field_index = 0; field_index < PICTURE_FIELD_COUNT; ++field_index)
    {
        double number = 0.0;
        if (settings_json_read_number(picture_object, picture_field_keys[field_index], -1000.0, 1000.0, &number))
        {
            *fields[field_index] = (float)number;
        }
    }
    picture_adjustments_clamp(out_picture);
}

// Reads the "mode" object. Returns false and leaves out_mode as it was when it is absent, null or invalid.
// is_invalid tells the last two apart.
static bool settings_json_read_mode(const cJSON* object, SDL_CameraSpec* out_mode, bool* is_invalid)
{
    *is_invalid = false;
    const cJSON* mode = cJSON_GetObjectItemCaseSensitive(object, "mode");
    if (mode == NULL || cJSON_IsNull(mode))
    {
        return false;
    }
    double width = 0.0;
    double height = 0.0;
    double numerator = 0.0;
    double denominator = 0.0;
    const cJSON* format_item = cJSON_GetObjectItemCaseSensitive(mode, "format");
    SDL_PixelFormat format = SDL_PIXELFORMAT_UNKNOWN;
    if (!cJSON_IsObject(mode) || !settings_json_read_number(mode, "width", 1.0, 16384.0, &width) ||
        !settings_json_read_number(mode, "height", 1.0, 16384.0, &height) ||
        !settings_json_read_number(mode, "frame_rate_numerator", 1.0, 1000000.0, &numerator) ||
        !settings_json_read_number(mode, "frame_rate_denominator", 1.0, 1000000.0, &denominator) ||
        !cJSON_IsString(format_item) || !settings_parse_format(format_item->valuestring, &format))
    {
        *is_invalid = true;
        return false;
    }
    SDL_zerop(out_mode);
    out_mode->format = format;
    out_mode->width = (int)width;
    out_mode->height = (int)height;
    out_mode->framerate_numerator = (int)numerator;
    out_mode->framerate_denominator = (int)denominator;
    return true;
}

static void settings_json_read_profile(SettingsStore* store, const cJSON* object)
{
    if (!cJSON_IsObject(object))
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Settings profile entry is not an object, skipped");
        return;
    }
    char name[PROFILE_NAME_CAPACITY] = "";
    settings_json_read_string(object, "name", name, sizeof(name));
    const int profile_index = settings_store_add_profile(store, name);
    if (profile_index < 0)
    {
        return;
    }
    DeviceProfile* profile = &store->profiles[profile_index];
    settings_json_read_string(object, "device", profile->device_name, sizeof(profile->device_name));
    double number = 0.0;
    if (settings_json_read_number(object, "last_used", 0.0, 9007199254740992.0, &number))
    {
        profile->last_used = (Uint64)number;
    }
    if (settings_json_read_number(object, "audio_delay_ms", 0.0, AUDIO_MAX_DELAY_MS, &number))
    {
        profile->audio_delay_ms = (int)number;
    }
    settings_json_read_picture(object, &profile->picture);
    char token[16] = "";
    settings_json_read_string(object, "range", token, sizeof(token));
    if (token[0] != '\0' && !settings_parse_range_token(token, &profile->range_override))
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Profile '%s' range '%s' is unknown, using Auto", profile->name, token);
    }
    token[0] = '\0';
    settings_json_read_string(object, "matrix", token, sizeof(token));
    if (token[0] != '\0' && !settings_parse_matrix_token(token, &profile->matrix_override))
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Profile '%s' matrix '%s' is unknown, using Auto", profile->name, token);
    }
    bool is_invalid = false;
    if (!settings_json_read_mode(object, &profile->manual_mode, &is_invalid) && is_invalid)
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Profile '%s' has an invalid mode, using Auto", profile->name);
    }
    if (profile->last_used > store->use_counter)
    {
        store->use_counter = profile->last_used;
    }
}

static bool settings_store_append_slow_mode(SettingsStore* store, const char* device_name, const SDL_CameraSpec* mode,
                                            float delivered_frame_rate);

static void settings_json_read_slow_mode(SettingsStore* store, const cJSON* object)
{
    char device_name[DEVICE_NAME_CAPACITY] = "";
    SDL_CameraSpec mode;
    SDL_zero(mode);
    bool is_invalid = false;
    double delivered = 0.0;
    if (cJSON_IsObject(object))
    {
        settings_json_read_string(object, "device", device_name, sizeof(device_name));
    }
    if (!cJSON_IsObject(object) || device_name[0] == '\0' || !settings_json_read_mode(object, &mode, &is_invalid) ||
        !settings_json_read_number(object, "delivered_fps", 0.0, 1000.0, &delivered))
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Settings slow mode entry is invalid, skipped");
        return;
    }
    if (settings_store_find_slow_mode(store, device_name, &mode) == NULL)
    {
        settings_store_append_slow_mode(store, device_name, &mode, (float)delivered);
    }
}

// Returns false when the text is not a JSON object, which the caller treats as a corrupt file.
static bool settings_store_from_json(SettingsStore* store, Settings* settings, const char* text, size_t length)
{
    cJSON* root = cJSON_ParseWithLength(text, length);
    if (root == NULL || !cJSON_IsObject(root))
    {
        cJSON_Delete(root);
        return false;
    }
    double version = 0.0;
    if (settings_json_read_number(root, "version", 0.0, 1000000.0, &version) && version > SETTINGS_FILE_VERSION)
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Settings file version %g is newer than this build (%d), reading what it knows",
                    version, SETTINGS_FILE_VERSION);
    }
    settings_json_read_string(root, "video_device", store->video_device_name, sizeof(store->video_device_name));
    settings_json_read_bool(root, "audio_input_follows_video", &settings->audio_input_follows_camera);
    settings_json_read_string(root, "audio_input", store->audio_input_name, sizeof(store->audio_input_name));
    settings_json_read_string(root, "audio_output", store->audio_output_name, sizeof(store->audio_output_name));
    settings_json_read_bool(root, "overlay_visible", &settings->overlay_visible);
    settings_json_read_bool(root, "fullscreen", &settings->fullscreen);
    settings_json_read_bool(root, "exclusive_fullscreen", &settings->exclusive_fullscreen);
    double ui_scale = 0.0;
    if (settings_json_read_number(root, "ui_scale", (double)UI_SCALE_MIN, (double)UI_SCALE_MAX, &ui_scale))
    {
        settings->ui_scale = (float)ui_scale;
    }
    double ignored_seconds = 0.0;
    if (settings_json_read_number(root, "hide_button_ignores_mouse_seconds", 0.0, (double)HIDE_BUTTON_IGNORES_MOUSE_MAX_SECONDS,
                                  &ignored_seconds))
    {
        settings->hide_button_ignores_mouse_seconds = (float)ignored_seconds;
    }
    settings_json_read_string(root, "screenshot_folder", settings->screenshot_folder, sizeof(settings->screenshot_folder));
    settings_json_read_bool(root, "include_panels_in_screenshots", &settings->include_panels_in_screenshots);
    settings_json_read_panels(root, settings);
    settings_json_read_notes_keys(root, "pinned_notes", store->notes_marks.pins, &store->notes_marks.pin_count, NOTES_PIN_CAPACITY);
    settings_json_read_notes_keys(root, "recent_notes", store->notes_marks.recents, &store->notes_marks.recent_count,
                                  NOTES_RECENT_CAPACITY);
    char filter_token[16] = "";
    settings_json_read_string(root, "upscale_filter", filter_token, sizeof(filter_token));
    if (filter_token[0] != '\0' && !settings_parse_filter_token(filter_token, &settings->scaling.filter))
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Settings field 'upscale_filter' is '%s', not bilinear, nearest, lanczos or fsr1, ignored",
                    filter_token);
    }
    char fit_mode_token[16] = "";
    settings_json_read_string(root, "fit_mode", fit_mode_token, sizeof(fit_mode_token));
    if (fit_mode_token[0] != '\0' && !settings_parse_fit_mode_token(fit_mode_token, &settings->scaling.fit_mode))
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Settings field 'fit_mode' is '%s', not fit, fill, stretch, integer or 1:1, ignored",
                    fit_mode_token);
    }
    double sharpness_stops = 0.0;
    if (settings_json_read_number(root, "fsr_sharpness_stops", 0.0, (double)RENDER_FSR_SHARPNESS_MAX_STOPS, &sharpness_stops))
    {
        settings->scaling.sharpness_stops = (float)sharpness_stops;
    }
    settings_json_read_bool(root, "sharpen", &settings->scaling.sharpen);
    char deblock_token[16] = "";
    settings_json_read_string(root, "deblock", deblock_token, sizeof(deblock_token));
    if (deblock_token[0] != '\0' && !settings_parse_deblock_token(deblock_token, &settings->scaling.deblock))
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Settings field 'deblock' is '%s', not off, edge, dct-fast or dct-high, ignored",
                    deblock_token);
    }
    double deblock_strength = 0.0;
    if (settings_json_read_number(root, "deblock_strength", (double)RENDER_DEBLOCK_STRENGTH_MIN,
                                  (double)RENDER_DEBLOCK_STRENGTH_MAX, &deblock_strength))
    {
        settings->scaling.deblock_strength = (float)deblock_strength;
    }
    settings_json_read_bool(root, "temporal_denoise", &settings->scaling.temporal_denoise);
    double temporal_strength = 0.0;
    if (settings_json_read_number(root, "temporal_strength", 0.0, 1.0, &temporal_strength))
    {
        settings->scaling.temporal_strength = (float)temporal_strength;
    }
    settings_json_read_bool(root, "check_for_updates", &settings->check_for_updates);
    settings_json_read_bool(root, "include_prereleases", &settings->include_prereleases);
    char newest_release[RELEASE_VERSION_TEXT_CAPACITY] = "";
    settings_json_read_string(root, "newest_release", newest_release, sizeof(newest_release));
    if (newest_release[0] != '\0' && !update_parse_version(newest_release, &store->newest_release))
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Settings field 'newest_release' is '%s', not a version, ignored", newest_release);
    }
    double counter = 0.0;
    if (settings_json_read_number(root, "profile_use_counter", 0.0, 9007199254740992.0, &counter))
    {
        store->use_counter = (Uint64)counter;
    }
    const cJSON* profiles = cJSON_GetObjectItemCaseSensitive(root, "profiles");
    if (cJSON_IsArray(profiles))
    {
        const cJSON* profile = NULL;
        cJSON_ArrayForEach(profile, profiles)
        {
            settings_json_read_profile(store, profile);
        }
    }
    else if (profiles != NULL)
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Settings field 'profiles' is not an array, ignored");
    }
    const cJSON* slow_modes = cJSON_GetObjectItemCaseSensitive(root, "slow_modes");
    if (cJSON_IsArray(slow_modes))
    {
        const cJSON* slow_mode = NULL;
        cJSON_ArrayForEach(slow_mode, slow_modes)
        {
            settings_json_read_slow_mode(store, slow_mode);
        }
    }
    else if (slow_modes != NULL)
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Settings field 'slow_modes' is not an array, ignored");
    }
    cJSON_Delete(root);
    return true;
}

// File

// Records what this instance holds now as the merge base for its next save.
static void settings_store_remember_saved(SettingsStore* store, cJSON* tree)
{
    cJSON_Delete(store->saved_tree);
    store->saved_tree = tree;
}

static bool settings_store_read_file(SettingsStore* store, Settings* settings)
{
    if (store->path[0] == '\0')
    {
        return false;
    }
    SDL_PathInfo info;
    if (!SDL_GetPathInfo(store->path, &info))
    {
        LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "No settings file at %s, using defaults", store->path);
        return false;
    }

    size_t length = 0;
    char* text = (char*)SDL_LoadFile(store->path, &length);
    if (text != NULL && settings_store_from_json(store, settings, text, length))
    {
        SDL_free(text);
        LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Settings loaded from %s, %d profiles", store->path, store->profile_count);
        return true;
    }
    if (text == NULL)
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Settings file %s is unreadable: %s", store->path, SDL_GetError());
    }
    else
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Settings file %s is not valid JSON", store->path);
    }
    SDL_free(text);

    // Keep the bad file for inspection and start from defaults. A partly read file may have filled
    // some fields, so reset everything.
    char backup_path[SETTINGS_PATH_CAPACITY + 8];
    SDL_snprintf(backup_path, sizeof(backup_path), "%s.bak", store->path);
    if (SDL_RenamePath(store->path, backup_path))
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Kept it as %s, starting with defaults", backup_path);
    }
    else
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Keeping it as %s failed (%s), starting with defaults", backup_path,
                    SDL_GetError());
    }
    char path[SETTINGS_PATH_CAPACITY];
    SDL_strlcpy(path, store->path, sizeof(path));
    settings_store_free(store);
    settings_store_init(store, path);
    settings_set_defaults(settings);
    return false;
}

bool settings_store_load(SettingsStore* store, Settings* settings)
{
    const bool loaded = settings_store_read_file(store, settings);
    // The base is this build's view of the file, not its text. Saves read the disk file the same way,
    // so a file that only differs in layout or in fields this build ignores does not count as edited.
    settings_store_remember_saved(store, settings_store_to_tree(store, settings));
    return loaded;
}

// Merge with the file on disk (several instances, issue 64)

static bool settings_merge_is_profiles(const cJSON* array)
{
    return SDL_strcmp(array->string, "profiles") == 0;
}

// The item in array with the same key as item: the name for a profile, the device and mode for a slow
// mode. NULL when array is NULL or holds no such item.
static const cJSON* settings_merge_find(const cJSON* array, const cJSON* item, bool is_profile)
{
    if (!cJSON_IsArray(array))
    {
        return NULL;
    }
    const cJSON* candidate = NULL;
    cJSON_ArrayForEach(candidate, array)
    {
        if (is_profile)
        {
            const char* name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "name"));
            const char* candidate_name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(candidate, "name"));
            if (name != NULL && candidate_name != NULL && SDL_strcmp(name, candidate_name) == 0)
            {
                return candidate;
            }
            continue;
        }
        const char* device = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "device"));
        const char* candidate_device = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(candidate, "device"));
        if (device != NULL && candidate_device != NULL && SDL_strcmp(device, candidate_device) == 0 &&
            cJSON_Compare(cJSON_GetObjectItemCaseSensitive(item, "mode"),
                          cJSON_GetObjectItemCaseSensitive(candidate, "mode"), true))
        {
            return candidate;
        }
    }
    return NULL;
}

static bool settings_merge_is_unchanged(const cJSON* item, const cJSON* base_item)
{
    return base_item != NULL && cJSON_Compare(item, base_item, true);
}

// merged starts as a copy of ours. An item ours left as it was in base takes the disk version, or goes
// when the disk no longer has it. An item only the disk has stays unless ours deleted it unchanged.
static bool settings_merge_keyed_array(cJSON* merged, const cJSON* ours, const cJSON* base, const cJSON* disk)
{
    const bool is_profile = settings_merge_is_profiles(merged);
    int item_index = 0;
    cJSON* item = merged->child;
    while (item != NULL)
    {
        cJSON* next = item->next;
        if (settings_merge_is_unchanged(item, settings_merge_find(base, item, is_profile)))
        {
            const cJSON* disk_item = settings_merge_find(disk, item, is_profile);
            if (disk_item == NULL)
            {
                cJSON_DeleteItemFromArray(merged, item_index);
                item = next;
                continue;
            }
            cJSON* copy = cJSON_Duplicate(disk_item, true);
            if (copy == NULL || !cJSON_ReplaceItemInArray(merged, item_index, copy))
            {
                cJSON_Delete(copy);
                return false;
            }
        }
        ++item_index;
        item = next;
    }
    if (!cJSON_IsArray(disk))
    {
        return true;
    }
    const cJSON* disk_item = NULL;
    cJSON_ArrayForEach(disk_item, disk)
    {
        if (settings_merge_find(ours, disk_item, is_profile) != NULL ||
            settings_merge_is_unchanged(disk_item, settings_merge_find(base, disk_item, is_profile)))
        {
            continue;
        }
        cJSON* copy = cJSON_Duplicate(disk_item, true);
        if (copy == NULL || !cJSON_AddItemToArray(merged, copy))
        {
            cJSON_Delete(copy);
            return false;
        }
    }
    return true;
}

// Returns the tree to write: ours merged with the file on disk against base, or a copy of ours when
// there is nothing to merge with. NULL when out of memory.
static cJSON* settings_merge_with_disk(const SettingsStore* store, const cJSON* ours)
{
    cJSON* merged = cJSON_Duplicate(ours, true);
    cJSON* disk = NULL;
    if (merged == NULL || store->saved_tree == NULL)
    {
        goto cleanup;
    }
    // The disk file goes through this build's reader and writer, so it compares with ours and the base
    // in the same form: a file another build or a person wrote differs in layout, not only in values.
    size_t length = 0;
    char* text = (char*)SDL_LoadFile(store->path, &length);
    if (text != NULL)
    {
        SettingsStore disk_store;
        Settings disk_settings;
        settings_store_init(&disk_store, NULL);
        settings_set_defaults(&disk_settings);
        if (settings_store_from_json(&disk_store, &disk_settings, text, length))
        {
            disk = settings_store_to_tree(&disk_store, &disk_settings);
        }
        settings_store_free(&disk_store);
        SDL_free(text);
    }
    if (disk == NULL)
    {
        goto cleanup; // Missing, unreadable or corrupt: this instance's values replace it.
    }
    if (cJSON_Compare(disk, store->saved_tree, true))
    {
        goto cleanup; // No other instance wrote since this one's last load or save.
    }
    LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Settings file changed since this window last read it, merging");

    const cJSON* disk_field = NULL;
    cJSON_ArrayForEach(disk_field, disk)
    {
        const char* key = disk_field->string;
        cJSON* merged_field = cJSON_GetObjectItemCaseSensitive(merged, key);
        const cJSON* base_field = cJSON_GetObjectItemCaseSensitive(store->saved_tree, key);
        if (SDL_strcmp(key, "version") == 0)
        {
            continue;
        }
        if (SDL_strcmp(key, "profiles") == 0 || SDL_strcmp(key, "slow_modes") == 0)
        {
            if (cJSON_IsArray(merged_field) && cJSON_IsArray(disk_field) &&
                !settings_merge_keyed_array(merged_field, cJSON_GetObjectItemCaseSensitive(ours, key), base_field, disk_field))
            {
                goto out_of_memory;
            }
            continue;
        }
        if (merged_field == NULL)
        {
            continue; // Both trees come from settings_store_to_tree, so this does not happen.
        }
        if (SDL_strcmp(key, "profile_use_counter") == 0)
        {
            // Profiles compare last_used against this counter, so it only moves forward.
            if (cJSON_IsNumber(disk_field) && disk_field->valuedouble > merged_field->valuedouble)
            {
                cJSON_SetNumberValue(merged_field, disk_field->valuedouble);
            }
            continue;
        }
        if (settings_merge_is_unchanged(merged_field, base_field))
        {
            cJSON* replacement = cJSON_Duplicate(disk_field, true);
            if (replacement == NULL || !cJSON_ReplaceItemInObjectCaseSensitive(merged, key, replacement))
            {
                cJSON_Delete(replacement);
                goto out_of_memory;
            }
        }
    }
    goto cleanup;

out_of_memory:
    cJSON_Delete(merged);
    merged = NULL;

cleanup:
    cJSON_Delete(disk);
    return merged;
}

bool settings_write_file(const char* path, const char* text, size_t length)
{
    bool is_written = false;
    // Thread IDs are unique across all running processes on Windows and Linux, so instances saving at
    // the same moment never write the same temporary file.
    char temporary_path[SETTINGS_PATH_CAPACITY + 32];
    SDL_snprintf(temporary_path, sizeof(temporary_path), "%s.%" SDL_PRIu64 ".tmp", path, (Uint64)SDL_GetCurrentThreadID());
    SDL_IOStream* stream = SDL_IOFromFile(temporary_path, "wb");
    if (stream == NULL)
    {
        return false;
    }
    // SDL_FlushIO calls fdatasync on POSIX and FlushFileBuffers on Windows (verified in SDL 3.4.20),
    // so the data is on disk before the rename makes it the real file.
    if (SDL_WriteIO(stream, text, length) != length || !SDL_FlushIO(stream))
    {
        goto cleanup;
    }
    const bool is_closed = SDL_CloseIO(stream);
    stream = NULL;
    if (!is_closed)
    {
        goto cleanup;
    }
    // SDL_RenamePath is rename() on POSIX and MoveFileExW(MOVEFILE_REPLACE_EXISTING) on Windows, both
    // atomic replacements on the same volume.
    // Ceiling: no directory fsync and no MOVEFILE_WRITE_THROUGH, so after a power loss the rename itself
    // may be lost and the previous file remains. Upgrade: fsync the directory, or MoveFileExW with
    // MOVEFILE_WRITE_THROUGH behind a platform check, if losing the last change ever matters.
    is_written = SDL_RenamePath(temporary_path, path);

cleanup:
    if (!is_written)
    {
        // Closing and removing could replace the error the caller reports.
        char error[256];
        SDL_strlcpy(error, SDL_GetError(), sizeof(error));
        if (stream != NULL)
        {
            SDL_CloseIO(stream);
        }
        SDL_RemovePath(temporary_path);
        SDL_SetError("%s", error);
    }
    return is_written;
}

bool settings_store_save(SettingsStore* store, const Settings* settings)
{
    bool saved = false;
    cJSON* merged = NULL;
    char* text = NULL;
    cJSON* ours = settings_store_to_tree(store, settings);
    // Ceiling: no lock spans the read of the disk file and the rename, so two instances saving within
    // that window (microseconds, and saves are debounced by SETTINGS_SAVE_DELAY_NS) can still drop the
    // first one's edits. Upgrade: hold a lock file around the read, merge and rename.
    merged = ours != NULL ? settings_merge_with_disk(store, ours) : NULL;
    text = merged != NULL ? cJSON_Print(merged) : NULL;
    if (text == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_DIAGNOSTICS, "Out of memory writing settings");
        goto cleanup;
    }
    if (!settings_write_file(store->path, text, SDL_strlen(text)))
    {
        LOG_ERROR(LOG_CHANNEL_DIAGNOSTICS, "Writing %s failed: %s", store->path, SDL_GetError());
        goto cleanup;
    }
    saved = true;
    LOG_VERBOSE(LOG_CHANNEL_DIAGNOSTICS, "Settings saved to %s", store->path);
    // The base is what this instance holds, not the merged file, so items another instance changed keep
    // counting as untouched here and keep following the disk on later saves.
    settings_store_remember_saved(store, ours);
    ours = NULL;

cleanup:
    cJSON_free(text);
    cJSON_Delete(merged);
    cJSON_Delete(ours);
    // A failed save is not retried until the next change, so a read-only folder logs once per change.
    store->is_dirty = false;
    return saved;
}

void settings_store_save_if_due(SettingsStore* store, const Settings* settings, Uint64 now_ns)
{
    if (store->path[0] != '\0' && store->is_dirty && now_ns - store->last_change_ns >= SETTINGS_SAVE_DELAY_NS)
    {
        settings_store_save(store, settings);
    }
}

// Device quirks

static bool device_quirks_read_entry(const cJSON* object, int entry_index, DeviceQuirk* out_quirk)
{
    SDL_zerop(out_quirk);
    const cJSON* device = cJSON_GetObjectItemCaseSensitive(object, "device");
    const cJSON* format = cJSON_GetObjectItemCaseSensitive(object, "format");
    const cJSON* range = cJSON_GetObjectItemCaseSensitive(object, "range");
    const cJSON* matrix = cJSON_GetObjectItemCaseSensitive(object, "matrix");
    if (!cJSON_IsObject(object) || !cJSON_IsString(device) || device->valuestring[0] == '\0')
    {
        LOG_WARNING(LOG_CHANNEL_DEVICE, "Quirks entry %d has no device name, ignored", entry_index);
        return false;
    }
    SDL_strlcpy(out_quirk->device_name, device->valuestring, sizeof(out_quirk->device_name));
    // "auto" is not a quirk, so only limited, full and a named matrix count as set.
    const bool format_valid = format == NULL || (cJSON_IsString(format) && settings_parse_format(format->valuestring, &out_quirk->format));
    const bool range_valid = range == NULL || (cJSON_IsString(range) && settings_parse_range_token(range->valuestring, &out_quirk->range) &&
                                               out_quirk->range != COLOR_RANGE_UNKNOWN);
    const bool matrix_valid = matrix == NULL || (cJSON_IsString(matrix) && settings_parse_matrix_token(matrix->valuestring, &out_quirk->matrix) &&
                                                 out_quirk->matrix != COLOR_MATRIX_UNKNOWN);
    if (!format_valid || !range_valid || !matrix_valid)
    {
        LOG_WARNING(LOG_CHANNEL_DEVICE, "Quirks entry %d ('%s') has an unknown format, range or matrix, ignored", entry_index,
                    out_quirk->device_name);
        return false;
    }
    if (out_quirk->range == COLOR_RANGE_UNKNOWN && out_quirk->matrix == COLOR_MATRIX_UNKNOWN)
    {
        LOG_WARNING(LOG_CHANNEL_DEVICE, "Quirks entry %d ('%s') sets nothing, ignored", entry_index, out_quirk->device_name);
        return false;
    }
    return true;
}

bool device_quirks_parse(DeviceQuirks* quirks, const char* text, size_t length)
{
    bool parsed = false;
    SDL_zerop(quirks);
    cJSON* root = cJSON_ParseWithLength(text, length);
    if (root == NULL || !cJSON_IsObject(root))
    {
        goto cleanup;
    }
    parsed = true;
    const cJSON* devices = cJSON_GetObjectItemCaseSensitive(root, "devices");
    if (!cJSON_IsArray(devices))
    {
        LOG_WARNING(LOG_CHANNEL_DEVICE, "Quirks file has no 'devices' array");
        goto cleanup;
    }
    const int entry_count = cJSON_GetArraySize(devices);
    if (entry_count == 0)
    {
        goto cleanup;
    }
    quirks->entries = (DeviceQuirk*)SDL_calloc((size_t)entry_count, sizeof(DeviceQuirk));
    if (quirks->entries == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_DEVICE, "Out of memory for %d quirks entries", entry_count);
        goto cleanup;
    }
    int entry_index = 0;
    const cJSON* entry = NULL;
    cJSON_ArrayForEach(entry, devices)
    {
        if (device_quirks_read_entry(entry, entry_index, &quirks->entries[quirks->count]))
        {
            ++quirks->count;
        }
        ++entry_index;
    }

cleanup:
    cJSON_Delete(root);
    return parsed;
}

bool device_quirks_load(DeviceQuirks* quirks, const char* path)
{
    SDL_zerop(quirks);
    size_t length = 0;
    char* text = (char*)SDL_LoadFile(path, &length);
    if (text == NULL)
    {
        LOG_WARNING(LOG_CHANNEL_DEVICE, "No quirks file at %s (%s), using reported device values", path, SDL_GetError());
        return false;
    }
    const bool parsed = device_quirks_parse(quirks, text, length);
    SDL_free(text);
    if (!parsed)
    {
        LOG_WARNING(LOG_CHANNEL_DEVICE, "Quirks file %s is not a JSON object, ignored", path);
        return false;
    }
    LOG_INFO(LOG_CHANNEL_DEVICE, "Loaded %d quirks entries from %s", quirks->count, path);
    return true;
}

void device_quirks_free(DeviceQuirks* quirks)
{
    SDL_free(quirks->entries);
    SDL_zerop(quirks);
}

void device_quirks_find_color(const DeviceQuirks* quirks, const char* device_name, SDL_PixelFormat format,
                              ColorRange* out_range, ColorMatrix* out_matrix)
{
    *out_range = COLOR_RANGE_UNKNOWN;
    *out_matrix = COLOR_MATRIX_UNKNOWN;
    for (int entry_index = 0; entry_index < quirks->count; ++entry_index)
    {
        const DeviceQuirk* quirk = &quirks->entries[entry_index];
        if (!device_name_contains(device_name, quirk->device_name) ||
            (quirk->format != SDL_PIXELFORMAT_UNKNOWN && quirk->format != format))
        {
            continue;
        }
        if (*out_range == COLOR_RANGE_UNKNOWN)
        {
            *out_range = quirk->range;
        }
        if (*out_matrix == COLOR_MATRIX_UNKNOWN)
        {
            *out_matrix = quirk->matrix;
        }
    }
}

// Overlay

static const ImVec2_c overlay_zero_size = {0.0f, 0.0f};

// Gap between corner windows and the window edge, in unscaled pixels.
#define OVERLAY_EDGE_MARGIN 12.0f
// Where the hover controls at the top right end, with a gap: the margin, the padding and one row of buttons.
#define HOVER_CONTROLS_BOTTOM 72.0f

static const char* overlay_range_name(ColorRange range)
{
    switch (range)
    {
    case COLOR_RANGE_LIMITED:
        return "Limited (16-235)";
    case COLOR_RANGE_FULL:
        return "Full (0-255)";
    default:
        return "Auto";
    }
}

static const char* overlay_matrix_name(ColorMatrix matrix)
{
    switch (matrix)
    {
    case COLOR_MATRIX_BT601:
        return "BT.601";
    case COLOR_MATRIX_BT709:
        return "BT.709";
    case COLOR_MATRIX_BT2020:
        return "BT.2020";
    default:
        return "Auto";
    }
}

static int settings_find_exact_mode(const CameraEntry* camera, int width, int height, const SDL_CameraSpec* frame_rate,
                                    SDL_PixelFormat format)
{
    // Modes are sorted best first, so the first match is the best one under the constraints.
    for (int mode_index = 0; mode_index < camera->mode_count; ++mode_index)
    {
        const SDL_CameraSpec* mode = &camera->modes[mode_index];
        if (mode->width != width || mode->height != height)
        {
            continue;
        }
        if (frame_rate != NULL && !capture_frame_rates_equal(mode, frame_rate))
        {
            continue;
        }
        if (format != SDL_PIXELFORMAT_UNKNOWN && mode->format != format)
        {
            continue;
        }
        return mode_index;
    }
    return -1;
}

int settings_find_mode(const CameraEntry* camera, int width, int height, const SDL_CameraSpec* frame_rate,
                       SDL_PixelFormat format)
{
    // Keep as much of the current choice as the device allows: drop the format first, then the frame rate.
    int mode_index = settings_find_exact_mode(camera, width, height, frame_rate, format);
    if (mode_index < 0)
    {
        mode_index = settings_find_exact_mode(camera, width, height, frame_rate, SDL_PIXELFORMAT_UNKNOWN);
    }
    if (mode_index < 0)
    {
        mode_index = settings_find_exact_mode(camera, width, height, NULL, SDL_PIXELFORMAT_UNKNOWN);
    }
    return mode_index;
}

static void overlay_describe_frame_rate(const SDL_CameraSpec* spec, char* buffer, size_t buffer_size)
{
    SDL_snprintf(buffer, buffer_size, "%.2f fps", (double)capture_spec_frame_rate(spec));
}

static const char* overlay_format_name(SDL_PixelFormat format, bool is_likely_decoded)
{
    switch (format)
    {
    case SDL_PIXELFORMAT_NV12:
        return is_likely_decoded ? "NV12 (likely decoded by Windows)" : "NV12 (uncompressed)";
    case SDL_PIXELFORMAT_YUY2:
        return "YUY2 (uncompressed)";
    case SDL_PIXELFORMAT_UYVY:
        return "UYVY (uncompressed)";
    case SDL_PIXELFORMAT_MJPG:
        return "MJPEG (compressed)";
    default:
        return SDL_GetPixelFormatName(format);
    }
}

// Mode picker: Resolution, then frame rate, then format, each listing only what the device offers
// with the choices above it. Auto lives in the Resolution list and follows the ADR 0007 policy.
static void overlay_draw_mode_controls(Settings* settings, const CameraEntry* camera, int slow_mode_count)
{
    const bool is_automatic = settings->manual_mode.format == SDL_PIXELFORMAT_UNKNOWN;
    const SDL_CameraSpec* automatic_mode =
        camera->preferred_mode_index >= 0 ? &camera->modes[camera->preferred_mode_index] : NULL;
    const SDL_CameraSpec* shown_mode = is_automatic ? automatic_mode : &settings->manual_mode;
    if (shown_mode == NULL)
    {
        igTextDisabled("No supported mode on this device.");
        return;
    }

    char preview[96];
    if (is_automatic)
    {
        SDL_snprintf(preview, sizeof(preview), "Auto (%dx%d)", shown_mode->width, shown_mode->height);
    }
    else
    {
        SDL_snprintf(preview, sizeof(preview), "%dx%d", shown_mode->width, shown_mode->height);
    }
    if (ui_row_combo_begin("Resolution", preview))
    {
        if (igSelectable_Bool("Auto", is_automatic, 0, overlay_zero_size))
        {
            SDL_zero(settings->manual_mode);
        }
        for (int mode_index = 0; mode_index < camera->mode_count; ++mode_index)
        {
            const SDL_CameraSpec* mode = &camera->modes[mode_index];
            if (settings_find_exact_mode(camera, mode->width, mode->height, NULL, SDL_PIXELFORMAT_UNKNOWN) != mode_index)
            {
                continue; // Listed at its first occurrence already.
            }
            char label[32];
            SDL_snprintf(label, sizeof(label), "%dx%d", mode->width, mode->height);
            igPushID_Int(mode_index);
            const bool is_selected = !is_automatic && mode->width == shown_mode->width && mode->height == shown_mode->height;
            if (igSelectable_Bool(label, is_selected, 0, overlay_zero_size))
            {
                const int picked = settings_find_mode(camera, mode->width, mode->height, shown_mode, shown_mode->format);
                settings->manual_mode = camera->modes[picked];
            }
            igPopID();
        }
        igEndCombo();
    }
    ui_row_end();

    // Frame rate and format follow Auto until a resolution is picked.
    igBeginDisabled(is_automatic);
    overlay_describe_frame_rate(shown_mode, preview, sizeof(preview));
    if (ui_row_combo_begin("Frame rate", preview))
    {
        for (int mode_index = 0; mode_index < camera->mode_count; ++mode_index)
        {
            const SDL_CameraSpec* mode = &camera->modes[mode_index];
            if (mode->width != shown_mode->width || mode->height != shown_mode->height ||
                settings_find_exact_mode(camera, mode->width, mode->height, mode, SDL_PIXELFORMAT_UNKNOWN) != mode_index)
            {
                continue;
            }
            char label[32];
            overlay_describe_frame_rate(mode, label, sizeof(label));
            igPushID_Int(mode_index);
            if (igSelectable_Bool(label, capture_frame_rates_equal(mode, shown_mode), 0, overlay_zero_size))
            {
                const int picked = settings_find_mode(camera, mode->width, mode->height, mode, shown_mode->format);
                settings->manual_mode = camera->modes[picked];
            }
            igPopID();
        }
        igEndCombo();
    }
    ui_row_end();
    const int shown_index =
        settings_find_exact_mode(camera, shown_mode->width, shown_mode->height, shown_mode, shown_mode->format);
    const bool shown_decoded = shown_index >= 0 && camera_mode_is_likely_decoded(camera, shown_index);
    if (ui_row_combo_begin("Format", overlay_format_name(shown_mode->format, shown_decoded)))
    {
        for (int mode_index = 0; mode_index < camera->mode_count; ++mode_index)
        {
            const SDL_CameraSpec* mode = &camera->modes[mode_index];
            if (mode->width != shown_mode->width || mode->height != shown_mode->height ||
                !capture_frame_rates_equal(mode, shown_mode))
            {
                continue;
            }
            igPushID_Int(mode_index);
            if (igSelectable_Bool(overlay_format_name(mode->format, camera_mode_is_likely_decoded(camera, mode_index)),
                                  mode->format == shown_mode->format, 0, overlay_zero_size))
            {
                settings->manual_mode = *mode;
            }
            igPopID();
        }
        igEndCombo();
    }
    ui_row_end();
    igEndDisabled();

    if (slow_mode_count > 0)
    {
        igTextDisabled("Auto skips %d mode%s this device delivered too slowly.", slow_mode_count,
                       slow_mode_count == 1 ? "" : "s");
        igSameLine(0.0f, -1.0f);
        if (igSmallButton("Re-test"))
        {
            settings->retest_slow_modes = true;
        }
    }
}

// Profiles bound to this device are shown in green, profiles from a similarly named device in yellow.
static void overlay_draw_profile_controls(Settings* settings, const CameraEntry* camera, const SettingsStore* store)
{
    if (store == NULL)
    {
        igTextDisabled("Profiles are off for launches with command line options.");
        return;
    }
    const bool has_profile = settings->active_profile_index >= 0;
    const char* preview = !has_profile                         ? "None yet, the first change creates one"
                          : settings->profile_name[0] != '\0' ? settings->profile_name
                                                              : "(unnamed)";
    if (ui_row_combo_begin("Profile", preview))
    {
        for (int profile_index = 0; profile_index < store->profile_count; ++profile_index)
        {
            const DeviceProfile* profile = &store->profiles[profile_index];
            const bool is_bound = SDL_strcmp(profile->device_name, camera->name) == 0;
            const bool is_similar = !is_bound && profile->device_name[0] != '\0' &&
                                    device_names_match(camera->name, profile->device_name);
            char label[PROFILE_NAME_CAPACITY + DEVICE_NAME_CAPACITY + 32];
            SDL_snprintf(label, sizeof(label), "%s  (%s)", profile->name[0] != '\0' ? profile->name : "(unnamed)",
                         is_bound ? "this device" : profile->device_name[0] != '\0' ? profile->device_name : "no device");
            if (is_bound || is_similar)
            {
                igPushStyleColor_Vec4(ImGuiCol_Text, ui_color(is_bound ? UI_COLOR_GOOD : UI_COLOR_WARNING));
            }
            igPushID_Int(profile_index);
            if (igSelectable_Bool(label, profile_index == settings->active_profile_index, 0, overlay_zero_size))
            {
                settings->active_profile_index = profile_index;
            }
            igPopID();
            if (is_bound || is_similar)
            {
                igPopStyleColor(1);
            }
        }
        igEndCombo();
    }
    ui_row_end();

    igBeginDisabled(!has_profile);
    ui_row_input_text("Profile name", "", settings->profile_name, sizeof(settings->profile_name));
    igEndDisabled();
    ui_hint("Mode, color and audio delay. Switching to a device applies the profile last used with it.");
    if (igButton("Save as new profile", overlay_zero_size))
    {
        settings->profile_request = PROFILE_REQUEST_SAVE_AS_NEW;
    }
    igSameLine(0.0f, -1.0f);
    igBeginDisabled(!has_profile);
    if (igButton("Delete profile", overlay_zero_size))
    {
        settings->profile_request = PROFILE_REQUEST_DELETE;
    }
    igEndDisabled();
}

// "Help choosing settings" (ADR 0007): the trade-offs behind the mode list and the scaling options.
static void overlay_draw_settings_help(void)
{
    ui_space(2.0f);
    if (igButton("Help choosing settings", overlay_zero_size))
    {
        igOpenPopup_Str("Help choosing settings", 0);
    }
    if (!igBeginPopup("Help choosing settings", ImGuiWindowFlags_AlwaysAutoResize))
    {
        return;
    }
    igPushTextWrapPos(560.0f * ui_scale());
    ui_section_title("Uncompressed or compressed");
    igTextWrapped("Uncompressed modes (NV12, YUY2) show exactly what the device sends and add no decode time. "
                  "Compressed modes (MJPEG) fit more pixels or frames through USB, but add a few milliseconds of "
                  "decoding and can show blocks in fine detail. NV12 that Windows decodes from MJPEG counts as "
                  "compressed. Auto prefers uncompressed when it reaches the same frame rate.");
    ui_section_title("Frame rate or resolution");
    igTextWrapped("For games, frame rate usually matters more: 1080p at 60 fps feels smoother and responds faster than "
                  "4K at 30 fps. Auto picks the highest frame rate your display can show, then the highest resolution.");
    ui_section_title("Detail-heavy sources");
    igTextWrapped("A desktop, a strategy game or small UI text can look better in a higher-resolution compressed mode "
                  "than in a lower-resolution uncompressed one, because scaling up blurs text more than light "
                  "compression does. Try both and keep the one that reads better.");
    ui_section_title("Fit and filter");
    igTextWrapped("Fit keeps the whole picture, Fill crops it to cover the window, Stretch ignores the aspect ratio, "
                  "Integer scales by whole numbers only, and 1:1 shows source pixels unscaled. Bilinear is smooth, "
                  "Nearest keeps hard pixel edges for pixel-art and retro sources (exact with Integer), Lanczos is "
                  "sharper than bilinear at a small GPU cost, and FSR 1 sharpens edges when the window is larger "
                  "than the video.");
    igPopTextWrapPos();
    if (igButton("Close", overlay_zero_size))
    {
        igCloseCurrentPopup();
    }
    igEndPopup();
}

static void overlay_draw_video_controls(Settings* settings, const DeviceCatalog* catalog, const SettingsStore* store,
                                        int slow_mode_count)
{
    const CameraEntry* selected_camera = device_catalog_find_camera(catalog, settings->camera_id);
    if (ui_row_combo_begin("Video device", selected_camera != NULL ? selected_camera->name : "None"))
    {
        if (igSelectable_Bool("None", selected_camera == NULL, 0, overlay_zero_size))
        {
            settings->camera_id = 0;
            SDL_zero(settings->manual_mode);
        }
        for (int camera_index = 0; camera_index < catalog->camera_count; ++camera_index)
        {
            const CameraEntry* camera = &catalog->cameras[camera_index];
            igPushID_Int(camera_index);
            char label[DEVICE_NAME_CAPACITY + 32];
            SDL_snprintf(label, sizeof(label), camera->is_claimed_elsewhere ? "%s (In use by another window)" : "%s",
                         camera->name);
            const ImGuiSelectableFlags flags = camera->is_claimed_elsewhere ? ImGuiSelectableFlags_Disabled : 0;
            if (igSelectable_Bool(label, camera->id == settings->camera_id, flags, overlay_zero_size))
            {
                if (camera->id != settings->camera_id)
                {
                    settings->camera_id = camera->id;
                    SDL_zero(settings->manual_mode);
                }
            }
            igPopID();
        }
        igEndCombo();
    }
    ui_row_end();

    if (selected_camera == NULL)
    {
        return;
    }
    overlay_draw_profile_controls(settings, selected_camera, store);
    overlay_draw_mode_controls(settings, selected_camera, slow_mode_count);
    overlay_draw_settings_help();
}

static void overlay_draw_audio_controls(Settings* settings, const DeviceCatalog* catalog)
{
    const char* input_name = device_catalog_find_audio_name(catalog->recording_devices, catalog->recording_device_count,
                                                     settings->audio_input_id);
    char input_preview[DEVICE_NAME_CAPACITY + 32];
    if (settings->audio_input_follows_camera)
    {
        SDL_snprintf(input_preview, sizeof(input_preview), "Match video (%s)", input_name != NULL ? input_name : "no match");
    }
    else
    {
        SDL_strlcpy(input_preview, input_name != NULL ? input_name : "None", sizeof(input_preview));
    }
    if (ui_row_combo_begin("Audio input", input_preview))
    {
        if (igSelectable_Bool("Match video device", settings->audio_input_follows_camera, 0, overlay_zero_size))
        {
            settings->audio_input_follows_camera = true;
        }
        if (igSelectable_Bool("None", !settings->audio_input_follows_camera && settings->audio_input_id == 0, 0,
                              overlay_zero_size))
        {
            settings->audio_input_follows_camera = false;
            settings->audio_input_id = 0;
        }
        for (int device_index = 0; device_index < catalog->recording_device_count; ++device_index)
        {
            const AudioDeviceEntry* device = &catalog->recording_devices[device_index];
            igPushID_Int(device_index);
            if (igSelectable_Bool(device->name, !settings->audio_input_follows_camera && device->id == settings->audio_input_id,
                                  0, overlay_zero_size))
            {
                settings->audio_input_follows_camera = false;
                settings->audio_input_id = device->id;
            }
            igPopID();
        }
        igEndCombo();
    }
    ui_row_end();

    const char* output_name = device_catalog_find_audio_name(catalog->playback_devices, catalog->playback_device_count,
                                                      settings->audio_output_id);
    if (ui_row_combo_begin("Audio output", output_name != NULL ? output_name : "System default"))
    {
        if (igSelectable_Bool("System default", settings->audio_output_id == 0, 0, overlay_zero_size))
        {
            settings->audio_output_id = 0;
        }
        for (int device_index = 0; device_index < catalog->playback_device_count; ++device_index)
        {
            const AudioDeviceEntry* device = &catalog->playback_devices[device_index];
            igPushID_Int(device_index);
            if (igSelectable_Bool(device->name, device->id == settings->audio_output_id, 0, overlay_zero_size))
            {
                settings->audio_output_id = device->id;
            }
            igPopID();
        }
        igEndCombo();
    }
    ui_row_end();

    ui_row_slider_int("Audio delay", &settings->audio_delay_ms, 0, AUDIO_MAX_DELAY_MS, "%d ms");
    ui_hint("Raise the delay until sound lines up with the picture. Ctrl+click to type a value.");
}

static void overlay_draw_color_controls(Settings* settings)
{
    if (ui_row_combo_begin("Range", overlay_range_name(settings->range_override)))
    {
        const ColorRange ranges[] = {COLOR_RANGE_UNKNOWN, COLOR_RANGE_LIMITED, COLOR_RANGE_FULL};
        for (size_t range_index = 0; range_index < SDL_arraysize(ranges); ++range_index)
        {
            if (igSelectable_Bool(overlay_range_name(ranges[range_index]), settings->range_override == ranges[range_index], 0,
                                  overlay_zero_size))
            {
                settings->range_override = ranges[range_index];
            }
        }
        igEndCombo();
    }
    ui_row_end();
    if (ui_row_combo_begin("Matrix", overlay_matrix_name(settings->matrix_override)))
    {
        const ColorMatrix matrices[] = {COLOR_MATRIX_UNKNOWN, COLOR_MATRIX_BT601, COLOR_MATRIX_BT709, COLOR_MATRIX_BT2020};
        for (size_t matrix_index = 0; matrix_index < SDL_arraysize(matrices); ++matrix_index)
        {
            if (igSelectable_Bool(overlay_matrix_name(matrices[matrix_index]), settings->matrix_override == matrices[matrix_index],
                                  0, overlay_zero_size))
            {
                settings->matrix_override = matrices[matrix_index];
            }
        }
        igEndCombo();
    }
    ui_row_end();
}

static void overlay_draw_white_balance_controls(Settings* settings, const OverlayStatus* status)
{
    const float neutral = 1.0f;
    PictureAdjustments* picture = &settings->picture;
    ui_row_slider_float("Red gain", &picture->red_gain, PICTURE_GAIN_MIN, PICTURE_GAIN_MAX, "%.3f", &neutral);
    ui_row_slider_float("Green gain", &picture->green_gain, PICTURE_GAIN_MIN, PICTURE_GAIN_MAX, "%.3f", &neutral);
    ui_row_slider_float("Blue gain", &picture->blue_gain, PICTURE_GAIN_MIN, PICTURE_GAIN_MAX, "%.3f", &neutral);
    ui_space(2.0f);
    if (settings->eyedropper_active)
    {
        if (igButton("Cancel eyedropper (Esc)", overlay_zero_size))
        {
            settings->eyedropper_active = false;
        }
        ui_hint("Click something white or light gray in the picture.");
    }
    else if (igButton("White balance eyedropper", overlay_zero_size))
    {
        settings->eyedropper_active = true;
    }
    if (status->eyedropper_message != NULL && status->eyedropper_message[0] != '\0')
    {
        ui_hint(status->eyedropper_message);
    }
}

static void overlay_draw_adjust_controls(Settings* settings)
{
    const float neutral = 1.0f;
    const float no_brightness = 0.0f;
    PictureAdjustments* picture = &settings->picture;
    ui_row_slider_float("Brightness", &picture->brightness, -PICTURE_BRIGHTNESS_LIMIT, PICTURE_BRIGHTNESS_LIMIT, "%+.3f",
                        &no_brightness);
    ui_row_slider_float("Contrast", &picture->contrast, 0.0f, PICTURE_CONTRAST_MAX, "%.3f", &neutral);
    ui_row_slider_float("Saturation", &picture->saturation, 0.0f, PICTURE_SATURATION_MAX, "%.3f", &neutral);
    ui_row_slider_float("Gamma", &picture->gamma, PICTURE_GAMMA_MIN, PICTURE_GAMMA_MAX, "%.3f", &neutral);
}

// What "Reset picture and white balance" replaced, and on which camera. 0 = nothing to undo. UI thread only.
static PictureAdjustments overlay_reset_picture;
static SDL_CameraID overlay_reset_camera_id;

// Resets the Color section's white balance too, like picture_adjustments_set_defaults.
static void overlay_draw_picture_reset(Settings* settings)
{
    ui_space(2.0f);
    // Gone after another device or change. Undo would then overwrite more than the reset.
    const bool can_undo = overlay_reset_camera_id != 0 && overlay_reset_camera_id == settings->camera_id &&
                          picture_adjustments_are_default(&settings->picture);
    if (!can_undo)
    {
        overlay_reset_camera_id = 0;
    }
    igBeginDisabled(picture_adjustments_are_default(&settings->picture));
    if (igButton("Reset picture and white balance", overlay_zero_size))
    {
        overlay_reset_picture = settings->picture;
        overlay_reset_camera_id = settings->camera_id;
        picture_adjustments_set_defaults(&settings->picture);
    }
    igEndDisabled();
    if (can_undo)
    {
        igSameLine(0.0f, -1.0f);
        if (igButton("Undo", overlay_zero_size))
        {
            settings->picture = overlay_reset_picture;
            overlay_reset_camera_id = 0;
        }
    }
    ui_hint("Saved per device. Ctrl+click a slider to type a value.");
}

static void overlay_draw_range_switch_notice(Settings* settings)
{
    igTextColored(ui_color(UI_COLOR_NOTICE), "Switched to full range: this device's levels go outside 16-235.");
    igSameLine(0.0f, -1.0f);
    if (igSmallButton("Undo"))
    {
        settings->range_switch_undone = true;
    }
}

static void overlay_draw_update_notice(Settings* settings, const OverlayStatus* status)
{
    if (status->update_state == UPDATE_STATE_INSTALLING)
    {
        igTextColored(ui_color(UI_COLOR_NOTICE), "Installing version %s. You can keep playing.", status->available_version);
        return;
    }
    if (status->update_state == UPDATE_STATE_INSTALLED)
    {
        igTextColored(ui_color(UI_COLOR_NOTICE), "Version %s is installed and runs from the next start.", status->available_version);
        if (igButton("Restart now", overlay_zero_size))
        {
            settings->restart_to_update = true;
        }
        return;
    }
    igTextColored(ui_color(UI_COLOR_NOTICE), "Version %s is available. This is version %s.", status->available_version, status->app_version);
    if (status->update_state == UPDATE_STATE_INSTALLABLE)
    {
        if (igButton(status->update_error[0] != '\0' ? "Try again" : "Update", overlay_zero_size))
        {
            settings->install_update = true;
        }
        igSameLine(0.0f, -1.0f);
    }
    if (igButton("Open release page", overlay_zero_size))
    {
        settings->open_release_page = true;
    }
    if (status->update_error[0] != '\0')
    {
        igTextColored(ui_color(UI_COLOR_WARNING), "%s", status->update_error);
    }
}

static void overlay_draw_update_controls(Settings* settings, const OverlayStatus* status)
{
    ui_row_checkbox("Check for updates on launch", &settings->check_for_updates);
    igBeginDisabled(status->is_checking_for_updates || status->update_state == UPDATE_STATE_INSTALLING ||
                    status->update_state == UPDATE_STATE_INSTALLED);
    // Disabled with the button, so the setting never changes under a running check or install.
    ui_row_checkbox("Include pre-releases", &settings->include_prereleases);
    ui_space(2.0f);
    if (igButton("Check now", overlay_zero_size))
    {
        settings->check_for_updates_now = true;
    }
    igEndDisabled();
    igSameLine(0.0f, -1.0f);
    igAlignTextToFramePadding();
    igText("This is version %s. %s", status->app_version,
           status->is_checking_for_updates ? "Checking..." : status->update_check_message);
    ui_hint("The check asks GitHub for the newest release. Installing needs a click.");
}

#define WINDOW_HEADER_HEIGHT 44.0f

// The windows with a header, from back to front. UI thread only.
typedef struct WindowOrder
{
    ImGuiID front_id;      // The front one in the last draw. 0 = none.
    ImGuiID top_id;        // The front one so far in this draw, and its place in ImGui's order.
    int top_index;
    bool* closable_is_open; // The same without the ones kept on screen, for Escape. NULL = none.
    int closable_index;
    bool is_escape_taken; // Something else had a use for Escape in the last draw.
} WindowOrder;

static WindowOrder window_order = {0, 0, -1, NULL, -1, false};

// Open in the last draw, or hidden since. They come back without taking the front. UI thread only.
static bool update_popup_was_open;
static bool licenses_were_open;

// Records the current window for settings_end_windows. Returns whether another one is in front of it.
static bool window_note_order(bool* is_open, bool is_kept_on_screen)
{
    ImGuiWindow* window = igGetCurrentWindow();
    const int index = igFindWindowDisplayIndex(window);
    if (index > window_order.top_index)
    {
        window_order.top_index = index;
        window_order.top_id = window->ID;
    }
    if (!is_kept_on_screen && index > window_order.closable_index)
    {
        window_order.closable_index = index;
        window_order.closable_is_open = is_open;
    }
    return window_order.front_id != 0 && window_order.front_id != window->ID;
}

// The top of every window: pin, title, opacity while pinned, close button, and a line below. The window has no title bar
// of ImGui's own, and does not scroll itself. layout is NULL for a window that cannot be kept on screen, which has no pin.
static void window_draw_header(const char* title, bool* is_open, PanelLayout* layout)
{
    const float scale = ui_scale();
    const float margin = 10.0f * scale;
    const float spacing = 8.0f * scale;
    const float height = WINDOW_HEADER_HEIGHT * scale;
    const float width = igGetWindowWidth();
    const float button_size = igGetFrameHeight();
    const float button_y = (height - button_size) * 0.5f;
    const float text_y = (height - igGetTextLineHeight()) * 0.5f;
    const ImVec2_c padding = igGetStyle()->WindowPadding;

    const bool is_kept_on_screen = layout != NULL && layout->is_kept_on_screen;
    const bool is_behind = window_note_order(is_open, is_kept_on_screen);
    // Not on a see-through panel, where it would be hard to read.
    igPushStyleVar_Float(ImGuiStyleVar_Alpha, igGetStyle()->Alpha * (is_behind && !is_kept_on_screen ? 0.5f : 1.0f));
    igPushID_Str("Header");
    float title_x = padding.x;
    if (layout != NULL)
    {
        title_x = margin + button_size + spacing;
        igSetCursorPosX(margin);
        igSetCursorPosY(button_y);
        if (ui_glyph_button("##Pin", UI_GLYPH_PIN, layout->is_kept_on_screen))
        {
            layout->is_kept_on_screen = !layout->is_kept_on_screen;
        }
        if (igIsItemHovered(0))
        {
            igSetTooltip("Keep on screen: stays over the video while you play and ignores the mouse and keyboard.\n"
                         "Move the mouse to use it.");
        }
    }
    igSetCursorPosX(title_x);
    igSetCursorPosY(text_y);
    ui_push_title_font(15.0f);
    igTextUnformatted(title, NULL);
    const float title_end = title_x + igCalcTextSize(title, NULL, false, -1.0f).x;
    igPopFont();

    const float close_x = width - margin - button_size;
    if (layout != NULL)
    {
        if (layout->is_kept_on_screen)
        {
            char opacity_text[8];
            SDL_snprintf(opacity_text, sizeof(opacity_text), "%d%%", layout->opacity_percent);
            const float text_width = igCalcTextSize(opacity_text, NULL, false, -1.0f).x;
            const float text_end = close_x - spacing;
            const float slider_end = text_end - igCalcTextSize("100%", NULL, false, -1.0f).x - spacing;
            const float slider_width = SDL_min(110.0f * scale, slider_end - title_end - spacing);
            igSetCursorPosX(slider_end - slider_width);
            igSetCursorPosY(button_y);
            ui_slider_int("##Opacity", &layout->opacity_percent, PANEL_OPACITY_MIN_PERCENT, 100, "%d%%", slider_width);
            if (igIsItemHovered(0))
            {
                igSetTooltip("Opacity");
            }
            igSetCursorPosX(text_end - text_width);
            igSetCursorPosY(text_y);
            igTextDisabled("%s", opacity_text);
        }
    }
    // The button must not count as content. A window that fits its content would grow by the padding on every frame.
    const float content_end = igGetCurrentWindow()->DC.CursorMaxPos.x;
    igSetCursorPosX(close_x);
    igSetCursorPosY(button_y);
    if (ui_glyph_button("##Close", UI_GLYPH_CLOSE, false))
    {
        *is_open = false;
    }
    igGetCurrentWindow()->DC.CursorMaxPos.x = content_end;
    igPopID();
    igPopStyleVar(1);

    const ImVec2_c corner = igGetWindowPos();
    const ImVec2_c line_start = {corner.x, corner.y + height - 1.0f};
    const ImVec2_c line_end = {corner.x + width, corner.y + height};
    // Over the window's own padding, which clips what is drawn in it.
    ImDrawList_PushClipRect(igGetWindowDrawList(), corner, line_end, false);
    ImDrawList_AddRectFilled(igGetWindowDrawList(), line_start, line_end, igGetColorU32_Col(ImGuiCol_Border, 1.0f), 0.0f, 0);
    ImDrawList_PopClipRect(igGetWindowDrawList());
    igSetCursorPosX(padding.x);
    igSetCursorPosY(height + padding.y * 0.75f);
}

void settings_draw_update_popup(Settings* settings, const OverlayStatus* status, float bottom_inset)
{
    const ImGuiViewport* viewport = igGetMainViewport();
    const float margin = OVERLAY_EDGE_MARGIN * ui_scale();
    // Bottom right, away from the settings overlay at the top left. Above "Hide", which is as high as the bar at the top.
    const ImVec2_c position = {viewport->WorkPos.x + viewport->WorkSize.x - margin,
                               viewport->WorkPos.y + viewport->WorkSize.y - bottom_inset - HOVER_CONTROLS_BOTTOM * ui_scale()};
    const ImVec2_c pivot = {1.0f, 1.0f};
    if (!update_popup_was_open)
    {
        igSetNextWindowPos(position, ImGuiCond_Always, pivot);
    }
    igSetNextWindowBgAlpha(0.88f);
    // No focus on appearing, so keys and an open text field stay where they were.
    const ImGuiWindowFlags flags = ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar |
                                   ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings;
    if (igBegin("Update", NULL, flags))
    {
        window_draw_header("Update", &settings->update_popup_visible, NULL);
        overlay_draw_update_notice(settings, status);
        ui_checkbox("Check for updates on launch", &settings->check_for_updates);
        if (igButton(status->update_state == UPDATE_STATE_INSTALLING || status->update_state == UPDATE_STATE_INSTALLED ? "Close" : "Not now",
                     overlay_zero_size))
        {
            settings->update_popup_visible = false;
        }
    }
    igEnd();
}

static void overlay_draw_status(const OverlayStatus* status)
{
    char text[128];
    ui_row_text("Capture", status->capture_state);
    if (status->active_mode[0] != '\0')
    {
        ui_row_text("Mode", status->active_mode);
    }
    SDL_snprintf(text, sizeof(text), "%.1f fps delivered of %.2f", (double)status->delivered_frame_rate,
                 (double)status->requested_frame_rate);
    ui_row_text("Frame rate", text);
    SDL_snprintf(text, sizeof(text), "%.1f fps, %llu skipped", (double)status->measured_frame_rate,
                 (unsigned long long)status->skipped_frame_count);
    ui_row_text("Presented", text);
    if (status->is_under_delivering)
    {
        igPushStyleColor_Vec4(ImGuiCol_Text, ui_color(UI_COLOR_WARNING));
        igTextWrapped("The device delivers fewer frames than this mode advertises. %s",
                      status->is_automatic ? "Auto tries other modes and keeps the fastest."
                                           : "Try a lower resolution at the same frame rate under Video.");
        igPopStyleColor(1);
    }
    SDL_snprintf(text, sizeof(text), "%.2f ms average, %.2f ms maximum", (double)status->average_latency_ms,
                 (double)status->maximum_latency_ms);
    ui_row_text("App latency", text);
    SDL_snprintf(text, sizeof(text), "%s on %s", render_present_mode_name(status->present_mode), status->gpu_driver);
    ui_row_text("Present", text);
    SDL_snprintf(text, sizeof(text), "%s, %s", overlay_range_name(status->effective_range),
                 overlay_matrix_name(status->effective_matrix));
    ui_row_text("Color", text);
    ui_row_text("Audio", status->audio_state);
    ui_hint("App latency is measured from frame acquired to GPU submit. It excludes the device, the OS compositor and the "
            "display.");
}

static void overlay_draw_scaling_controls(Settings* settings)
{
    if (ui_row_combo_begin("Fit", render_fit_mode_name(settings->scaling.fit_mode)))
    {
        for (int fit_index = 0; fit_index < RENDER_FIT_MODE_COUNT; ++fit_index)
        {
            const RenderFitMode fit_mode = (RenderFitMode)fit_index;
            if (igSelectable_Bool(render_fit_mode_name(fit_mode), settings->scaling.fit_mode == fit_mode, 0, overlay_zero_size))
            {
                settings->scaling.fit_mode = fit_mode;
            }
        }
        igEndCombo();
    }
    ui_row_end();
    if (settings->scaling.fit_mode == RENDER_FIT_MODE_INTEGER && settings->scaling.filter == RENDER_FILTER_NEAREST)
    {
        ui_hint("Integer with Nearest: every source pixel becomes an exact square block.");
    }
    if (ui_row_combo_begin("Upscale filter", render_filter_name(settings->scaling.filter)))
    {
        for (int filter_index = 0; filter_index < RENDER_FILTER_COUNT; ++filter_index)
        {
            const RenderFilter filter = (RenderFilter)filter_index;
            if (igSelectable_Bool(render_filter_name(filter), settings->scaling.filter == filter, 0, overlay_zero_size))
            {
                settings->scaling.filter = filter;
            }
        }
        igEndCombo();
    }
    ui_row_end();
    ui_row_checkbox("Sharpen", &settings->scaling.sharpen);
    if (settings->scaling.filter == RENDER_FILTER_FSR1 || settings->scaling.sharpen)
    {
        // Stops run the other way from what a slider suggests, so the slider shows strength instead.
        float strength = RENDER_FSR_SHARPNESS_MAX_STOPS - settings->scaling.sharpness_stops;
        if (ui_row_slider_float("Sharpening", &strength, 0.0f, RENDER_FSR_SHARPNESS_MAX_STOPS, "%.2f", NULL))
        {
            settings->scaling.sharpness_stops = RENDER_FSR_SHARPNESS_MAX_STOPS - strength;
        }
    }
    if (settings->scaling.filter == RENDER_FILTER_FSR1)
    {
        ui_hint("AMD FSR 1 sharpens edges when the window is larger than the video. At or below the video's size it draws "
                "bilinear, sharpened only when Sharpen is on.");
    }
}

static void overlay_draw_cleanup_controls(Settings* settings)
{
    if (ui_row_combo_begin("Deblock", render_deblock_name(settings->scaling.deblock)))
    {
        for (int deblock_index = 0; deblock_index < RENDER_DEBLOCK_COUNT; ++deblock_index)
        {
            const RenderDeblock deblock = (RenderDeblock)deblock_index;
            if (igSelectable_Bool(render_deblock_name(deblock), settings->scaling.deblock == deblock, 0, overlay_zero_size))
            {
                settings->scaling.deblock = deblock;
            }
        }
        igEndCombo();
    }
    ui_row_end();
    if (settings->scaling.deblock != RENDER_DEBLOCK_OFF)
    {
        ui_row_slider_float("Deblock strength", &settings->scaling.deblock_strength, RENDER_DEBLOCK_STRENGTH_MIN,
                            RENDER_DEBLOCK_STRENGTH_MAX, "%.2f", NULL);
        ui_hint("Removes JPEG blocks from MJPEG modes and NV12 that Windows decodes from MJPEG.");
    }
    ui_row_checkbox("Temporal denoise", &settings->scaling.temporal_denoise);
    if (settings->scaling.temporal_denoise)
    {
        ui_row_slider_float("Temporal strength", &settings->scaling.temporal_strength, 0.01f, 1.0f, "%.2f", NULL);
        ui_hint("Blends still areas with earlier frames. Adds no latency, may smear fast motion.");
    }
}

static void overlay_draw_screenshot_controls(Settings* settings)
{
    char default_folder[SCREENSHOT_FOLDER_CAPACITY];
    if (!settings_default_screenshot_folder(default_folder, sizeof(default_folder)))
    {
        default_folder[0] = '\0';
    }
    ui_row_input_text("Folder", default_folder, settings->screenshot_folder, sizeof(settings->screenshot_folder));
    ui_row_checkbox("Include panels in screenshots", &settings->include_panels_in_screenshots);
    ui_hint("F12 saves the picture at window size. An empty folder uses the default one.");
}

void settings_draw_no_signal(const char* detail)
{
    const ImGuiIO* io = igGetIO_Nil();
    const ImVec2_c position = {io->DisplaySize.x * 0.5f, io->DisplaySize.y * 0.5f};
    const ImVec2_c pivot = {0.5f, 0.5f};
    igSetNextWindowPos(position, ImGuiCond_Always, pivot);
    igSetNextWindowBgAlpha(0.0f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                   ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav |
                                   ImGuiWindowFlags_NoBringToFrontOnFocus;
    if (igBegin("No signal", NULL, flags))
    {
        ui_push_title_font(32.0f);
        const char* title = "No signal";
        const float window_width = igGetWindowWidth();
        igSetCursorPosX((window_width - igCalcTextSize(title, NULL, false, -1.0f).x) * 0.5f);
        igTextUnformatted(title, NULL);
        igPopFont();
        if (detail != NULL && detail[0] != '\0')
        {
            igSetCursorPosX((window_width - igCalcTextSize(detail, NULL, false, -1.0f).x) * 0.5f);
            igTextDisabled("%s", detail);
        }
    }
    igEnd();
}

static void overlay_draw_window_controls(Settings* settings)
{
    static const char* const mode_names[] = {"Windowed", "Borderless fullscreen", "Exclusive fullscreen"};
    const int selected = !settings->fullscreen ? 0 : settings->exclusive_fullscreen ? 2 : 1;
    if (ui_row_combo_begin("Window mode", mode_names[selected]))
    {
        for (int mode_index = 0; mode_index < (int)SDL_arraysize(mode_names); ++mode_index)
        {
            if (igSelectable_Bool(mode_names[mode_index], mode_index == selected, 0, overlay_zero_size))
            {
                settings->fullscreen = mode_index != 0;
                // Windowed keeps the last fullscreen kind, so F11 returns to it.
                if (mode_index != 0)
                {
                    settings->exclusive_fullscreen = mode_index == 2;
                }
            }
        }
        igEndCombo();
    }
    ui_row_end();
    if (selected == 2)
    {
        ui_hint("Exclusive minimizes when another app takes focus.");
    }

    // Presets, not a slider: the UI rescales on change, which would move a slider under the mouse.
    static const float ui_scale_presets[] = {0.75f, 1.0f, 1.25f, 1.5f, 1.75f, 2.0f, 2.5f, 3.0f};
    char preview[16];
    SDL_snprintf(preview, sizeof(preview), "%d%%", (int)SDL_lroundf(settings->ui_scale * 100.0f));
    if (ui_row_combo_begin("UI scale", preview))
    {
        for (int preset_index = 0; preset_index < (int)SDL_arraysize(ui_scale_presets); ++preset_index)
        {
            char label[16];
            SDL_snprintf(label, sizeof(label), "%d%%", (int)SDL_lroundf(ui_scale_presets[preset_index] * 100.0f));
            if (igSelectable_Bool(label, settings->ui_scale == ui_scale_presets[preset_index], 0, overlay_zero_size))
            {
                settings->ui_scale = ui_scale_presets[preset_index];
            }
        }
        igEndCombo();
    }
    ui_row_end();
    ui_hint("On top of the display's scaling setting.");
}

void settings_draw_corner_notice(const char* window_id, const char* text, bool at_bottom, float edge_offset)
{
    // Right side, so a notice never covers the settings overlay or the range hint at the top left.
    const ImGuiIO* io = igGetIO_Nil();
    const float margin = OVERLAY_EDGE_MARGIN * ui_scale();
    const ImVec2_c position = {io->DisplaySize.x - margin, at_bottom ? io->DisplaySize.y - margin - edge_offset : margin + edge_offset};
    const ImVec2_c pivot = {1.0f, at_bottom ? 1.0f : 0.0f};
    igSetNextWindowPos(position, ImGuiCond_Always, pivot);
    igSetNextWindowBgAlpha(0.75f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                   ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav;
    if (igBegin(window_id, NULL, flags))
    {
        igTextUnformatted(text, NULL);
    }
    igEnd();
}

// One button with a hotkey tooltip. Returns true when clicked.
static bool hover_controls_button(const char* label, const char* tooltip)
{
    igSameLine(0.0f, -1.0f);
    const bool clicked = igButton(label, overlay_zero_size);
    if (igIsItemHovered(0))
    {
        igSetTooltip("%s", tooltip);
    }
    return clicked;
}

// Icon size and the space between the icons, in unscaled pixels.
#define PANEL_ICON_SIZE 58.0f
#define PANEL_ICON_SPACING 14.0f
// Room on both sides of the icons, for the shadow on the left and the dot of an open panel on the right.
#define PANEL_ICON_MARGIN 14.0f

// Toggles *is_open on a click.
static void panel_icon_button(const char* id, UiAppIcon icon, float size, const char* tooltip, bool* is_open)
{
    const ImVec2_c corner = igGetCursorScreenPos();
    if (ui_app_icon_button(id, icon, size, *is_open))
    {
        *is_open = !*is_open;
    }
    if (igIsItemHovered(0))
    {
        // Left of the column. At the mouse it would cover the icon below.
        const ImVec2_c tooltip_position = {corner.x - 12.0f * ui_scale(), corner.y + size * 0.5f};
        const ImVec2_c tooltip_pivot = {1.0f, 0.5f};
        igSetNextWindowPos(tooltip_position, ImGuiCond_Always, tooltip_pivot);
        igSetTooltip("%s", tooltip);
    }
}

// Centered on the right edge, but clear of the buttons above and below, and smaller in a window too low for all of them.
static void settings_draw_panel_icons(Settings* settings, float minimum_top, float maximum_bottom)
{
    const ImGuiIO* io = igGetIO_Nil();
    const float scale = ui_scale();
    const float spacing = PANEL_ICON_SPACING * scale;
    const float margin = PANEL_ICON_MARGIN * scale;
    const float free_height = maximum_bottom - minimum_top - 2.0f * margin - (float)(PANEL_COUNT - 1) * spacing;
    const float size = SDL_clamp(free_height / (float)PANEL_COUNT, 28.0f, PANEL_ICON_SIZE * scale);
    const float height = (float)PANEL_COUNT * size + (float)(PANEL_COUNT - 1) * spacing + 2.0f * margin;
    const float top = SDL_max(SDL_min((io->DisplaySize.y - height) * 0.5f, maximum_bottom - height), minimum_top);
    const ImVec2_c position = {io->DisplaySize.x - 4.0f * scale, top};
    const ImVec2_c pivot = {1.0f, 0.0f};
    const ImVec2_c padding = {margin, margin};
    const ImVec2_c spacing_vector = {spacing, spacing};
    igSetNextWindowPos(position, ImGuiCond_Always, pivot);
    igPushStyleVar_Vec2(ImGuiStyleVar_WindowPadding, padding);
    igPushStyleVar_Vec2(ImGuiStyleVar_ItemSpacing, spacing_vector);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                   ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoBackground;
    const bool is_shown = igBegin("Panel icons", NULL, flags);
    igPopStyleVar(2); // Only for the column, not for the tooltips.
    igPushStyleVar_Vec2(ImGuiStyleVar_ItemSpacing, spacing_vector);
    if (is_shown)
    {
        panel_icon_button("##Settings", UI_APP_ICON_SETTINGS, size, "Settings (F1)", &settings->overlay_visible);
        panel_icon_button("##Log", UI_APP_ICON_LOG, size, "Log (the key left of 1)", &settings->log_panel_visible);
        panel_icon_button("##Notes", UI_APP_ICON_NOTES, size, "Notes", &settings->notes_panel_visible);
    }
    igPopStyleVar(1);
    igEnd();
}

HoverControlsResult settings_draw_hover_controls(Settings* settings, float bottom_inset)
{
    HoverControlsResult result = {HOVER_CONTROLS_ACTION_NONE, 0.0f, 0.0f};
    const ImGuiIO* io = igGetIO_Nil();
    const float margin = OVERLAY_EDGE_MARGIN * ui_scale();
    const ImVec2_c position = {io->DisplaySize.x - margin, margin};
    const ImVec2_c pivot = {1.0f, 0.0f};
    igSetNextWindowPos(position, ImGuiCond_Always, pivot);
    igSetNextWindowBgAlpha(0.75f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                   ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_NoNav;
    if (igBegin("Hover controls", NULL, flags))
    {
        // The first button starts the row, the helper puts the rest on the same line.
        if (igButton("Screenshot", overlay_zero_size))
        {
            result.action = HOVER_CONTROLS_ACTION_SCREENSHOT;
        }
        if (igIsItemHovered(0))
        {
            igSetTooltip("F12");
        }
        if (hover_controls_button(settings->fullscreen ? "Windowed" : "Fullscreen", "F11 or Alt+Enter"))
        {
            settings->fullscreen = !settings->fullscreen;
        }
        if (settings->fullscreen && hover_controls_button("Minimize", "Minimize the window"))
        {
            result.action = HOVER_CONTROLS_ACTION_MINIMIZE;
        }
        if (settings->fullscreen && hover_controls_button("Exit", "Alt+F4"))
        {
            result.action = HOVER_CONTROLS_ACTION_QUIT;
        }
        const ImVec2_c size = igGetWindowSize();
        result.top_height = size.y + 6.0f * ui_scale();
    }
    igEnd();
    // Away from the bar, so nobody hides everything when reaching for "Exit".
    const ImVec2_c hide_position = {io->DisplaySize.x - margin, io->DisplaySize.y - margin - bottom_inset};
    const ImVec2_c hide_pivot = {1.0f, 1.0f};
    igSetNextWindowPos(hide_position, ImGuiCond_Always, hide_pivot);
    igSetNextWindowBgAlpha(0.75f);
    if (igBegin("Hide control", NULL, flags))
    {
        if (igButton("Hide", overlay_zero_size))
        {
            result.action = HOVER_CONTROLS_ACTION_HIDE;
        }
        const ImVec2_c size = igGetWindowSize();
        if (igIsItemHovered(0))
        {
            // Left of the button. Below the mouse the taskbar would cover it.
            const ImVec2_c tooltip_position = {hide_position.x - size.x - 6.0f * ui_scale(), hide_position.y - size.y * 0.5f};
            const ImVec2_c tooltip_pivot = {1.0f, 0.5f};
            igSetNextWindowPos(tooltip_position, ImGuiCond_Always, tooltip_pivot);
            igSetTooltip("Hide the buttons and every window that is not pinned");
        }
        result.bottom_height = bottom_inset + size.y + 6.0f * ui_scale();
    }
    igEnd();
    settings_draw_panel_icons(settings, margin + result.top_height, io->DisplaySize.y - margin - result.bottom_height);
    return result;
}

static bool licenses_are_visible = false;

// The executable is all that a release ships, so it shows the license texts itself.
static void overlay_draw_licenses(void)
{
    const ImGuiViewport* viewport = igGetMainViewport();
    const ImVec2_c size = {viewport->WorkSize.x * 0.6f, viewport->WorkSize.y * 0.7f};
    const ImVec2_c position = {viewport->WorkPos.x + (viewport->WorkSize.x - size.x) * 0.5f,
                               viewport->WorkPos.y + (viewport->WorkSize.y - size.y) * 0.5f};
    igSetNextWindowPos(position, ImGuiCond_FirstUseEver, overlay_zero_size);
    igSetNextWindowSize(size, ImGuiCond_FirstUseEver);
    if (igBegin("Licenses", NULL, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse |
                                      (licenses_were_open ? ImGuiWindowFlags_NoFocusOnAppearing : 0)))
    {
        window_draw_header("Licenses", &licenses_are_visible, NULL);
        igBeginChild_Str("Texts", overlay_zero_size, ImGuiChildFlags_None, ImGuiWindowFlags_HorizontalScrollbar);
        for (int index = 0; index < embedded_license_count; ++index)
        {
            if (igCollapsingHeader_TreeNodeFlags(embedded_licenses[index].name, ImGuiTreeNodeFlags_None))
            {
                igTextUnformatted(embedded_licenses[index].text, NULL);
            }
        }
        igEndChild();
    }
    igEnd();
}

// The smallest size of a panel, in unscaled pixels.
#define PANEL_MIN_WIDTH 420.0f
#define PANEL_MIN_HEIGHT 200.0f

// Session state of a panel. UI thread only.
typedef struct PanelSession
{
    ImVec2_c display_size; // Window size and UI scale of the last draw. A change places the panel again.
    float scale;
    ImVec2_c position;
    ImVec2_c size;
    bool is_see_through; // In this draw.
    bool was_open;       // In the last draw, or hidden since.
} PanelSession;

static PanelSession panel_sessions[PANEL_COUNT];

static float panel_minimum_width(void)
{
    return SDL_min(PANEL_MIN_WIDTH * ui_scale(), igGetIO_Nil()->DisplaySize.x);
}

static float panel_minimum_height(void)
{
    return SDL_min(PANEL_MIN_HEIGHT * ui_scale(), igGetIO_Nil()->DisplaySize.y);
}

// The width between the left edge and the icon column.
static float panel_free_width(void)
{
    return igGetIO_Nil()->DisplaySize.x - (PANEL_ICON_SIZE + 2.0f * PANEL_ICON_MARGIN) * ui_scale();
}

// Begins a panel's window. While it is kept on screen the video shows through it, and it takes no input while idle, that is
// without the hover controls. default_position and default_size place it until
// the user does. It has no title bar: panel_draw_header draws one, and any empty space moves it. Call panel_end in any case.
static bool panel_begin(const Settings* settings, PanelId panel, const char* title, ImVec2_c default_position,
                        ImVec2_c default_size, bool controls_are_shown)
{
    const PanelLayout* layout = &settings->panels[panel];
    PanelSession* session = &panel_sessions[panel];
    const ImVec2_c display_size = igGetIO_Nil()->DisplaySize;
    const float scale = ui_scale();
    const bool is_placed_again =
        session->display_size.x != display_size.x || session->display_size.y != display_size.y || session->scale != scale;
    session->display_size = display_size;
    session->scale = scale;
    const ImGuiCond condition = is_placed_again ? ImGuiCond_Always : ImGuiCond_FirstUseEver;
    if (layout->has_place)
    {
        // The pivot makes the anchor a share of the free space.
        const ImVec2_c pivot = {layout->anchor_x, layout->anchor_y};
        const ImVec2_c position = {display_size.x * layout->anchor_x, display_size.y * layout->anchor_y};
        igSetNextWindowPos(position, condition, pivot);
    }
    else
    {
        igSetNextWindowPos(default_position, condition, overlay_zero_size);
    }
    const bool has_size = layout->has_place && layout->width > 0.0f && layout->height > 0.0f;
    const ImVec2_c size = {SDL_min(has_size ? layout->width * scale : default_size.x, display_size.x),
                           SDL_min(has_size ? layout->height * scale : default_size.y, display_size.y)};
    igSetNextWindowSize(size, condition);
    const ImVec2_c minimum_size = {panel_minimum_width(), panel_minimum_height()};
    igSetNextWindowSizeConstraints(minimum_size, display_size, NULL, NULL);
    const bool is_idle = layout->is_kept_on_screen && !controls_are_shown;
    // Kept, because the pin and the slider in the header change the layout during the draw.
    session->is_see_through = layout->is_kept_on_screen;
    const float opacity = (float)layout->opacity_percent / 100.0f;
    if (session->is_see_through)
    {
        igSetNextWindowBgAlpha(opacity);
        ui_begin_see_through(opacity);
    }
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse;
    flags |= is_idle ? ImGuiWindowFlags_NoInputs : 0;
    // Only a panel that was just opened comes to the front, not one that was hidden or that comes back at launch.
    flags |= is_idle || session->was_open ? ImGuiWindowFlags_NoFocusOnAppearing : 0;
    return igBegin(title, NULL, flags);
}

static void panel_draw_header(Settings* settings, PanelId panel, const char* title, bool* is_open)
{
    window_draw_header(title, is_open, &settings->panels[panel]);
}

// Ends the panel's window and records where the user dragged it.
static void panel_end(Settings* settings, PanelId panel)
{
    PanelLayout* layout = &settings->panels[panel];
    PanelSession* session = &panel_sessions[panel];
    const ImVec2_c position = igGetWindowPos();
    const ImVec2_c size = igGetWindowSize();
    const bool is_focused = igIsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    const bool has_moved = position.x != session->position.x || position.y != session->position.y ||
                           size.x != session->size.x || size.y != session->size.y;
    session->position = position;
    session->size = size;
    if (has_moved && is_focused && igIsMouseDragging(ImGuiMouseButton_Left, -1.0f))
    {
        const float free_width = session->display_size.x - size.x;
        const float free_height = session->display_size.y - size.y;
        layout->has_place = true;
        layout->anchor_x = free_width > 0.0f ? SDL_clamp(position.x / free_width, 0.0f, 1.0f) : 0.0f;
        layout->anchor_y = free_height > 0.0f ? SDL_clamp(position.y / free_height, 0.0f, 1.0f) : 0.0f;
        layout->width = size.x / session->scale;
        layout->height = size.y / session->scale;
    }
    igEnd();
    if (session->is_see_through)
    {
        ui_end_see_through();
    }
}

// Sections of the settings panel, in the order of the sidebar.
typedef enum OverlaySection
{
    OVERLAY_SECTION_VIDEO = 0,
    OVERLAY_SECTION_AUDIO,
    OVERLAY_SECTION_COLOR,
    OVERLAY_SECTION_PICTURE,
    OVERLAY_SECTION_WINDOW,
    OVERLAY_SECTION_SCREENSHOTS,
    OVERLAY_SECTION_UPDATES,
    OVERLAY_SECTION_STATUS,
    OVERLAY_SECTION_COUNT
} OverlaySection;

static const char* const overlay_section_names[OVERLAY_SECTION_COUNT] = {"Video",  "Audio",       "Color",   "Picture",
                                                                   "Window", "Screenshots", "Updates", "Status"};
static const UiGlyph overlay_section_glyphs[OVERLAY_SECTION_COUNT] = {UI_GLYPH_VIDEO,  UI_GLYPH_AUDIO,       UI_GLYPH_COLOR,
                                                                UI_GLYPH_PICTURE, UI_GLYPH_WINDOW,     UI_GLYPH_SCREENSHOTS,
                                                                UI_GLYPH_UPDATES, UI_GLYPH_STATUS};

// UI thread only, kept for the session.
static OverlaySection overlay_section = OVERLAY_SECTION_VIDEO; // The one at the top of the page. The sidebar marks it.
static int overlay_section_to_show = -1;                       // Clicked in the sidebar. -1 = none.
static bool overlay_is_picture_dragged; // A slider that changes the picture was held in the last draw.

static void overlay_draw_sidebar(const OverlayStatus* status)
{
    ui_space(10.0f);
    for (int section_index = 0; section_index < OVERLAY_SECTION_COUNT; ++section_index)
    {
        const bool has_mark = (section_index == OVERLAY_SECTION_UPDATES && status->available_version[0] != '\0') ||
                              (section_index == OVERLAY_SECTION_STATUS && status->is_under_delivering);
        if (ui_navigation_item(overlay_section_names[section_index], overlay_section_glyphs[section_index],
                               section_index == (int)overlay_section, has_mark))
        {
            overlay_section_to_show = section_index;
        }
    }
    // The build at the bottom, or below the sections when they need the whole height.
    char build[64];
    SDL_snprintf(build, sizeof(build), "%s (%s)", status->app_version, status->app_commit);
    const float bottom_height = 34.0f * ui_scale();
    ui_space(8.0f);
    igSetCursorPosX(22.0f * ui_scale()); // In line with the icons.
    igSetCursorPosY(SDL_max(igGetCursorPosY(), igGetWindowHeight() - bottom_height));
    ui_hint(build);
    ui_space(8.0f);
}

static void overlay_draw_section(Settings* settings, const DeviceCatalog* catalog, const SettingsStore* store,
                                 const OverlayStatus* status, OverlaySection section)
{
    const bool has_camera = device_catalog_find_camera(catalog, settings->camera_id) != NULL;
    switch (section)
    {
    case OVERLAY_SECTION_VIDEO:
        overlay_draw_video_controls(settings, catalog, store, status->slow_mode_count);
        break;
    case OVERLAY_SECTION_AUDIO:
        overlay_draw_audio_controls(settings, catalog);
        break;
    case OVERLAY_SECTION_COLOR:
        ui_section_title("Signal");
        overlay_draw_color_controls(settings);
        if (has_camera)
        {
            ui_section_title("White balance");
            overlay_draw_white_balance_controls(settings, status);
        }
        break;
    case OVERLAY_SECTION_PICTURE:
        if (has_camera)
        {
            ui_section_title("Adjust");
            overlay_draw_adjust_controls(settings);
            overlay_draw_picture_reset(settings);
        }
        ui_section_title("Scaling");
        overlay_draw_scaling_controls(settings);
        ui_section_title("Cleanup");
        overlay_draw_cleanup_controls(settings);
        break;
    case OVERLAY_SECTION_WINDOW:
        overlay_draw_window_controls(settings);
        ui_section_title("Shortcuts");
        ui_row_text("Settings", "F1");
        ui_row_text("Log", "The key left of 1");
        ui_row_text("Fullscreen", "F11 or Alt+Enter");
        ui_row_text("Screenshot", "F12");
        ui_row_text("Close the front window", "Esc");
        ui_hint("Move the mouse over the video for the buttons, icons and open windows. Pinned windows stay.");
        break;
    case OVERLAY_SECTION_SCREENSHOTS:
        overlay_draw_screenshot_controls(settings);
        break;
    case OVERLAY_SECTION_UPDATES:
        overlay_draw_update_controls(settings, status);
        ui_section_title("About");
        if (igButton("Licenses", overlay_zero_size))
        {
            licenses_are_visible = !licenses_are_visible;
        }
        break;
    case OVERLAY_SECTION_STATUS:
        overlay_draw_status(status);
        if (igButton(settings->log_panel_visible ? "Hide log" : "Show log", overlay_zero_size))
        {
            settings->log_panel_visible = !settings->log_panel_visible;
        }
        break;
    default:
        break;
    }
}

// All sections below each other. Scrolls to the one clicked in the sidebar and records which one is at the top.
static void overlay_draw_page(Settings* settings, const DeviceCatalog* catalog, const SettingsStore* store,
                              const OverlayStatus* status)
{
    const float scale = ui_scale();
    const float first_y = igGetCursorPosY(); // The page's top padding.
    const float scroll_y = igGetScrollY();
    float section_y = first_y;
    for (int section_index = 0; section_index < OVERLAY_SECTION_COUNT; ++section_index)
    {
        if (section_index > 0)
        {
            ui_space(24.0f);
        }
        section_y = igGetCursorPosY();
        // A little early, so rounding does not leave the section before marked after a click.
        if (section_index == 0 || scroll_y + 8.0f * scale >= section_y - first_y)
        {
            overlay_section = (OverlaySection)section_index;
        }
        if (section_index == overlay_section_to_show)
        {
            igSetScrollY_Float(section_y - first_y);
        }
        igPushID_Int(section_index); // Sections may use the same labels.
        ui_page_title(overlay_section_names[section_index]);
        overlay_draw_section(settings, catalog, store, status, (OverlaySection)section_index);
        igPopID();
        const bool is_slider_dragged = ui_take_slider_drag();
        if (section_index == OVERLAY_SECTION_COLOR || section_index == OVERLAY_SECTION_PICTURE)
        {
            overlay_is_picture_dragged = is_slider_dragged || overlay_is_picture_dragged;
        }
    }
    overlay_section_to_show = -1;
    // Space below, so that the last section reaches the top as well.
    const ImVec2_c rest = {0.0f, igGetWindowHeight() - (igGetCursorPosY() - section_y) - 2.0f * first_y};
    if (rest.y > 0.0f)
    {
        igDummy(rest);
    }
}

void settings_draw_overlay(Settings* settings, const DeviceCatalog* catalog, const SettingsStore* store,
                           const OverlayStatus* status, bool controls_are_shown)
{
    const float scale = ui_scale();
    const float margin = OVERLAY_EDGE_MARGIN * scale;
    const ImVec2_c display_size = igGetIO_Nil()->DisplaySize;
    // Centered beside the icon column, and below the buttons at the top right, which would cover its close button.
    const float top = HOVER_CONTROLS_BOTTOM * scale;
    const float free_width = panel_free_width();
    const ImVec2_c size = {SDL_max(SDL_min(880.0f * scale, free_width - 2.0f * margin), panel_minimum_width()),
                           SDL_max(SDL_min(580.0f * scale, display_size.y - top - margin), panel_minimum_height())};
    const ImVec2_c position = {SDL_max((free_width - size.x) * 0.5f, margin), SDL_max((display_size.y - size.y) * 0.5f, SDL_min(top, display_size.y - size.y))};
    const ImVec2_c page_padding = {28.0f * scale, 22.0f * scale};
    const ImVec2_c popup_padding = igGetStyle()->WindowPadding;
    // Out of the way of the picture while a slider changes it. The slider's own row stays.
    igPushStyleVar_Float(ImGuiStyleVar_Alpha, overlay_is_picture_dragged ? 0.12f : 1.0f);
    overlay_is_picture_dragged = false;
    igPushStyleVar_Vec2(ImGuiStyleVar_WindowPadding, overlay_zero_size);
    const bool is_shown = panel_begin(settings, PANEL_SETTINGS, "Capture Viewer", position, size, controls_are_shown);
    if (is_shown)
    {
        igPushStyleVar_Vec2(ImGuiStyleVar_WindowPadding, popup_padding);
        panel_draw_header(settings, PANEL_SETTINGS, "Settings", &settings->overlay_visible);
        igPopStyleVar(1);
        igSetCursorPosX(0.0f);
        igSetCursorPosY(WINDOW_HEADER_HEIGHT * scale);
        // The two parts scroll on their own. The sidebar gives way in a narrow window.
        const ImVec2_c sidebar_size = {SDL_min(210.0f * scale, igGetWindowWidth() * 0.4f), 0.0f};
        const ImVec2_c no_spacing = {0.0f, 0.0f};
        const ImVec2_c spacing = igGetStyle()->ItemSpacing;
        igPushStyleVar_Vec2(ImGuiStyleVar_ItemSpacing, no_spacing);
        if (igBeginChild_Str("Sidebar", sidebar_size, ImGuiChildFlags_None, 0))
        {
            overlay_draw_sidebar(status);
        }
        igEndChild();
        const ImVec2_c line_start = {igGetItemRectMax().x, igGetItemRectMin().y};
        const ImVec2_c line_end = {line_start.x + 1.0f, igGetItemRectMax().y};
        ImDrawList_AddRectFilled(igGetWindowDrawList(), line_start, line_end, igGetColorU32_Col(ImGuiCol_Border, 1.0f), 0.0f, 0);
        igSameLine(0.0f, 1.0f);
        igBeginGroup();
        igPushStyleVar_Vec2(ImGuiStyleVar_WindowPadding, page_padding);
        const bool has_range_notice = status->range_switched_by_detection;
        const bool has_update_notice = status->available_version[0] != '\0' && !settings->update_popup_visible;
        // Above the page, so they show wherever it is scrolled to.
        if (has_range_notice || has_update_notice)
        {
            if (igBeginChild_Str("Notices", overlay_zero_size, ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_AutoResizeY, 0))
            {
                igPushStyleVar_Vec2(ImGuiStyleVar_ItemSpacing, spacing);
                if (has_range_notice)
                {
                    overlay_draw_range_switch_notice(settings);
                }
                if (has_update_notice)
                {
                    overlay_draw_update_notice(settings, status);
                }
                igPopStyleVar(1);
            }
            igEndChild();
            igSeparator();
        }
        const bool is_page_shown = igBeginChild_Str("Page", overlay_zero_size, ImGuiChildFlags_AlwaysUseWindowPadding, 0);
        igPopStyleVar(2);
        igPushStyleVar_Vec2(ImGuiStyleVar_WindowPadding, popup_padding); // For open lists and tooltips.
        if (is_page_shown)
        {
            overlay_draw_page(settings, catalog, store, status);
        }
        igPopStyleVar(1);
        igEndChild();
        igEndGroup();
    }
    panel_end(settings, PANEL_SETTINGS);
    igPopStyleVar(2);
    if (licenses_are_visible && controls_are_shown) // It has no pin of its own.
    {
        overlay_draw_licenses();
    }
}

// Log panel filters. UI thread only, kept for the session.
static int log_panel_level_index = 0;
static char log_panel_filter[128];
static bool log_panel_auto_scroll = true;

static const char* const log_panel_level_names[] = {"All", "Info and up", "Warnings and errors", "Errors"};
static const SDL_LogPriority log_panel_level_minimums[] = {SDL_LOG_PRIORITY_TRACE, SDL_LOG_PRIORITY_INFO,
                                                           SDL_LOG_PRIORITY_WARN, SDL_LOG_PRIORITY_ERROR};

static bool log_panel_shows(const LogEntry* entry)
{
    if (entry->priority < log_panel_level_minimums[log_panel_level_index])
    {
        return false;
    }
    return log_panel_filter[0] == '\0' || SDL_strcasestr(entry->text, log_panel_filter) != NULL ||
           SDL_strcasestr(log_channel_name(entry->category), log_panel_filter) != NULL;
}

static void log_panel_draw_line(const LogEntry* entry)
{
    char line[LOG_ENTRY_TEXT_CAPACITY + 48];
    // In words too, because not everyone can tell the colors apart.
    const char* level = entry->priority >= SDL_LOG_PRIORITY_ERROR ? "Error: " : entry->priority == SDL_LOG_PRIORITY_WARN ? "Warning: " : "";
    SDL_snprintf(line, sizeof(line), "%9.3f  %-11s %s%s", (double)entry->time_ns / (double)SDL_NS_PER_SECOND,
                 log_channel_name(entry->category), level, entry->text);
    if (entry->priority >= SDL_LOG_PRIORITY_ERROR)
    {
        igPushStyleColor_Vec4(ImGuiCol_Text, ui_color(UI_COLOR_ERROR));
    }
    else if (entry->priority == SDL_LOG_PRIORITY_WARN)
    {
        igPushStyleColor_Vec4(ImGuiCol_Text, ui_color(UI_COLOR_WARNING));
    }
    else if (entry->priority < SDL_LOG_PRIORITY_INFO)
    {
        igPushStyleColor_Vec4(ImGuiCol_Text, igGetStyle()->Colors[ImGuiCol_TextDisabled]);
    }
    else
    {
        igPushStyleColor_Vec4(ImGuiCol_Text, igGetStyle()->Colors[ImGuiCol_Text]);
    }
    igTextUnformatted(line, NULL);
    igPopStyleColor(1);
}

void settings_draw_log_panel(Settings* settings, bool controls_are_shown)
{
    const float scale = ui_scale();
    const float margin = OVERLAY_EDGE_MARGIN * scale;
    const ImGuiViewport* viewport = igGetMainViewport();
    const float free_width = panel_free_width();
    const ImVec2_c size = {SDL_max(SDL_min(viewport->WorkSize.x * 0.6f, free_width - margin), panel_minimum_width()),
                           SDL_max(viewport->WorkSize.y * 0.35f, panel_minimum_height())};
    const ImVec2_c position = {SDL_max(free_width - size.x, 0.0f), SDL_max(viewport->WorkSize.y - size.y - margin, 0.0f)};
    if (panel_begin(settings, PANEL_LOG, "Log", position, size, controls_are_shown))
    {
        panel_draw_header(settings, PANEL_LOG, "Log", &settings->log_panel_visible);
        const ImGuiStyle* style = igGetStyle();
        const float checkbox_size = ui_checkbox_size();
        const float buttons_width = checkbox_size + style->ItemInnerSpacing.x + igCalcTextSize("Auto-scroll", NULL, false, -1.0f).x +
                                    igCalcTextSize("Clear", NULL, false, -1.0f).x + 2.0f * style->FramePadding.x +
                                    2.0f * style->ItemSpacing.x;
        igSetNextItemWidth(SDL_min(170.0f * scale, igGetContentRegionAvail().x * 0.3f));
        igCombo_Str_arr("##Level", &log_panel_level_index, log_panel_level_names, (int)SDL_arraysize(log_panel_level_names), -1);
        igSameLine(0.0f, -1.0f);
        // The filter gives way in a narrow panel.
        igSetNextItemWidth(SDL_clamp(igGetContentRegionAvail().x - buttons_width, 40.0f * scale, 220.0f * scale));
        igInputTextWithHint("##Filter", "Filter text or channel", log_panel_filter, sizeof(log_panel_filter), 0, NULL, NULL);
        igSameLine(0.0f, -1.0f);
        const float row_y = igGetCursorPosY();
        igSetCursorPosY(row_y + (igGetFrameHeight() - checkbox_size) * 0.5f);
        ui_checkbox("Auto-scroll", &log_panel_auto_scroll);
        igSameLine(0.0f, -1.0f);
        igSetCursorPosY(row_y);
        if (igButton("Clear", overlay_zero_size))
        {
            log_history_clear();
        }
        const char* file_path = log_file_path();
        if (file_path[0] != '\0')
        {
            igPushFont(NULL, 13.0f);
            igTextDisabled("Also written to %s", file_path);
            igPopFont();
        }
        igSeparator();
        if (igBeginChild_Str("Log lines", overlay_zero_size, ImGuiChildFlags_None, ImGuiWindowFlags_HorizontalScrollbar))
        {
            ui_push_monospace_font(); // Keeps the columns.
            // No logging until the unlock below, see log_history_lock.
            log_history_lock();
            static int shown_indices[LOG_HISTORY_CAPACITY];
            int shown_count = 0;
            const int count = log_history_count();
            for (int index = 0; index < count; ++index)
            {
                if (log_panel_shows(log_history_entry(index)))
                {
                    shown_indices[shown_count++] = index;
                }
            }
            ImGuiListClipper* clipper = ImGuiListClipper_ImGuiListClipper();
            ImGuiListClipper_Begin(clipper, shown_count, -1.0f);
            while (ImGuiListClipper_Step(clipper))
            {
                for (int row = clipper->DisplayStart; row < clipper->DisplayEnd; ++row)
                {
                    log_panel_draw_line(log_history_entry(shown_indices[row]));
                }
            }
            ImGuiListClipper_destroy(clipper);
            log_history_unlock();
            igPopFont();
            // Follows new lines only while scrolled to the bottom, so scrolling up to read holds still.
            if (log_panel_auto_scroll && igGetScrollY() >= igGetScrollMaxY())
            {
                igSetScrollHereY(1.0f);
            }
        }
        igEndChild();
    }
    panel_end(settings, PANEL_LOG);
}

// Notes panel (issue #115)

typedef enum NotesDialog
{
    NOTES_DIALOG_NONE = 0,
    NOTES_DIALOG_ADD_SECTION,
    NOTES_DIALOG_ADD_PAGE,
    NOTES_DIALOG_RENAME,
    NOTES_DIALOG_DELETE
} NotesDialog;

// UI thread only, kept for the session.
typedef struct NotesPanelSession
{
    NotesDialog dialog;
    bool is_dialog_requested; // Opens it in this draw, outside the lists' ID scopes.
    NotesKey dialog_key;      // What it acts on. For a new page, its section.
    char dialog_name[NOTES_NAME_CAPACITY];
    bool is_name_refused; // Puts the cursor back in the name field.
    char task_text[1024]; // What is typed in "Add an item".
    char section[NOTES_NAME_CAPACITY]; // Where "New page" adds one: the section used last.
} NotesPanelSession;

static NotesPanelSession notes_session;

static void notes_panel_request_dialog(NotesDialog dialog, const NotesKey* key)
{
    notes_session.dialog = dialog;
    notes_session.is_dialog_requested = true;
    notes_session.dialog_key = *key;
    const char* name = dialog != NOTES_DIALOG_RENAME ? "" : key->page[0] != '\0' ? key->page : key->section;
    SDL_strlcpy(notes_session.dialog_name, name, sizeof(notes_session.dialog_name));
}

// The pin mark and the "..." menu at the right end of a row, for the item just drawn. Changes to the notes go to
// notes_session or out_pin_change, because the lists are being walked.
static void notes_panel_draw_row_tools(const Notes* notes, const NotesKey* key, NotesKey* out_pin_change)
{
    const float scale = ui_scale();
    const ImVec2_c row_min = igGetItemRectMin();
    const ImVec2_c row_max = igGetItemRectMax();
    const bool is_pinned = notes_is_pinned(notes, key);
    const char* menu = "Row menu";
    if (igIsItemClicked(ImGuiMouseButton_Right))
    {
        igOpenPopup_Str(menu, 0);
    }
    const float button_width = 24.0f * scale;
    if (is_pinned)
    {
        const float height = row_max.y - row_min.y;
        const ImVec2_c head = {row_max.x - button_width - 8.0f * scale, row_min.y + height * 0.38f};
        const ImVec2_c tip = {head.x, row_min.y + height * 0.8f};
        const ImU32 color = igGetColorU32_Col(ImGuiCol_CheckMark, 1.0f);
        ImDrawList_AddCircleFilled(igGetWindowDrawList(), head, height * 0.17f, color, 0);
        ImDrawList_AddLine(igGetWindowDrawList(), head, tip, color, 1.5f * scale, 0);
    }
    // Also while the button is held down, or it would vanish before the click ends.
    const bool is_hovered = igIsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) && igIsMouseHoveringRect(row_min, row_max, true);
    if (is_hovered || igIsPopupOpen_Str(menu, 0))
    {
        igSameLine(row_max.x - igGetWindowPos().x - button_width, -1.0f);
        if (igSmallButton("..."))
        {
            igOpenPopup_Str(menu, 0);
        }
    }
    if (igBeginPopup(menu, 0))
    {
        if (key->page[0] == '\0' && igMenuItem_Bool("New page", NULL, false, true))
        {
            notes_panel_request_dialog(NOTES_DIALOG_ADD_PAGE, key);
        }
        if (igMenuItem_Bool("Pin to top", NULL, is_pinned, true))
        {
            *out_pin_change = *key;
        }
        if (igMenuItem_Bool("Rename", NULL, false, true))
        {
            notes_panel_request_dialog(NOTES_DIALOG_RENAME, key);
        }
        if (igMenuItem_Bool("Delete", NULL, false, true))
        {
            notes_panel_request_dialog(NOTES_DIALOG_DELETE, key);
        }
        igEndPopup();
    }
}

static NotesKey notes_panel_key(const char* section, const char* page)
{
    NotesKey key;
    SDL_zero(key);
    SDL_strlcpy(key.section, section, sizeof(key.section));
    SDL_strlcpy(key.page, page, sizeof(key.page));
    return key;
}

// Names go through "%s", because a "##" in a label would hide the rest of it.
static void notes_panel_draw_lists(Notes* notes)
{
    NotesKey page_to_open;
    NotesKey pin_change;
    SDL_zero(page_to_open);
    SDL_zero(pin_change);
    const ImGuiTreeNodeFlags row_flags = ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_AllowOverlap;
    const ImGuiTreeNodeFlags page_flags = row_flags | ImGuiTreeNodeFlags_Leaf | ImGuiTreeNodeFlags_NoTreePushOnOpen;

    bool has_recents = false;
    for (int recent_index = 0; recent_index < notes->marks->recent_count; ++recent_index)
    {
        const NotesKey* recent = &notes->marks->recents[recent_index];
        if (!notes_has_page(notes, recent))
        {
            continue; // Gone, or on a drive that is not there now.
        }
        if (!has_recents)
        {
            ui_section_title("Recents");
            has_recents = true;
        }
        igPushID_Int(recent_index);
        igTreeNodeEx_StrStr("##Recent", page_flags, "%s", recent->page);
        if (igIsItemClicked(ImGuiMouseButton_Left))
        {
            page_to_open = *recent;
        }
        if (igIsItemHovered(0))
        {
            igSetTooltip("In %s", recent->section);
        }
        igPopID();
    }

    ui_section_title("Sections");
    for (int section_index = 0; section_index < notes->section_count; ++section_index)
    {
        const NotesSection* section = &notes->sections[section_index];
        const NotesKey section_key = notes_panel_key(section->name, "");
        igPushID_Str(section->name);
        const bool is_expanded = igTreeNodeEx_StrStr("##Section", row_flags | ImGuiTreeNodeFlags_DefaultOpen, "%s", section->name);
        if (igIsItemClicked(ImGuiMouseButton_Left))
        {
            SDL_strlcpy(notes_session.section, section->name, sizeof(notes_session.section));
        }
        notes_panel_draw_row_tools(notes, &section_key, &pin_change);
        for (int page_index = 0; is_expanded && page_index < section->page_count; ++page_index)
        {
            const NotesKey key = notes_panel_key(section->name, section->pages[page_index]);
            const bool is_open = notes->text != NULL && SDL_strcmp(notes->open.section, key.section) == 0 &&
                                 SDL_strcmp(notes->open.page, key.page) == 0;
            igPushID_Str(key.page);
            igTreeNodeEx_StrStr("##Page", page_flags | (is_open ? ImGuiTreeNodeFlags_Selected : 0), "%s", key.page);
            if (igIsItemClicked(ImGuiMouseButton_Left))
            {
                page_to_open = key;
            }
            notes_panel_draw_row_tools(notes, &key, &pin_change);
            igPopID();
        }
        if (is_expanded)
        {
            igTreePop();
        }
        igPopID();
    }

    if (pin_change.section[0] != '\0')
    {
        notes_set_pinned(notes, &pin_change, !notes_is_pinned(notes, &pin_change));
    }
    if (page_to_open.section[0] != '\0' && notes_open_page(notes, &page_to_open))
    {
        SDL_strlcpy(notes_session.section, page_to_open.section, sizeof(notes_session.section));
    }
}

// Asks for a name, or whether to delete.
static void notes_panel_draw_dialog(Notes* notes)
{
    const char* id = "Notes dialog";
    if (notes_session.is_dialog_requested)
    {
        notes_session.is_dialog_requested = false;
        notes->message[0] = '\0';
        igOpenPopup_Str(id, 0);
    }
    if (!igBeginPopup(id, 0))
    {
        return;
    }
    const NotesKey* key = &notes_session.dialog_key;
    const bool is_page = key->page[0] != '\0';
    const char* button = "Add";
    switch (notes_session.dialog)
    {
    case NOTES_DIALOG_ADD_SECTION:
        igTextUnformatted("New section", NULL);
        break;
    case NOTES_DIALOG_ADD_PAGE:
        igText("New page in %s", key->section);
        break;
    case NOTES_DIALOG_RENAME:
        igText("Rename %s", is_page ? key->page : key->section);
        button = "Rename";
        break;
    default:
        igText(is_page ? "Delete the page %s?" : "Delete the section %s and its pages?", is_page ? key->page : key->section);
        igTextDisabled("It moves to the Deleted folder in your notes folder.");
        button = "Delete";
        break;
    }
    bool is_confirmed = false;
    if (notes_session.dialog != NOTES_DIALOG_DELETE)
    {
        if (igIsWindowAppearing() || notes_session.is_name_refused)
        {
            igSetKeyboardFocusHere(0);
            notes_session.is_name_refused = false;
        }
        igSetNextItemWidth(260.0f * ui_scale());
        is_confirmed = igInputTextWithHint("##Name", "Name", notes_session.dialog_name, sizeof(notes_session.dialog_name),
                                           ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll, NULL, NULL);
    }
    if (notes->message[0] != '\0')
    {
        igTextUnformatted(notes->message, NULL);
    }
    is_confirmed = igButton(button, overlay_zero_size) || is_confirmed;
    igSameLine(0.0f, -1.0f);
    const bool is_canceled = igButton("Cancel", overlay_zero_size);
    bool is_done = is_canceled;
    if (is_confirmed && !is_canceled)
    {
        switch (notes_session.dialog)
        {
        case NOTES_DIALOG_ADD_SECTION:
            is_done = notes_add_section(notes, notes_session.dialog_name);
            break;
        case NOTES_DIALOG_ADD_PAGE:
            is_done = notes_add_page(notes, key->section, notes_session.dialog_name);
            break;
        case NOTES_DIALOG_RENAME:
            is_done = notes_rename(notes, key, notes_session.dialog_name);
            break;
        default:
            is_done = notes_delete(notes, key);
            break;
        }
    }
    if (is_done)
    {
        // Cancel leaves the dialog set, like a click beside it, and the panel then drops the message.
        if (!is_canceled)
        {
            notes_session.dialog = NOTES_DIALOG_NONE;
        }
        igCloseCurrentPopup();
    }
    else
    {
        notes_session.is_name_refused = is_confirmed;
    }
    igEndPopup();
}

// Grows the text buffer while typing. When out of memory it keeps the old size, and ImGui cuts the new text to fit.
static int notes_panel_resize_text(ImGuiInputTextCallbackData* data)
{
    Notes* notes = (Notes*)data->UserData;
    if (data->EventFlag == ImGuiInputTextFlags_CallbackResize)
    {
        // ImGui calls this for every edit, also when the text still fits.
        const size_t needed = (size_t)data->BufTextLen + 1;
        if (needed > notes->text_capacity)
        {
            const size_t capacity = needed * 2; // So typing does not reallocate for every letter.
            char* grown = (char*)SDL_realloc(notes->text, capacity);
            if (grown != NULL)
            {
                notes->text = grown;
                notes->text_capacity = capacity;
            }
        }
        data->Buf = notes->text;
        data->BufSize = (int)notes->text_capacity;
    }
    return 0;
}

// The open page with its task lines as checkboxes and all other lines as plain text.
// Ceiling: lays out every line on every draw. Upgrade: skip the lines out of view, once someone has thousands.
static void notes_panel_draw_checklist(Notes* notes)
{
    const ImGuiStyle* style = igGetStyle();
    const ImVec2_c list_size = {0.0f, -(igGetFrameHeight() + style->ItemSpacing.y)};
    if (igBeginChild_Str("Checklist", list_size, 0, 0))
    {
        size_t toggled_position = 0; // The bracket before a mark means 0 is never one.
        const char* line = notes->text;
        while (*line != '\0')
        {
            const char* line_end = SDL_strchr(line, '\n');
            const size_t length = line_end != NULL ? (size_t)(line_end - line) : SDL_strlen(line);
            const size_t position = (size_t)(line - notes->text);
            NotesTask task;
            if (notes_parse_task(line, length, &task))
            {
                const float indentation = (float)task.indentation * igGetFontSize() * 0.5f;
                if (task.indentation > 0) // igIndent takes 0 as its default width.
                {
                    igIndent(indentation);
                }
                igPushID_Int((int)position);
                bool is_done = task.is_done;
                bool is_toggled = ui_checkbox("##Done", &is_done);
                igSameLine(0.0f, style->ItemInnerSpacing.x); // The checkbox sets the height the text lines up with.
                igPushStyleColor_Vec4(ImGuiCol_Text, style->Colors[task.is_done ? ImGuiCol_TextDisabled : ImGuiCol_Text]);
                igTextWrapped("%.*s", (int)(length - task.text_offset), line + task.text_offset);
                igPopStyleColor(1);
                is_toggled = igIsItemClicked(ImGuiMouseButton_Left) || is_toggled;
                igPopID();
                if (task.indentation > 0)
                {
                    igUnindent(indentation);
                }
                if (is_toggled)
                {
                    toggled_position = position + task.mark_offset;
                }
            }
            else
            {
                igTextWrapped("%.*s", (int)length, line);
            }
            line += length + (line_end != NULL ? 1 : 0);
        }
        if (toggled_position > 0)
        {
            notes_toggle_task(notes, toggled_position, SDL_GetTicksNS());
        }
    }
    igEndChild();
    igSetNextItemWidth(-1.0f);
    if (igInputTextWithHint("##Add an item", "Add an item", notes_session.task_text, sizeof(notes_session.task_text),
                            ImGuiInputTextFlags_EnterReturnsTrue, NULL, NULL))
    {
        if (notes_add_task(notes, notes_session.task_text, SDL_GetTicksNS()))
        {
            notes_session.task_text[0] = '\0';
        }
        igSetKeyboardFocusHere(-1); // Enter ends typing. Most lists get more than one item.
    }
}

static void notes_panel_draw_page(Notes* notes)
{
    if (notes->save_error[0] != '\0')
    {
        igPushStyleColor_Vec4(ImGuiCol_Text, ui_color(UI_COLOR_WARNING));
        igTextWrapped("%s", notes->save_error);
        igPopStyleColor(1);
    }
    if (notes->message[0] != '\0' && notes_session.dialog == NOTES_DIALOG_NONE)
    {
        igTextWrapped("%s", notes->message);
    }
    if (notes->text == NULL)
    {
        igTextDisabled(notes->section_count == 0 ? "Add a section to start, then pages in it." : "Pick a page, or add one.");
        return;
    }
    igText("%s", notes->open.page);
    igSameLine(0.0f, -1.0f);
    igTextDisabled("in %s", notes->open.section);
    if (notes->is_checklist)
    {
        notes_panel_draw_checklist(notes);
        return;
    }
    // Escape makes the text field drop everything typed since it was clicked. A new ID ends the typing instead and
    // keeps the text.
    if (igIsKeyPressed_Bool(ImGuiKey_Escape, false))
    {
        ++notes->text_revision;
    }
    igPushID_Int(notes->text_revision); // The field holds its own copy while active, so replaced text needs a new one.
    const ImVec2_c size = {-1.0f, -1.0f};
    if (igInputTextMultiline("##Text", notes->text, notes->text_capacity, size,
                             ImGuiInputTextFlags_WordWrap | ImGuiInputTextFlags_CallbackResize, notes_panel_resize_text, notes))
    {
        notes_mark_edited(notes, SDL_GetTicksNS());
    }
    igPopID();
}

void settings_draw_notes_panel(Settings* settings, Notes* notes, bool controls_are_shown)
{
    const float scale = ui_scale();
    const ImGuiViewport* viewport = igGetMainViewport();
    const ImVec2_c size = {SDL_max(viewport->WorkSize.x * 0.5f, panel_minimum_width()),
                           SDL_max(viewport->WorkSize.y * 0.55f, panel_minimum_height())};
    const ImVec2_c position = {viewport->WorkPos.x + (viewport->WorkSize.x - size.x) * 0.5f,
                               viewport->WorkPos.y + (viewport->WorkSize.y - size.y) * 0.5f};
    if (panel_begin(settings, PANEL_NOTES, "Notes", position, size, controls_are_shown))
    {
        panel_draw_header(settings, PANEL_NOTES, "Notes", &settings->notes_panel_visible);
        const NotesKey no_key = notes_panel_key("", "");
        if (igButton("New section", overlay_zero_size))
        {
            notes_panel_request_dialog(NOTES_DIALOG_ADD_SECTION, &no_key);
        }
        igSameLine(0.0f, -1.0f);
        // The section used last, or the first one when that is gone.
        const char* page_section = notes->section_count > 0 ? notes->sections[0].name : "";
        for (int section_index = 0; section_index < notes->section_count; ++section_index)
        {
            const char* wanted = notes_session.section[0] != '\0' ? notes_session.section : notes->open.section;
            if (SDL_strcmp(notes->sections[section_index].name, wanted) == 0)
            {
                page_section = notes->sections[section_index].name;
            }
        }
        igBeginDisabled(notes->section_count == 0);
        if (igButton("New page", overlay_zero_size))
        {
            const NotesKey key = notes_panel_key(page_section, "");
            notes_panel_request_dialog(NOTES_DIALOG_ADD_PAGE, &key);
        }
        igEndDisabled();
        if (notes->text != NULL)
        {
            igSameLine(0.0f, -1.0f);
            const float checkbox_size = ui_checkbox_size();
            igSetCursorPosY(igGetCursorPosY() + (igGetFrameHeight() - checkbox_size) * 0.5f);
            ui_checkbox("Checklist", &notes->is_checklist);
            if (igIsItemHovered(0))
            {
                igSetTooltip("Shows lines like \"- [ ] item\" as checkboxes. Turn it off to edit the text.");
            }
        }

        const ImVec2_c lists_size = {size.x * 0.32f, 0.0f};
        const ImVec2_c minimum_size = {120.0f * scale, 0.0f};
        const ImVec2_c maximum_size = {SDL_max(igGetContentRegionAvail().x - 120.0f * scale, minimum_size.x), SDL_MAX_SINT16};
        igSetNextWindowSizeConstraints(minimum_size, maximum_size, NULL, NULL);
        if (igBeginChild_Str("Lists", lists_size, ImGuiChildFlags_Borders | ImGuiChildFlags_ResizeX, 0))
        {
            notes_panel_draw_lists(notes);
        }
        igEndChild();
        igSameLine(0.0f, -1.0f);
        if (igBeginChild_Str("Page", overlay_zero_size, 0, 0))
        {
            notes_panel_draw_page(notes);
        }
        igEndChild();
        notes_panel_draw_dialog(notes);
        if (notes_session.dialog != NOTES_DIALOG_NONE && !igIsPopupOpen_Str("Notes dialog", 0))
        {
            // Dismissed. What was wrong with the name does not matter any more.
            notes_session.dialog = NOTES_DIALOG_NONE;
            notes->message[0] = '\0';
        }
    }
    panel_end(settings, PANEL_NOTES);
}

bool settings_is_ui_busy(const Settings* settings)
{
    return settings->eyedropper_active || igIsAnyItemActive() || igIsPopupOpen_Str(NULL, ImGuiPopupFlags_AnyPopup);
}

bool settings_end_windows(const Settings* settings)
{
    if (igIsKeyPressed_Bool(ImGuiKey_Escape, false) && !window_order.is_escape_taken && window_order.closable_is_open != NULL)
    {
        *window_order.closable_is_open = false;
    }
    // Recorded for the next draw, because by then ImGui has already used the key to close a list or end the typing.
    const bool is_busy = settings_is_ui_busy(settings);
    window_order.is_escape_taken = is_busy;
    window_order.front_id = window_order.top_id;
    window_order.top_id = 0;
    window_order.top_index = -1;
    window_order.closable_is_open = NULL;
    window_order.closable_index = -1;
    for (int panel_index = 0; panel_index < PANEL_COUNT; ++panel_index)
    {
        panel_sessions[panel_index].was_open = settings_is_panel_open(settings, (PanelId)panel_index);
    }
    update_popup_was_open = settings->update_popup_visible;
    licenses_were_open = licenses_are_visible;
    return is_busy || igIsWindowHovered(ImGuiHoveredFlags_AnyWindow);
}

void settings_draw_range_hint(void)
{
    const float margin = OVERLAY_EDGE_MARGIN * ui_scale();
    const ImVec2_c position = {margin, margin};
    igSetNextWindowPos(position, ImGuiCond_Always, overlay_zero_size);
    igSetNextWindowBgAlpha(0.75f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                   ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing |
                                   ImGuiWindowFlags_NoSavedSettings;
    if (igBegin("Range hint", NULL, flags))
    {
        igText("Switched to full range. Press F1, then Undo, to go back.");
    }
    igEnd();
}
