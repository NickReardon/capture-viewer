#include "render.h"

#include "log.h"
#include "present_shaders.h"
#include "profile.h"

#include <SDL3/SDL.h>

#include <stdatomic.h>

// D3D12 copies texture rows at 256-byte pitch and 512-byte placement alignment. Staging the upload in
// that layout keeps SDL on its direct copy path instead of realigning through a temporary buffer.
#define RENDER_UPLOAD_ROW_ALIGNMENT 256u
#define RENDER_UPLOAD_PLANE_ALIGNMENT 512u

static Uint32 render_align(Uint32 value, Uint32 alignment)
{
    return (value + alignment - 1u) & ~(alignment - 1u);
}

#define RENDER_SCREENSHOT_PATH_CAPACITY 1024

typedef enum RenderWindowScreenshotPhase
{
    RENDER_WINDOW_SCREENSHOT_REQUESTED,   // Waiting for the next presented frame.
    RENDER_WINDOW_SCREENSHOT_DOWNLOADING, // Submitted, fence not yet signaled.
    RENDER_WINDOW_SCREENSHOT_SAVING,      // Worker thread encodes and writes the PNG.
    RENDER_WINDOW_SCREENSHOT_FAILED
} RenderWindowScreenshotPhase;

struct RenderWindowScreenshot
{
    RenderWindowScreenshotPhase phase;
    char path[RENDER_SCREENSHOT_PATH_CAPACITY];
    bool include_overlay;
    SDL_GPUFence* fence;
    Uint32 width;
    Uint32 height;
    Uint32 row_pitch;
    SDL_PixelFormat surface_format;
    // Owned by the worker thread from its creation until is_done is set.
    SDL_Surface* surface;
    bool succeeded;
    SDL_Thread* save_thread;
    atomic_bool is_done;
};

static void render_window_screenshot_free(RenderContext* context, RenderWindowScreenshot* screenshot);
static void render_release_cleanup_plane(RenderContext* context, RenderCleanupPlane* plane);
static SDL_GPUTexture* render_create_cleanup_texture(RenderContext* context, RenderPlane plane, int width, int height);
static void render_dispatch_cleanup(RenderContext* context, SDL_GPUCommandBuffer* command_buffer, RenderCleanupPass pass,
                                    RenderPlane plane, SDL_GPUTexture* source, SDL_GPUTexture* history,
                                    SDL_GPUTexture* output, const RenderCleanupConstants* constants);

// Pure helpers

SDL_FRect render_compute_fit_rect(RenderFitMode fit_mode, int source_width, int source_height, int target_width,
                                  int target_height)
{
    SDL_FRect rect = {0.0f, 0.0f, (float)target_width, (float)target_height};
    if (source_width <= 0 || source_height <= 0 || target_width <= 0 || target_height <= 0 ||
        fit_mode == RENDER_FIT_MODE_STRETCH)
    {
        return rect;
    }
    const float scale_x = (float)target_width / (float)source_width;
    const float scale_y = (float)target_height / (float)source_height;
    const float fit_scale = SDL_min(scale_x, scale_y);
    float scale = fit_scale;
    switch (fit_mode)
    {
    case RENDER_FIT_MODE_FILL:
        scale = SDL_max(scale_x, scale_y);
        break;
    case RENDER_FIT_MODE_NATIVE:
        scale = 1.0f;
        break;
    case RENDER_FIT_MODE_INTEGER:
        scale = fit_scale >= 1.0f ? SDL_floorf(fit_scale) : fit_scale;
        break;
    case RENDER_FIT_MODE_FIT:
    case RENDER_FIT_MODE_STRETCH:
    case RENDER_FIT_MODE_COUNT:
    default:
        break;
    }
    // Whole pixels so the letterbox edges stay sharp.
    rect.w = SDL_floorf((float)source_width * scale + 0.5f);
    rect.h = SDL_floorf((float)source_height * scale + 0.5f);
    rect.x = SDL_floorf(((float)target_width - rect.w) * 0.5f);
    rect.y = SDL_floorf(((float)target_height - rect.h) * 0.5f);
    return rect;
}

const char* render_fit_mode_name(RenderFitMode fit_mode)
{
    switch (fit_mode)
    {
    case RENDER_FIT_MODE_FILL:
        return "Fill";
    case RENDER_FIT_MODE_STRETCH:
        return "Stretch";
    case RENDER_FIT_MODE_INTEGER:
        return "Integer";
    case RENDER_FIT_MODE_NATIVE:
        return "1:1";
    case RENDER_FIT_MODE_FIT:
    case RENDER_FIT_MODE_COUNT:
    default:
        return "Fit";
    }
}

const char* render_filter_name(RenderFilter filter)
{
    switch (filter)
    {
    case RENDER_FILTER_NEAREST:
        return "Nearest";
    case RENDER_FILTER_LANCZOS:
        return "Lanczos";
    case RENDER_FILTER_FSR1:
        return "FSR 1";
    case RENDER_FILTER_BILINEAR:
    case RENDER_FILTER_COUNT:
    default:
        return "Bilinear";
    }
}

const char* render_deblock_name(RenderDeblock deblock)
{
    switch (deblock)
    {
    case RENDER_DEBLOCK_EDGE:
        return "Edge";
    case RENDER_DEBLOCK_DCT_FAST:
        return "DCT fast";
    case RENDER_DEBLOCK_DCT_HIGH:
        return "DCT high quality";
    case RENDER_DEBLOCK_OFF:
    case RENDER_DEBLOCK_COUNT:
    default:
        return "Off";
    }
}

bool render_scaling_equals(const RenderScaling* left, const RenderScaling* right)
{
    return left->fit_mode == right->fit_mode && left->filter == right->filter &&
           left->sharpness_stops == right->sharpness_stops &&
           left->sharpen == right->sharpen && left->deblock == right->deblock &&
           left->deblock_strength == right->deblock_strength && left->temporal_denoise == right->temporal_denoise &&
           left->temporal_strength == right->temporal_strength;
}

void render_compute_cleanup_constants(const Uint16 quantization[CAPTURE_JPEG_BLOCK_COEFFICIENTS], float deblock_strength,
                                      float temporal_strength, int plane_width, int plane_height,
                                      RenderCleanupConstants* out_constants)
{
    SDL_zerop(out_constants);
    const float strength = SDL_clamp(deblock_strength, RENDER_DEBLOCK_STRENGTH_MIN, RENDER_DEBLOCK_STRENGTH_MAX);
    // Texture values are 0-1, JPEG steps are in 0-255 levels.
    for (int index = 0; index < CAPTURE_JPEG_BLOCK_COEFFICIENTS; ++index)
    {
        out_constants->thresholds[index] = strength * (float)quantization[index] * 0.5f / 255.0f;
    }
    // The largest of the DC and first two AC steps bounds the step a block edge can show. Chroma often
    // has a fine DC step and coarse AC steps, so DC alone would leave chroma blocks in place.
    const float block_step = (float)SDL_max(quantization[0], SDL_max(quantization[1], quantization[8]));
    out_constants->edge_alpha = strength * block_step / 255.0f;
    out_constants->edge_beta = out_constants->edge_alpha * 0.5f;
    const float temporal = SDL_clamp(temporal_strength, 0.0f, 1.0f);
    out_constants->history_weight = 0.9f * temporal;
    out_constants->motion_threshold = (2.0f + 8.0f * temporal) / 255.0f;
    out_constants->plane_width = plane_width;
    out_constants->plane_height = plane_height;
}

bool render_uses_fsr(const RenderScaling* scaling, int source_width, int source_height, float fit_width, float fit_height)
{
    if (scaling == NULL || scaling->filter != RENDER_FILTER_FSR1 || source_width <= 0 || source_height <= 0)
    {
        return false;
    }
    return fit_width > (float)source_width || fit_height > (float)source_height;
}

// scaling NULL draws Fit, like the scripted screenshot.
static RenderFitMode render_fit_mode(const RenderScaling* scaling)
{
    return scaling != NULL ? scaling->fit_mode : RENDER_FIT_MODE_FIT;
}

// The sampler that scales the frame into the window.
static SDL_GPUSampler* render_video_sampler(const RenderContext* context, const RenderScaling* scaling)
{
    return scaling != NULL && scaling->filter == RENDER_FILTER_NEAREST ? context->nearest_sampler : context->bilinear_sampler;
}

static Uint32 render_float_bits(float value)
{
    Uint32 bits;
    SDL_memcpy(&bits, &value, sizeof(bits));
    return bits;
}

void render_compute_easu_constants(float input_width, float input_height, float output_width, float output_height,
                                   Uint32 out_constants[16])
{
    // Output pixel position to input pixel position.
    out_constants[0] = render_float_bits(input_width / output_width);
    out_constants[1] = render_float_bits(input_height / output_height);
    out_constants[2] = render_float_bits(0.5f * input_width / output_width - 0.5f);
    out_constants[3] = render_float_bits(0.5f * input_height / output_height - 0.5f);
    // Input pixel position to texture coordinates, offset to the centers of the four gathers.
    out_constants[4] = render_float_bits(1.0f / input_width);
    out_constants[5] = render_float_bits(1.0f / input_height);
    out_constants[6] = render_float_bits(1.0f / input_width);
    out_constants[7] = render_float_bits(-1.0f / input_height);
    out_constants[8] = render_float_bits(-1.0f / input_width);
    out_constants[9] = render_float_bits(2.0f / input_height);
    out_constants[10] = render_float_bits(1.0f / input_width);
    out_constants[11] = render_float_bits(2.0f / input_height);
    out_constants[12] = render_float_bits(0.0f);
    out_constants[13] = render_float_bits(4.0f / input_height);
    out_constants[14] = 0u;
    out_constants[15] = 0u;
}

// Luma weights of a matrix: red, green, blue. Unknown counts as BT.709.
static void render_matrix_luma_weights(ColorMatrix matrix, float out_weights[3])
{
    float red_weight = 0.2126f;
    float blue_weight = 0.0722f;
    if (matrix == COLOR_MATRIX_BT601)
    {
        red_weight = 0.299f;
        blue_weight = 0.114f;
    }
    else if (matrix == COLOR_MATRIX_BT2020)
    {
        red_weight = 0.2627f;
        blue_weight = 0.0593f;
    }
    out_weights[0] = red_weight;
    out_weights[1] = 1.0f - red_weight - blue_weight;
    out_weights[2] = blue_weight;
}

void render_compute_color_conversion(ColorMatrix matrix, ColorRange range, RenderColorConversion* out_conversion)
{
    float weights[3];
    render_matrix_luma_weights(matrix, weights);
    const float red_weight = weights[0];
    const float green_weight = weights[1];
    const float blue_weight = weights[2];

    const bool is_full_range = range == COLOR_RANGE_FULL;
    const float luma_scale = is_full_range ? 1.0f : 255.0f / 219.0f;
    const float luma_offset = is_full_range ? 0.0f : 16.0f / 255.0f;
    const float chroma_scale = is_full_range ? 1.0f : 255.0f / 224.0f;
    const float chroma_offset = 128.0f / 255.0f;

    const float red_from_red_difference = 2.0f * (1.0f - red_weight);
    const float blue_from_blue_difference = 2.0f * (1.0f - blue_weight);
    const float green_from_blue_difference = blue_from_blue_difference * blue_weight / green_weight;
    const float green_from_red_difference = red_from_red_difference * red_weight / green_weight;

    const float luma_constant = -luma_scale * luma_offset;

    out_conversion->red_row[0] = luma_scale;
    out_conversion->red_row[1] = 0.0f;
    out_conversion->red_row[2] = red_from_red_difference * chroma_scale;
    out_conversion->red_row[3] = luma_constant - red_from_red_difference * chroma_scale * chroma_offset;

    out_conversion->green_row[0] = luma_scale;
    out_conversion->green_row[1] = -green_from_blue_difference * chroma_scale;
    out_conversion->green_row[2] = -green_from_red_difference * chroma_scale;
    out_conversion->green_row[3] =
        luma_constant + (green_from_blue_difference + green_from_red_difference) * chroma_scale * chroma_offset;

    out_conversion->blue_row[0] = luma_scale;
    out_conversion->blue_row[1] = blue_from_blue_difference * chroma_scale;
    out_conversion->blue_row[2] = 0.0f;
    out_conversion->blue_row[3] = luma_constant - blue_from_blue_difference * chroma_scale * chroma_offset;

    out_conversion->gamma_row[0] = 1.0f;
    out_conversion->gamma_row[1] = 0.0f;
    out_conversion->gamma_row[2] = 0.0f;
    out_conversion->gamma_row[3] = 0.0f;
}

// Picture adjustments (issue #22)

void picture_adjustments_set_defaults(PictureAdjustments* adjustments)
{
    adjustments->red_gain = 1.0f;
    adjustments->green_gain = 1.0f;
    adjustments->blue_gain = 1.0f;
    adjustments->brightness = 0.0f;
    adjustments->contrast = 1.0f;
    adjustments->saturation = 1.0f;
    adjustments->gamma = 1.0f;
}

bool picture_adjustments_are_default(const PictureAdjustments* adjustments)
{
    PictureAdjustments defaults;
    picture_adjustments_set_defaults(&defaults);
    return picture_adjustments_equal(adjustments, &defaults);
}

