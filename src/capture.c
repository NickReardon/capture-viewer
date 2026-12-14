#include "capture.h"

#include "log.h"

#include <SDL3/SDL.h>

#if CAPTURE_VIEWER_HAS_FFMPEG
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/pixdesc.h>
#endif

// Frame pool

void capture_frame_pool_init(CaptureFramePool* pool)
{
    SDL_zerop(pool);
    pool->capture_slot = 0;
    SDL_SetAtomicInt(&pool->shared_slot, 1);
    pool->main_slot = 2;
}

void capture_frame_pool_free(CaptureFramePool* pool)
{
    for (int slot_index = 0; slot_index < CAPTURE_FRAME_POOL_SIZE; ++slot_index)
    {
        SDL_free(pool->slots[slot_index].luma_plane);
        SDL_free(pool->slots[slot_index].chroma_plane);
    }
    SDL_zerop(pool);
}

CaptureFrame* capture_frame_pool_capture_slot(CaptureFramePool* pool)
{
    return &pool->slots[pool->capture_slot];
}

void capture_frame_pool_publish(CaptureFramePool* pool)
{
    const int previous_shared = SDL_SetAtomicInt(&pool->shared_slot, pool->capture_slot | CAPTURE_FRAME_POOL_FRESH_BIT);
    pool->capture_slot = previous_shared & CAPTURE_FRAME_POOL_INDEX_MASK;
}

CaptureFrame* capture_frame_pool_take_latest(CaptureFramePool* pool)
{
    if ((SDL_GetAtomicInt(&pool->shared_slot) & CAPTURE_FRAME_POOL_FRESH_BIT) == 0)
    {
        return NULL;
    }
    // Only the capture thread sets the fresh bit, so it is still set here and the swap takes it.
    const int previous_shared = SDL_SetAtomicInt(&pool->shared_slot, pool->main_slot);
    pool->main_slot = previous_shared & CAPTURE_FRAME_POOL_INDEX_MASK;
    return &pool->slots[pool->main_slot];
}

// Mode policy

bool capture_is_format_uncompressed(SDL_PixelFormat format)
{
    return format == SDL_PIXELFORMAT_NV12 || format == SDL_PIXELFORMAT_YUY2 || format == SDL_PIXELFORMAT_UYVY;
}

bool capture_has_mjpeg_support(void)
{
#if CAPTURE_VIEWER_HAS_FFMPEG
    return true;
#else
    return false;
#endif
}

bool capture_is_format_supported(SDL_PixelFormat format)
{
    if (capture_is_format_uncompressed(format))
    {
        return true;
    }
    return format == SDL_PIXELFORMAT_MJPG && capture_has_mjpeg_support();
}

float capture_spec_frame_rate(const SDL_CameraSpec* spec)
{
    if (spec->framerate_denominator <= 0)
    {
        return 0.0f;
    }
    return (float)spec->framerate_numerator / (float)spec->framerate_denominator;
}

// Lower is better. NV12 needs no CPU repack, so it wins ties against packed 4:2:2.
static int capture_format_preference_rank(SDL_PixelFormat format)
{
    switch (format)
    {
    case SDL_PIXELFORMAT_NV12:
        return 0;
    case SDL_PIXELFORMAT_YUY2:
        return 1;
    case SDL_PIXELFORMAT_UYVY:
        return 2;
    default:
        return 3;
    }
}

