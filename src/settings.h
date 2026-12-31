// Settings, the device catalog and the settings overlay.
//
// ADR 0005: the overlay edits Settings directly and has no side effects. settings_apply_changes in
// main.c compares Settings with the previous frame's copy and performs every reconfiguration.
#pragma once

#include "capture.h"
#include "notes.h"
#include "render.h"
#include "update.h"

#include <SDL3/SDL_audio.h>
#include <SDL3/SDL_camera.h>
#include <SDL3/SDL_gpu.h>
#include <SDL3/SDL_time.h>

#include <stdbool.h>

#define DEVICE_NAME_CAPACITY 128
#define PROFILE_NAME_CAPACITY 64
#define SCREENSHOT_FOLDER_CAPACITY 512
// The user's UI scale multiplier, on top of the display's content scale.
#define UI_SCALE_MIN 0.5f
#define UI_SCALE_MAX 3.0f
#define HIDE_BUTTON_IGNORES_MOUSE_MAX_SECONDS 60.0f

// One-shot profile actions from the overlay. settings_store_apply_changes performs and clears them.
typedef enum ProfileRequest
{
    PROFILE_REQUEST_NONE = 0,
    PROFILE_REQUEST_SAVE_AS_NEW,
    PROFILE_REQUEST_DELETE
} ProfileRequest;

// Windows that can stay on screen over the video (issue #112). Each has an icon beside the hover controls.
typedef enum PanelId
{
    PANEL_SETTINGS,
    PANEL_LOG,
    PANEL_NOTES,
    PANEL_COUNT
} PanelId;

#define PANEL_OPACITY_MIN_PERCENT 20

// A kept panel stays over the video while the hover controls are hidden, faded and without input.
typedef struct PanelLayout
{
    bool is_kept_on_screen;
    int opacity_percent; // Of the background while kept. PANEL_OPACITY_MIN_PERCENT to 100.
    // Where the user put it. False = the panel's default place.
    bool has_place;
    // Share of the free space left of and above the panel, 0 to 1, so it stays in view and in its corner when
    // the window size changes.
    float anchor_x;
    float anchor_y;
    float width; // Before UI scaling. 0 = the default size.
    float height;
} PanelLayout;

typedef struct Settings
{
    SDL_CameraID camera_id;             // 0 = none.
    SDL_CameraSpec manual_mode;         // format SDL_PIXELFORMAT_UNKNOWN = automatic (ADR 0007 policy).
    bool audio_input_follows_camera;    // Pick the input whose name matches the camera.
    SDL_AudioDeviceID audio_input_id;   // 0 = none.
    SDL_AudioDeviceID audio_output_id;  // 0 = system default.
    int audio_delay_ms;
    PictureAdjustments picture;         // Issue #22. Live copy of the active profile's values.
    bool eyedropper_active;             // The next click on the picture sets white balance. Esc cancels.
    ColorRange range_override;          // UNKNOWN = automatic (ADR 0008).
    ColorMatrix matrix_override;        // UNKNOWN = automatic (ADR 0008).
    bool overlay_visible;
    bool log_panel_visible;             // Grave key (left of 1) or the overlay's Log button. Saved while the panel is kept.
    bool notes_panel_visible;           // Saved while the panel is kept.
    PanelLayout panels[PANEL_COUNT];
    bool fullscreen;                    // F11 and Alt+Enter toggle this.
    bool exclusive_fullscreen;          // Kind used when fullscreen: false = borderless, true = exclusive.
    RenderScaling scaling;              // Upscale filter and FSR 1 sharpness (ADR 0007). Global, not per profile.
    float ui_scale;                     // Multiplier on the display's content scale. 1 = follow the OS.
    float hide_button_ignores_mouse_seconds; // How long mouse movement does nothing after "Hide". Only in settings.json.
    char screenshot_folder[SCREENSHOT_FOLDER_CAPACITY]; // Empty = settings_default_screenshot_folder.
    bool include_panels_in_screenshots; // Off: F12 saves only the picture, without any ImGui window.
    // Profiles (issue #11). manual_mode, the two overrides, audio_delay_ms and picture above are the live copy
    // of the active profile's values.
    int active_profile_index;                 // -1 = none. Index into SettingsStore.profiles.
    char profile_name[PROFILE_NAME_CAPACITY]; // Active profile's name, renamed in place.
    ProfileRequest profile_request;
    bool retest_slow_modes; // One-shot: forget this device's slow marks (ADR 0007). The settings diff clears it.
    // One-shot from the overlay: the user undid the automatic switch to full range (ADR 0008).
    bool range_switch_undone;
    bool check_for_updates;    // On launch (issue #87).
    bool include_prereleases;  // The update check offers prereleases too (issue #104).
    bool update_popup_visible; // Opens when a check finds a newer version. Not saved.
    // One-shots from the update controls. The settings diff clears them.
    bool check_for_updates_now; // Works with check_for_updates off too.
    bool open_release_page;
    bool install_update;
    bool restart_to_update;
} Settings;

