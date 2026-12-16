// Settings, the device catalog and the settings overlay.
//
// ADR 0005: the overlay edits Settings directly and has no side effects. settings_apply_changes in
// main.c compares Settings with the previous frame's copy and performs every reconfiguration.
#pragma once

#include "capture.h"

#include <SDL3/SDL_audio.h>
#include <SDL3/SDL_camera.h>
#include <SDL3/SDL_gpu.h>
#include <SDL3/SDL_time.h>

#include <stdbool.h>

#define DEVICE_NAME_CAPACITY 128
#define PROFILE_NAME_CAPACITY 64
#define SCREENSHOT_FOLDER_CAPACITY 512

// One-shot profile actions from the overlay. settings_store_apply_changes performs and clears them.
typedef enum ProfileRequest
{
    PROFILE_REQUEST_NONE = 0,
    PROFILE_REQUEST_SAVE_AS_NEW,
    PROFILE_REQUEST_DELETE
} ProfileRequest;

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
    char screenshot_folder[SCREENSHOT_FOLDER_CAPACITY]; // Empty = settings_default_screenshot_folder.
    // Profiles (issue #11). manual_mode, the two overrides and audio_delay_ms above are the live copy
    // of the active profile's values.
    int active_profile_index;                 // -1 = none. Index into SettingsStore.profiles.
    char profile_name[PROFILE_NAME_CAPACITY]; // Active profile's name, renamed in place.
    ProfileRequest profile_request;
    // One-shot from the overlay: the user undid the automatic switch to full range (ADR 0008).
    bool range_switch_undone;
} Settings;

void settings_set_defaults(Settings* settings);

// Screenshots (issue #14). The default folder is "Capture Viewer" in the user's Pictures folder, or in
// the app's preferences folder where the OS has no Pictures folder. Returns false when neither exists.
bool settings_default_screenshot_folder(char* out_folder, size_t out_folder_size);
// <folder>/capture-viewer_YYYY-MM-DD_HH-MM-SS-mmm.png in local time. Milliseconds keep two presses in
// one second apart. Returns false when the result does not fit.
bool settings_screenshot_file_path(const char* folder, const SDL_DateTime* time, char* out_path, size_t out_path_size);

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
// Exact name lookups, for restoring saved choices. Return NULL or 0 when absent.
const CameraEntry* device_catalog_find_camera_by_name(const DeviceCatalog* catalog, const char* name);
SDL_AudioDeviceID device_catalog_find_audio_id(const AudioDeviceEntry* entries, int count, const char* name);
const char* device_catalog_find_audio_name(const AudioDeviceEntry* entries, int count, SDL_AudioDeviceID device_id);
// Recording device whose name contains the camera name or is contained in it, or 0.
SDL_AudioDeviceID device_catalog_match_recording_device(const DeviceCatalog* catalog, const char* camera_name);
// Best mode with this resolution, keeping frame_rate and then format when the device offers them.
// frame_rate NULL or format SDL_PIXELFORMAT_UNKNOWN mean any. Returns -1 when the resolution is not offered.
int settings_find_mode(const CameraEntry* camera, int width, int height, const SDL_CameraSpec* frame_rate,
                       SDL_PixelFormat format);
// Pure name matcher behind device_catalog_match_recording_device, exposed for tests.
bool device_names_match(const char* camera_name, const char* audio_name);

// Persistence and profiles (issue #11)
//
// A profile is a saved set of per-device values. It remembers the video device it was last used with,
// so switching to a device applies its most recently used profile without asking. Settings are keyed
// by name because SDL exposes no stable device ID, and identical units without a USB serial cannot be
// told apart anyway. The user picks between profiles when several fit.

typedef struct DeviceProfile
{
    char name[PROFILE_NAME_CAPACITY];
    char device_name[DEVICE_NAME_CAPACITY]; // Video device it was last used with.
    Uint64 last_used;                        // SettingsStore.use_counter at last use. Larger is more recent.
    SDL_CameraSpec manual_mode;              // format SDL_PIXELFORMAT_UNKNOWN = automatic.
    ColorRange range_override;
    ColorMatrix matrix_override;
    int audio_delay_ms;
} DeviceProfile;

#define SETTINGS_PATH_CAPACITY 1024

// Everything persisted that is not a live Settings field. Owned by the main thread.
typedef struct SettingsStore
{
    char path[SETTINGS_PATH_CAPACITY]; // Empty = persistence off for this launch.
    DeviceProfile* profiles;
    int profile_count;
    int profile_capacity;
    Uint64 use_counter;
    // Devices the user last chose, restored by name when present.
    char video_device_name[DEVICE_NAME_CAPACITY];
    char audio_input_name[DEVICE_NAME_CAPACITY];
    char audio_output_name[DEVICE_NAME_CAPACITY]; // Empty = system default.
    bool is_dirty;
    Uint64 last_change_ns;
} SettingsStore;