int capture_select_preferred_mode(const SDL_CameraSpec* const* specs, int spec_count, float display_refresh_hz)
{
    // Tolerance so 59.94 counts as 60 and a 59.95 Hz display accepts a 60 fps mode.
    const float frame_rate_tolerance = 0.5f;
    const float target_frame_rate = 60.0f;
    const float display_limit = (display_refresh_hz > 0.0f ? display_refresh_hz : 60.0f) + frame_rate_tolerance;

    // 1. Uncompressed over compressed: compressed only when no uncompressed mode reaches 60 fps.
    bool has_uncompressed_at_target = false;
    for (int spec_index = 0; spec_index < spec_count; ++spec_index)
    {
        const SDL_CameraSpec* spec = specs[spec_index];
        if (capture_is_format_uncompressed(spec->format) &&
            capture_spec_frame_rate(spec) + frame_rate_tolerance >= target_frame_rate)
        {
            has_uncompressed_at_target = true;
            break;
        }
    }

    int best_index = -1;
    for (int spec_index = 0; spec_index < spec_count; ++spec_index)
    {
        const SDL_CameraSpec* candidate = specs[spec_index];
        if (!capture_is_format_supported(candidate->format))
        {
            continue;
        }
        if (has_uncompressed_at_target && !capture_is_format_uncompressed(candidate->format))
        {
            continue;
        }
        if (best_index < 0)
        {
            best_index = spec_index;
            continue;
        }

        const SDL_CameraSpec* best = specs[best_index];
        const float candidate_rate = capture_spec_frame_rate(candidate);
        const float best_rate = capture_spec_frame_rate(best);
        const bool candidate_within_display = candidate_rate <= display_limit;
        const bool best_within_display = best_rate <= display_limit;

        // 2. Frame rate up to the display refresh. A mode above the display limit only wins when
        // every mode is above it, and then the slowest one does.
        if (candidate_within_display != best_within_display)
        {
            if (candidate_within_display)
            {
                best_index = spec_index;
            }
            continue;
        }
        if (SDL_fabsf(candidate_rate - best_rate) > frame_rate_tolerance)
        {
            const bool candidate_faster = candidate_rate > best_rate;
            if (candidate_within_display == candidate_faster)
            {
                best_index = spec_index;
            }
            continue;
        }

        // 3. Highest resolution.
        // Ceiling: no source-native cap, the device does not report the source signal through SDL.
        // Upgrade: quirks file entries per device (ADR 0007).
        const Sint64 candidate_pixels = (Sint64)candidate->width * candidate->height;
        const Sint64 best_pixels = (Sint64)best->width * best->height;
        if (candidate_pixels != best_pixels)
        {
            if (candidate_pixels > best_pixels)
            {
                best_index = spec_index;
            }
            continue;
        }

        if (capture_format_preference_rank(candidate->format) < capture_format_preference_rank(best->format))
        {
            best_index = spec_index;
        }
    }
    return best_index;
}

static const char* capture_format_name(SDL_PixelFormat format)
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
        return SDL_GetPixelFormatName(format);
    }
}

void capture_describe_mode(const SDL_CameraSpec* spec, char* buffer, size_t buffer_size)
{
    SDL_snprintf(buffer, buffer_size, "%dx%d  %.2f fps  %s", spec->width, spec->height,
                 (double)capture_spec_frame_rate(spec), capture_format_name(spec->format));
}

// Pixel conversion

bool capture_frame_reserve(CaptureFrame* frame, int width, int height, int chroma_width, int chroma_height)
{
    const size_t luma_size = (size_t)width * (size_t)height;
    const size_t chroma_size = (size_t)chroma_width * (size_t)chroma_height * 2;
    if (luma_size > frame->luma_capacity)
    {
        Uint8* luma_plane = (Uint8*)SDL_realloc(frame->luma_plane, luma_size);
        if (luma_plane == NULL)
        {
            return false;
        }
        frame->luma_plane = luma_plane;
        frame->luma_capacity = luma_size;
    }
    if (chroma_size > frame->chroma_capacity)
    {
        Uint8* chroma_plane = (Uint8*)SDL_realloc(frame->chroma_plane, chroma_size);
        if (chroma_plane == NULL)
        {
            return false;
        }
        frame->chroma_plane = chroma_plane;
        frame->chroma_capacity = chroma_size;
    }
    frame->width = width;
    frame->height = height;
    frame->chroma_width = chroma_width;
    frame->chroma_height = chroma_height;
    return true;
}

// Expects capture_frame_reserve with 4:2:0 chroma dimensions first. The chroma plane follows the
// luma plane at pitch * height, which is how Media Foundation and V4L2 deliver contiguous NV12.
void capture_convert_nv12(CaptureFrame* frame, const Uint8* pixels, int pitch, int width, int height)
{
    for (int row = 0; row < height; ++row)
    {
        SDL_memcpy(frame->luma_plane + (size_t)row * (size_t)width, pixels + (size_t)row * (size_t)pitch, (size_t)width);
    }
    const Uint8* chroma_source = pixels + (size_t)pitch * (size_t)height;
    const size_t chroma_row_bytes = (size_t)frame->chroma_width * 2;
    for (int row = 0; row < frame->chroma_height; ++row)
    {
        SDL_memcpy(frame->chroma_plane + (size_t)row * chroma_row_bytes, chroma_source + (size_t)row * (size_t)pitch,
                   chroma_row_bytes);
    }
}