void settings_set_defaults(Settings* settings);
bool settings_is_panel_open(const Settings* settings, PanelId panel);
// Whether a panel is open and not hidden. Without the hover controls only the ones kept on screen show.
bool settings_is_panel_shown(const Settings* settings, PanelId panel, bool controls_are_shown);

// Scale for ImGui sizes and fonts, in window coordinates. display_scale and pixel_density are SDL's for
// the window: on Windows and X11 the density is 1 and the display scale carries the OS setting, on macOS
// and Wayland the framebuffer scale already covers the density, so only their ratio applies. Clamped to
// [UI_SCALE_MIN, 4 * UI_SCALE_MAX] so a bad value from the OS or the file cannot make the UI unusable.
float settings_effective_ui_scale(float display_scale, float pixel_density, float user_scale);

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
    Uint64 claim_key;      // capture_device_claim_key, 0 for the replay source, which is never claimed.
    int mode_count;
    // What Auto opens: the ADR 0007 pick among modes not marked slow, else the best measured slow mode,
    // or -1 when no mode is supported. device_catalog_update_auto_mode recomputes it.
    int preferred_mode_index;
    bool os_may_decode_mjpeg; // CAPTURE_OS_MAY_DECODE_MJPEG, kept per entry so tests can set it.
    bool is_claimed_elsewhere; // Another viewer instance has it open. Refreshed by the main loop.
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

typedef struct SettingsStore SettingsStore;

// store may be NULL, then no mode counts as slow.
void device_catalog_refresh_cameras(DeviceCatalog* catalog, float display_refresh_hz, const SettingsStore* store);
// Recomputes camera->preferred_mode_index from the ADR 0007 order and the slow marks for its name.
void device_catalog_update_auto_mode(CameraEntry* camera, const SettingsStore* store, float display_refresh_hz);
// True when modes[mode_index] is NV12 that the OS likely decoded from the device's MJPEG (ADR 0007).
bool camera_mode_is_likely_decoded(const CameraEntry* camera, int mode_index);
void device_catalog_refresh_audio(DeviceCatalog* catalog);
void device_catalog_free(DeviceCatalog* catalog);
// Adds the replay source as the first video entry, with its one mode, and when it has audio, its audio
// as the first input under the same name so "Match video device" picks it.
bool device_catalog_add_replay_source(DeviceCatalog* catalog, const CaptureReplaySource* source);
bool device_catalog_add_replay_audio(DeviceCatalog* catalog, const CaptureReplaySource* source);
const CameraEntry* device_catalog_find_camera(const DeviceCatalog* catalog, SDL_CameraID camera_id);
bool device_catalog_has_recording_device(const DeviceCatalog* catalog, SDL_AudioDeviceID device_id);
bool device_catalog_has_playback_device(const DeviceCatalog* catalog, SDL_AudioDeviceID device_id);
// Exact name lookups, for restoring saved choices. Return NULL or 0 when absent. The camera lookup
// skips devices another viewer instance has open, so a second identical unit can still match.
const CameraEntry* device_catalog_find_free_camera_by_name(const DeviceCatalog* catalog, const char* name);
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
    PictureAdjustments picture;
} DeviceProfile;