bool picture_adjustments_equal(const PictureAdjustments* left, const PictureAdjustments* right)
{
    return left->red_gain == right->red_gain && left->green_gain == right->green_gain &&
           left->blue_gain == right->blue_gain && left->brightness == right->brightness &&
           left->contrast == right->contrast && left->saturation == right->saturation && left->gamma == right->gamma;
}

void picture_adjustments_clamp(PictureAdjustments* adjustments)
{
    adjustments->red_gain = SDL_clamp(adjustments->red_gain, PICTURE_GAIN_MIN, PICTURE_GAIN_MAX);
    adjustments->green_gain = SDL_clamp(adjustments->green_gain, PICTURE_GAIN_MIN, PICTURE_GAIN_MAX);
    adjustments->blue_gain = SDL_clamp(adjustments->blue_gain, PICTURE_GAIN_MIN, PICTURE_GAIN_MAX);
    adjustments->brightness = SDL_clamp(adjustments->brightness, -PICTURE_BRIGHTNESS_LIMIT, PICTURE_BRIGHTNESS_LIMIT);
    adjustments->contrast = SDL_clamp(adjustments->contrast, 0.0f, PICTURE_CONTRAST_MAX);
    adjustments->saturation = SDL_clamp(adjustments->saturation, 0.0f, PICTURE_SATURATION_MAX);
    adjustments->gamma = SDL_clamp(adjustments->gamma, PICTURE_GAMMA_MIN, PICTURE_GAMMA_MAX);
}

// Ceiling: the adjustments work on gamma-encoded values, not linear light, so white balance shifts hue
// slightly differently from a camera's. Upgrade: linearize, apply the gains, re-encode, which costs two
// pow calls per pixel in the present shader.
void render_apply_picture_adjustments(const PictureAdjustments* adjustments, ColorMatrix matrix,
                                      RenderColorConversion* conversion)
{
    if (picture_adjustments_are_default(adjustments))
    {
        return;
    }
    float weights[3];
    render_matrix_luma_weights(matrix, weights);
    const float gains[3] = {adjustments->red_gain, adjustments->green_gain, adjustments->blue_gain};
    const float saturation = adjustments->saturation;
    const float contrast = adjustments->contrast;

    // RGB -> RGB as one 3x3: contrast * saturation * gains. Saturation mixes each channel with luma:
    // out_i = saturation * in_i + (1 - saturation) * luma.
    float linear[3][3];
    for (int row = 0; row < 3; ++row)
    {
        for (int column = 0; column < 3; ++column)
        {
            const float saturation_term = (1.0f - saturation) * weights[column] + (row == column ? saturation : 0.0f);
            linear[row][column] = contrast * saturation_term * gains[column];
        }
    }
    // Contrast pivots on mid gray, then brightness shifts.
    const float offset = 0.5f * (1.0f - contrast) + adjustments->brightness;

    const float* source_rows[3] = {conversion->red_row, conversion->green_row, conversion->blue_row};
    float result[3][4];
    for (int row = 0; row < 3; ++row)
    {
        for (int column = 0; column < 4; ++column)
        {
            result[row][column] = linear[row][0] * source_rows[0][column] + linear[row][1] * source_rows[1][column] +
                                  linear[row][2] * source_rows[2][column];
        }
        result[row][3] += offset;
    }
    SDL_memcpy(conversion->red_row, result[0], sizeof(conversion->red_row));
    SDL_memcpy(conversion->green_row, result[1], sizeof(conversion->green_row));
    SDL_memcpy(conversion->blue_row, result[2], sizeof(conversion->blue_row));
    conversion->gamma_row[0] = 1.0f / adjustments->gamma;
}

void render_convert_sample(const RenderColorConversion* conversion, float luma, float blue_difference,
                           float red_difference, float out_rgb[3])
{
    const float sample[4] = {luma / 255.0f, blue_difference / 255.0f, red_difference / 255.0f, 1.0f};
    const float* rows[3] = {conversion->red_row, conversion->green_row, conversion->blue_row};
    for (int channel = 0; channel < 3; ++channel)
    {
        const float value = rows[channel][0] * sample[0] + rows[channel][1] * sample[1] + rows[channel][2] * sample[2] +
                            rows[channel][3] * sample[3];
        out_rgb[channel] = SDL_clamp(value, 0.0f, 1.0f);
    }
}

PictureNeutralResult picture_compute_neutral_gains(const float patch_rgb[3], ColorMatrix matrix, float out_gains[3])
{
    for (int channel = 0; channel < 3; ++channel)
    {
        if (patch_rgb[channel] >= PICTURE_NEUTRAL_CLIP_LEVEL)
        {
            return PICTURE_NEUTRAL_CLIPPED;
        }
    }
    float weights[3];
    render_matrix_luma_weights(matrix, weights);
    const float luma = weights[0] * patch_rgb[0] + weights[1] * patch_rgb[1] + weights[2] * patch_rgb[2];
    if (luma < PICTURE_NEUTRAL_DARK_LUMA)
    {
        return PICTURE_NEUTRAL_TOO_DARK;
    }
    // Each channel scaled to the luma gives gray at the same luma. The dark check keeps every channel
    // that matters above zero, and the clamp bounds a channel that is near zero anyway.
    for (int channel = 0; channel < 3; ++channel)
    {
        const float gain = patch_rgb[channel] > 0.0f ? luma / patch_rgb[channel] : PICTURE_GAIN_MAX;
        out_gains[channel] = SDL_clamp(gain, PICTURE_GAIN_MIN, PICTURE_GAIN_MAX);
    }
    return PICTURE_NEUTRAL_OK;
}

const char* render_present_mode_name(SDL_GPUPresentMode present_mode)
{
    switch (present_mode)
    {
    case SDL_GPU_PRESENTMODE_MAILBOX:
        return "Mailbox";
    case SDL_GPU_PRESENTMODE_IMMEDIATE:
        return "Immediate";
    case SDL_GPU_PRESENTMODE_VSYNC:
    default:
        return "VSync";
    }
}

// Setup

// One shader in both formats, from the generated header.
typedef struct RenderShaderCode
{
    const unsigned char* spirv;
    size_t spirv_size;
    const unsigned char* dxil;
    size_t dxil_size;
} RenderShaderCode;

static SDL_GPUShader* render_create_shader(SDL_GPUDevice* device, SDL_GPUShaderStage stage, const RenderShaderCode* code,
                                           Uint32 sampler_count, Uint32 uniform_buffer_count)
{
    const SDL_GPUShaderFormat formats = SDL_GetGPUShaderFormats(device);

    SDL_GPUShaderCreateInfo create_info;
    SDL_zero(create_info);
    create_info.stage = stage;
    create_info.entrypoint = stage == SDL_GPU_SHADERSTAGE_VERTEX ? "VertexMain" : "FragmentMain";
    create_info.num_samplers = sampler_count;
    create_info.num_uniform_buffers = uniform_buffer_count;
    if ((formats & SDL_GPU_SHADERFORMAT_DXIL) != 0)
    {
        create_info.format = SDL_GPU_SHADERFORMAT_DXIL;
        create_info.code = code->dxil;
        create_info.code_size = code->dxil_size;
    }
    else if ((formats & SDL_GPU_SHADERFORMAT_SPIRV) != 0)
    {
        create_info.format = SDL_GPU_SHADERFORMAT_SPIRV;
        create_info.code = code->spirv;
        create_info.code_size = code->spirv_size;
    }
    else
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "GPU device takes neither DXIL nor SPIR-V");
        return NULL;
    }
    SDL_GPUShader* shader = SDL_CreateGPUShader(device, &create_info);
    if (shader == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "SDL_CreateGPUShader failed: %s", SDL_GetError());
    }
    return shader;
}

// A full-viewport triangle pipeline that writes the swapchain format. Every pass here uses one: the
// present pass, and the FSR 1 passes, whose intermediate textures share that format.
static SDL_GPUGraphicsPipeline* render_create_fullscreen_pipeline(RenderContext* context, SDL_GPUShader* vertex_shader,
                                                                  const RenderShaderCode* fragment_code, Uint32 sampler_count,
                                                                  const char* name)
{
    SDL_GPUGraphicsPipeline* pipeline = NULL;
    SDL_GPUShader* fragment_shader =
        render_create_shader(context->device, SDL_GPU_SHADERSTAGE_FRAGMENT, fragment_code, sampler_count, 1);
    if (fragment_shader == NULL)
    {
        goto cleanup;
    }

    SDL_GPUColorTargetDescription color_target;
    SDL_zero(color_target);
    color_target.format = render_swapchain_format(context);

    SDL_GPUGraphicsPipelineCreateInfo pipeline_info;
    SDL_zero(pipeline_info);
    pipeline_info.vertex_shader = vertex_shader;
    pipeline_info.fragment_shader = fragment_shader;
    pipeline_info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
    pipeline_info.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    pipeline_info.rasterizer_state.cull_mode = SDL_GPU_CULLMODE_NONE;
    pipeline_info.target_info.num_color_targets = 1;
    pipeline_info.target_info.color_target_descriptions = &color_target;
    pipeline = SDL_CreateGPUGraphicsPipeline(context->device, &pipeline_info);
    if (pipeline == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "SDL_CreateGPUGraphicsPipeline (%s) failed: %s", name, SDL_GetError());
    }

cleanup:
    if (fragment_shader != NULL)
    {
        SDL_ReleaseGPUShader(context->device, fragment_shader);
    }
    return pipeline;
}

// Cleanup compute pipelines (issue #56)

#define RENDER_CLEANUP_LUMA_FORMAT SDL_GPU_TEXTUREFORMAT_R16_UNORM
#define RENDER_CLEANUP_CHROMA_FORMAT SDL_GPU_TEXTUREFORMAT_R16G16_UNORM
#define RENDER_CLEANUP_TEXTURE_USAGE (SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COMPUTE_STORAGE_WRITE)
// Tile of one CLEANUP_DCT group, as in shaders/cleanup.hlsl.
#define RENDER_DCT_TILE_WIDTH 32
#define RENDER_DCT_TILE_HEIGHT 24

static SDL_GPUComputePipeline* render_create_compute_pipeline(RenderContext* context, const RenderShaderCode* code,
                                                              Uint32 sampler_count, Uint32 thread_count_x,
                                                              Uint32 thread_count_y, const char* name)
{
    const SDL_GPUShaderFormat formats = SDL_GetGPUShaderFormats(context->device);
    SDL_GPUComputePipelineCreateInfo create_info;
    SDL_zero(create_info);
    if ((formats & SDL_GPU_SHADERFORMAT_DXIL) != 0)
    {
        create_info.format = SDL_GPU_SHADERFORMAT_DXIL;
        create_info.code = code->dxil;
        create_info.code_size = code->dxil_size;
    }
    else
    {
        create_info.format = SDL_GPU_SHADERFORMAT_SPIRV;
        create_info.code = code->spirv;
        create_info.code_size = code->spirv_size;
    }
    create_info.entrypoint = "ComputeMain";
    create_info.num_samplers = sampler_count;
    create_info.num_readwrite_storage_textures = 1;
    create_info.num_uniform_buffers = 1;
    create_info.threadcount_x = thread_count_x;
    create_info.threadcount_y = thread_count_y;
    create_info.threadcount_z = 1;
    SDL_GPUComputePipeline* pipeline = SDL_CreateGPUComputePipeline(context->device, &create_info);
    if (pipeline == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "SDL_CreateGPUComputePipeline (%s) failed: %s", name, SDL_GetError());
    }
    return pipeline;
}

static void render_release_cleanup_pipelines(RenderContext* context)
{
    for (int pass = 0; pass < RENDER_CLEANUP_PASS_COUNT; ++pass)
    {
        for (int plane = 0; plane < RENDER_PLANE_COUNT; ++plane)
        {
            if (context->cleanup_pipelines[pass][plane] != NULL)
            {
                SDL_ReleaseGPUComputePipeline(context->device, context->cleanup_pipelines[pass][plane]);
                context->cleanup_pipelines[pass][plane] = NULL;
            }
        }
    }
}

