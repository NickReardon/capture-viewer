// Render: SDL_GPU device and swapchain, frame upload, YCbCr to RGB present pass.
// Main thread only.
#pragma once

#include "capture.h"

#include <SDL3/SDL_gpu.h>
#include <SDL3/SDL_rect.h>
#include <SDL3/SDL_video.h>

#include <stdbool.h>
#include <stddef.h>

typedef struct RenderColorConversion
{
    float red_row[4];
    float green_row[4];
    float blue_row[4];
    float gamma_row[4]; // x: exponent applied to each channel after the rows, 1 = none. yzw unused.
} RenderColorConversion;

// Picture adjustments (issue #22), per device. All are applied in display (gamma-encoded) space, in this
// order: white balance gains, saturation, contrast and brightness, then gamma.
typedef struct PictureAdjustments
{
    float red_gain; // White balance as per-channel gains, 1 = unchanged. The eyedropper sets these.
    float green_gain;
    float blue_gain;
    float brightness; // Offset added to every channel, 0 = unchanged.
    float contrast;   // Scale around mid gray, 1 = unchanged.
    float saturation; // 0 = gray, 1 = unchanged.
    float gamma;      // Output = input ^ (1 / gamma), so above 1 brightens the midtones. 1 = unchanged.
} PictureAdjustments;

#define PICTURE_GAIN_MIN 0.5f
#define PICTURE_GAIN_MAX 2.0f
#define PICTURE_BRIGHTNESS_LIMIT 0.5f
#define PICTURE_CONTRAST_MAX 2.0f
#define PICTURE_SATURATION_MAX 2.0f
#define PICTURE_GAMMA_MIN 0.5f
#define PICTURE_GAMMA_MAX 2.5f

// Upscale filter (ADR 0007). The slot where later upscalers (NVIDIA NIS, RTX Video) would go.
typedef enum RenderFilter
{
    RENDER_FILTER_BILINEAR = 0,
    RENDER_FILTER_NEAREST, // Pixel art and retro sources. Pixel-exact with the Integer fit mode.
    RENDER_FILTER_LANCZOS, // Lanczos-3 from an RGB copy of the frame. Sharper than bilinear, no halos.
    RENDER_FILTER_FSR1,    // AMD FSR 1: EASU upscale, then RCAS sharpening. Only when the frame is enlarged.
    RENDER_FILTER_COUNT
} RenderFilter;

// Where the frame goes in the window (ADR 0007). Geometry only: a viewport change, no extra pass.
typedef enum RenderFitMode
{
    RENDER_FIT_MODE_FIT = 0, // Keep aspect, letterbox or pillarbox.
    RENDER_FIT_MODE_FILL,    // Keep aspect, crop the overflowing edges.
    RENDER_FIT_MODE_STRETCH, // Fill the window, ignore aspect.
    RENDER_FIT_MODE_INTEGER, // Largest whole-number scale that fits, centered. Fit when 1x does not fit.
    RENDER_FIT_MODE_NATIVE,  // 1:1 pixels, centered, cropped when the window is smaller.
    RENDER_FIT_MODE_COUNT
} RenderFitMode;

#define RENDER_FSR_SHARPNESS_DEFAULT_STOPS 0.2f
#define RENDER_FSR_SHARPNESS_MAX_STOPS 2.0f

// Deblocking of JPEG artifacts (issue #56). Applies only to frames whose compression is not NONE.
typedef enum RenderDeblock
{
    RENDER_DEBLOCK_OFF = 0,
    RENDER_DEBLOCK_EDGE,     // Smooths small steps across 8x8 block boundaries. Cheapest.
    RENDER_DEBLOCK_DCT_FAST, // Shifted-DCT requantization over 8 grid shifts, with the frame's JPEG tables.
    RENDER_DEBLOCK_DCT_HIGH, // The same over all 64 shifts. About 8 times the cost of DCT fast.
    RENDER_DEBLOCK_COUNT
} RenderDeblock;