// A mode that delivered below CAPTURE_UNDER_DELIVERY_RATIO of its advertised rate in Auto (ADR 0007
// "Delivered rate check"). Auto skips it on this device until the user asks to re-test.
typedef struct SlowMode
{
    char device_name[DEVICE_NAME_CAPACITY];
    SDL_CameraSpec mode;
    float delivered_frame_rate;
} SlowMode;

#define SETTINGS_PATH_CAPACITY 1024

// Everything persisted that is not a live Settings field. Owned by the main thread.
struct SettingsStore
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
    // Hardware facts, not user choices, so they are keyed by device name outside the profiles. Kept for
    // the session even when persistence is off.
    SlowMode* slow_modes;
    int slow_mode_count;
    int slow_mode_capacity;
    // Kept so the overlay offers an update without a connection too (issue #87). Unknown until a check finds one.
    ReleaseVersion newest_release;
    NotesMarks notes_marks; // Pinned and recent notes (issue #115). Notes.marks points here.
    bool is_dirty;
    Uint64 last_change_ns;
    // The file contents as this instance last loaded or saved them, the base of the merge on save.
    // NULL when nothing was loaded or saved, then a save writes this instance's values as they are.
    struct cJSON* saved_tree;
};

// Changes are written this long after the last one, so dragging a slider does not write every frame.
#define SETTINGS_SAVE_DELAY_NS ((Uint64)SDL_NS_PER_SECOND)

// Writes a temporary file in the same directory, flushes it to disk, then renames it over path, so a crash at any
// point leaves either the old file or the new one. Logs nothing. Returns false with an SDL error.
bool settings_write_file(const char* path, const char* text, size_t length);

void settings_store_init(SettingsStore* store, const char* path);
void settings_store_free(SettingsStore* store);
// Reads the file into store and settings. A missing file leaves defaults. A corrupt or unreadable file
// logs a warning, is renamed to <path>.bak, and leaves defaults. Returns true when the file was read.
bool settings_store_load(SettingsStore* store, Settings* settings);
// Saves through settings_write_file. Several instances may
// share the file, so the save first merges with what is on disk, per item: a top-level field, a profile
// by name or a slow mode by device and mode. Items this instance changed since its last load or save
// take its values, and all other items keep the values on disk, so one instance does not undo another's
// edits.
bool settings_store_save(SettingsStore* store, const Settings* settings);
void settings_store_mark_dirty(SettingsStore* store, Uint64 now_ns);
// Saves when a change is pending and SETTINGS_SAVE_DELAY_NS has passed since the last one.
void settings_store_save_if_due(SettingsStore* store, const Settings* settings, Uint64 now_ns);
// Marks camera->modes[mode_index] slow at the measured rate, together with its decoded twin: the likely
// decoded NV12 and the MJPEG at the same resolution and rate carry one stream (ADR 0007). A mode marked
// already keeps its first measurement. Returns false when out of memory.
bool settings_store_mark_slow_mode(SettingsStore* store, const CameraEntry* camera, int mode_index,
                                   float delivered_frame_rate);
const SlowMode* settings_store_find_slow_mode(const SettingsStore* store, const char* device_name,
                                              const SDL_CameraSpec* mode);