// The cleanup filters are optional: without 16-bit storage textures or with a pipeline failure they
// are all off, and the video draws from the uploaded planes as before.
static void render_create_cleanup_pipelines(RenderContext* context)
{
    if (!SDL_GPUTextureSupportsFormat(context->device, RENDER_CLEANUP_LUMA_FORMAT, SDL_GPU_TEXTURETYPE_2D,
                                      RENDER_CLEANUP_TEXTURE_USAGE) ||
        !SDL_GPUTextureSupportsFormat(context->device, RENDER_CLEANUP_CHROMA_FORMAT, SDL_GPU_TEXTURETYPE_2D,
                                      RENDER_CLEANUP_TEXTURE_USAGE))
    {
        LOG_WARNING(LOG_CHANNEL_RENDER, "No 16-bit storage textures on this GPU driver, deblock and temporal denoise are off");
        return;
    }
    const RenderShaderCode codes[RENDER_CLEANUP_PASS_COUNT][RENDER_PLANE_COUNT] = {
        {{cleanup_edge_luma_spirv, sizeof(cleanup_edge_luma_spirv), cleanup_edge_luma_dxil, sizeof(cleanup_edge_luma_dxil)},
         {cleanup_edge_chroma_spirv, sizeof(cleanup_edge_chroma_spirv), cleanup_edge_chroma_dxil,
          sizeof(cleanup_edge_chroma_dxil)}},
        {{cleanup_dct_luma_spirv, sizeof(cleanup_dct_luma_spirv), cleanup_dct_luma_dxil, sizeof(cleanup_dct_luma_dxil)},
         {cleanup_dct_chroma_spirv, sizeof(cleanup_dct_chroma_spirv), cleanup_dct_chroma_dxil,
          sizeof(cleanup_dct_chroma_dxil)}},
        {{cleanup_temporal_luma_spirv, sizeof(cleanup_temporal_luma_spirv), cleanup_temporal_luma_dxil,
          sizeof(cleanup_temporal_luma_dxil)},
         {cleanup_temporal_chroma_spirv, sizeof(cleanup_temporal_chroma_spirv), cleanup_temporal_chroma_dxil,
          sizeof(cleanup_temporal_chroma_dxil)}},
    };
    static const char* const names[RENDER_CLEANUP_PASS_COUNT][RENDER_PLANE_COUNT] = {
        {"edge deblock luma", "edge deblock chroma"},
        {"DCT deblock luma", "DCT deblock chroma"},
        {"temporal denoise luma", "temporal denoise chroma"},
    };
    for (int pass = 0; pass < RENDER_CLEANUP_PASS_COUNT; ++pass)
    {
        const bool is_dct = pass == RENDER_CLEANUP_PASS_DCT;
        const Uint32 sampler_count = pass == RENDER_CLEANUP_PASS_TEMPORAL ? 2u : 1u;
        for (int plane = 0; plane < RENDER_PLANE_COUNT; ++plane)
        {
            context->cleanup_pipelines[pass][plane] = render_create_compute_pipeline(
                context, &codes[pass][plane], sampler_count, is_dct ? 64u : 8u, is_dct ? 1u : 8u, names[pass][plane]);
            if (context->cleanup_pipelines[pass][plane] == NULL)
            {
                LOG_WARNING(LOG_CHANNEL_RENDER, "Deblock and temporal denoise are off");
                render_release_cleanup_pipelines(context);
                return;
            }
        }
    }
}

static bool render_has_cleanup(const RenderContext* context)
{
    return context->cleanup_pipelines[0][0] != NULL;
}

static bool render_create_pipelines(RenderContext* context)
{
    const RenderShaderCode vertex_code = {present_vertex_spirv, sizeof(present_vertex_spirv), present_vertex_dxil,
                                          sizeof(present_vertex_dxil)};
    const RenderShaderCode present_code = {present_fragment_spirv, sizeof(present_fragment_spirv), present_fragment_dxil,
                                           sizeof(present_fragment_dxil)};
    const RenderShaderCode easu_code = {fsr_easu_fragment_spirv, sizeof(fsr_easu_fragment_spirv), fsr_easu_fragment_dxil,
                                        sizeof(fsr_easu_fragment_dxil)};
    const RenderShaderCode rcas_code = {fsr_rcas_fragment_spirv, sizeof(fsr_rcas_fragment_spirv), fsr_rcas_fragment_dxil,
                                        sizeof(fsr_rcas_fragment_dxil)};
    const RenderShaderCode rgb_code = {present_rgb_fragment_spirv, sizeof(present_rgb_fragment_spirv),
                                       present_rgb_fragment_dxil, sizeof(present_rgb_fragment_dxil)};
    const RenderShaderCode lanczos_code = {present_lanczos_fragment_spirv, sizeof(present_lanczos_fragment_spirv),
                                           present_lanczos_fragment_dxil, sizeof(present_lanczos_fragment_dxil)};

    SDL_GPUShader* vertex_shader = render_create_shader(context->device, SDL_GPU_SHADERSTAGE_VERTEX, &vertex_code, 0, 0);
    if (vertex_shader == NULL)
    {
        return false;
    }
    context->video_pipeline = render_create_fullscreen_pipeline(context, vertex_shader, &present_code, 2, "present");
    context->easu_pipeline = render_create_fullscreen_pipeline(context, vertex_shader, &easu_code, 1, "FSR 1 EASU");
    context->rcas_pipeline = render_create_fullscreen_pipeline(context, vertex_shader, &rcas_code, 1, "FSR 1 RCAS");
    context->rgb_pipeline = render_create_fullscreen_pipeline(context, vertex_shader, &rgb_code, 1, "RGB");
    context->lanczos_pipeline = render_create_fullscreen_pipeline(context, vertex_shader, &lanczos_code, 1, "Lanczos");
    SDL_ReleaseGPUShader(context->device, vertex_shader);
    // FSR 1 is optional: without it the Filter setting falls back to bilinear.
    if (context->easu_pipeline == NULL || context->rcas_pipeline == NULL)
    {
        LOG_WARNING(LOG_CHANNEL_RENDER, "FSR 1 unavailable on this GPU driver, the FSR 1 filter draws bilinear");
        if (context->easu_pipeline != NULL)
        {
            SDL_ReleaseGPUGraphicsPipeline(context->device, context->easu_pipeline);
            context->easu_pipeline = NULL;
        }
        if (context->rcas_pipeline != NULL)
        {
            SDL_ReleaseGPUGraphicsPipeline(context->device, context->rcas_pipeline);
            context->rcas_pipeline = NULL;
        }
    }
    if (context->rgb_pipeline == NULL)
    {
        LOG_WARNING(LOG_CHANNEL_RENDER, "RGB pipeline unavailable, Sharpen without FSR 1 does nothing");
    }
    if (context->lanczos_pipeline == NULL)
    {
        LOG_WARNING(LOG_CHANNEL_RENDER, "Lanczos pipeline unavailable, the Lanczos filter draws bilinear");
    }
    render_create_cleanup_pipelines(context);
    return context->video_pipeline != NULL;
}

static SDL_GPUTexture* render_create_plane_texture(SDL_GPUDevice* device, SDL_GPUTextureFormat format, int width, int height)
{
    SDL_GPUTextureCreateInfo texture_info;
    SDL_zero(texture_info);
    texture_info.type = SDL_GPU_TEXTURETYPE_2D;
    texture_info.format = format;
    texture_info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    texture_info.width = (Uint32)width;
    texture_info.height = (Uint32)height;
    texture_info.layer_count_or_depth = 1;
    texture_info.num_levels = 1;
    SDL_GPUTexture* texture = SDL_CreateGPUTexture(device, &texture_info);
    if (texture == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "SDL_CreateGPUTexture %dx%d failed: %s", width, height, SDL_GetError());
    }
    return texture;
}

// Draws the video pipeline once into the first swapchain image and waits on its fence. Some drivers
// (lavapipe for one) compile shader variants on first draw, not at pipeline creation, which stalled
// the first presented frame by 0.15-1.5 s and skipped every frame captured meanwhile. Paying that
// cost here keeps it out of the present path (ADR 0003). The planes use the real plane formats,
// since drivers key variants on them. Their contents do not matter: an all-zero color conversion
// draws black. Drawing into the swapchain, not an offscreen target, avoids releasing a color target,
// which trips a lock-order inversion inside SDL's Vulkan backend under ThreadSanitizer.
// Ceiling: warms only the video and FSR 1 pipelines. The UI overlay pipeline still compiles on its first draw.
// Upgrade: warm the overlay pipeline the same way if its first frame shows a stall.
static bool render_warm_up(RenderContext* context)
{
    bool succeeded = false;
    SDL_GPUTexture* luma = NULL;
    SDL_GPUTexture* chroma = NULL;
    SDL_GPUTexture* rgb = NULL;
    SDL_GPUTexture* cleanup_outputs[RENDER_PLANE_COUNT] = {NULL, NULL};
    SDL_GPUFence* fence = NULL;
    const Uint64 start_ns = SDL_GetTicksNS();

    luma = render_create_plane_texture(context->device, SDL_GPU_TEXTUREFORMAT_R8_UNORM, 2, 2);
    chroma = render_create_plane_texture(context->device, SDL_GPU_TEXTUREFORMAT_R8G8_UNORM, 1, 1);
    // Sampled only, never a color target, so releasing it is safe (see render_destroy_device).
    rgb = render_create_plane_texture(context->device, render_swapchain_format(context), 1, 1);
    if (luma == NULL || chroma == NULL || rgb == NULL)
    {
        goto cleanup;
    }

    SDL_GPUCommandBuffer* command_buffer = SDL_AcquireGPUCommandBuffer(context->device);
    if (command_buffer == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "SDL_AcquireGPUCommandBuffer failed: %s", SDL_GetError());
        goto cleanup;
    }
    SDL_GPUTexture* swapchain_texture = NULL;
    if (!SDL_WaitAndAcquireGPUSwapchainTexture(command_buffer, context->window, &swapchain_texture, NULL, NULL))
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "SDL_WaitAndAcquireGPUSwapchainTexture failed: %s", SDL_GetError());
        SDL_CancelGPUCommandBuffer(command_buffer);
        goto cleanup;
    }
    if (swapchain_texture == NULL)
    {
        // Minimized at startup. The first presented frame pays the compile instead.
        LOG_WARNING(LOG_CHANNEL_RENDER, "No swapchain image at startup, video pipelines not warmed up");
        SDL_CancelGPUCommandBuffer(command_buffer);
        succeeded = true;
        goto cleanup;
    }

    SDL_GPUColorTargetInfo color_target;
    SDL_zero(color_target);
    color_target.texture = swapchain_texture;
    color_target.clear_color.a = 1.0f;
    color_target.load_op = SDL_GPU_LOADOP_CLEAR;
    color_target.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass* render_pass = SDL_BeginGPURenderPass(command_buffer, &color_target, 1, NULL);
    const SDL_GPUTextureSamplerBinding sampler_bindings[2] = {
        {luma, context->bilinear_sampler},
        {chroma, context->bilinear_sampler},
    };
    RenderColorConversion color;
    SDL_zero(color);
    SDL_BindGPUGraphicsPipeline(render_pass, context->video_pipeline);
    SDL_BindGPUFragmentSamplers(render_pass, 0, sampler_bindings, 2);
    SDL_PushGPUFragmentUniformData(command_buffer, 0, &color, sizeof(color));
    SDL_DrawGPUPrimitives(render_pass, 3, 1, 0, 0);
    // The FSR 1 pipelines too, so switching the filter on later does not stall either. Zero constants
    // are harmless: the draws only exist to make the driver compile.
    if (context->easu_pipeline != NULL)
    {
        const SDL_GPUTextureSamplerBinding rgb_binding = {rgb, context->bilinear_sampler};
        const Uint32 zero_constants[16] = {0};
        SDL_BindGPUGraphicsPipeline(render_pass, context->easu_pipeline);
        SDL_BindGPUFragmentSamplers(render_pass, 0, &rgb_binding, 1);
        SDL_PushGPUFragmentUniformData(command_buffer, 0, zero_constants, 16u * sizeof(Uint32));
        SDL_DrawGPUPrimitives(render_pass, 3, 1, 0, 0);
        SDL_BindGPUGraphicsPipeline(render_pass, context->rcas_pipeline);
        SDL_BindGPUFragmentSamplers(render_pass, 0, &rgb_binding, 1);
        SDL_PushGPUFragmentUniformData(command_buffer, 0, zero_constants, 8u * sizeof(Uint32));
        SDL_DrawGPUPrimitives(render_pass, 3, 1, 0, 0);
    }
    if (context->rgb_pipeline != NULL)
    {
        const SDL_GPUTextureSamplerBinding rgb_binding = {rgb, context->bilinear_sampler};
        const float zero_constants[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        SDL_BindGPUGraphicsPipeline(render_pass, context->rgb_pipeline);
        SDL_BindGPUFragmentSamplers(render_pass, 0, &rgb_binding, 1);
        SDL_PushGPUFragmentUniformData(command_buffer, 0, zero_constants, sizeof(zero_constants));
        SDL_DrawGPUPrimitives(render_pass, 3, 1, 0, 0);
    }
    if (context->lanczos_pipeline != NULL)
    {
        // A 1x1 frame, so every load stays inside the texture.
        const SDL_GPUTextureSamplerBinding rgb_binding = {rgb, context->bilinear_sampler};
        const float frame_size[4] = {1.0f, 1.0f, 0.0f, 0.0f};
        SDL_BindGPUGraphicsPipeline(render_pass, context->lanczos_pipeline);
        SDL_BindGPUFragmentSamplers(render_pass, 0, &rgb_binding, 1);
        SDL_PushGPUFragmentUniformData(command_buffer, 0, frame_size, sizeof(frame_size));
        SDL_DrawGPUPrimitives(render_pass, 3, 1, 0, 0);
    }
    SDL_EndGPURenderPass(render_pass);

    // The cleanup compute pipelines, on 1x1 planes. lavapipe compiled them on first dispatch, which
    // stalled the first frame with a filter on by about 2 s.
    if (render_has_cleanup(context))
    {
        SDL_GPUTexture* const sources[RENDER_PLANE_COUNT] = {luma, chroma};
        RenderCleanupConstants constants;
        SDL_zero(constants);
        constants.plane_width = 1;
        constants.plane_height = 1;
        for (int plane = 0; plane < RENDER_PLANE_COUNT; ++plane)
        {
            cleanup_outputs[plane] = render_create_cleanup_texture(context, (RenderPlane)plane, 1, 1);
            if (cleanup_outputs[plane] == NULL)
            {
                SDL_CancelGPUCommandBuffer(command_buffer);
                goto cleanup;
            }
            for (int pass = 0; pass < RENDER_CLEANUP_PASS_COUNT; ++pass)
            {
                render_dispatch_cleanup(context, command_buffer, (RenderCleanupPass)pass, (RenderPlane)plane,
                                        sources[plane], sources[plane], cleanup_outputs[plane], &constants);
            }
        }
    }

    fence = SDL_SubmitGPUCommandBufferAndAcquireFence(command_buffer);
    if (fence == NULL || !SDL_WaitForGPUFences(context->device, true, &fence, 1))
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "Warm-up submit or wait failed: %s", SDL_GetError());
        goto cleanup;
    }
    LOG_INFO(LOG_CHANNEL_RENDER, "Video, FSR 1 and cleanup pipelines warmed up in %.1f ms", (double)(SDL_GetTicksNS() - start_ns) / 1.0e6);
    succeeded = true;