// YUY2 is Y0 U Y1 V, UYVY is U Y0 V Y1. Expects 4:2:2 chroma dimensions (half width, full height).
// Ceiling: scalar repack, about 1 ms per 1080p frame. Upgrade: sample the packed texture directly in
// the shader if this shows up in the timing overlay.
void capture_convert_packed_422(CaptureFrame* frame, const Uint8* pixels, int pitch, int width, int height, bool luma_first)
{
    const int luma_offset = luma_first ? 0 : 1;
    const int chroma_offset = luma_first ? 1 : 0;
    const size_t pair_count = (size_t)width / 2;
    for (int row = 0; row < height; ++row)
    {
        const Uint8* source_row = pixels + (size_t)row * (size_t)pitch;
        Uint8* luma_row = frame->luma_plane + (size_t)row * (size_t)width;
        Uint8* chroma_row = frame->chroma_plane + (size_t)row * (size_t)frame->chroma_width * 2;
        for (size_t pair = 0; pair < pair_count; ++pair)
        {
            const Uint8* source = source_row + pair * 4;
            luma_row[pair * 2] = source[luma_offset];
            luma_row[pair * 2 + 1] = source[luma_offset + 2];
            chroma_row[pair * 2] = source[chroma_offset];
            chroma_row[pair * 2 + 1] = source[chroma_offset + 2];
        }
        if ((width & 1) != 0)
        {
            const Uint8* source = source_row + pair_count * 4;
            luma_row[width - 1] = source[luma_offset];
            chroma_row[pair_count * 2] = source[chroma_offset];
            chroma_row[pair_count * 2 + 1] = source[chroma_offset + 2];
        }
    }
}

// MJPEG decode

#if CAPTURE_VIEWER_HAS_FFMPEG

struct MjpegDecoder
{
    AVCodecContext* codec_context;
    AVPacket* packet;
    AVFrame* decoded_frame;
    Uint8* padded_input;
    size_t padded_input_capacity;
};

static void mjpeg_decoder_destroy(MjpegDecoder* decoder)
{
    if (decoder == NULL)
    {
        return;
    }
    avcodec_free_context(&decoder->codec_context);
    av_packet_free(&decoder->packet);
    av_frame_free(&decoder->decoded_frame);
    SDL_free(decoder->padded_input);
    SDL_free(decoder);
}

static MjpegDecoder* mjpeg_decoder_create(void)
{
    MjpegDecoder* decoder = (MjpegDecoder*)SDL_calloc(1, sizeof(MjpegDecoder));
    if (decoder == NULL)
    {
        goto failed;
    }
    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_MJPEG);
    if (codec == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_DECODE, "FFmpeg has no MJPEG decoder");
        goto failed;
    }
    decoder->codec_context = avcodec_alloc_context3(codec);
    decoder->packet = av_packet_alloc();
    decoder->decoded_frame = av_frame_alloc();
    if (decoder->codec_context == NULL || decoder->packet == NULL || decoder->decoded_frame == NULL)
    {
        goto failed;
    }
    // Frame threading would add a frame of latency per thread. One thread decodes each frame as it arrives.
    // Ceiling: software decode is ~3-8 ms per 1080p frame. Upgrade: FFmpeg hardware decode (ADR 0002).
    decoder->codec_context->thread_count = 1;
    decoder->codec_context->flags |= AV_CODEC_FLAG_LOW_DELAY;
    if (avcodec_open2(decoder->codec_context, codec, NULL) < 0)
    {
        LOG_ERROR(LOG_CHANNEL_DECODE, "avcodec_open2 failed for MJPEG");
        goto failed;
    }
    LOG_INFO(LOG_CHANNEL_DECODE, "MJPEG decoder ready (%s)", av_version_info());
    return decoder;

failed:
    mjpeg_decoder_destroy(decoder);
    return NULL;
}

static ColorRange mjpeg_color_range(enum AVColorRange range, enum AVPixelFormat pixel_format)
{
    if (range == AVCOL_RANGE_JPEG || pixel_format == AV_PIX_FMT_YUVJ420P || pixel_format == AV_PIX_FMT_YUVJ422P ||
        pixel_format == AV_PIX_FMT_YUVJ444P)
    {
        return COLOR_RANGE_FULL;
    }
    if (range == AVCOL_RANGE_MPEG)
    {
        return COLOR_RANGE_LIMITED;
    }
    return COLOR_RANGE_UNKNOWN;
}

static ColorMatrix mjpeg_color_matrix(enum AVColorSpace color_space)
{
    switch (color_space)
    {
    case AVCOL_SPC_BT709:
        return COLOR_MATRIX_BT709;
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M:
        return COLOR_MATRIX_BT601;
    case AVCOL_SPC_BT2020_NCL:
        return COLOR_MATRIX_BT2020;
    default:
        return COLOR_MATRIX_UNKNOWN;
    }
}