// Deblock strength scales the thresholds the JPEG tables give: 1 drops what quantization could have
// made, higher smooths more.
#define RENDER_DEBLOCK_STRENGTH_DEFAULT 1.0f
#define RENDER_DEBLOCK_STRENGTH_MIN 0.25f
#define RENDER_DEBLOCK_STRENGTH_MAX 3.0f
// Temporal denoise strength, 0-1: how much of the previous output a still pixel keeps, and how much
// change still counts as still.
#define RENDER_TEMPORAL_STRENGTH_DEFAULT 0.5f

// Every picture filter after upload: cleanup on the planes, the upscale filter and sharpening.
// Global, not per profile (ADR 0007).
typedef struct RenderScaling
{
    RenderFitMode fit_mode;
    RenderFilter filter;
    float sharpness_stops; // RCAS, for FSR 1 and for sharpen: 0 = sharpest, each stop halves the sharpening.
    // RCAS at the frame's own size when FSR 1 is not enlarging. FSR 1 always sharpens with its own RCAS.
    bool sharpen;
    RenderDeblock deblock;
    float deblock_strength;
    bool temporal_denoise;
    float temporal_strength;
} RenderScaling;

typedef enum RenderPlane
{
    RENDER_PLANE_LUMA = 0,
    RENDER_PLANE_CHROMA,
    RENDER_PLANE_COUNT
} RenderPlane;

typedef enum RenderCleanupPass
{
    RENDER_CLEANUP_PASS_EDGE = 0,
    RENDER_CLEANUP_PASS_DCT,
    RENDER_CLEANUP_PASS_TEMPORAL,
    RENDER_CLEANUP_PASS_COUNT
} RenderCleanupPass;

// Cleanup outputs for one plane, 16-bit, at the plane's size.
typedef struct RenderCleanupPlane
{
    SDL_GPUTexture* deblocked;
    SDL_GPUTexture* history[2]; // Temporal outputs. history[history_index] holds the newest.
    int width;
    int height;
    int history_index;
    bool has_history; // history[history_index] holds the previous frame's output at this size.
} RenderCleanupPlane;

// Uniforms of the cleanup compute passes, laid out like CleanupConstants in shaders/cleanup.hlsl.
// Values are in 0-1 texture units.
typedef struct RenderCleanupConstants
{
    float thresholds[CAPTURE_JPEG_BLOCK_COEFFICIENTS]; // DCT: half a quantization step, times strength.
    Sint32 plane_width;
    Sint32 plane_height;
    Uint32 shift_count;
    float edge_alpha;
    float edge_beta;
    float history_weight;
    float motion_threshold;
    float padding;
} RenderCleanupConstants;

// One full-window screenshot in progress. Defined in render.c.
typedef struct RenderWindowScreenshot RenderWindowScreenshot;