cleanup:
    if (fence != NULL)
    {
        SDL_ReleaseGPUFence(context->device, fence);
    }
    for (int plane = 0; plane < RENDER_PLANE_COUNT; ++plane)
    {
        if (cleanup_outputs[plane] != NULL)
        {
            SDL_ReleaseGPUTexture(context->device, cleanup_outputs[plane]);
        }
    }
    if (rgb != NULL)
    {
        SDL_ReleaseGPUTexture(context->device, rgb);
    }
    if (chroma != NULL)
    {
        SDL_ReleaseGPUTexture(context->device, chroma);
    }
    if (luma != NULL)
    {
        SDL_ReleaseGPUTexture(context->device, luma);
    }
    return succeeded;
}

// Releasing a color target that has been drawn to trips a lock-order inversion inside SDL's Vulkan
// backend (SDL 3.4.8). Destroying the texture, which SDL defers to its next cleanup, takes the dispose
// lock and then the framebuffer cache lock to drop the texture's framebuffers. Releasing the window's
// swapchain takes them in the other order. Both run on the calling thread, and every GPU call here is on
// the main thread, so it cannot deadlock, but ThreadSanitizer reports it. SDL is not instrumented, so a
// report names only our frames above the function that calls SDL: tests/tsan_suppressions.txt matches
// render_shutdown, which is why the SDL calls that run that cleanup sit one level below it. Runtime
// releases (render_ensure_window_capture growing, render_save_screenshot, the FSR 1 textures on a mode
// change or a larger window) are not covered, and CI runs none of them under ThreadSanitizer.
// Ceiling: relies on Debug builds keeping this function out of line. Upgrade: drop it and the
// suppression once an SDL release orders those locks consistently (issue #40).
static void render_destroy_device(RenderContext* context)
{
    SDL_ReleaseWindowFromGPUDevice(context->device, context->window);
    SDL_DestroyGPUDevice(context->device);
}

bool render_init(RenderContext* context, SDL_Window* window)
{
    SDL_zerop(context);
    context->window = window;
    context->cleanup_logged_state = -1;

    context->device = SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_DXIL | SDL_GPU_SHADERFORMAT_SPIRV, false, NULL);
    if (context->device == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "SDL_CreateGPUDevice failed: %s", SDL_GetError());
        goto failed;
    }
    LOG_INFO(LOG_CHANNEL_RENDER, "GPU driver: %s", SDL_GetGPUDeviceDriver(context->device));

    if (!SDL_ClaimWindowForGPUDevice(context->device, window))
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "SDL_ClaimWindowForGPUDevice failed: %s", SDL_GetError());
        goto failed;
    }

    // ADR 0009: mailbox, falling back to vsync where the driver lacks it.
    context->present_mode = SDL_GPU_PRESENTMODE_MAILBOX;
    if (!SDL_WindowSupportsGPUPresentMode(context->device, window, SDL_GPU_PRESENTMODE_MAILBOX))
    {
        context->present_mode = SDL_GPU_PRESENTMODE_VSYNC;
        LOG_WARNING(LOG_CHANNEL_RENDER, "Mailbox present mode unsupported, falling back to VSync (adds latency)");
    }
    if (!SDL_SetGPUSwapchainParameters(context->device, window, SDL_GPU_SWAPCHAINCOMPOSITION_SDR, context->present_mode))
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "SDL_SetGPUSwapchainParameters failed: %s", SDL_GetError());
        goto failed;
    }
    // ADR 0003: one frame in flight. Acquiring a swapchain texture never blocks, it returns none while
    // the previous frame is still on the GPU and the caller retries.
    if (!SDL_SetGPUAllowedFramesInFlight(context->device, 1))
    {
        LOG_WARNING(LOG_CHANNEL_RENDER, "SDL_SetGPUAllowedFramesInFlight(1) failed: %s", SDL_GetError());
    }
    LOG_INFO(LOG_CHANNEL_RENDER, "Present mode: %s", render_present_mode_name(context->present_mode));

    if (!render_create_pipelines(context))
    {
        goto failed;
    }

    SDL_GPUSamplerCreateInfo sampler_info;
    SDL_zero(sampler_info);
    sampler_info.min_filter = SDL_GPU_FILTER_LINEAR;
    sampler_info.mag_filter = SDL_GPU_FILTER_LINEAR;
    sampler_info.mipmap_mode = SDL_GPU_SAMPLERMIPMAPMODE_NEAREST;
    sampler_info.address_mode_u = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    sampler_info.address_mode_v = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    sampler_info.address_mode_w = SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    context->bilinear_sampler = SDL_CreateGPUSampler(context->device, &sampler_info);
    sampler_info.min_filter = SDL_GPU_FILTER_NEAREST;
    sampler_info.mag_filter = SDL_GPU_FILTER_NEAREST;
    context->nearest_sampler = SDL_CreateGPUSampler(context->device, &sampler_info);
    if (context->bilinear_sampler == NULL || context->nearest_sampler == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "SDL_CreateGPUSampler failed: %s", SDL_GetError());
        goto failed;
    }
    if (!render_warm_up(context))
    {
        goto failed;
    }
    return true;

failed:
    render_shutdown(context);
    return false;
}

void render_shutdown(RenderContext* context)
{
    if (context->device == NULL)
    {
        return;
    }
    SDL_WaitForGPUIdle(context->device);
    if (context->window_screenshot != NULL)
    {
        render_window_screenshot_free(context, context->window_screenshot);
    }
    if (context->window_capture_buffer != NULL)
    {
        SDL_ReleaseGPUTransferBuffer(context->device, context->window_capture_buffer);
    }
    if (context->window_capture_texture != NULL)
    {
        SDL_ReleaseGPUTexture(context->device, context->window_capture_texture);
    }
    if (context->upload_buffer != NULL)
    {
        SDL_ReleaseGPUTransferBuffer(context->device, context->upload_buffer);
    }
    if (context->luma_texture != NULL)
    {
        SDL_ReleaseGPUTexture(context->device, context->luma_texture);
    }
    if (context->chroma_texture != NULL)
    {
        SDL_ReleaseGPUTexture(context->device, context->chroma_texture);
    }
    if (context->nearest_sampler != NULL)
    {
        SDL_ReleaseGPUSampler(context->device, context->nearest_sampler);
        context->nearest_sampler = NULL;
    }
    if (context->bilinear_sampler != NULL)
    {
        SDL_ReleaseGPUSampler(context->device, context->bilinear_sampler);
    }
    if (context->fsr_easu_texture != NULL)
    {
        SDL_ReleaseGPUTexture(context->device, context->fsr_easu_texture);
    }
    if (context->fsr_rgb_texture != NULL)
    {
        SDL_ReleaseGPUTexture(context->device, context->fsr_rgb_texture);
    }
    if (context->video_pipeline != NULL)
    {
        SDL_ReleaseGPUGraphicsPipeline(context->device, context->video_pipeline);
    }
    if (context->easu_pipeline != NULL)
    {
        SDL_ReleaseGPUGraphicsPipeline(context->device, context->easu_pipeline);
    }
    if (context->rcas_pipeline != NULL)
    {
        SDL_ReleaseGPUGraphicsPipeline(context->device, context->rcas_pipeline);
    }
    if (context->lanczos_pipeline != NULL)
    {
        SDL_ReleaseGPUGraphicsPipeline(context->device, context->lanczos_pipeline);
        context->lanczos_pipeline = NULL;
    }
    if (context->rgb_pipeline != NULL)
    {
        SDL_ReleaseGPUGraphicsPipeline(context->device, context->rgb_pipeline);
    }
    for (int plane = 0; plane < RENDER_PLANE_COUNT; ++plane)
    {
        render_release_cleanup_plane(context, &context->cleanup_planes[plane]);
    }
    render_release_cleanup_pipelines(context);
    render_destroy_device(context);
    SDL_zerop(context);
}

SDL_GPUTextureFormat render_swapchain_format(const RenderContext* context)
{
    return SDL_GetGPUSwapchainTextureFormat(context->device, context->window);
}

void render_clear_video(RenderContext* context)
{
    context->has_video = false;
    // The next mode's first frame must not blend with this one's last.
    for (int plane = 0; plane < RENDER_PLANE_COUNT; ++plane)
    {
        context->cleanup_planes[plane].has_history = false;
    }
}

// Upload

static bool render_ensure_textures(RenderContext* context, const CaptureFrame* frame)
{
    if (context->luma_texture == NULL || context->luma_texture_width != frame->width ||
        context->luma_texture_height != frame->height)
    {
        if (context->luma_texture != NULL)
        {
            SDL_ReleaseGPUTexture(context->device, context->luma_texture);
        }
        context->luma_texture =
            render_create_plane_texture(context->device, SDL_GPU_TEXTUREFORMAT_R8_UNORM, frame->width, frame->height);
        if (context->luma_texture == NULL)
        {
            return false;
        }
        context->luma_texture_width = frame->width;
        context->luma_texture_height = frame->height;
        LOG_INFO(LOG_CHANNEL_RENDER, "Luma texture %dx%d", frame->width, frame->height);
    }
    if (context->chroma_texture == NULL || context->chroma_texture_width != frame->chroma_width ||
        context->chroma_texture_height != frame->chroma_height)
    {
        if (context->chroma_texture != NULL)
        {
            SDL_ReleaseGPUTexture(context->device, context->chroma_texture);
        }
        context->chroma_texture = render_create_plane_texture(context->device, SDL_GPU_TEXTUREFORMAT_R8G8_UNORM,
                                                              frame->chroma_width, frame->chroma_height);
        if (context->chroma_texture == NULL)
        {
            return false;
        }
        context->chroma_texture_width = frame->chroma_width;
        context->chroma_texture_height = frame->chroma_height;
        LOG_INFO(LOG_CHANNEL_RENDER, "Chroma texture %dx%d", frame->chroma_width, frame->chroma_height);
    }
    return true;
}

static bool render_upload_frame(RenderContext* context, SDL_GPUCommandBuffer* command_buffer, const CaptureFrame* frame)
{
    if (!render_ensure_textures(context, frame))
    {
        return false;
    }

    const Uint32 luma_pitch = render_align((Uint32)frame->width, RENDER_UPLOAD_ROW_ALIGNMENT);
    const Uint32 chroma_row_bytes = (Uint32)frame->chroma_width * 2u;
    const Uint32 chroma_pitch = render_align(chroma_row_bytes, RENDER_UPLOAD_ROW_ALIGNMENT);
    const Uint32 chroma_offset = render_align(luma_pitch * (Uint32)frame->height, RENDER_UPLOAD_PLANE_ALIGNMENT);
    const Uint32 upload_size = chroma_offset + chroma_pitch * (Uint32)frame->chroma_height;

    if (context->upload_buffer == NULL || context->upload_buffer_size < upload_size)
    {
        if (context->upload_buffer != NULL)
        {
            SDL_ReleaseGPUTransferBuffer(context->device, context->upload_buffer);
        }
        SDL_GPUTransferBufferCreateInfo buffer_info;
        SDL_zero(buffer_info);
        buffer_info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
        buffer_info.size = upload_size;
        context->upload_buffer = SDL_CreateGPUTransferBuffer(context->device, &buffer_info);
        if (context->upload_buffer == NULL)
        {
            LOG_ERROR(LOG_CHANNEL_RENDER, "SDL_CreateGPUTransferBuffer failed: %s", SDL_GetError());
            context->upload_buffer_size = 0;
            return false;
        }
        context->upload_buffer_size = upload_size;
    }

    // Cycling hands back a fresh buffer if the GPU still reads the previous one, so mapping never waits.
    // Ceiling: one CPU copy of the frame into the transfer buffer, ~0.3 ms at 1080p NV12, more at 4K.
    // Upgrade: capture thread writes straight into persistently mapped transfer buffers.
    Uint8* mapped = (Uint8*)SDL_MapGPUTransferBuffer(context->device, context->upload_buffer, true);
    if (mapped == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "SDL_MapGPUTransferBuffer failed: %s", SDL_GetError());
        return false;
    }
    for (int row = 0; row < frame->height; ++row)
    {
        SDL_memcpy(mapped + (size_t)row * luma_pitch, frame->luma_plane + (size_t)row * (size_t)frame->width,
                   (size_t)frame->width);
    }
    for (int row = 0; row < frame->chroma_height; ++row)
    {
        SDL_memcpy(mapped + chroma_offset + (size_t)row * chroma_pitch,
                   frame->chroma_plane + (size_t)row * chroma_row_bytes, chroma_row_bytes);
    }
    SDL_UnmapGPUTransferBuffer(context->device, context->upload_buffer);

    SDL_GPUCopyPass* copy_pass = SDL_BeginGPUCopyPass(command_buffer);
    SDL_GPUTextureTransferInfo source;
    SDL_GPUTextureRegion destination;

    SDL_zero(source);
    source.transfer_buffer = context->upload_buffer;
    source.offset = 0;
    source.pixels_per_row = luma_pitch;
    source.rows_per_layer = (Uint32)frame->height;
    SDL_zero(destination);
    destination.texture = context->luma_texture;
    destination.w = (Uint32)frame->width;
    destination.h = (Uint32)frame->height;
    destination.d = 1;
    SDL_UploadToGPUTexture(copy_pass, &source, &destination, true);

    source.offset = chroma_offset;
    source.pixels_per_row = chroma_pitch / 2u;
    source.rows_per_layer = (Uint32)frame->chroma_height;
    destination.texture = context->chroma_texture;
    destination.w = (Uint32)frame->chroma_width;
    destination.h = (Uint32)frame->chroma_height;
    SDL_UploadToGPUTexture(copy_pass, &source, &destination, true);
    SDL_EndGPUCopyPass(copy_pass);
    return true;
}