// True when a slow mark of the same format on this device delivered fewer pixels per second than mode
// needs to reach CAPTURE_UNDER_DELIVERY_RATIO of its rate. Auto skips such modes without measuring them.
bool settings_store_predicts_slow(const SettingsStore* store, const char* device_name, const SDL_CameraSpec* mode);
// Removes every mark for the device. Returns true when there were any.
bool settings_store_forget_slow_modes(SettingsStore* store, const char* device_name);
// Auto demotions per open before Auto settles on the best measured mode (ADR 0007).
#define AUTO_MODE_MAX_DEMOTIONS 3
// Delivered rate check for an Auto mode (ADR 0007). Call once per open with the rate measured on
// camera->modes[mode_index]. A slow mode is marked, then Auto moves to the next mode in order while
// *demotion_count is below AUTO_MODE_MAX_DEMOTIONS, and to the best measured mode after that.
// Returns true when Auto must reopen with the new camera->preferred_mode_index.
bool settings_auto_mode_measured(SettingsStore* store, CameraEntry* camera, int mode_index, float delivered_frame_rate,
                                 float display_refresh_hz, int* demotion_count);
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
// data/quirks.json is built in, for devices that misreport their output. A quirks.json beside the executable replaces it. Its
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
    bool has_filter;
    RenderFilter filter;
    bool has_fit_mode;
    RenderFitMode fit_mode;
    bool has_deblock;
    RenderDeblock deblock;
    float deblock_strength;  // 0 = unset.
    float temporal_strength; // 0 = unset. --temporal-denoise turns temporal denoise on at this strength.
    float sharpen_stops;     // -1 = unset. --sharpen turns sharpening on at this many stops.
    bool hide_overlay;
    bool undo_range_switch; // Test: undo an automatic switch to full range 1 s after it happens.
    float run_seconds;  // 0 = until closed.
    int run_recovery_count; // Test: run until the device was lost and recovered this many times. 0 = off.
    char screenshot_path[COMMAND_LINE_PATH_CAPACITY];
    char window_screenshot_path[COMMAND_LINE_PATH_CAPACITY]; // --screenshot-window, video plus overlay.
    float screenshot_after_seconds;
    char dump_yuv_path[COMMAND_LINE_PATH_CAPACITY];
    char replay_path[COMMAND_LINE_PATH_CAPACITY]; // Empty = live device.
    CaptureReplayEnd replay_end;
    ReleaseVersion assumed_release; // Test: act as if this were the newest release. Unknown = unset.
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
// Command line and settings file spelling of a deblock mode: "off", "edge", "dct-fast" or "dct-high".
const char* settings_deblock_token(RenderDeblock deblock);
bool settings_parse_deblock_token(const char* text, RenderDeblock* out_deblock);
// Command line and settings file spelling of a filter: "bilinear" or "fsr1".
const char* settings_filter_token(RenderFilter filter);
bool settings_parse_filter_token(const char* text, RenderFilter* out_filter);
// Command line and settings file spelling of a fit mode: "fit", "fill", "stretch", "integer" or "1:1".
const char* settings_fit_mode_token(RenderFitMode fit_mode);
bool settings_parse_fit_mode_token(const char* text, RenderFitMode* out_fit_mode);

typedef enum UpdateState
{
    UPDATE_STATE_LINK_ONLY = 0, // This build or folder cannot install updates.
    UPDATE_STATE_INSTALLABLE,   // Also after a failed try, then OverlayStatus.update_error is set.
    UPDATE_STATE_INSTALLING,
    UPDATE_STATE_INSTALLED      // The next start runs it.
} UpdateState;

// Read-only state shown in the overlay.
typedef struct OverlayStatus
{
    const char* capture_state;
    char active_mode[96];
    float measured_frame_rate;   // Presented to the screen.
    float delivered_frame_rate;  // Produced by the device.
    float requested_frame_rate;  // What the open mode advertises.
    bool is_under_delivering;
    bool is_automatic;           // The open mode is Auto's pick, so a slow mode gets demoted, not just warned.
    int slow_mode_count;         // Slow marks on the selected device.
    float average_latency_ms; // Frame acquired by the capture thread to command buffer submitted.
    float maximum_latency_ms;
    Uint64 skipped_frame_count;
    SDL_GPUPresentMode present_mode;
    const char* gpu_driver;
    const char* audio_state;
    ColorRange effective_range;
    ColorMatrix effective_matrix;
    bool range_switched_by_detection; // Range detection set Range to Full (ADR 0008). Offers Undo.
    const char* eyedropper_message;   // Result of the last eyedropper click. Empty = none.
    const char* app_version;
    const char* app_commit; // Short hash, with a + for a build with uncommitted changes.
    const char* available_version;    // A newer release than this build. Empty = none known.
    UpdateState update_state;
    const char* update_error;         // Why the last install failed. Empty = it did not.
    bool is_checking_for_updates;
    const char* update_check_message; // Result of the last check. Empty = none yet.
} OverlayStatus;