// Changes are written this long after the last one, so dragging a slider does not write every frame.
#define SETTINGS_SAVE_DELAY_NS ((Uint64)SDL_NS_PER_SECOND)

void settings_store_init(SettingsStore* store, const char* path);
void settings_store_free(SettingsStore* store);
// Reads the file into store and settings. A missing file leaves defaults. A corrupt or unreadable file
// logs a warning, is renamed to <path>.bak, and leaves defaults. Returns true when the file was read.
bool settings_store_load(SettingsStore* store, Settings* settings);
// Writes a temporary file in the same directory, flushes it to disk, then renames it over the
// original, so a crash at any point leaves either the old file or the new one.
bool settings_store_save(SettingsStore* store, const Settings* settings);
void settings_store_mark_dirty(SettingsStore* store, Uint64 now_ns);
// Saves when a change is pending and SETTINGS_SAVE_DELAY_NS has passed since the last one.
void settings_store_save_if_due(SettingsStore* store, const Settings* settings, Uint64 now_ns);
// Most recently used profile bound to this device name, or -1.
int settings_store_pick_profile(const SettingsStore* store, const char* device_name);
// The profile side of the settings diff (ADR 0005), called first by settings_apply_changes:
// - Video device changed: apply the device's profile, or reset the per-device values when it has none.
// - Profile picked: copy its values into the live fields.
// - Per-device value edited: write it back into the active profile, creating one named after the
//   device when none is active.
// - Save as new, delete and rename requests.
// record_device_names is false when the app, not the user, changed a device this frame, for example
// falling back while the saved device is unplugged, so the saved choice survives.
void settings_store_apply_changes(SettingsStore* store, Settings* settings, const Settings* previous,
                                  const DeviceCatalog* catalog, bool record_device_names, Uint64 now_ns);

// Device quirks (ADR 0007, ADR 0008)
//
// A read-only JSON file shipped beside the executable, for devices that misreport their output. Its
// values sit between the user's override and what the device reports. Each entry matches a video
// device name and optionally one capture format, and sets any of its values. Range and matrix are
// resolved separately: the first matching entry that sets a value wins.
// Ceiling: matched by device name, so two models with the same name cannot be told apart. Upgrade: USB
// vendor and product IDs, if SDL exposes them.

#define DEVICE_QUIRKS_FILE_NAME "quirks.json"

typedef struct DeviceQuirk
{
    char device_name[DEVICE_NAME_CAPACITY]; // Case-insensitive part of the video device name.
    SDL_PixelFormat format;                 // SDL_PIXELFORMAT_UNKNOWN = every format.
    ColorRange range;                       // UNKNOWN = not set by this entry.
    ColorMatrix matrix;                     // UNKNOWN = not set by this entry.
} DeviceQuirk;

typedef struct DeviceQuirks
{
    DeviceQuirk* entries;
    int count;
} DeviceQuirks;

// Reads the file. A missing or invalid file logs and leaves no entries. Returns true when it was read.
bool device_quirks_load(DeviceQuirks* quirks, const char* path);
// Parses file contents. Invalid entries are skipped with a warning. Returns false when the text is not
// a JSON object. Exposed for tests.
bool device_quirks_parse(DeviceQuirks* quirks, const char* text, size_t length);
void device_quirks_free(DeviceQuirks* quirks);
// Leaves a value UNKNOWN when no entry for this device and format sets it.
void device_quirks_find_color(const DeviceQuirks* quirks, const char* device_name, SDL_PixelFormat format,
                              ColorRange* out_range, ColorMatrix* out_matrix);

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
    bool undo_range_switch; // Test: undo an automatic switch to full range 1 s after it happens.
    float run_seconds;  // 0 = until closed.
    char screenshot_path[COMMAND_LINE_PATH_CAPACITY];
    char window_screenshot_path[COMMAND_LINE_PATH_CAPACITY]; // --screenshot-window, video plus overlay.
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
    bool range_switched_by_detection; // Range detection set Range to Full (ADR 0008). Offers Undo.
} OverlayStatus;

// store is NULL when persistence is off for this launch.
void settings_draw_overlay(Settings* settings, const DeviceCatalog* catalog, const SettingsStore* store,
                           const OverlayStatus* status);
// Shown for a few seconds after range detection switches to full range while the overlay is hidden.
// Takes no input.
void settings_draw_range_hint(void);

// Screenshot result in the bottom right corner: one line of text, no inputs. The caller decides how long
// it shows and calls it between igNewFrame and igRender.
void settings_draw_screenshot_notice(const char* text);