static bool mjpeg_decoder_decode(MjpegDecoder* decoder, const Uint8* data, size_t size, CaptureFrame* frame)
{
    // FFmpeg reads up to AV_INPUT_BUFFER_PADDING_SIZE bytes past the end of the input.
    const size_t padded_size = size + AV_INPUT_BUFFER_PADDING_SIZE;
    if (padded_size > decoder->padded_input_capacity)
    {
        Uint8* padded_input = (Uint8*)SDL_realloc(decoder->padded_input, padded_size);
        if (padded_input == NULL)
        {
            return false;
        }
        decoder->padded_input = padded_input;
        decoder->padded_input_capacity = padded_size;
    }
    SDL_memcpy(decoder->padded_input, data, size);
    SDL_memset(decoder->padded_input + size, 0, AV_INPUT_BUFFER_PADDING_SIZE);

    decoder->packet->data = decoder->padded_input;
    decoder->packet->size = (int)size;
    int result = avcodec_send_packet(decoder->codec_context, decoder->packet);
    av_packet_unref(decoder->packet);
    if (result < 0)
    {
        LOG_WARNING(LOG_CHANNEL_DECODE, "avcodec_send_packet failed: %d", result);
        return false;
    }
    result = avcodec_receive_frame(decoder->codec_context, decoder->decoded_frame);
    if (result < 0)
    {
        LOG_WARNING(LOG_CHANNEL_DECODE, "avcodec_receive_frame failed: %d", result);
        return false;
    }

    const AVFrame* decoded = decoder->decoded_frame;
    const AVPixFmtDescriptor* descriptor = av_pix_fmt_desc_get((enum AVPixelFormat)decoded->format);
    const bool is_planar_yuv = descriptor != NULL && descriptor->nb_components == 3 &&
                               (descriptor->flags & AV_PIX_FMT_FLAG_PLANAR) != 0 &&
                               (descriptor->flags & AV_PIX_FMT_FLAG_RGB) == 0 && descriptor->comp[0].depth == 8;
    if (!is_planar_yuv)
    {
        LOG_WARNING(LOG_CHANNEL_DECODE, "Unsupported MJPEG output format %s",
                    descriptor != NULL ? descriptor->name : "unknown");
        av_frame_unref(decoder->decoded_frame);
        return false;
    }

    const int width = decoded->width;
    const int height = decoded->height;
    const int chroma_width = AV_CEIL_RSHIFT(width, descriptor->log2_chroma_w);
    const int chroma_height = AV_CEIL_RSHIFT(height, descriptor->log2_chroma_h);
    if (!capture_frame_reserve(frame, width, height, chroma_width, chroma_height))
    {
        av_frame_unref(decoder->decoded_frame);
        return false;
    }
    for (int row = 0; row < height; ++row)
    {
        SDL_memcpy(frame->luma_plane + (size_t)row * (size_t)width, decoded->data[0] + (ptrdiff_t)row * decoded->linesize[0],
                   (size_t)width);
    }
    for (int row = 0; row < chroma_height; ++row)
    {
        const Uint8* blue_row = decoded->data[1] + (ptrdiff_t)row * decoded->linesize[1];
        const Uint8* red_row = decoded->data[2] + (ptrdiff_t)row * decoded->linesize[2];
        Uint8* chroma_row = frame->chroma_plane + (size_t)row * (size_t)chroma_width * 2;
        for (size_t column = 0; column < (size_t)chroma_width; ++column)
        {
            chroma_row[column * 2] = blue_row[column];
            chroma_row[column * 2 + 1] = red_row[column];
        }
    }
    frame->reported_range = mjpeg_color_range(decoded->color_range, (enum AVPixelFormat)decoded->format);
    frame->reported_matrix = mjpeg_color_matrix(decoded->colorspace);
    av_frame_unref(decoder->decoded_frame);
    return true;
}

#else

struct MjpegDecoder
{
    int unused;
};

static void mjpeg_decoder_destroy(MjpegDecoder* decoder)
{
    SDL_free(decoder);
}

static MjpegDecoder* mjpeg_decoder_create(void)
{
    LOG_ERROR(LOG_CHANNEL_DECODE, "Built without FFmpeg, MJPEG modes are unavailable");
    return NULL;
}

static bool mjpeg_decoder_decode(MjpegDecoder* decoder, const Uint8* data, size_t size, CaptureFrame* frame)
{
    (void)decoder;
    (void)data;
    (void)size;
    (void)frame;
    return false;
}

