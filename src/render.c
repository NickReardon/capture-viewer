#include "render.h"

#include "log.h"
#include "present_shaders.h"

#include <SDL3/SDL.h>

// D3D12 copies texture rows at 256-byte pitch and 512-byte placement alignment. Staging the upload in
// that layout keeps SDL on its direct copy path instead of realigning through a temporary buffer.
#define RENDER_UPLOAD_ROW_ALIGNMENT 256u
#define RENDER_UPLOAD_PLANE_ALIGNMENT 512u

static Uint32 render_align(Uint32 value, Uint32 alignment)
{
    return (value + alignment - 1u) & ~(alignment - 1u);
}

// Pure helpers

SDL_FRect render_compute_fit_rect(int source_width, int source_height, int target_width, int target_height)
{
    SDL_FRect rect = {0.0f, 0.0f, (float)target_width, (float)target_height};
    if (source_width <= 0 || source_height <= 0 || target_width <= 0 || target_height <= 0)
    {
        return rect;
    }
    const float scale_x = (float)target_width / (float)source_width;
    const float scale_y = (float)target_height / (float)source_height;
    const float scale = scale_x < scale_y ? scale_x : scale_y;
    // Whole pixels so the letterbox edges stay sharp.
    rect.w = SDL_floorf((float)source_width * scale + 0.5f);
    rect.h = SDL_floorf((float)source_height * scale + 0.5f);
    rect.x = SDL_floorf(((float)target_width - rect.w) * 0.5f);
    rect.y = SDL_floorf(((float)target_height - rect.h) * 0.5f);
    return rect;
}

void render_compute_color_conversion(ColorMatrix matrix, ColorRange range, RenderColorConversion* out_conversion)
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
    const float green_weight = 1.0f - red_weight - blue_weight;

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