// Cleanup passes (issue #56)
//
// Compute passes on the uploaded planes, recorded right after the upload of a new frame and before any
// pass that samples the planes, all within the frame that presents (ADR 0003). Each pass writes a
// 16-bit plane. video_planes then names the last output, which the video passes sample.

static void render_release_cleanup_plane(RenderContext* context, RenderCleanupPlane* plane)
{
    // Storage textures, never color targets, so releasing them at runtime is safe (render_destroy_device).
    SDL_GPUTexture* textures[3] = {plane->deblocked, plane->history[0], plane->history[1]};
    for (int index = 0; index < 3; ++index)
    {
        if (textures[index] != NULL)
        {
            SDL_ReleaseGPUTexture(context->device, textures[index]);
        }
    }
    SDL_zerop(plane);
}

static SDL_GPUTexture* render_create_cleanup_texture(RenderContext* context, RenderPlane plane, int width, int height)
{
    SDL_GPUTextureCreateInfo texture_info;
    SDL_zero(texture_info);
    texture_info.type = SDL_GPU_TEXTURETYPE_2D;
    texture_info.format = plane == RENDER_PLANE_LUMA ? RENDER_CLEANUP_LUMA_FORMAT : RENDER_CLEANUP_CHROMA_FORMAT;
    texture_info.usage = RENDER_CLEANUP_TEXTURE_USAGE;
    texture_info.width = (Uint32)width;
    texture_info.height = (Uint32)height;
    texture_info.layer_count_or_depth = 1;
    texture_info.num_levels = 1;
    SDL_GPUTexture* texture = SDL_CreateGPUTexture(context->device, &texture_info);
    if (texture == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "Cleanup texture %dx%d failed: %s", width, height, SDL_GetError());
    }
    return texture;
}

// Creates the textures the enabled passes need, at the plane's size. A size change drops them all,
// and with them the temporal history.
static bool render_ensure_cleanup_plane(RenderContext* context, RenderPlane plane_index, int width, int height,
                                        bool needs_deblocked, bool needs_history)
{
    RenderCleanupPlane* plane = &context->cleanup_planes[plane_index];
    if (plane->width != width || plane->height != height)
    {
        render_release_cleanup_plane(context, plane);
        plane->width = width;
        plane->height = height;
    }
    if (needs_deblocked && plane->deblocked == NULL)
    {
        plane->deblocked = render_create_cleanup_texture(context, plane_index, width, height);
        if (plane->deblocked == NULL)
        {
            return false;
        }
    }
    for (int index = 0; needs_history && index < 2; ++index)
    {
        if (plane->history[index] == NULL)
        {
            plane->history[index] = render_create_cleanup_texture(context, plane_index, width, height);
            if (plane->history[index] == NULL)
            {
                return false;
            }
        }
    }
    return true;
}

static void render_dispatch_cleanup(RenderContext* context, SDL_GPUCommandBuffer* command_buffer, RenderCleanupPass pass,
                                    RenderPlane plane, SDL_GPUTexture* source, SDL_GPUTexture* history,
                                    SDL_GPUTexture* output, const RenderCleanupConstants* constants)
{
    SDL_GPUStorageTextureReadWriteBinding output_binding;
    SDL_zero(output_binding);
    output_binding.texture = output;
    // Every texel is rewritten, so a texture the GPU still reads can be swapped for a fresh one. Temporal
    // outputs cannot: the next frame reads this one back as its history.
    output_binding.cycle = pass != RENDER_CLEANUP_PASS_TEMPORAL;
    SDL_GPUComputePass* compute_pass = SDL_BeginGPUComputePass(command_buffer, &output_binding, 1, NULL, 0);
    const SDL_GPUTextureSamplerBinding inputs[2] = {
        {source, context->bilinear_sampler}, // The shaders read with Load, so the filter does not matter.
        {history, context->bilinear_sampler},
    };
    SDL_BindGPUComputePipeline(compute_pass, context->cleanup_pipelines[pass][plane]);
    SDL_BindGPUComputeSamplers(compute_pass, 0, inputs, pass == RENDER_CLEANUP_PASS_TEMPORAL ? 2u : 1u);
    SDL_PushGPUComputeUniformData(command_buffer, 0, constants, sizeof(*constants));
    const Uint32 width = (Uint32)constants->plane_width;
    const Uint32 height = (Uint32)constants->plane_height;
    if (pass == RENDER_CLEANUP_PASS_DCT)
    {
        SDL_DispatchGPUCompute(compute_pass, (width + RENDER_DCT_TILE_WIDTH - 1u) / RENDER_DCT_TILE_WIDTH,
                               (height + RENDER_DCT_TILE_HEIGHT - 1u) / RENDER_DCT_TILE_HEIGHT, 1);
    }
    else
    {
        SDL_DispatchGPUCompute(compute_pass, (width + 7u) / 8u, (height + 7u) / 8u, 1);
    }
    SDL_EndGPUComputePass(compute_pass);
}

static void render_log_cleanup(RenderContext* context, RenderDeblock deblock, bool deblocks, bool temporal,
                               CaptureCompression compression)
{
    const int state = (int)deblock | (deblocks ? 0x8 : 0) | (temporal ? 0x10 : 0) | ((int)compression << 8);
    if (state == context->cleanup_logged_state)
    {
        return;
    }
    context->cleanup_logged_state = state;
    const char* tables = deblock == RENDER_DEBLOCK_OFF                         ? "not selected"
                         : compression == CAPTURE_COMPRESSION_JPEG          ? "the frame's JPEG tables"
                         : compression == CAPTURE_COMPRESSION_JPEG_ASSUMED ? "assumed quality-75 tables"
                                                                           : "uncompressed source, not needed";
    LOG_INFO(LOG_CHANNEL_RENDER, "Cleanup: deblock %s (%s), temporal denoise %s",
             deblocks ? render_deblock_name(deblock) : "off", tables, temporal ? "on" : "off");
}

static void render_run_cleanup(RenderContext* context, SDL_GPUCommandBuffer* command_buffer, const CaptureFrame* frame,
                               const RenderScaling* scaling)
{
    SDL_GPUTexture* const uploads[RENDER_PLANE_COUNT] = {context->luma_texture, context->chroma_texture};
    const int widths[RENDER_PLANE_COUNT] = {frame->width, frame->chroma_width};
    const int heights[RENDER_PLANE_COUNT] = {frame->height, frame->chroma_height};
    const Uint16* const tables[RENDER_PLANE_COUNT] = {frame->luma_quantization, frame->chroma_quantization};

    const bool is_available = render_has_cleanup(context) && scaling != NULL;
    const bool deblocks = is_available && scaling->deblock != RENDER_DEBLOCK_OFF && scaling->deblock < RENDER_DEBLOCK_COUNT &&
                          frame->compression != CAPTURE_COMPRESSION_NONE;
    const bool temporal = is_available && scaling->temporal_denoise;
    if (is_available)
    {
        render_log_cleanup(context, scaling->deblock, deblocks, temporal, frame->compression);
    }

    for (int plane_index = 0; plane_index < RENDER_PLANE_COUNT; ++plane_index)
    {
        const RenderPlane plane = (RenderPlane)plane_index;
        RenderCleanupPlane* cleanup_plane = &context->cleanup_planes[plane];
        SDL_GPUTexture* current = uploads[plane];
        if ((deblocks || temporal) &&
            !render_ensure_cleanup_plane(context, plane, widths[plane], heights[plane], deblocks, temporal))
        {
            render_release_cleanup_plane(context, cleanup_plane);
            context->video_planes[plane] = current;
            continue;
        }
        RenderCleanupConstants constants;
        render_compute_cleanup_constants(tables[plane], scaling != NULL ? scaling->deblock_strength : 0.0f,
                                         scaling != NULL ? scaling->temporal_strength : 0.0f, widths[plane],
                                         heights[plane], &constants);
        if (deblocks)
        {
            const bool is_edge = scaling->deblock == RENDER_DEBLOCK_EDGE;
            constants.shift_count = scaling->deblock == RENDER_DEBLOCK_DCT_HIGH ? 64u : 8u;
            render_dispatch_cleanup(context, command_buffer, is_edge ? RENDER_CLEANUP_PASS_EDGE : RENDER_CLEANUP_PASS_DCT,
                                    plane, current, NULL, cleanup_plane->deblocked, &constants);
            current = cleanup_plane->deblocked;
        }
        if (temporal)
        {
            // With no history yet the frame is its own history, which passes it through unchanged.
            const int next_index = 1 - cleanup_plane->history_index;
            SDL_GPUTexture* history = cleanup_plane->has_history ? cleanup_plane->history[cleanup_plane->history_index] : current;
            render_dispatch_cleanup(context, command_buffer, RENDER_CLEANUP_PASS_TEMPORAL, plane, current, history,
                                    cleanup_plane->history[next_index], &constants);
            cleanup_plane->history_index = next_index;
            cleanup_plane->has_history = true;
            current = cleanup_plane->history[next_index];
        }
        else
        {
            cleanup_plane->has_history = false;
        }
        context->video_planes[plane] = current;
    }
}

// Frame

// FSR 1 (ADR 0007)
//
// Three passes in place of the one bilinear draw: YCbCr to RGB at the frame's size, EASU from there
// to the fit size, both recorded before the present pass, then RCAS inside the present pass. All
// three are GPU work within the same frame, so no frame is queued (ADR 0003).

static SDL_GPUTexture* render_create_intermediate_texture(RenderContext* context, Uint32 width, Uint32 height,
                                                          const char* name)
{
    SDL_GPUTextureCreateInfo texture_info;
    SDL_zero(texture_info);
    texture_info.type = SDL_GPU_TEXTURETYPE_2D;
    texture_info.format = render_swapchain_format(context);
    texture_info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
    texture_info.width = width;
    texture_info.height = height;
    texture_info.layer_count_or_depth = 1;
    texture_info.num_levels = 1;
    SDL_GPUTexture* texture = SDL_CreateGPUTexture(context->device, &texture_info);
    if (texture == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "FSR 1 %s texture %ux%u failed: %s", name, (unsigned)width, (unsigned)height,
                  SDL_GetError());
    }
    else
    {
        LOG_INFO(LOG_CHANNEL_RENDER, "FSR 1 %s texture %ux%u", name, (unsigned)width, (unsigned)height);
    }
    return texture;
}

// The RGB texture matches the frame exactly, so EASU's edge taps clamp to the frame's edge. The EASU
// texture only grows, so dragging the window larger does not recreate it every frame. RCAS clamps
// its reads to the part in use.
// Ceiling: either release at runtime trips SDL's lock-order inversion under ThreadSanitizer (see
// render_destroy_device). Upgrade: create the EASU texture at the display size once, and drop the
// note with issue #40.
static bool render_ensure_rgb_texture(RenderContext* context)
{
    if (context->fsr_rgb_texture == NULL || context->fsr_rgb_texture_width != context->luma_texture_width ||
        context->fsr_rgb_texture_height != context->luma_texture_height)
    {
        if (context->fsr_rgb_texture != NULL)
        {
            SDL_ReleaseGPUTexture(context->device, context->fsr_rgb_texture);
        }
        context->fsr_rgb_texture = render_create_intermediate_texture(context, (Uint32)context->luma_texture_width,
                                                                      (Uint32)context->luma_texture_height, "RGB");
        context->fsr_rgb_texture_width = context->fsr_rgb_texture != NULL ? context->luma_texture_width : 0;
        context->fsr_rgb_texture_height = context->fsr_rgb_texture != NULL ? context->luma_texture_height : 0;
        if (context->fsr_rgb_texture == NULL)
        {
            return false;
        }
    }
    return true;
}

static bool render_ensure_fsr_textures(RenderContext* context, Uint32 output_width, Uint32 output_height)
{
    if (!render_ensure_rgb_texture(context))
    {
        return false;
    }
    if (context->fsr_easu_texture == NULL || context->fsr_easu_texture_width < output_width ||
        context->fsr_easu_texture_height < output_height)
    {
        const Uint32 texture_width = SDL_max(output_width, context->fsr_easu_texture_width);
        const Uint32 texture_height = SDL_max(output_height, context->fsr_easu_texture_height);
        if (context->fsr_easu_texture != NULL)
        {
            SDL_ReleaseGPUTexture(context->device, context->fsr_easu_texture);
        }
        context->fsr_easu_texture = render_create_intermediate_texture(context, texture_width, texture_height, "EASU");
        context->fsr_easu_texture_width = context->fsr_easu_texture != NULL ? texture_width : 0;
        context->fsr_easu_texture_height = context->fsr_easu_texture != NULL ? texture_height : 0;
        if (context->fsr_easu_texture == NULL)
        {
            return false;
        }
    }
    return true;
}