#endif

// Still source

static bool capture_still_source_load_planes(const char* path, const char* name, CaptureStillSource* source)
{
    const char* marker = SDL_strstr(name, "_luma_");
    int width = 0;
    int height = 0;
    if (marker == NULL || SDL_sscanf(marker + 6, "%dx%d", &width, &height) != 2 || width <= 0 || height <= 0 ||
        width > 16384 || height > 16384)
    {
        LOG_ERROR(LOG_CHANNEL_CAPTURE, "%s is not a JPEG and not named like a --dump-yuv luma plane "
                                       "(<prefix>_luma_<W>x<H>.raw)", name);
        return false;
    }
    size_t luma_size = 0;
    Uint8* luma_data = (Uint8*)SDL_LoadFile(path, &luma_size);
    Uint8* chroma_data = NULL;
    size_t chroma_size = 0;
    bool loaded = false;
    if (luma_data == NULL || luma_size != (size_t)width * (size_t)height)
    {
        LOG_ERROR(LOG_CHANNEL_CAPTURE, "%s: expected %d bytes of luma", name, width * height);
        goto cleanup;
    }

    // The chroma file sits beside the luma file. Its size is 4:2:0, 4:2:2 or 4:4:4 depending on the source.
    const int prefix_length = (int)((marker - name) + (name - path));
    const int chroma_sizes[3][2] = {{(width + 1) / 2, (height + 1) / 2}, {(width + 1) / 2, height}, {width, height}};
    int chroma_width = 0;
    int chroma_height = 0;
    for (int candidate = 0; candidate < 3 && chroma_data == NULL; ++candidate)
    {
        char chroma_path[1024];
        SDL_snprintf(chroma_path, sizeof(chroma_path), "%.*s_cbcr_%dx%d.raw", prefix_length, path,
                     chroma_sizes[candidate][0], chroma_sizes[candidate][1]);
        chroma_data = (Uint8*)SDL_LoadFile(chroma_path, &chroma_size);
        chroma_width = chroma_sizes[candidate][0];
        chroma_height = chroma_sizes[candidate][1];
    }
    if (chroma_data == NULL || chroma_size != (size_t)chroma_width * (size_t)chroma_height * 2)
    {
        LOG_ERROR(LOG_CHANNEL_CAPTURE, "%s: no matching <prefix>_cbcr_<CW>x<CH>.raw beside it", name);
        goto cleanup;
    }
    if (!capture_frame_reserve(&source->planes, width, height, chroma_width, chroma_height))
    {
        goto cleanup;
    }
    SDL_memcpy(source->planes.luma_plane, luma_data, luma_size);
    SDL_memcpy(source->planes.chroma_plane, chroma_data, chroma_size);
    source->spec.format = SDL_PIXELFORMAT_NV12;
    loaded = true;

cleanup:
    SDL_free(luma_data);
    SDL_free(chroma_data);
    return loaded;
}

bool capture_still_source_load(const char* path, CaptureStillSource* out_source)
{
    SDL_zerop(out_source);
    const char* name = path;
    for (const char* character = path; *character != '\0'; ++character)
    {
        if (*character == '/' || *character == '\\')
        {
            name = character + 1;
        }
    }
    SDL_strlcpy(out_source->name, name, sizeof(out_source->name));

    MjpegDecoder* decoder = NULL;
    size_t file_size = 0;
    Uint8* file_data = (Uint8*)SDL_LoadFile(path, &file_size);
    if (file_data == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_CAPTURE, "Reading %s failed: %s", path, SDL_GetError());
        goto failed;
    }
    if (file_size >= 3 && file_data[0] == 0xFF && file_data[1] == 0xD8 && file_data[2] == 0xFF)
    {
        // Decoded once here to learn the size and validate the file. The capture thread decodes it again per frame.
        decoder = mjpeg_decoder_create();
        if (decoder == NULL || !mjpeg_decoder_decode(decoder, file_data, file_size, &out_source->planes))
        {
            LOG_ERROR(LOG_CHANNEL_CAPTURE, "%s: MJPEG decode failed", name);
            goto failed;
        }
        out_source->spec.format = SDL_PIXELFORMAT_MJPG;
        out_source->packet = file_data;
        out_source->packet_size = file_size;
        file_data = NULL;
    }
    else
    {
        SDL_free(file_data);
        file_data = NULL;
        if (!capture_still_source_load_planes(path, name, out_source))
        {
            goto failed;
        }
    }
    mjpeg_decoder_destroy(decoder);
    out_source->spec.width = out_source->planes.width;
    out_source->spec.height = out_source->planes.height;
    out_source->spec.framerate_numerator = CAPTURE_STILL_SOURCE_FRAME_RATE;
    out_source->spec.framerate_denominator = 1;
    char mode_description[96];
    capture_describe_mode(&out_source->spec, mode_description, sizeof(mode_description));
    LOG_INFO(LOG_CHANNEL_CAPTURE, "Still source %s: %s, chroma %dx%d", name, mode_description,
             out_source->planes.chroma_width, out_source->planes.chroma_height);
    return true;