static SDL_GPUShader* render_create_shader(SDL_GPUDevice* device, SDL_GPUShaderStage stage)
{
    const SDL_GPUShaderFormat formats = SDL_GetGPUShaderFormats(device);
    const bool is_vertex = stage == SDL_GPU_SHADERSTAGE_VERTEX;

    SDL_GPUShaderCreateInfo create_info;
    SDL_zero(create_info);
    create_info.stage = stage;
    create_info.entrypoint = is_vertex ? "VertexMain" : "FragmentMain";
    create_info.num_samplers = is_vertex ? 0 : 2;
    create_info.num_uniform_buffers = is_vertex ? 0 : 1;
    if ((formats & SDL_GPU_SHADERFORMAT_DXIL) != 0)
    {
        create_info.format = SDL_GPU_SHADERFORMAT_DXIL;
        create_info.code = is_vertex ? present_vertex_dxil : present_fragment_dxil;
        create_info.code_size = is_vertex ? sizeof(present_vertex_dxil) : sizeof(present_fragment_dxil);
    }
    else if ((formats & SDL_GPU_SHADERFORMAT_SPIRV) != 0)
    {
        create_info.format = SDL_GPU_SHADERFORMAT_SPIRV;
        create_info.code = is_vertex ? present_vertex_spirv : present_fragment_spirv;
        create_info.code_size = is_vertex ? sizeof(present_vertex_spirv) : sizeof(present_fragment_spirv);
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

static bool render_create_pipeline(RenderContext* context)
{
    bool succeeded = false;
    SDL_GPUShader* vertex_shader = render_create_shader(context->device, SDL_GPU_SHADERSTAGE_VERTEX);
    SDL_GPUShader* fragment_shader = render_create_shader(context->device, SDL_GPU_SHADERSTAGE_FRAGMENT);
    if (vertex_shader == NULL || fragment_shader == NULL)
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
    context->video_pipeline = SDL_CreateGPUGraphicsPipeline(context->device, &pipeline_info);
    if (context->video_pipeline == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "SDL_CreateGPUGraphicsPipeline failed: %s", SDL_GetError());
        goto cleanup;
    }
    succeeded = true;

cleanup:
    if (vertex_shader != NULL)
    {
        SDL_ReleaseGPUShader(context->device, vertex_shader);
    }
    if (fragment_shader != NULL)
    {
        SDL_ReleaseGPUShader(context->device, fragment_shader);
    }
    return succeeded;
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
// Ceiling: warms only the video pipeline. The UI overlay pipeline still compiles on its first draw.
// Upgrade: warm the overlay pipeline the same way if its first frame shows a stall.
static bool render_warm_up(RenderContext* context)
{
    bool succeeded = false;
    SDL_GPUTexture* luma = NULL;
    SDL_GPUTexture* chroma = NULL;
    SDL_GPUFence* fence = NULL;
    const Uint64 start_ns = SDL_GetTicksNS();

    luma = render_create_plane_texture(context->device, SDL_GPU_TEXTUREFORMAT_R8_UNORM, 2, 2);
    chroma = render_create_plane_texture(context->device, SDL_GPU_TEXTUREFORMAT_R8G8_UNORM, 1, 1);
    if (luma == NULL || chroma == NULL)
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
        LOG_WARNING(LOG_CHANNEL_RENDER, "No swapchain image at startup, video pipeline not warmed up");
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
    SDL_EndGPURenderPass(render_pass);

    fence = SDL_SubmitGPUCommandBufferAndAcquireFence(command_buffer);
    if (fence == NULL || !SDL_WaitForGPUFences(context->device, true, &fence, 1))
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "Warm-up submit or wait failed: %s", SDL_GetError());
        goto cleanup;
    }
    LOG_INFO(LOG_CHANNEL_RENDER, "Video pipeline warmed up in %.1f ms", (double)(SDL_GetTicksNS() - start_ns) / 1.0e6);
    succeeded = true;

cleanup:
    if (fence != NULL)
    {
        SDL_ReleaseGPUFence(context->device, fence);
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

bool render_init(RenderContext* context, SDL_Window* window)
{
    SDL_zerop(context);
    context->window = window;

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

    if (!render_create_pipeline(context))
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
    if (context->bilinear_sampler == NULL)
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
    if (context->bilinear_sampler != NULL)
    {
        SDL_ReleaseGPUSampler(context->device, context->bilinear_sampler);
    }
    if (context->video_pipeline != NULL)
    {
        SDL_ReleaseGPUGraphicsPipeline(context->device, context->video_pipeline);
    }
    SDL_ReleaseWindowFromGPUDevice(context->device, context->window);
    SDL_DestroyGPUDevice(context->device);
    SDL_zerop(context);
}

SDL_GPUTextureFormat render_swapchain_format(const RenderContext* context)
{
    return SDL_GetGPUSwapchainTextureFormat(context->device, context->window);
}

void render_clear_video(RenderContext* context)
{
    context->has_video = false;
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

// Frame

RenderResult render_frame(RenderContext* context, const CaptureFrame* new_frame, const RenderColorConversion* color,
                          const RenderOverlay* overlay)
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
    if (!SDL_AcquireGPUSwapchainTexture(command_buffer, context->window, &swapchain_texture, &swapchain_width,
                                        &swapchain_height))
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
        context->has_video = render_upload_frame(context, command_buffer, new_frame);
    }
    if (overlay != NULL && overlay->prepare != NULL)
    {
        overlay->prepare(command_buffer);
    }

    SDL_GPUColorTargetInfo color_target;
    SDL_zero(color_target);
    color_target.texture = swapchain_texture;
    color_target.clear_color.a = 1.0f;
    color_target.load_op = SDL_GPU_LOADOP_CLEAR;
    color_target.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass* render_pass = SDL_BeginGPURenderPass(command_buffer, &color_target, 1, NULL);

    if (context->has_video)
    {
        const SDL_FRect fit_rect = render_compute_fit_rect(context->luma_texture_width, context->luma_texture_height,
                                                           (int)swapchain_width, (int)swapchain_height);
        const SDL_GPUViewport viewport = {fit_rect.x, fit_rect.y, fit_rect.w, fit_rect.h, 0.0f, 1.0f};
        const SDL_GPUTextureSamplerBinding sampler_bindings[2] = {
            {context->luma_texture, context->bilinear_sampler},
            {context->chroma_texture, context->bilinear_sampler},
        };
        SDL_BindGPUGraphicsPipeline(render_pass, context->video_pipeline);
        SDL_SetGPUViewport(render_pass, &viewport);
        SDL_BindGPUFragmentSamplers(render_pass, 0, sampler_bindings, 2);
        SDL_PushGPUFragmentUniformData(command_buffer, 0, color, sizeof(*color));
        SDL_DrawGPUPrimitives(render_pass, 3, 1, 0, 0);

        // Restore the full viewport for the overlay.
        const SDL_GPUViewport full_viewport = {0.0f, 0.0f, (float)swapchain_width, (float)swapchain_height, 0.0f, 1.0f};
        SDL_SetGPUViewport(render_pass, &full_viewport);
    }
    if (overlay != NULL && overlay->draw != NULL)
    {
        overlay->draw(command_buffer, render_pass);
    }
    SDL_EndGPURenderPass(render_pass);

    if (!SDL_SubmitGPUCommandBuffer(command_buffer))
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

bool render_save_screenshot(RenderContext* context, const RenderColorConversion* color, const char* path)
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
    SDL_GPUColorTargetInfo color_target;
    SDL_zero(color_target);
    color_target.texture = target;
    color_target.clear_color.a = 1.0f;
    color_target.load_op = SDL_GPU_LOADOP_CLEAR;
    color_target.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass* render_pass = SDL_BeginGPURenderPass(command_buffer, &color_target, 1, NULL);
    const SDL_GPUViewport viewport = {0.0f, 0.0f, (float)width, (float)height, 0.0f, 1.0f};
    const SDL_GPUTextureSamplerBinding sampler_bindings[2] = {
        {context->luma_texture, context->bilinear_sampler},
        {context->chroma_texture, context->bilinear_sampler},
    };
    SDL_BindGPUGraphicsPipeline(render_pass, context->video_pipeline);
    SDL_SetGPUViewport(render_pass, &viewport);
    SDL_BindGPUFragmentSamplers(render_pass, 0, sampler_bindings, 2);
    SDL_PushGPUFragmentUniformData(command_buffer, 0, color, sizeof(*color));
    SDL_DrawGPUPrimitives(render_pass, 3, 1, 0, 0);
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
