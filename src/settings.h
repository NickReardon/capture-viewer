// Settings, the device catalog and the settings overlay.
//
// ADR 0005: the overlay edits Settings directly and has no side effects. settings_apply_changes in
// main.c compares Settings with the previous frame's copy and performs every reconfiguration.
#pragma once

#include "capture.h"

#include <SDL3/SDL_audio.h>
#include <SDL3/SDL_camera.h>
#include <SDL3/SDL_gpu.h>

#include <stdbool.h>

typedef struct Settings
{
    SDL_CameraID camera_id;             // 0 = none.
    SDL_CameraSpec manual_mode;         // format SDL_PIXELFORMAT_UNKNOWN = automatic (ADR 0007 policy).
    bool audio_input_follows_camera;    // Pick the input whose name matches the camera.
    SDL_AudioDeviceID audio_input_id;   // 0 = none.
    SDL_AudioDeviceID audio_output_id;  // 0 = system default.
    int audio_delay_ms;
    ColorRange range_override;          // UNKNOWN = automatic (ADR 0008).
    ColorMatrix matrix_override;        // UNKNOWN = automatic (ADR 0008).
    bool overlay_visible;
    bool fullscreen;
} Settings;

void settings_set_defaults(Settings* settings);

#define DEVICE_NAME_CAPACITY 128

typedef struct CameraEntry
{
    SDL_CameraID id;
    char name[DEVICE_NAME_CAPACITY];
    SDL_CameraSpec* modes; // Supported modes only, sorted for display.
    int mode_count;
    int preferred_mode_index; // ADR 0007 pick, or -1 when no mode is supported.
} CameraEntry;

typedef struct AudioDeviceEntry
{
    SDL_AudioDeviceID id;
    char name[DEVICE_NAME_CAPACITY];
} AudioDeviceEntry;

typedef struct DeviceCatalog
{
    CameraEntry* cameras;
    int camera_count;
    AudioDeviceEntry* recording_devices;
    int recording_device_count;
    AudioDeviceEntry* playback_devices;
    int playback_device_count;
} DeviceCatalog;

void device_catalog_refresh_cameras(DeviceCatalog* catalog, float display_refresh_hz);
void device_catalog_refresh_audio(DeviceCatalog* catalog);
void device_catalog_free(DeviceCatalog* catalog);
// Adds the replay source as the first video entry, with its one mode, and when it has audio, its audio
// as the first input under the same name so "Match video device" picks it.
bool device_catalog_add_replay_source(DeviceCatalog* catalog, const CaptureReplaySource* source);
bool device_catalog_add_replay_audio(DeviceCatalog* catalog, const CaptureReplaySource* source);
const CameraEntry* device_catalog_find_camera(const DeviceCatalog* catalog, SDL_CameraID camera_id);
bool device_catalog_has_recording_device(const DeviceCatalog* catalog, SDL_AudioDeviceID device_id);
bool device_catalog_has_playback_device(const DeviceCatalog* catalog, SDL_AudioDeviceID device_id);
// Recording device whose name contains the camera name or is contained in it, or 0.
SDL_AudioDeviceID device_catalog_match_recording_device(const DeviceCatalog* catalog, const char* camera_name);
// Best mode with this resolution, keeping frame_rate and then format when the device offers them.
// frame_rate NULL or format SDL_PIXELFORMAT_UNKNOWN mean any. Returns -1 when the resolution is not offered.
int settings_find_mode(const CameraEntry* camera, int width, int height, const SDL_CameraSpec* frame_rate,
                       SDL_PixelFormat format);
// Pure name matcher behind device_catalog_match_recording_device, exposed for tests.
bool device_names_match(const char* camera_name, const char* audio_name);

// Command line for scripted testing. Options preset Settings before the first frame, so they go
// through settings_apply_changes like any overlay change (ADR 0005).

#define COMMAND_LINE_PATH_CAPACITY 512

// Any part may be missing: "1280x720", "@60", ":MJPEG", "1280x720@59.94:NV12".
typedef struct ModeRequest
{
    int width; // 0 = any.
    int height;
    float frame_rate; // 0 = any.
    SDL_PixelFormat format; // SDL_PIXELFORMAT_UNKNOWN = any.
} ModeRequest;

typedef struct CommandLineOptions
{
    bool show_help;
    bool list_modes;
    char device_name[DEVICE_NAME_CAPACITY]; // Case-insensitive substring. Empty = default device.
    bool has_mode;
    ModeRequest mode;
    ColorRange range;   // UNKNOWN = automatic.
    ColorMatrix matrix; // UNKNOWN = automatic.
    int audio_delay_ms; // -1 = unset.
    bool hide_overlay;
    float run_seconds;  // 0 = until closed.
    char screenshot_path[COMMAND_LINE_PATH_CAPACITY];
    float screenshot_after_seconds;
    char dump_yuv_path[COMMAND_LINE_PATH_CAPACITY];
    char replay_path[COMMAND_LINE_PATH_CAPACITY]; // Empty = live device.
    CaptureReplayEnd replay_end;
} CommandLineOptions;

extern const char* const command_line_usage;

// Returns false with a message in error_message when an argument is unknown or malformed.
bool settings_parse_command_line(int argc, char** argv, CommandLineOptions* out_options, char* error_message,
                                 size_t error_message_size);
bool settings_parse_mode_request(const char* text, ModeRequest* out_request);
// Best mode matching every part the request names, or -1.
int settings_match_mode_request(const CameraEntry* camera, const ModeRequest* request);
const char* settings_range_token(ColorRange range);
const char* settings_matrix_token(ColorMatrix matrix);

// Read-only state shown in the overlay.
typedef struct OverlayStatus
{
    const char* capture_state;
    char active_mode[96];
    float measured_frame_rate;   // Presented to the screen.
    float delivered_frame_rate;  // Produced by the device.
    float requested_frame_rate;  // What the open mode advertises.
    bool is_under_delivering;
    float average_latency_ms; // Frame acquired by the capture thread to command buffer submitted.
    float maximum_latency_ms;
    Uint64 skipped_frame_count;
    SDL_GPUPresentMode present_mode;
    const char* gpu_driver;
    const char* audio_state;
    ColorRange effective_range;
    ColorMatrix effective_matrix;
} OverlayStatus;

void settings_draw_overlay(Settings* settings, const DeviceCatalog* catalog, const OverlayStatus* status);