failed:
    mjpeg_decoder_destroy(decoder);
    SDL_free(file_data);
    capture_still_source_free(out_source);
    return false;
}

void capture_still_source_free(CaptureStillSource* source)
{
    SDL_free(source->packet);
    SDL_free(source->planes.luma_plane);
    SDL_free(source->planes.chroma_plane);
    SDL_zerop(source);
}

// Capture thread

static void capture_post_event(const CaptureContext* context, CaptureEventCode code)
{
    SDL_Event event;
    SDL_zero(event);
    event.type = context->wake_event_type;
    event.user.code = (Sint32)code;
    SDL_PushEvent(&event);
}

static void capture_color_from_colorspace(SDL_Colorspace colorspace, CaptureFrame* frame)
{
    frame->reported_range = COLOR_RANGE_UNKNOWN;
    frame->reported_matrix = COLOR_MATRIX_UNKNOWN;
    if (colorspace == SDL_COLORSPACE_UNKNOWN || SDL_COLORSPACETYPE(colorspace) != SDL_COLOR_TYPE_YCBCR)
    {
        return;
    }
    const SDL_ColorRange range = SDL_COLORSPACERANGE(colorspace);
    if (range == SDL_COLOR_RANGE_LIMITED)
    {
        frame->reported_range = COLOR_RANGE_LIMITED;
    }
    else if (range == SDL_COLOR_RANGE_FULL)
    {
        frame->reported_range = COLOR_RANGE_FULL;
    }
    switch (SDL_COLORSPACEMATRIX(colorspace))
    {
    case SDL_MATRIX_COEFFICIENTS_BT709:
        frame->reported_matrix = COLOR_MATRIX_BT709;
        break;
    case SDL_MATRIX_COEFFICIENTS_BT601:
    case SDL_MATRIX_COEFFICIENTS_BT470BG:
        frame->reported_matrix = COLOR_MATRIX_BT601;
        break;
    case SDL_MATRIX_COEFFICIENTS_BT2020_NCL:
        frame->reported_matrix = COLOR_MATRIX_BT2020;
        break;
    default:
        break;
    }
}

static void capture_close_device(CaptureContext* context)
{
    if (context->camera != NULL)
    {
        SDL_CloseCamera(context->camera);
        context->camera = NULL;
        LOG_INFO(LOG_CHANNEL_CAPTURE, "Camera closed");
    }
    if (context->is_still_source_open)
    {
        context->is_still_source_open = false;
        LOG_INFO(LOG_CHANNEL_CAPTURE, "Still source closed");
    }
    mjpeg_decoder_destroy(context->mjpeg_decoder);
    context->mjpeg_decoder = NULL;
    SDL_zero(context->active_spec);
}

static bool capture_open_device(CaptureContext* context, const CaptureRequest* request)
{
    const bool is_still_source = request->camera_id == CAPTURE_STILL_SOURCE_ID;
    if (is_still_source && context->still_source == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_CAPTURE, "Still source requested but none was loaded");
        return false;
    }
    char mode_description[96];
    capture_describe_mode(&request->spec, mode_description, sizeof(mode_description));
    const char* camera_name = is_still_source ? context->still_source->name : SDL_GetCameraName(request->camera_id);
    LOG_INFO(LOG_CHANNEL_CAPTURE, "Opening camera %u (%s) as %s", (unsigned)request->camera_id,
             camera_name != NULL ? camera_name : "unnamed", mode_description);

    if (request->spec.format == SDL_PIXELFORMAT_MJPG)
    {
        context->mjpeg_decoder = mjpeg_decoder_create();
        if (context->mjpeg_decoder == NULL)
        {
            goto failed;
        }
    }

    if (is_still_source)
    {
        context->is_still_source_open = true;
        context->active_spec = request->spec;
        context->next_still_frame_ns = SDL_GetTicksNS();
        return true;
    }

    // The spec is one the device advertises, so SDL passes frames through without converting them.
    context->camera = SDL_OpenCamera(request->camera_id, &request->spec);
    if (context->camera == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_CAPTURE, "SDL_OpenCamera failed: %s", SDL_GetError());
        goto failed;
    }
    context->active_spec = request->spec;
    LOG_INFO(LOG_CHANNEL_CAPTURE, "Camera opened with driver %s", SDL_GetCurrentCameraDriver());
    return true;