typedef struct RenderContext
{
    SDL_Window* window;
    SDL_GPUDevice* device;
    SDL_GPUGraphicsPipeline* video_pipeline;
    SDL_GPUGraphicsPipeline* easu_pipeline;
    SDL_GPUGraphicsPipeline* rcas_pipeline;
    SDL_GPUGraphicsPipeline* rgb_pipeline; // Draws an RGB intermediate into the fit rectangle (sharpen).
    SDL_GPUGraphicsPipeline* lanczos_pipeline; // Lanczos from an RGB intermediate into the fit rectangle.
    SDL_GPUSampler* bilinear_sampler;
    SDL_GPUSampler* nearest_sampler; // RENDER_FILTER_NEAREST.
    SDL_GPUTexture* luma_texture;
    SDL_GPUTexture* chroma_texture;
    SDL_GPUTransferBuffer* upload_buffer;
    Uint32 upload_buffer_size;
    int luma_texture_width;
    int luma_texture_height;
    int chroma_texture_width;
    int chroma_texture_height;
    SDL_GPUPresentMode present_mode;
    bool has_video;
    // FSR 1 (ADR 0007). The RGB copy of the frame at its own size, and the EASU output at the fit size.
    // The EASU texture only grows, and may be larger than the output it holds.
    SDL_GPUTexture* fsr_rgb_texture;
    int fsr_rgb_texture_width;
    int fsr_rgb_texture_height;
    SDL_GPUTexture* fsr_easu_texture;
    Uint32 fsr_easu_texture_width;
    Uint32 fsr_easu_texture_height;
    // Size of the EASU output that is current: the latest frame, color and fit size. 0 = none.
    Uint32 fsr_output_width;
    Uint32 fsr_output_height;
    RenderColorConversion fsr_output_color;
    // Output width when FSR 1 was last logged as on, 0 = logged as off. The Render channel logs only
    // switches, not every size while the window is dragged.
    Uint32 fsr_logged_width;
    // Sharpen without FSR 1: RCAS from the RGB texture into the EASU texture at the frame's size, then
    // drawn bilinear. True while that output shows the latest frame and color.
    bool has_sharpen_output;
    // Lanczos without sharpen: the RGB texture holds the latest frame in lanczos_input_color.
    bool has_lanczos_input;
    RenderColorConversion lanczos_input_color;
    RenderColorConversion sharpen_output_color;
    float sharpen_output_stops;
    // Cleanup passes (issue #56), compute. NULL pipelines when the GPU lacks 16-bit storage textures.
    SDL_GPUComputePipeline* cleanup_pipelines[RENDER_CLEANUP_PASS_COUNT][RENDER_PLANE_COUNT];
    RenderCleanupPlane cleanup_planes[RENDER_PLANE_COUNT];
    // What the video passes sample: the uploaded planes, or the last cleanup pass's output.
    SDL_GPUTexture* video_planes[RENDER_PLANE_COUNT];
    // The cleanup setting last logged, to log changes only. -1 = nothing logged.
    int cleanup_logged_state;
    // Full-window screenshot (issue #14). Created on the first request, grown with the window, kept
    // until shutdown.
    SDL_GPUTexture* window_capture_texture;
    Uint32 window_capture_texture_width;
    Uint32 window_capture_texture_height;
    SDL_GPUTransferBuffer* window_capture_buffer;
    Uint32 window_capture_buffer_size;
    RenderWindowScreenshot* window_screenshot; // NULL = none in progress.
} RenderContext;

typedef enum RenderResult
{
    RENDER_RESULT_PRESENTED,
    RENDER_RESULT_SWAPCHAIN_BUSY, // Too many frames in flight or window minimized. Retry later.
    RENDER_RESULT_FAILED
} RenderResult;

// Callback that draws the UI overlay into the render pass. NULL skips it.
typedef struct RenderOverlay
{
    void (*prepare)(SDL_GPUCommandBuffer* command_buffer);
    void (*draw)(SDL_GPUCommandBuffer* command_buffer, SDL_GPURenderPass* render_pass);
} RenderOverlay;

bool render_init(RenderContext* context, SDL_Window* window);
void render_shutdown(RenderContext* context);
SDL_GPUTextureFormat render_swapchain_format(const RenderContext* context);
const char* render_present_mode_name(SDL_GPUPresentMode present_mode);

// Uploads new_frame when it is not NULL, then draws the latest uploaded frame and the overlay.
RenderResult render_frame(RenderContext* context, const CaptureFrame* new_frame, const RenderColorConversion* color,
                          const RenderScaling* scaling, const RenderOverlay* overlay);
void render_clear_video(RenderContext* context);

// Renders the last uploaded frame again at its source resolution, with no overlay or window scaling,
// reads it back and saves it as PNG. Samples with filter when it is Nearest, otherwise bilinear, so a
// Nearest screenshot is the reference an Integer window must match pixel for pixel. Waits on the GPU, so it is for testing only and never runs in
// the normal present path (ADR 0003).
bool render_save_screenshot(RenderContext* context, const RenderColorConversion* color, RenderFilter filter, const char* path);

typedef enum RenderScreenshotStatus
{
    RENDER_SCREENSHOT_IDLE,
    RENDER_SCREENSHOT_IN_PROGRESS,
    RENDER_SCREENSHOT_SAVED,
    RENDER_SCREENSHOT_FAILED
} RenderScreenshotStatus;