static SDL_GPURenderPass* render_begin_overwrite_pass(SDL_GPUCommandBuffer* command_buffer, SDL_GPUTexture* target)
{
    SDL_GPUColorTargetInfo color_target;
    SDL_zero(color_target);
    color_target.texture = target;
    color_target.load_op = SDL_GPU_LOADOP_DONT_CARE; // Every texel read later is drawn first.
    color_target.store_op = SDL_GPU_STOREOP_STORE;
    return SDL_BeginGPURenderPass(command_buffer, &color_target, 1, NULL);
}

static bool render_color_conversion_equals(const RenderColorConversion* left, const RenderColorConversion* right)
{
    for (int column = 0; column < 4; ++column)
    {
        if (left->red_row[column] != right->red_row[column] || left->green_row[column] != right->green_row[column] ||
            left->blue_row[column] != right->blue_row[column] || left->gamma_row[column] != right->gamma_row[column])
        {
            return false;
        }
    }
    return true;
}

// YCbCr to RGB at the frame's own size, into the RGB texture, for EASU or for sharpening.
static void render_record_rgb_pass(RenderContext* context, SDL_GPUCommandBuffer* command_buffer, const RenderColorConversion* color)
{
    SDL_GPURenderPass* render_pass = render_begin_overwrite_pass(command_buffer, context->fsr_rgb_texture);
    const SDL_GPUViewport rgb_viewport = {0.0f, 0.0f, (float)context->fsr_rgb_texture_width,
                                          (float)context->fsr_rgb_texture_height, 0.0f, 1.0f};
    const SDL_GPUTextureSamplerBinding plane_bindings[2] = {
        {context->video_planes[RENDER_PLANE_LUMA], context->bilinear_sampler},
        {context->video_planes[RENDER_PLANE_CHROMA], context->bilinear_sampler},
    };
    SDL_BindGPUGraphicsPipeline(render_pass, context->video_pipeline);
    SDL_SetGPUViewport(render_pass, &rgb_viewport);
    SDL_BindGPUFragmentSamplers(render_pass, 0, plane_bindings, 2);
    SDL_PushGPUFragmentUniformData(command_buffer, 0, color, sizeof(*color));
    SDL_DrawGPUPrimitives(render_pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(render_pass);
}

// AMD's FsrRcasCon and the region RCAS reads: sharpness in stops to a linear factor, the output's
// top-left in the target, and the last valid texel of the input.
static void render_push_rcas_constants(SDL_GPUCommandBuffer* command_buffer, float sharpness_stops, Sint32 output_x,
                                       Sint32 output_y, Uint32 input_width, Uint32 input_height)
{
    const float stops = SDL_clamp(sharpness_stops, 0.0f, RENDER_FSR_SHARPNESS_MAX_STOPS);
    Uint32 rcas_constants[8] = {0};
    rcas_constants[0] = render_float_bits(SDL_powf(2.0f, -stops));
    const Sint32 region[4] = {output_x, output_y, (Sint32)input_width - 1, (Sint32)input_height - 1};
    SDL_memcpy(&rcas_constants[4], region, sizeof(region));
    SDL_PushGPUFragmentUniformData(command_buffer, 0, rcas_constants, sizeof(rcas_constants));
}

// Records the RGB and EASU passes for a target of target_width x target_height, unless the EASU output
// is already current, as on a redraw for the overlay alone. Leaves no output when FSR 1 does not apply
// or a texture cannot be created, and the present pass then draws bilinear.
static void render_record_fsr_passes(RenderContext* context, SDL_GPUCommandBuffer* command_buffer, Uint32 target_width,
                                     Uint32 target_height, const RenderColorConversion* color, const RenderScaling* scaling)
{
    const SDL_FRect fit_rect = render_compute_fit_rect(render_fit_mode(scaling), context->luma_texture_width,
                                                       context->luma_texture_height, (int)target_width, (int)target_height);
    const bool uses_fsr = context->has_video && context->easu_pipeline != NULL && render_uses_fsr(scaling, context->luma_texture_width,
                                                                context->luma_texture_height, fit_rect.w, fit_rect.h);
    if (!uses_fsr)
    {
        context->fsr_output_width = 0;
        context->fsr_output_height = 0;
        if (context->fsr_logged_width != 0)
        {
            const char* reason = !context->has_video                                          ? "no video"
                                 : scaling != NULL && scaling->filter == RENDER_FILTER_FSR1 ? "frame not enlarged, bilinear"
                                                                                            : "filter is bilinear";
            LOG_INFO(LOG_CHANNEL_RENDER, "FSR 1 off (%s)", reason);
            context->fsr_logged_width = 0;
        }
        return;
    }
    const Uint32 output_width = (Uint32)fit_rect.w;
    const Uint32 output_height = (Uint32)fit_rect.h;
    if (context->fsr_logged_width == 0)
    {
        LOG_INFO(LOG_CHANNEL_RENDER, "FSR 1 on: %dx%d to %ux%u (%.2fx)", context->luma_texture_width,
                 context->luma_texture_height, (unsigned)output_width, (unsigned)output_height,
                 (double)(fit_rect.w / (float)context->luma_texture_width));
        context->fsr_logged_width = output_width;
    }
    if (context->fsr_output_width == output_width && context->fsr_output_height == output_height &&
        render_color_conversion_equals(&context->fsr_output_color, color))
    {
        return;
    }
    context->fsr_output_width = 0;
    context->fsr_output_height = 0;
    if (!render_ensure_fsr_textures(context, output_width, output_height))
    {
        return;
    }

    render_record_rgb_pass(context, command_buffer, color);

    Uint32 easu_constants[16];
    render_compute_easu_constants((float)context->fsr_rgb_texture_width, (float)context->fsr_rgb_texture_height,
                                  fit_rect.w, fit_rect.h, easu_constants);
    SDL_GPURenderPass* render_pass = render_begin_overwrite_pass(command_buffer, context->fsr_easu_texture);
    // At the texture's origin, so the shader's pixel position is the output position.
    const SDL_GPUViewport easu_viewport = {0.0f, 0.0f, fit_rect.w, fit_rect.h, 0.0f, 1.0f};
    // Clamp to edge matters, filtering does not: EASU reads with gathers.
    const SDL_GPUTextureSamplerBinding rgb_binding = {context->fsr_rgb_texture, context->bilinear_sampler};
    SDL_BindGPUGraphicsPipeline(render_pass, context->easu_pipeline);
    SDL_SetGPUViewport(render_pass, &easu_viewport);
    SDL_BindGPUFragmentSamplers(render_pass, 0, &rgb_binding, 1);
    SDL_PushGPUFragmentUniformData(command_buffer, 0, easu_constants, sizeof(easu_constants));
    SDL_DrawGPUPrimitives(render_pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(render_pass);

    context->fsr_output_width = output_width;
    context->fsr_output_height = output_height;
    context->fsr_output_color = *color;
}

// RCAS from the EASU output into the fit rectangle. The render pass already has that viewport.
static void render_draw_rcas(RenderContext* context, SDL_GPUCommandBuffer* command_buffer, SDL_GPURenderPass* render_pass,
                             const SDL_FRect* fit_rect, const RenderScaling* scaling)
{
    const SDL_GPUTextureSamplerBinding easu_binding = {context->fsr_easu_texture, context->bilinear_sampler};
    SDL_BindGPUGraphicsPipeline(render_pass, context->rcas_pipeline);
    SDL_BindGPUFragmentSamplers(render_pass, 0, &easu_binding, 1);
    render_push_rcas_constants(command_buffer, scaling->sharpness_stops, (Sint32)fit_rect->x, (Sint32)fit_rect->y,
                               context->fsr_output_width, context->fsr_output_height);
    SDL_DrawGPUPrimitives(render_pass, 3, 1, 0, 0);
}

// Sharpen without FSR 1: true when it applies to a frame drawn into fit_width x fit_height.
static bool render_uses_sharpen(const RenderContext* context, const RenderScaling* scaling, float fit_width, float fit_height)
{
    return context->has_video && scaling != NULL && scaling->sharpen && context->rcas_pipeline != NULL &&
           context->rgb_pipeline != NULL &&
           !render_uses_fsr(scaling, context->luma_texture_width, context->luma_texture_height, fit_width, fit_height);
}

// Records the RGB pass and RCAS at the frame's own size into the EASU texture, unless that output is
// current. Sharpening at the source size keeps its strength the same at every window size, and the
// present pass then scales the result bilinear like the unsharpened frame.
// Ceiling: one extra full-frame pass over bilinear (RGB, then RCAS), well under 0.1 ms at 720p on a
// desktop GPU. Upgrade: RCAS straight into the window when the fit rectangle is 1:1.
static void render_record_sharpen_passes(RenderContext* context, SDL_GPUCommandBuffer* command_buffer, Uint32 target_width,
                                         Uint32 target_height, const RenderColorConversion* color, const RenderScaling* scaling)
{
    const SDL_FRect fit_rect = render_compute_fit_rect(render_fit_mode(scaling), context->luma_texture_width,
                                                       context->luma_texture_height, (int)target_width, (int)target_height);
    if (!render_uses_sharpen(context, scaling, fit_rect.w, fit_rect.h))
    {
        context->has_sharpen_output = false;
        return;
    }
    if (context->has_sharpen_output && context->sharpen_output_stops == scaling->sharpness_stops &&
        render_color_conversion_equals(&context->sharpen_output_color, color))
    {
        return;
    }
    context->has_sharpen_output = false;
    const Uint32 frame_width = (Uint32)context->luma_texture_width;
    const Uint32 frame_height = (Uint32)context->luma_texture_height;
    if (!render_ensure_fsr_textures(context, frame_width, frame_height))
    {
        return;
    }
    render_record_rgb_pass(context, command_buffer, color);

    SDL_GPURenderPass* render_pass = render_begin_overwrite_pass(command_buffer, context->fsr_easu_texture);
    const SDL_GPUViewport viewport = {0.0f, 0.0f, (float)frame_width, (float)frame_height, 0.0f, 1.0f};
    const SDL_GPUTextureSamplerBinding rgb_binding = {context->fsr_rgb_texture, context->bilinear_sampler};
    SDL_BindGPUGraphicsPipeline(render_pass, context->rcas_pipeline);
    SDL_SetGPUViewport(render_pass, &viewport);
    SDL_BindGPUFragmentSamplers(render_pass, 0, &rgb_binding, 1);
    render_push_rcas_constants(command_buffer, scaling->sharpness_stops, 0, 0, frame_width, frame_height);
    SDL_DrawGPUPrimitives(render_pass, 3, 1, 0, 0);
    SDL_EndGPURenderPass(render_pass);

    context->has_sharpen_output = true;
    context->sharpen_output_stops = scaling->sharpness_stops;
    context->sharpen_output_color = *color;
    // The EASU texture now holds the sharpened frame, not an EASU output.
    context->fsr_output_width = 0;
    context->fsr_output_height = 0;
}

// Draws the sharpened frame from the top left of the EASU texture into the fit rectangle.
static void render_draw_sharpened(RenderContext* context, SDL_GPUCommandBuffer* command_buffer, SDL_GPURenderPass* render_pass,
                                  const RenderScaling* scaling)
{
    const float uv_scale[4] = {(float)context->luma_texture_width / (float)context->fsr_easu_texture_width,
                               (float)context->luma_texture_height / (float)context->fsr_easu_texture_height, 0.0f, 0.0f};
    const SDL_GPUTextureSamplerBinding binding = {context->fsr_easu_texture, render_video_sampler(context, scaling)};
    SDL_BindGPUGraphicsPipeline(render_pass, context->rgb_pipeline);
    SDL_BindGPUFragmentSamplers(render_pass, 0, &binding, 1);
    SDL_PushGPUFragmentUniformData(command_buffer, 0, uv_scale, sizeof(uv_scale));
    SDL_DrawGPUPrimitives(render_pass, 3, 1, 0, 0);
}

static bool render_uses_lanczos(const RenderContext* context, const RenderScaling* scaling)
{
    return context->has_video && scaling != NULL && scaling->filter == RENDER_FILTER_LANCZOS &&
           context->lanczos_pipeline != NULL && context->rgb_pipeline != NULL;
}

// Lanczos reads RGB: the sharpened frame when Sharpen made one, else an RGB pass of the frame, recorded
// here unless the RGB texture already holds this frame in this color.
static void render_record_lanczos_input(RenderContext* context, SDL_GPUCommandBuffer* command_buffer,
                                        const RenderColorConversion* color, const RenderScaling* scaling)
{
    if (!render_uses_lanczos(context, scaling) || context->has_sharpen_output)
    {
        context->has_lanczos_input = false;
        return;
    }
    if (context->has_lanczos_input && render_color_conversion_equals(&context->lanczos_input_color, color))
    {
        return;
    }
    context->has_lanczos_input = false;
    if (!render_ensure_rgb_texture(context))
    {
        return;
    }
    render_record_rgb_pass(context, command_buffer, color);
    context->has_lanczos_input = true;
    context->lanczos_input_color = *color;
}

// Ceiling: 36 texel loads per output pixel, about 2 to 3 times bilinear's cost in the present pass, plus
// the RGB pass at the frame's size. Upgrade: a separable two-pass version (12 loads) through an
// intermediate at the output width.
static void render_draw_lanczos(RenderContext* context, SDL_GPUCommandBuffer* command_buffer, SDL_GPURenderPass* render_pass,
                                SDL_GPUTexture* source)
{
    const float frame_size[4] = {(float)context->luma_texture_width, (float)context->luma_texture_height, 0.0f, 0.0f};
    const SDL_GPUTextureSamplerBinding binding = {source, context->bilinear_sampler}; // Load ignores the sampler.
    SDL_BindGPUGraphicsPipeline(render_pass, context->lanczos_pipeline);
    SDL_BindGPUFragmentSamplers(render_pass, 0, &binding, 1);
    SDL_PushGPUFragmentUniformData(command_buffer, 0, frame_size, sizeof(frame_size));
    SDL_DrawGPUPrimitives(render_pass, 3, 1, 0, 0);
}

// Draws the latest uploaded frame fitted into the target, then the overlay over the whole target.
// scaling NULL draws bilinear. FSR 1 draws only when render_record_fsr_passes left an output of the
// fit size in this command buffer.
static void render_draw_scene(RenderContext* context, SDL_GPUCommandBuffer* command_buffer, SDL_GPURenderPass* render_pass,
                              Uint32 target_width, Uint32 target_height, const RenderColorConversion* color,
                              const RenderScaling* scaling, const RenderOverlay* overlay)
{
    if (context->has_video)
    {
        const SDL_FRect fit_rect = render_compute_fit_rect(render_fit_mode(scaling), context->luma_texture_width,
                                                           context->luma_texture_height, (int)target_width, (int)target_height);
        const SDL_GPUViewport viewport = {fit_rect.x, fit_rect.y, fit_rect.w, fit_rect.h, 0.0f, 1.0f};
        SDL_SetGPUViewport(render_pass, &viewport);
        const bool has_fsr_output = context->fsr_output_width == (Uint32)fit_rect.w &&
                                    context->fsr_output_height == (Uint32)fit_rect.h &&
                                    render_uses_fsr(scaling, context->luma_texture_width, context->luma_texture_height,
                                                    fit_rect.w, fit_rect.h);
        const bool uses_lanczos = render_uses_lanczos(context, scaling);
        if (has_fsr_output)
        {
            render_draw_rcas(context, command_buffer, render_pass, &fit_rect, scaling);
        }
        else if (uses_lanczos && context->has_sharpen_output && render_uses_sharpen(context, scaling, fit_rect.w, fit_rect.h))
        {
            render_draw_lanczos(context, command_buffer, render_pass, context->fsr_easu_texture);
        }
        else if (uses_lanczos && context->has_lanczos_input)
        {
            render_draw_lanczos(context, command_buffer, render_pass, context->fsr_rgb_texture);
        }
        else if (context->has_sharpen_output && render_uses_sharpen(context, scaling, fit_rect.w, fit_rect.h))
        {
            render_draw_sharpened(context, command_buffer, render_pass, scaling);
        }
        else
        {
            SDL_GPUSampler* sampler = render_video_sampler(context, scaling);
            const SDL_GPUTextureSamplerBinding sampler_bindings[2] = {
                {context->video_planes[RENDER_PLANE_LUMA], sampler},
                {context->video_planes[RENDER_PLANE_CHROMA], sampler},
            };
            SDL_BindGPUGraphicsPipeline(render_pass, context->video_pipeline);
            SDL_BindGPUFragmentSamplers(render_pass, 0, sampler_bindings, 2);
            SDL_PushGPUFragmentUniformData(command_buffer, 0, color, sizeof(*color));
            SDL_DrawGPUPrimitives(render_pass, 3, 1, 0, 0);
        }

        // Restore the full viewport for the overlay.
        const SDL_GPUViewport full_viewport = {0.0f, 0.0f, (float)target_width, (float)target_height, 0.0f, 1.0f};
        SDL_SetGPUViewport(render_pass, &full_viewport);
    }
    if (overlay != NULL && overlay->draw != NULL)
    {
        overlay->draw(command_buffer, render_pass);
    }
}

static SDL_GPURenderPass* render_begin_cleared_pass(SDL_GPUCommandBuffer* command_buffer, SDL_GPUTexture* target)
{
    SDL_GPUColorTargetInfo color_target;
    SDL_zero(color_target);
    color_target.texture = target;
    color_target.clear_color.a = 1.0f;
    color_target.load_op = SDL_GPU_LOADOP_CLEAR;
    color_target.store_op = SDL_GPU_STOREOP_STORE;
    return SDL_BeginGPURenderPass(command_buffer, &color_target, 1, NULL);
}

static SDL_PixelFormat render_surface_format_for(SDL_GPUTextureFormat texture_format);

// Grows the offscreen texture and download buffer to cover width x height, and never shrinks them, so
// they are released only when the window grows between screenshots and at shutdown.
// Ceiling: a release at runtime trips SDL's lock-order inversion under ThreadSanitizer (see
// render_destroy_device). Upgrade: create both at the display size on the first request.
static bool render_ensure_window_capture(RenderContext* context, Uint32 width, Uint32 height)
{
    if (context->window_capture_texture == NULL || context->window_capture_texture_width < width ||
        context->window_capture_texture_height < height)
    {
        const Uint32 texture_width = SDL_max(width, context->window_capture_texture_width);
        const Uint32 texture_height = SDL_max(height, context->window_capture_texture_height);
        if (context->window_capture_texture != NULL)
        {
            SDL_ReleaseGPUTexture(context->device, context->window_capture_texture);
            context->window_capture_texture = NULL;
        }
        SDL_GPUTextureCreateInfo texture_info;
        SDL_zero(texture_info);
        texture_info.type = SDL_GPU_TEXTURETYPE_2D;
        // Both pipelines target the swapchain format, so the copy of the window uses it too.
        texture_info.format = render_swapchain_format(context);
        texture_info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
        texture_info.width = texture_width;
        texture_info.height = texture_height;
        texture_info.layer_count_or_depth = 1;
        texture_info.num_levels = 1;
        context->window_capture_texture = SDL_CreateGPUTexture(context->device, &texture_info);
        if (context->window_capture_texture == NULL)
        {
            LOG_ERROR(LOG_CHANNEL_RENDER, "Window screenshot texture %ux%u failed: %s", (unsigned)texture_width,
                      (unsigned)texture_height, SDL_GetError());
            context->window_capture_texture_width = 0;
            context->window_capture_texture_height = 0;
            return false;
        }
        context->window_capture_texture_width = texture_width;
        context->window_capture_texture_height = texture_height;
        LOG_INFO(LOG_CHANNEL_RENDER, "Window screenshot texture %ux%u", (unsigned)texture_width, (unsigned)texture_height);
    }
    const Uint32 buffer_size = render_align(width * 4u, RENDER_UPLOAD_ROW_ALIGNMENT) * height;
    if (context->window_capture_buffer == NULL || context->window_capture_buffer_size < buffer_size)
    {
        if (context->window_capture_buffer != NULL)
        {
            SDL_ReleaseGPUTransferBuffer(context->device, context->window_capture_buffer);
            context->window_capture_buffer = NULL;
        }
        SDL_GPUTransferBufferCreateInfo buffer_info;
        SDL_zero(buffer_info);
        buffer_info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
        buffer_info.size = buffer_size;
        context->window_capture_buffer = SDL_CreateGPUTransferBuffer(context->device, &buffer_info);
        if (context->window_capture_buffer == NULL)
        {
            LOG_ERROR(LOG_CHANNEL_RENDER, "Window screenshot download buffer failed: %s", SDL_GetError());
            context->window_capture_buffer_size = 0;
            return false;
        }
        context->window_capture_buffer_size = buffer_size;
    }
    return true;
}

// Records the second draw of this frame into the offscreen texture and its download. Returns false,
// recording nothing, when the resources are missing.
static bool render_record_window_capture(RenderContext* context, SDL_GPUCommandBuffer* command_buffer, Uint32 width,
                                         Uint32 height, const RenderColorConversion* color, const RenderScaling* scaling,
                                         const RenderOverlay* overlay)
{
    RenderWindowScreenshot* screenshot = context->window_screenshot;
    screenshot->surface_format = render_surface_format_for(render_swapchain_format(context));
    if (screenshot->surface_format == SDL_PIXELFORMAT_UNKNOWN)
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "Window screenshot unsupported for swapchain format %d",
                  (int)render_swapchain_format(context));
        return false;
    }
    if (!render_ensure_window_capture(context, width, height))
    {
        return false;
    }
    screenshot->width = width;
    screenshot->height = height;
    screenshot->row_pitch = render_align(width * 4u, RENDER_UPLOAD_ROW_ALIGNMENT);

    // The texture may be larger than the window after it shrank. The clear covers all of it, the scene
    // and the download only the window's part.
    SDL_GPURenderPass* render_pass = render_begin_cleared_pass(command_buffer, context->window_capture_texture);
    const SDL_GPUViewport viewport = {0.0f, 0.0f, (float)width, (float)height, 0.0f, 1.0f};
    SDL_SetGPUViewport(render_pass, &viewport);
    render_draw_scene(context, command_buffer, render_pass, width, height, color, scaling, overlay);
    SDL_EndGPURenderPass(render_pass);

    SDL_GPUCopyPass* copy_pass = SDL_BeginGPUCopyPass(command_buffer);
    SDL_GPUTextureRegion source;
    SDL_zero(source);
    source.texture = context->window_capture_texture;
    source.w = width;
    source.h = height;
    source.d = 1;
    SDL_GPUTextureTransferInfo destination;
    SDL_zero(destination);
    destination.transfer_buffer = context->window_capture_buffer;
    destination.pixels_per_row = screenshot->row_pitch / 4u;
    destination.rows_per_layer = height;
    SDL_DownloadFromGPUTexture(copy_pass, &source, &destination);
    SDL_EndGPUCopyPass(copy_pass);
    return true;
}