failed:
    capture_close_device(context);
    return false;
}

static bool capture_fill_slot(CaptureContext* context, const SDL_Surface* surface, CaptureFrame* frame)
{
    const SDL_PixelFormat format = context->active_spec.format;
    const int width = surface->w;
    const int height = surface->h;
    switch (format)
    {
    case SDL_PIXELFORMAT_NV12:
        if (!capture_frame_reserve(frame, width, height, (width + 1) / 2, (height + 1) / 2))
        {
            return false;
        }
        capture_convert_nv12(frame, (const Uint8*)surface->pixels, surface->pitch, width, height);
        capture_color_from_colorspace(context->active_spec.colorspace, frame);
        return true;
    case SDL_PIXELFORMAT_YUY2:
    case SDL_PIXELFORMAT_UYVY:
        if (!capture_frame_reserve(frame, width, height, (width + 1) / 2, height))
        {
            return false;
        }
        capture_convert_packed_422(frame, (const Uint8*)surface->pixels, surface->pitch, width, height,
                                   format == SDL_PIXELFORMAT_YUY2);
        capture_color_from_colorspace(context->active_spec.colorspace, frame);
        return true;
    case SDL_PIXELFORMAT_MJPG:
        // SDL stores the compressed size in pitch for MJPEG surfaces.
        return mjpeg_decoder_decode(context->mjpeg_decoder, (const Uint8*)surface->pixels, (size_t)surface->pitch, frame);
    default:
        return false;
    }
}

static bool capture_poll_frame(CaptureContext* context)
{
    Uint64 device_timestamp_ns = 0;
    SDL_Surface* surface = SDL_AcquireCameraFrame(context->camera, &device_timestamp_ns);
    if (surface == NULL)
    {
        return false;
    }
    const Uint64 acquired_ticks_ns = SDL_GetTicksNS();
    CaptureFrame* frame = capture_frame_pool_capture_slot(&context->pool);
    const bool filled = capture_fill_slot(context, surface, frame);
    SDL_ReleaseCameraFrame(context->camera, surface);
    if (!filled)
    {
        return true;
    }
    frame->device_timestamp_ns = device_timestamp_ns;
    frame->acquired_ticks_ns = acquired_ticks_ns;
    frame->ready_ticks_ns = SDL_GetTicksNS();
    frame->sequence = ++context->next_sequence;
    capture_frame_pool_publish(&context->pool);
    capture_post_event(context, CAPTURE_EVENT_FRAME_READY);
    return true;
}

// Publishes the still source again once per tick. Returns false while the next tick is not due.
static bool capture_poll_still_frame(CaptureContext* context)
{
    const Uint64 now_ns = SDL_GetTicksNS();
    if (now_ns < context->next_still_frame_ns)
    {
        return false;
    }
    const Uint64 period_ns = SDL_NS_PER_SECOND / CAPTURE_STILL_SOURCE_FRAME_RATE;
    context->next_still_frame_ns += period_ns;
    if (context->next_still_frame_ns <= now_ns)
    {
        context->next_still_frame_ns = now_ns + period_ns;
    }

    const CaptureStillSource* source = context->still_source;
    CaptureFrame* frame = capture_frame_pool_capture_slot(&context->pool);
    bool filled = false;
    if (source->spec.format == SDL_PIXELFORMAT_MJPG)
    {
        filled = mjpeg_decoder_decode(context->mjpeg_decoder, source->packet, source->packet_size, frame);
    }
    else
    {
        const CaptureFrame* planes = &source->planes;
        filled = capture_frame_reserve(frame, planes->width, planes->height, planes->chroma_width, planes->chroma_height);
        if (filled)
        {
            SDL_memcpy(frame->luma_plane, planes->luma_plane, (size_t)planes->width * (size_t)planes->height);
            SDL_memcpy(frame->chroma_plane, planes->chroma_plane,
                       (size_t)planes->chroma_width * (size_t)planes->chroma_height * 2);
            frame->reported_range = COLOR_RANGE_UNKNOWN;
            frame->reported_matrix = COLOR_MATRIX_UNKNOWN;
        }
    }
    if (!filled)
    {
        return true;
    }
    frame->device_timestamp_ns = now_ns;
    frame->acquired_ticks_ns = now_ns;
    frame->ready_ticks_ns = SDL_GetTicksNS();
    frame->sequence = ++context->next_sequence;
    capture_frame_pool_publish(&context->pool);
    capture_post_event(context, CAPTURE_EVENT_FRAME_READY);
    return true;
}