// Saves what the window shows, the video and with include_overlay the UI over it, on the next presented frame. That frame draws
// everything a second time into an offscreen texture and downloads it, because swapchain textures
// cannot be read back. No step waits: render_poll_window_screenshot checks the download fence on
// later frames and a worker thread writes the PNG (ADR 0003). Returns false while another is in progress.
bool render_request_window_screenshot(RenderContext* context, const char* path, bool include_overlay);
// Call once per loop iteration. Returns SAVED or FAILED exactly once per request, with its path in
// out_path, IN_PROGRESS until then, and IDLE when nothing was requested.
RenderScreenshotStatus render_poll_window_screenshot(RenderContext* context, char* out_path, size_t out_path_size);

// Pure helpers, exposed for tests.
// The frame's rectangle in the target, in whole pixels. Fill and 1:1 can reach past the target's edges,
// which the viewport then crops.
SDL_FRect render_compute_fit_rect(RenderFitMode fit_mode, int source_width, int source_height, int target_width,
                                  int target_height);
const char* render_filter_name(RenderFilter filter);
const char* render_fit_mode_name(RenderFitMode fit_mode);
const char* render_deblock_name(RenderDeblock deblock);
bool render_scaling_equals(const RenderScaling* left, const RenderScaling* right);
// Constants for one plane from its JPEG quantization table and the strengths. shift_count is left 0
// for the caller to set.
void render_compute_cleanup_constants(const Uint16 quantization[CAPTURE_JPEG_BLOCK_COEFFICIENTS], float deblock_strength,
                                      float temporal_strength, int plane_width, int plane_height,
                                      RenderCleanupConstants* out_constants);
// True when scaling selects FSR 1 and the fit rectangle enlarges the frame. Bilinear handles 1:1 and
// shrinking, which EASU is not made for.
bool render_uses_fsr(const RenderScaling* scaling, int source_width, int source_height, float fit_width, float fit_height);
// AMD's FsrEasuCon: four uint4 constants as float bit patterns, for an input of input_width x
// input_height pixels in a texture of the same size, enlarged to output_width x output_height.
void render_compute_easu_constants(float input_width, float input_height, float output_width, float output_height,
                                   Uint32 out_constants[16]);
void render_compute_color_conversion(ColorMatrix matrix, ColorRange range, RenderColorConversion* out_conversion);

void picture_adjustments_set_defaults(PictureAdjustments* adjustments);
bool picture_adjustments_are_default(const PictureAdjustments* adjustments);
bool picture_adjustments_equal(const PictureAdjustments* left, const PictureAdjustments* right);
// Clamps every value into its slider range. Values from the settings file pass through here.
void picture_adjustments_clamp(PictureAdjustments* adjustments);
// Folds the affine adjustments into the conversion rows and sets the gamma exponent. matrix gives the
// luma weights saturation keeps. Leaves the conversion untouched at default values, so the output stays
// bit-identical to no adjustment.
void render_apply_picture_adjustments(const PictureAdjustments* adjustments, ColorMatrix matrix,
                                      RenderColorConversion* conversion);
// Converts one YCbCr sample (0-255) to RGB (0-1) with the conversion's rows and no gamma, clamped to 0-1.
void render_convert_sample(const RenderColorConversion* conversion, float luma, float blue_difference,
                           float red_difference, float out_rgb[3]);

typedef enum PictureNeutralResult
{
    PICTURE_NEUTRAL_OK = 0,
    PICTURE_NEUTRAL_CLIPPED, // A channel is near white, so its true level is unknown.
    PICTURE_NEUTRAL_TOO_DARK // Too little signal: noise would decide the gains.
} PictureNeutralResult;

#define PICTURE_NEUTRAL_CLIP_LEVEL (250.0f / 255.0f)
#define PICTURE_NEUTRAL_DARK_LUMA (40.0f / 255.0f)

// Eyedropper white balance: gains that turn the RGB patch (0-1, before any adjustment) gray while
// keeping its luma under matrix's weights, each clamped to PICTURE_GAIN_MIN..MAX. out_gains is
// written only on PICTURE_NEUTRAL_OK.
PictureNeutralResult picture_compute_neutral_gains(const float patch_rgb[3], ColorMatrix matrix, float out_gains[3]);