// store is NULL when persistence is off for this launch.
// The panels take controls_are_shown, whether the hover controls show. A kept panel ignores input without them. Do not call
// these for the others then: see settings_is_panel_shown.
void settings_draw_overlay(Settings* settings, const DeviceCatalog* catalog, const SettingsStore* store,
                           const OverlayStatus* status, bool controls_are_shown);
// The log panel (issue #79): the newest lines from every channel, with level and text filters. Its close
// button clears settings->log_panel_visible.
void settings_draw_log_panel(Settings* settings, bool controls_are_shown);
// The notes panel (issue #115): recent pages, sections and their pages on the left, the open page's text on the right.
// Its close button clears settings->notes_panel_visible.
void settings_draw_notes_panel(Settings* settings, Notes* notes, bool controls_are_shown);
// Offers the newer version, with the overlay hidden too. Closing it clears settings->update_popup_visible.
void settings_draw_update_popup(Settings* settings, const OverlayStatus* status, float bottom_inset);
// Call after drawing all windows, before igRender. Escape closes the front one that is not kept on screen, unless a list,
// a text field or the eyedropper had a use for it. Returns whether the UI is in use, also with the mouse resting on it, so
// the caller keeps the hover controls up.
bool settings_end_windows(const Settings* settings);
// Whether something would break off if the windows went away now: typing, dragging, an open list or the eyedropper.
bool settings_is_ui_busy(const Settings* settings);
// Shown for a few seconds after range detection switches to full range while the overlay is hidden.
// Takes no input.
void settings_draw_range_hint(void);

// Centered "No signal" screen over the cleared video while the device or its signal is lost (issue #9).
// detail is a second, smaller line, such as what the app is doing about it. Takes no input.
void settings_draw_no_signal(const char* detail);

// A small window in the top or bottom right corner with one line of text and no inputs: the mode notice at
// the top, the screenshot result at the bottom. window_id must differ per notice. The caller decides how
// long it shows and calls it between igNewFrame and igRender.
// edge_offset moves a notice away from its edge, clear of the hover controls while they show.
void settings_draw_corner_notice(const char* window_id, const char* text, bool at_bottom, float edge_offset);

// Hover controls (issue #49): a small bar in the top right corner, a column of panel icons centered on the right
// edge (issue #111) and "Hide" in the bottom right corner, which show while the mouse moves. The icons and the
// fullscreen button edit settings directly. The rest are actions for the caller.
typedef enum HoverControlsAction
{
    HOVER_CONTROLS_ACTION_NONE,
    HOVER_CONTROLS_ACTION_SCREENSHOT,
    HOVER_CONTROLS_ACTION_HIDE,
    HOVER_CONTROLS_ACTION_MINIMIZE,
    HOVER_CONTROLS_ACTION_QUIT
} HoverControlsAction;

typedef struct HoverControlsResult
{
    HoverControlsAction action;
    float top_height;    // Of the bar at the top in ImGui units, for notices below it.
    float bottom_height; // Of "Hide" and what it stays clear of, for notices above it.
} HoverControlsResult;

// Minimize and Exit show only in fullscreen, where the window has no title bar. bottom_inset is the height that the
// taskbar covers at the bottom of the window.
HoverControlsResult settings_draw_hover_controls(Settings* settings, float bottom_inset);