static int SDLCALL capture_thread_main(void* user_data)
{
    CaptureContext* context = (CaptureContext*)user_data;
    LOG_INFO(LOG_CHANNEL_CAPTURE, "Capture thread started");
    for (;;)
    {
        const int command = SDL_GetAtomicInt(&context->command);
        if (command == CAPTURE_COMMAND_QUIT)
        {
            break;
        }
        if (command == CAPTURE_COMMAND_OPEN)
        {
            const CaptureRequest request = context->pending_request;
            SDL_CompareAndSwapAtomicInt(&context->command, CAPTURE_COMMAND_OPEN, CAPTURE_COMMAND_NONE);
            capture_close_device(context);
            capture_post_event(context, capture_open_device(context, &request) ? CAPTURE_EVENT_OPENED : CAPTURE_EVENT_OPEN_FAILED);
            continue;
        }
        if (command == CAPTURE_COMMAND_CLOSE)
        {
            SDL_CompareAndSwapAtomicInt(&context->command, CAPTURE_COMMAND_CLOSE, CAPTURE_COMMAND_NONE);
            capture_close_device(context);
            capture_post_event(context, CAPTURE_EVENT_CLOSED);
            continue;
        }

        if (context->is_still_source_open)
        {
            if (!capture_poll_still_frame(context))
            {
                SDL_DelayPrecise(SDL_US_TO_NS(500));
            }
            continue;
        }
        if (context->camera == NULL)
        {
            SDL_Delay(10);
            continue;
        }
        if (SDL_GetCameraPermissionState(context->camera) == SDL_CAMERA_PERMISSION_STATE_DENIED)
        {
            LOG_ERROR(LOG_CHANNEL_CAPTURE, "Camera permission denied");
            capture_close_device(context);
            capture_post_event(context, CAPTURE_EVENT_DEVICE_LOST);
            continue;
        }
        if (!capture_poll_frame(context))
        {
            // Ceiling: SDL3 camera has no blocking wait, so polling adds up to 0.5 ms before a frame is
            // picked up. Upgrade: a platform capture backend with an event-driven frame callback.
            SDL_DelayPrecise(SDL_US_TO_NS(500));
        }
    }
    capture_close_device(context);
    LOG_INFO(LOG_CHANNEL_CAPTURE, "Capture thread stopped");
    return 0;
}

// Main thread API

bool capture_start(CaptureContext* context, Uint32 wake_event_type, const CaptureStillSource* still_source)
{
    SDL_zerop(context);
    context->wake_event_type = wake_event_type;
    context->still_source = still_source;
    capture_frame_pool_init(&context->pool);
    SDL_SetAtomicInt(&context->command, CAPTURE_COMMAND_NONE);
    context->thread = SDL_CreateThread(capture_thread_main, "capture", context);
    if (context->thread == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_CAPTURE, "SDL_CreateThread failed: %s", SDL_GetError());
        capture_frame_pool_free(&context->pool);
        return false;
    }
    return true;
}

void capture_stop(CaptureContext* context)
{
    if (context->thread != NULL)
    {
        SDL_SetAtomicInt(&context->command, CAPTURE_COMMAND_QUIT);
        SDL_WaitThread(context->thread, NULL);
        context->thread = NULL;
    }
    capture_frame_pool_free(&context->pool);
}

bool capture_request_open(CaptureContext* context, SDL_CameraID camera_id, const SDL_CameraSpec* spec)
{
    if (SDL_GetAtomicInt(&context->command) != CAPTURE_COMMAND_NONE)
    {
        return false;
    }
    context->pending_request.camera_id = camera_id;
    context->pending_request.spec = *spec;
    SDL_SetAtomicInt(&context->command, CAPTURE_COMMAND_OPEN);
    return true;
}

bool capture_request_close(CaptureContext* context)
{
    return SDL_CompareAndSwapAtomicInt(&context->command, CAPTURE_COMMAND_NONE, CAPTURE_COMMAND_CLOSE);
}

CaptureFrame* capture_take_latest_frame(CaptureContext* context)
{
    return capture_frame_pool_take_latest(&context->pool);
}
