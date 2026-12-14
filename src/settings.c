#include "settings.h"

#include "audio.h"
#include "log.h"
#include "render.h"

#include <SDL3/SDL.h>

#if defined(__clang_analyzer__) && !defined(_WIN32)
#include <strings.h> // SDL maps SDL_strcasecmp to strcasecmp for static analyzers.
#endif

#define CIMGUI_DEFINE_ENUMS_AND_STRUCTS
#include "cimgui.h"

void settings_set_defaults(Settings* settings)
{
    SDL_zerop(settings);
    settings->audio_input_follows_camera = true;
    settings->overlay_visible = true;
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

static bool device_catalog_load_camera(CameraEntry* entry, SDL_CameraID camera_id, float display_refresh_hz)
{
    SDL_zerop(entry);
    entry->id = camera_id;
    entry->preferred_mode_index = -1;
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

    const SDL_CameraSpec** mode_pointers =
        (const SDL_CameraSpec**)SDL_calloc((size_t)(entry->mode_count > 0 ? entry->mode_count : 1), sizeof(SDL_CameraSpec*));
    if (mode_pointers == NULL)
    {
        return false;
    }
    for (int mode_index = 0; mode_index < entry->mode_count; ++mode_index)
    {
        mode_pointers[mode_index] = &entry->modes[mode_index];
    }
    entry->preferred_mode_index = capture_select_preferred_mode(mode_pointers, entry->mode_count, display_refresh_hz);
    SDL_free((void*)mode_pointers);

    if (entry->preferred_mode_index >= 0)
    {
        char description[96];
        capture_describe_mode(&entry->modes[entry->preferred_mode_index], description, sizeof(description));
        LOG_INFO(LOG_CHANNEL_DEVICE, "Camera '%s': %d supported modes, preferred %s", entry->name, entry->mode_count,
                 description);
    }
    else
    {
        LOG_WARNING(LOG_CHANNEL_DEVICE, "Camera '%s': no supported modes", entry->name);
    }
    return true;
}

void device_catalog_refresh_cameras(DeviceCatalog* catalog, float display_refresh_hz)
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
                                               display_refresh_hz))
                {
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
    "  --no-overlay                 Start with the overlay hidden\n"
    "  --run-seconds <s>            Run for <s> seconds after the mode opens, print a summary line, exit\n"
    "  --screenshot <file.png>      Save one frame at source resolution, then exit unless --run-seconds is longer\n"
    "  --screenshot-after <s>       Seconds after the mode opens before the screenshot (default 3)\n"
    "  --dump-yuv <prefix>          With --screenshot, also write the raw luma and CbCr planes\n"
    "  --help                       Show this text\n"
    "Exit codes: 0 ok, 1 startup failure, 2 bad arguments or no matching device or mode,\n"
    "            3 mode delivered under 80% of its frame rate, 4 no frames or screenshot failed\n";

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
        "--device", "--mode", "--range", "--matrix", "--audio-delay", "--run-seconds",
        "--screenshot", "--screenshot-after", "--dump-yuv", "--input-frame", "--replay", "--replay-end",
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
        else if (SDL_strcmp(argument, "--run-seconds") == 0)
        {
            is_valid = settings_parse_float(value, 0.1f, 86400.0f, &out_options->run_seconds);
        }
        else if (SDL_strcmp(argument, "--screenshot") == 0)
        {
            is_valid = SDL_strlcpy(out_options->screenshot_path, value, sizeof(out_options->screenshot_path)) <
                       sizeof(out_options->screenshot_path);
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

// Overlay

static const ImVec2_c overlay_zero_size = {0.0f, 0.0f};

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

static const char* overlay_find_audio_name(const AudioDeviceEntry* entries, int count, SDL_AudioDeviceID device_id)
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

static bool settings_frame_rates_equal(const SDL_CameraSpec* left, const SDL_CameraSpec* right)
{
    return (Sint64)left->framerate_numerator * right->framerate_denominator ==
           (Sint64)right->framerate_numerator * left->framerate_denominator;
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
        if (frame_rate != NULL && !settings_frame_rates_equal(mode, frame_rate))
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

static const char* overlay_format_name(SDL_PixelFormat format)
{
    switch (format)
    {
    case SDL_PIXELFORMAT_NV12:
        return "NV12 (uncompressed)";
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
static void overlay_draw_mode_controls(Settings* settings, const CameraEntry* camera)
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
    if (igBeginCombo("Resolution", preview, 0))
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

    // Frame rate and format follow Auto until a resolution is picked.
    igBeginDisabled(is_automatic);
    overlay_describe_frame_rate(shown_mode, preview, sizeof(preview));
    if (igBeginCombo("Frame rate", preview, 0))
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
            if (igSelectable_Bool(label, settings_frame_rates_equal(mode, shown_mode), 0, overlay_zero_size))
            {
                const int picked = settings_find_mode(camera, mode->width, mode->height, mode, shown_mode->format);
                settings->manual_mode = camera->modes[picked];
            }
            igPopID();
        }
        igEndCombo();
    }
    if (igBeginCombo("Format", overlay_format_name(shown_mode->format), 0))
    {
        for (int mode_index = 0; mode_index < camera->mode_count; ++mode_index)
        {
            const SDL_CameraSpec* mode = &camera->modes[mode_index];
            if (mode->width != shown_mode->width || mode->height != shown_mode->height ||
                !settings_frame_rates_equal(mode, shown_mode))
            {
                continue;
            }
            igPushID_Int(mode_index);
            if (igSelectable_Bool(overlay_format_name(mode->format), mode->format == shown_mode->format, 0, overlay_zero_size))
            {
                settings->manual_mode = *mode;
            }
            igPopID();
        }
        igEndCombo();
    }
    igEndDisabled();
}

static void overlay_draw_video_controls(Settings* settings, const DeviceCatalog* catalog)
{
    const CameraEntry* selected_camera = device_catalog_find_camera(catalog, settings->camera_id);
    if (igBeginCombo("Video device", selected_camera != NULL ? selected_camera->name : "None", 0))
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
            if (igSelectable_Bool(camera->name, camera->id == settings->camera_id, 0, overlay_zero_size))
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

    if (selected_camera == NULL)
    {
        return;
    }
    overlay_draw_mode_controls(settings, selected_camera);
}

static void overlay_draw_audio_controls(Settings* settings, const DeviceCatalog* catalog)
{
    const char* input_name = overlay_find_audio_name(catalog->recording_devices, catalog->recording_device_count,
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
    if (igBeginCombo("Audio input", input_preview, 0))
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

    const char* output_name = overlay_find_audio_name(catalog->playback_devices, catalog->playback_device_count,
                                                      settings->audio_output_id);
    if (igBeginCombo("Audio output", output_name != NULL ? output_name : "System default", 0))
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

    igSliderInt("Audio delay", &settings->audio_delay_ms, 0, AUDIO_MAX_DELAY_MS, "%d ms", ImGuiSliderFlags_AlwaysClamp);
    igTextDisabled("Raise the delay until sound lines up with the picture. Ctrl+click to type a value.");
}

static void overlay_draw_color_controls(Settings* settings)
{
    if (igBeginCombo("Range", overlay_range_name(settings->range_override), 0))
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
    if (igBeginCombo("Matrix", overlay_matrix_name(settings->matrix_override), 0))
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
}

static void overlay_draw_status(const OverlayStatus* status)
{
    igText("Capture: %s", status->capture_state);
    if (status->active_mode[0] != '\0')
    {
        igText("Mode: %s", status->active_mode);
    }
    igText("Frame rate: %.1f fps delivered of %.2f requested, %.1f presented   Skipped: %llu",
           (double)status->delivered_frame_rate, (double)status->requested_frame_rate,
           (double)status->measured_frame_rate, (unsigned long long)status->skipped_frame_count);
    if (status->is_under_delivering)
    {
        const ImVec4_c warning_color = {1.0f, 0.75f, 0.2f, 1.0f};
        igTextColored(warning_color, "The device delivers fewer frames than this mode advertises.");
        igTextColored(warning_color, "Try a lower resolution at the same frame rate in Mode.");
    }
    igText("App latency: %.2f ms avg, %.2f ms max", (double)status->average_latency_ms, (double)status->maximum_latency_ms);
    igTextDisabled("Measured from frame acquired to GPU submit. Excludes the device, the OS compositor and the display.");
    igText("Present: %s on %s", render_present_mode_name(status->present_mode), status->gpu_driver);
    igText("Color: %s, %s", overlay_range_name(status->effective_range), overlay_matrix_name(status->effective_matrix));
    igText("Audio: %s", status->audio_state);
}

void settings_draw_overlay(Settings* settings, const DeviceCatalog* catalog, const OverlayStatus* status)
{
    const ImVec2_c position = {12.0f, 12.0f};
    igSetNextWindowPos(position, ImGuiCond_FirstUseEver, overlay_zero_size);
    igSetNextWindowBgAlpha(0.88f);
    if (igBegin("Capture Viewer", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse))
    {
        igPushItemWidth(360.0f);
        igSeparatorText("Video");
        overlay_draw_video_controls(settings, catalog);
        igSeparatorText("Audio");
        overlay_draw_audio_controls(settings, catalog);
        igSeparatorText("Color");
        overlay_draw_color_controls(settings);
        igSeparatorText("Status");
        overlay_draw_status(status);
        igSeparator();
        igTextDisabled("F1 hide this overlay   F11 or Alt+Enter fullscreen");
        igPopItemWidth();
    }
    igEnd();
}
