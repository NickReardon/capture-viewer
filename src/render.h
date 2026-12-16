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
} RenderColorConversion;

// One full-window screenshot in progress. Defined in render.c.
typedef struct RenderWindowScreenshot RenderWindowScreenshot;

typedef struct RenderContext
{
    SDL_Window* window;
    SDL_GPUDevice* device;
    SDL_GPUGraphicsPipeline* video_pipeline;
    SDL_GPUSampler* bilinear_sampler;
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
                          const RenderOverlay* overlay);
void render_clear_video(RenderContext* context);

// Renders the last uploaded frame again at its source resolution, with no overlay or window scaling,
// reads it back and saves it as PNG. Waits on the GPU, so it is for testing only and never runs in
// the normal present path (ADR 0003).
bool render_save_screenshot(RenderContext* context, const RenderColorConversion* color, const char* path);

typedef enum RenderScreenshotStatus
{
    RENDER_SCREENSHOT_IDLE,
    RENDER_SCREENSHOT_IN_PROGRESS,
    RENDER_SCREENSHOT_SAVED,
    RENDER_SCREENSHOT_FAILED
} RenderScreenshotStatus;

// Saves what the window shows, video and overlay, on the next presented frame. That frame draws
// everything a second time into an offscreen texture and downloads it, because swapchain textures
// cannot be read back. No step waits: render_poll_window_screenshot checks the download fence on
// later frames and a worker thread writes the PNG (ADR 0003). Returns false while another is in progress.
bool render_request_window_screenshot(RenderContext* context, const char* path);
// Call once per loop iteration. Returns SAVED or FAILED exactly once per request, with its path in
// out_path, IN_PROGRESS until then, and IDLE when nothing was requested.
RenderScreenshotStatus render_poll_window_screenshot(RenderContext* context, char* out_path, size_t out_path_size);

// Pure helpers, exposed for tests.
SDL_FRect render_compute_fit_rect(int source_width, int source_height, int target_width, int target_height);
void render_compute_color_conversion(ColorMatrix matrix, ColorRange range, RenderColorConversion* out_conversion);