RenderResult render_frame(RenderContext* context, const CaptureFrame* new_frame, const RenderColorConversion* color,
                          const RenderScaling* scaling, const RenderOverlay* overlay)
{
    SDL_GPUCommandBuffer* command_buffer = SDL_AcquireGPUCommandBuffer(context->device);
    if (command_buffer == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "SDL_AcquireGPUCommandBuffer failed: %s", SDL_GetError());
        return RENDER_RESULT_FAILED;
    }

    SDL_GPUTexture* swapchain_texture = NULL;
    Uint32 swapchain_width = 0;
    Uint32 swapchain_height = 0;
    // GPU time is not visible to the profiler (SDL_GPU exposes no timestamp queries). Waits here and in the
    // submit, where presenting can block, show when the GPU or the display holds a frame back.
    PROFILE_ZONE_BEGIN(acquire_zone, "Acquire swapchain texture");
    const bool acquired = SDL_AcquireGPUSwapchainTexture(command_buffer, context->window, &swapchain_texture,
                                                         &swapchain_width, &swapchain_height);
    PROFILE_ZONE_END(acquire_zone);
    if (!acquired)
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "SDL_AcquireGPUSwapchainTexture failed: %s", SDL_GetError());
        SDL_CancelGPUCommandBuffer(command_buffer);
        return RENDER_RESULT_FAILED;
    }
    if (swapchain_texture == NULL)
    {
        SDL_CancelGPUCommandBuffer(command_buffer);
        return RENDER_RESULT_SWAPCHAIN_BUSY;
    }

    // Upload only once a swapchain texture is in hand, so a busy swapchain never wastes a copy.
    if (new_frame != NULL)
    {
        PROFILE_ZONE_BEGIN(upload_zone, "Upload frame");
        context->has_video = render_upload_frame(context, command_buffer, new_frame);
        PROFILE_ZONE_END(upload_zone);
        if (context->has_video)
        {
            PROFILE_ZONE_BEGIN(cleanup_zone, "Record cleanup passes");
            render_run_cleanup(context, command_buffer, new_frame, scaling);
            PROFILE_ZONE_END(cleanup_zone);
        }
        context->fsr_output_width = 0; // The EASU output shows the previous frame.
        context->fsr_output_height = 0;
        context->has_sharpen_output = false;
        context->has_lanczos_input = false;
    }
    if (overlay != NULL && overlay->prepare != NULL)
    {
        PROFILE_ZONE_BEGIN(overlay_zone, "Prepare overlay");
        overlay->prepare(command_buffer);
        PROFILE_ZONE_END(overlay_zone);
    }
    PROFILE_ZONE_BEGIN(passes_zone, "Record scaling passes");
    // A screenshot this frame has the swapchain's size, so it reuses the same EASU output.
    render_record_fsr_passes(context, command_buffer, swapchain_width, swapchain_height, color, scaling);
    render_record_sharpen_passes(context, command_buffer, swapchain_width, swapchain_height, color, scaling);
    render_record_lanczos_input(context, command_buffer, color, scaling);
    PROFILE_ZONE_END(passes_zone);

    PROFILE_ZONE_BEGIN(scene_zone, "Record scene");
    SDL_GPURenderPass* render_pass = render_begin_cleared_pass(command_buffer, swapchain_texture);
    render_draw_scene(context, command_buffer, render_pass, swapchain_width, swapchain_height, color, scaling, overlay);
    SDL_EndGPURenderPass(render_pass);
    PROFILE_ZONE_END(scene_zone);

    // A requested screenshot draws the same scene a second time. Only that frame pays for it.
    RenderWindowScreenshot* screenshot = context->window_screenshot;
    const bool is_capturing = screenshot != NULL && screenshot->phase == RENDER_WINDOW_SCREENSHOT_REQUESTED;
    if (is_capturing &&
        !render_record_window_capture(context, command_buffer, swapchain_width, swapchain_height, color, scaling,
                                      screenshot->include_overlay ? overlay : NULL))
    {
        screenshot->phase = RENDER_WINDOW_SCREENSHOT_FAILED;
    }

    if (is_capturing && screenshot->phase == RENDER_WINDOW_SCREENSHOT_REQUESTED)
    {
        screenshot->fence = SDL_SubmitGPUCommandBufferAndAcquireFence(command_buffer);
        if (screenshot->fence == NULL)
        {
            LOG_ERROR(LOG_CHANNEL_RENDER, "SDL_SubmitGPUCommandBufferAndAcquireFence failed: %s", SDL_GetError());
            screenshot->phase = RENDER_WINDOW_SCREENSHOT_FAILED;
            return RENDER_RESULT_FAILED;
        }
        screenshot->phase = RENDER_WINDOW_SCREENSHOT_DOWNLOADING;
        return RENDER_RESULT_PRESENTED;
    }
    PROFILE_ZONE_BEGIN(submit_zone, "Submit and present");
    const bool submitted = SDL_SubmitGPUCommandBuffer(command_buffer);
    PROFILE_ZONE_END(submit_zone);
    if (!submitted)
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "SDL_SubmitGPUCommandBuffer failed: %s", SDL_GetError());
        return RENDER_RESULT_FAILED;
    }
    return RENDER_RESULT_PRESENTED;
}

// Screenshot

static SDL_PixelFormat render_surface_format_for(SDL_GPUTextureFormat texture_format)
{
    switch (texture_format)
    {
    case SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM:
        return SDL_PIXELFORMAT_BGRA32;
    case SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM:
        return SDL_PIXELFORMAT_RGBA32;
    default:
        return SDL_PIXELFORMAT_UNKNOWN;
    }
}

bool render_save_screenshot(RenderContext* context, const RenderColorConversion* color, RenderFilter filter, const char* path)
{
    bool succeeded = false;
    SDL_GPUTexture* target = NULL;
    SDL_GPUTransferBuffer* download_buffer = NULL;
    SDL_GPUFence* fence = NULL;
    SDL_Surface* surface = NULL;

    if (!context->has_video)
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "Screenshot requested with no video frame");
        return false;
    }
    // The pipeline targets the swapchain format, so the offscreen target uses it too.
    const SDL_GPUTextureFormat target_format = render_swapchain_format(context);
    const SDL_PixelFormat surface_format = render_surface_format_for(target_format);
    if (surface_format == SDL_PIXELFORMAT_UNKNOWN)
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "Screenshot unsupported for swapchain format %d", (int)target_format);
        return false;
    }
    const Uint32 width = (Uint32)context->luma_texture_width;
    const Uint32 height = (Uint32)context->luma_texture_height;
    const Uint32 row_pitch = render_align(width * 4u, RENDER_UPLOAD_ROW_ALIGNMENT);

    SDL_GPUTextureCreateInfo texture_info;
    SDL_zero(texture_info);
    texture_info.type = SDL_GPU_TEXTURETYPE_2D;
    texture_info.format = target_format;
    texture_info.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET;
    texture_info.width = width;
    texture_info.height = height;
    texture_info.layer_count_or_depth = 1;
    texture_info.num_levels = 1;
    target = SDL_CreateGPUTexture(context->device, &texture_info);

    SDL_GPUTransferBufferCreateInfo buffer_info;
    SDL_zero(buffer_info);
    buffer_info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD;
    buffer_info.size = row_pitch * height;
    download_buffer = SDL_CreateGPUTransferBuffer(context->device, &buffer_info);
    if (target == NULL || download_buffer == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "Screenshot resources failed: %s", SDL_GetError());
        goto cleanup;
    }

    SDL_GPUCommandBuffer* command_buffer = SDL_AcquireGPUCommandBuffer(context->device);
    if (command_buffer == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "SDL_AcquireGPUCommandBuffer failed: %s", SDL_GetError());
        goto cleanup;
    }
    // At source size every fit mode is the whole target, so only the sampler matters.
    SDL_GPURenderPass* render_pass = render_begin_cleared_pass(command_buffer, target);
    RenderScaling screenshot_scaling;
    SDL_zero(screenshot_scaling);
    screenshot_scaling.fit_mode = RENDER_FIT_MODE_FIT;
    screenshot_scaling.filter = filter == RENDER_FILTER_NEAREST ? RENDER_FILTER_NEAREST : RENDER_FILTER_BILINEAR;
    render_draw_scene(context, command_buffer, render_pass, width, height, color, &screenshot_scaling, NULL);
    SDL_EndGPURenderPass(render_pass);

    SDL_GPUCopyPass* copy_pass = SDL_BeginGPUCopyPass(command_buffer);
    SDL_GPUTextureRegion source;
    SDL_zero(source);
    source.texture = target;
    source.w = width;
    source.h = height;
    source.d = 1;
    SDL_GPUTextureTransferInfo destination;
    SDL_zero(destination);
    destination.transfer_buffer = download_buffer;
    destination.pixels_per_row = row_pitch / 4u;
    destination.rows_per_layer = height;
    SDL_DownloadFromGPUTexture(copy_pass, &source, &destination);
    SDL_EndGPUCopyPass(copy_pass);

    fence = SDL_SubmitGPUCommandBufferAndAcquireFence(command_buffer);
    if (fence == NULL || !SDL_WaitForGPUFences(context->device, true, &fence, 1))
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "Screenshot submit or wait failed: %s", SDL_GetError());
        goto cleanup;
    }

    const Uint8* mapped = (const Uint8*)SDL_MapGPUTransferBuffer(context->device, download_buffer, false);
    if (mapped == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "SDL_MapGPUTransferBuffer failed: %s", SDL_GetError());
        goto cleanup;
    }
    surface = SDL_CreateSurface((int)width, (int)height, surface_format);
    if (surface != NULL)
    {
        for (Uint32 row = 0; row < height; ++row)
        {
            SDL_memcpy((Uint8*)surface->pixels + (size_t)row * (size_t)surface->pitch, mapped + (size_t)row * row_pitch,
                       (size_t)width * 4u);
        }
    }
    SDL_UnmapGPUTransferBuffer(context->device, download_buffer);
    if (surface == NULL || !SDL_SavePNG(surface, path))
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "Saving screenshot %s failed: %s", path, SDL_GetError());
        goto cleanup;
    }
    LOG_INFO(LOG_CHANNEL_RENDER, "Screenshot saved: %s (%ux%u)", path, (unsigned)width, (unsigned)height);
    succeeded = true;

cleanup:
    SDL_DestroySurface(surface);
    if (fence != NULL)
    {
        SDL_ReleaseGPUFence(context->device, fence);
    }
    if (download_buffer != NULL)
    {
        SDL_ReleaseGPUTransferBuffer(context->device, download_buffer);
    }
    if (target != NULL)
    {
        SDL_ReleaseGPUTexture(context->device, target);
    }
    return succeeded;
}

// Full-window screenshot

static void render_window_screenshot_free(RenderContext* context, RenderWindowScreenshot* screenshot)
{
    if (screenshot->save_thread != NULL)
    {
        SDL_WaitThread(screenshot->save_thread, NULL);
    }
    if (screenshot->fence != NULL)
    {
        SDL_ReleaseGPUFence(context->device, screenshot->fence);
    }
    SDL_DestroySurface(screenshot->surface);
    SDL_free(screenshot);
}

// Worker thread: PNG encoding of a large window takes tens of milliseconds, too long for the main thread.
static int SDLCALL render_window_screenshot_save(void* user_data)
{
    RenderWindowScreenshot* screenshot = (RenderWindowScreenshot*)user_data;
    // The window is opaque, so drop the alpha channel instead of storing a constant one.
    SDL_Surface* opaque = SDL_ConvertSurface(screenshot->surface, SDL_PIXELFORMAT_RGB24);
    screenshot->succeeded = opaque != NULL && SDL_SavePNG(opaque, screenshot->path);
    if (!screenshot->succeeded)
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "Saving window screenshot %s failed: %s", screenshot->path, SDL_GetError());
    }
    SDL_DestroySurface(opaque);
    atomic_store(&screenshot->is_done, true);
    return 0;
}

bool render_request_window_screenshot(RenderContext* context, const char* path, bool include_overlay)
{
    if (context->window_screenshot != NULL)
    {
        LOG_WARNING(LOG_CHANNEL_RENDER, "Window screenshot ignored, the previous one is still in progress");
        return false;
    }
    RenderWindowScreenshot* screenshot = (RenderWindowScreenshot*)SDL_calloc(1, sizeof(RenderWindowScreenshot));
    if (screenshot == NULL)
    {
        return false;
    }
    if (SDL_strlcpy(screenshot->path, path, sizeof(screenshot->path)) >= sizeof(screenshot->path))
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "Window screenshot path too long: %s", path);
        SDL_free(screenshot);
        return false;
    }
    screenshot->include_overlay = include_overlay;
    screenshot->phase = RENDER_WINDOW_SCREENSHOT_REQUESTED;
    atomic_init(&screenshot->is_done, false);
    context->window_screenshot = screenshot;
    return true;
}

// Copies the downloaded rows into a surface and hands it to the worker thread. Returns false on failure.
static bool render_window_screenshot_start_save(RenderContext* context, RenderWindowScreenshot* screenshot)
{
    const Uint8* mapped = (const Uint8*)SDL_MapGPUTransferBuffer(context->device, context->window_capture_buffer, false);
    if (mapped == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "SDL_MapGPUTransferBuffer failed: %s", SDL_GetError());
        return false;
    }
    // Ceiling: one CPU copy on the main thread, ~1-3 ms for a 1440p window. Upgrade: map in the worker
    // thread, which needs a download buffer per screenshot so the next one cannot reuse it meanwhile.
    screenshot->surface = SDL_CreateSurface((int)screenshot->width, (int)screenshot->height, screenshot->surface_format);
    if (screenshot->surface != NULL)
    {
        for (Uint32 row = 0; row < screenshot->height; ++row)
        {
            SDL_memcpy((Uint8*)screenshot->surface->pixels + (size_t)row * (size_t)screenshot->surface->pitch,
                       mapped + (size_t)row * screenshot->row_pitch, (size_t)screenshot->width * 4u);
        }
    }
    SDL_UnmapGPUTransferBuffer(context->device, context->window_capture_buffer);
    if (screenshot->surface == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "Window screenshot surface failed: %s", SDL_GetError());
        return false;
    }
    screenshot->save_thread = SDL_CreateThread(render_window_screenshot_save, "ScreenshotSave", screenshot);
    if (screenshot->save_thread == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "Window screenshot thread failed: %s", SDL_GetError());
        return false;
    }
    return true;
}

RenderScreenshotStatus render_poll_window_screenshot(RenderContext* context, char* out_path, size_t out_path_size)
{
    RenderWindowScreenshot* screenshot = context->window_screenshot;
    if (screenshot == NULL)
    {
        return RENDER_SCREENSHOT_IDLE;
    }
    if (screenshot->phase == RENDER_WINDOW_SCREENSHOT_DOWNLOADING)
    {
        // A query, never a wait, so the present path keeps its pace (ADR 0003).
        if (!SDL_QueryGPUFence(context->device, screenshot->fence))
        {
            return RENDER_SCREENSHOT_IN_PROGRESS;
        }
        SDL_ReleaseGPUFence(context->device, screenshot->fence);
        screenshot->fence = NULL;
        screenshot->phase = render_window_screenshot_start_save(context, screenshot) ? RENDER_WINDOW_SCREENSHOT_SAVING
                                                                                     : RENDER_WINDOW_SCREENSHOT_FAILED;
    }
    if (screenshot->phase == RENDER_WINDOW_SCREENSHOT_SAVING && !atomic_load(&screenshot->is_done))
    {
        return RENDER_SCREENSHOT_IN_PROGRESS;
    }
    if (screenshot->phase == RENDER_WINDOW_SCREENSHOT_REQUESTED)
    {
        return RENDER_SCREENSHOT_IN_PROGRESS;
    }

    // Saved or failed. The join only reaps a thread that has already finished.
    if (screenshot->save_thread != NULL)
    {
        SDL_WaitThread(screenshot->save_thread, NULL);
        screenshot->save_thread = NULL;
    }
    const bool succeeded = screenshot->phase == RENDER_WINDOW_SCREENSHOT_SAVING && screenshot->succeeded;
    if (succeeded)
    {
        LOG_INFO(LOG_CHANNEL_RENDER, "Window screenshot saved: %s (%ux%u)", screenshot->path, (unsigned)screenshot->width,
                 (unsigned)screenshot->height);
    }
    SDL_strlcpy(out_path, screenshot->path, out_path_size);
    render_window_screenshot_free(context, screenshot);
    context->window_screenshot = NULL;
    return succeeded ? RENDER_SCREENSHOT_SAVED : RENDER_SCREENSHOT_FAILED;
}
