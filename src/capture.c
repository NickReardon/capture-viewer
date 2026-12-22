// flock and O_CLOEXEC for the device claims are BSD and POSIX 2008, hidden under -std=c17.
#if !defined(_WIN32) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE // NOLINT(bugprone-reserved-identifier): a feature test macro, meant to be defined.
#endif

#include "capture.h"

#include "log.h"
#include "profile.h"

#include <SDL3/SDL.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <avrt.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>
#endif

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
    atomic_store(&pool->shared_slot, 1);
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
    const int previous_shared = atomic_exchange(&pool->shared_slot, pool->capture_slot | CAPTURE_FRAME_POOL_FRESH_BIT);
    pool->capture_slot = previous_shared & CAPTURE_FRAME_POOL_INDEX_MASK;
}

void capture_frame_pool_discard(CaptureFramePool* pool)
{
    atomic_fetch_and(&pool->shared_slot, CAPTURE_FRAME_POOL_INDEX_MASK);
}

CaptureFrame* capture_frame_pool_take_latest(CaptureFramePool* pool)
{
    if ((atomic_load(&pool->shared_slot) & CAPTURE_FRAME_POOL_FRESH_BIT) == 0)
    {
        return NULL;
    }
    // The capture thread may clear the fresh bit between the load and the swap (a discard on close). The
    // swap still trades whole slots, so the main thread then holds a frame from before the close, which
    // it takes before the close's status event and so never mistakes for a frame of the next open.
    const int previous_shared = atomic_exchange(&pool->shared_slot, pool->main_slot);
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

bool capture_frame_rates_equal(const SDL_CameraSpec* left, const SDL_CameraSpec* right)
{
    return (Sint64)left->framerate_numerator * right->framerate_denominator ==
           (Sint64)right->framerate_numerator * left->framerate_denominator;
}

bool capture_is_mode_likely_decoded(const SDL_CameraSpec* specs, int spec_count, int spec_index)
{
    // Ceiling: a heuristic over the advertised list, so a native NV12 card that also offers MJPEG at the
    // same mode and no packed raw mode at that rate is misranked. Upgrade: a platform query of native
    // media types (Media Foundation native types, DirectShow pins), ADR 0007.
    const SDL_CameraSpec* candidate = &specs[spec_index];
    if (candidate->format != SDL_PIXELFORMAT_NV12)
    {
        return false;
    }
    const float candidate_rate = capture_spec_frame_rate(candidate);
    bool has_mjpeg_twin = false;
    for (int other_index = 0; other_index < spec_count; ++other_index)
    {
        const SDL_CameraSpec* other = &specs[other_index];
        if (other->width != candidate->width || other->height != candidate->height)
        {
            continue;
        }
        const float other_rate = capture_spec_frame_rate(other);
        if ((other->format == SDL_PIXELFORMAT_YUY2 || other->format == SDL_PIXELFORMAT_UYVY) &&
            other_rate + CAPTURE_FRAME_RATE_TOLERANCE >= candidate_rate)
        {
            return false; // A packed raw mode reaches this rate, so the device sends raw video here.
        }
        if (other->format == SDL_PIXELFORMAT_MJPG && capture_frame_rates_equal(other, candidate))
        {
            has_mjpeg_twin = true;
        }
    }
    return has_mjpeg_twin;
}

// Uncompressed for ranking: a raw format that the OS did not likely decode from MJPEG.
static bool capture_mode_ranks_uncompressed(const SDL_CameraSpec* specs, int spec_count, int spec_index,
                                            bool os_may_decode_mjpeg)
{
    return capture_is_format_uncompressed(specs[spec_index].format) &&
           !(os_may_decode_mjpeg && capture_is_mode_likely_decoded(specs, spec_count, spec_index));
}

// Lower is better. NV12 needs no CPU repack, so it wins ties against packed 4:2:2. Likely decoded NV12
// ranks below MJPEG, because our FFmpeg path keeps the JPEG color metadata and avoids a second copy.
static int capture_format_preference_rank(SDL_PixelFormat format, bool is_likely_decoded)
{
    switch (format)
    {
    case SDL_PIXELFORMAT_NV12:
        return is_likely_decoded ? 4 : 0;
    case SDL_PIXELFORMAT_YUY2:
        return 1;
    case SDL_PIXELFORMAT_UYVY:
        return 2;
    default:
        return 3;
    }
}

int capture_select_preferred_mode(const SDL_CameraSpec* specs, int spec_count, float display_refresh_hz,
                                  bool os_may_decode_mjpeg, const bool* excluded)
{
    const float target_frame_rate = 60.0f;
    const float display_limit = (display_refresh_hz > 0.0f ? display_refresh_hz : 60.0f) + CAPTURE_FRAME_RATE_TOLERANCE;

    // 1. Uncompressed over compressed: compressed only when no uncompressed mode reaches 60 fps. Excluded
    // modes still count here, so demoting an uncompressed mode does not open the door to MJPEG at once.
    bool has_uncompressed_at_target = false;
    for (int spec_index = 0; spec_index < spec_count; ++spec_index)
    {
        if (capture_mode_ranks_uncompressed(specs, spec_count, spec_index, os_may_decode_mjpeg) &&
            capture_spec_frame_rate(&specs[spec_index]) + CAPTURE_FRAME_RATE_TOLERANCE >= target_frame_rate)
        {
            has_uncompressed_at_target = true;
            break;
        }
    }

    int best_index = -1;
    bool best_uncompressed = false;
    bool best_decoded = false;
    for (int spec_index = 0; spec_index < spec_count; ++spec_index)
    {
        const SDL_CameraSpec* candidate = &specs[spec_index];
        if (!capture_is_format_supported(candidate->format) || (excluded != NULL && excluded[spec_index]))
        {
            continue;
        }
        const bool candidate_uncompressed = capture_mode_ranks_uncompressed(specs, spec_count, spec_index, os_may_decode_mjpeg);
        const bool candidate_decoded = os_may_decode_mjpeg && capture_is_mode_likely_decoded(specs, spec_count, spec_index);
        if (best_index < 0)
        {
            best_index = spec_index;
            best_uncompressed = candidate_uncompressed;
            best_decoded = candidate_decoded;
            continue;
        }

        const SDL_CameraSpec* best = &specs[best_index];
        int verdict = 0; // Positive when the candidate wins.

        if (has_uncompressed_at_target && candidate_uncompressed != best_uncompressed)
        {
            verdict = candidate_uncompressed ? 1 : -1;
        }

        // 2. Frame rate up to the display refresh. A mode above the display limit only wins when
        // every mode is above it, and then the slowest one does.
        const float candidate_rate = capture_spec_frame_rate(candidate);
        const float best_rate = capture_spec_frame_rate(best);
        const bool candidate_within_display = candidate_rate <= display_limit;
        const bool best_within_display = best_rate <= display_limit;
        if (verdict == 0 && candidate_within_display != best_within_display)
        {
            verdict = candidate_within_display ? 1 : -1;
        }
        if (verdict == 0 && SDL_fabsf(candidate_rate - best_rate) > CAPTURE_FRAME_RATE_TOLERANCE)
        {
            const bool candidate_faster = candidate_rate > best_rate;
            verdict = candidate_within_display == candidate_faster ? 1 : -1;
        }

        // 3. Highest resolution.
        // Ceiling: no source-native cap, the device does not report the source signal through SDL.
        // Upgrade: quirks file entries per device (ADR 0007).
        const Sint64 candidate_pixels = (Sint64)candidate->width * candidate->height;
        const Sint64 best_pixels = (Sint64)best->width * best->height;
        if (verdict == 0 && candidate_pixels != best_pixels)
        {
            verdict = candidate_pixels > best_pixels ? 1 : -1;
        }

        if (verdict == 0 && capture_format_preference_rank(candidate->format, candidate_decoded) <
                                capture_format_preference_rank(best->format, best_decoded))
        {
            verdict = 1;
        }

        if (verdict > 0)
        {
            best_index = spec_index;
            best_uncompressed = candidate_uncompressed;
            best_decoded = candidate_decoded;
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

// CPU sampling and range detection (ADR 0008)

CaptureSample capture_frame_sample(const CaptureFrame* frame, int x, int y)
{
    CaptureSample sample;
    SDL_zero(sample);
    if (frame->width <= 0 || frame->height <= 0 || frame->chroma_width <= 0 || frame->chroma_height <= 0)
    {
        return sample;
    }
    x = SDL_clamp(x, 0, frame->width - 1);
    y = SDL_clamp(y, 0, frame->height - 1);
    const int chroma_x = (int)((Sint64)x * frame->chroma_width / frame->width);
    const int chroma_y = (int)((Sint64)y * frame->chroma_height / frame->height);
    const Uint8* chroma = frame->chroma_plane + ((size_t)chroma_y * (size_t)frame->chroma_width + (size_t)chroma_x) * 2;
    sample.luma = frame->luma_plane[(size_t)y * (size_t)frame->width + (size_t)x];
    sample.blue_difference = chroma[0];
    sample.red_difference = chroma[1];
    return sample;
}

// JPEG quantization tables

// Zigzag position to natural (row-major) position: DQT segments store their steps in zigzag order.
static const Uint8 capture_jpeg_zigzag_to_natural[CAPTURE_JPEG_BLOCK_COEFFICIENTS] = {
    0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
    41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
    30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

#define CAPTURE_JPEG_TABLE_SLOTS 4

bool capture_parse_jpeg_quantization(const Uint8* data, size_t size, Uint16 out_luma[CAPTURE_JPEG_BLOCK_COEFFICIENTS],
                                     Uint16 out_chroma[CAPTURE_JPEG_BLOCK_COEFFICIENTS])
{
    Uint16 tables[CAPTURE_JPEG_TABLE_SLOTS][CAPTURE_JPEG_BLOCK_COEFFICIENTS];
    bool is_defined[CAPTURE_JPEG_TABLE_SLOTS] = {false, false, false, false};
    int luma_slot = -1;
    int chroma_slot = -1;

    if (size < 4 || data[0] != 0xFF || data[1] != 0xD8)
    {
        return false;
    }
    size_t position = 2;
    while (position + 4 <= size)
    {
        if (data[position] != 0xFF)
        {
            return false;
        }
        const Uint8 marker = data[position + 1];
        if (marker == 0xFF)
        {
            ++position; // Fill byte before a marker.
            continue;
        }
        if (marker == 0xD8 || (marker >= 0xD0 && marker <= 0xD7) || marker == 0x01)
        {
            position += 2; // Markers without a length.
            continue;
        }
        if (marker == 0xDA || marker == 0xD9)
        {
            break; // Start of scan or end of image: every table and frame header comes before.
        }
        const size_t segment_length = ((size_t)data[position + 2] << 8) | data[position + 3];
        const size_t segment_end = position + 2 + segment_length;
        if (segment_length < 2 || segment_end > size)
        {
            return false;
        }
        size_t cursor = position + 4;
        if (marker == 0xDB)
        {
            while (cursor < segment_end)
            {
                const int precision = data[cursor] >> 4; // 0 = 8-bit steps, 1 = 16-bit steps.
                const int slot = data[cursor] & 0x0F;
                const size_t table_bytes = precision == 0 ? 64u : 128u;
                if (precision > 1 || slot >= CAPTURE_JPEG_TABLE_SLOTS || cursor + 1 + table_bytes > segment_end)
                {
                    return false;
                }
                for (int index = 0; index < CAPTURE_JPEG_BLOCK_COEFFICIENTS; ++index)
                {
                    const Uint8* step = data + cursor + 1 + (precision == 0 ? index : index * 2);
                    tables[slot][capture_jpeg_zigzag_to_natural[index]] =
                        precision == 0 ? (Uint16)step[0] : (Uint16)((step[0] << 8) | step[1]);
                }
                is_defined[slot] = true;
                cursor += 1 + table_bytes;
            }
        }
        else if (marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC)
        {
            // Frame header: precision, height, width, component count, then 3 bytes per component with
            // its table slot last.
            if (segment_length < 8)
            {
                return false;
            }
            const int component_count = data[position + 9];
            if (component_count < 1 || segment_length < 8 + (size_t)component_count * 3)
            {
                return false;
            }
            luma_slot = data[position + 12] & 0x0F;
            chroma_slot = component_count > 1 ? data[position + 15] & 0x0F : luma_slot;
        }
        position = segment_end;
    }

    if (luma_slot < 0 || luma_slot >= CAPTURE_JPEG_TABLE_SLOTS || chroma_slot >= CAPTURE_JPEG_TABLE_SLOTS ||
        !is_defined[luma_slot] || !is_defined[chroma_slot])
    {
        return false;
    }
    SDL_memcpy(out_luma, tables[luma_slot], sizeof(tables[luma_slot]));
    SDL_memcpy(out_chroma, tables[chroma_slot], sizeof(tables[chroma_slot]));
    return true;
}

void capture_default_jpeg_quantization(Uint16 out_luma[CAPTURE_JPEG_BLOCK_COEFFICIENTS],
                                       Uint16 out_chroma[CAPTURE_JPEG_BLOCK_COEFFICIENTS])
{
    // ITU-T T.81 Annex K example tables, natural order.
    static const Uint8 example_luma[CAPTURE_JPEG_BLOCK_COEFFICIENTS] = {
        16, 11, 10, 16, 24,  40,  51,  61,  12, 12, 14, 19, 26,  58,  60,  55,  14, 13, 16, 24, 40, 57,
        69, 56, 14, 17, 22,  29,  51,  87,  80, 62, 18, 22, 37,  56,  68,  109, 103, 77, 24, 35, 55, 64,
        81, 104, 113, 92, 49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99};
    static const Uint8 example_chroma[CAPTURE_JPEG_BLOCK_COEFFICIENTS] = {
        17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99,
        99, 99, 47, 66, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
        99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99};
    // IJG quality scaling: quality 75 is 50 percent of the example steps, rounded, at least 1.
    for (int index = 0; index < CAPTURE_JPEG_BLOCK_COEFFICIENTS; ++index)
    {
        out_luma[index] = (Uint16)SDL_max((example_luma[index] * 50 + 50) / 100, 1);
        out_chroma[index] = (Uint16)SDL_max((example_chroma[index] * 50 + 50) / 100, 1);
    }
}

// A 64x36 grid is 2304 reads per frame for 5 s, negligible next to the frame's upload. Dense enough that
// a small share of extreme pixels, such as a HUD's black outlines, still lands on several samples.
// Ceiling: only the first 5 s after a mode opens are sampled, so a source that shows no deep black or
// bright white in that window is not switched. Upgrade: rerun on scene changes, or a longer window.
#define RANGE_GRID_COLUMNS 64
#define RANGE_GRID_ROWS 36
// Clearly outside limited range: 8 levels past 16 and 235, beyond codec noise around limited black and white.
#define RANGE_FULL_BLACK_MAXIMUM 7
#define RANGE_FULL_WHITE_MINIMUM 248
// A frame is evidence when at least 0.3% of its samples (7 of 2304) are outside. Limited range video
// has no values that far out, so a few samples are enough. Measured on the ShadowCast (YUY2, Windows):
// full range game content reached 0-255 with only 0.6-1.0% of samples outside, below an earlier 1% bar.
// A flat frame, such as a black no-signal screen, is never evidence: its level says nothing about how the
// device encodes black.
#define RANGE_EVIDENCE_SAMPLE_PERMILLE 3
#define RANGE_FLAT_FRAME_SPREAD 16
#define RANGE_EVIDENCE_FRAMES_NEEDED 10

void capture_range_detector_reset(CaptureRangeDetector* detector)
{
    SDL_zerop(detector);
    detector->darkest_luma = 255;
}

static void capture_range_detector_log_verdict(const CaptureRangeDetector* detector, const char* verdict)
{
    LOG_INFO(LOG_CHANNEL_DIAGNOSTICS,
             "Range detection %s: %d frames sampled (%d flat), %d of %d evidence frames needed, luma %d-%d, "
             "%d frames with any sample outside, peak %d.%d%% of samples at or below %d or at or above %d "
             "(evidence needs %d.%d%%)",
             verdict, detector->sampled_frame_count, detector->flat_frame_count, detector->evidence_frame_count,
             RANGE_EVIDENCE_FRAMES_NEEDED, detector->sampled_frame_count > 0 ? detector->darkest_luma : 0,
             detector->brightest_luma, detector->outside_frame_count, detector->peak_outside_permille / 10,
             detector->peak_outside_permille % 10, RANGE_FULL_BLACK_MAXIMUM, RANGE_FULL_WHITE_MINIMUM,
             RANGE_EVIDENCE_SAMPLE_PERMILLE / 10, RANGE_EVIDENCE_SAMPLE_PERMILLE % 10);
}

bool capture_range_detector_add_frame(CaptureRangeDetector* detector, const CaptureFrame* frame, Uint64 now_ns)
{
    if (detector->is_finished)
    {
        return false;
    }
    if (detector->first_frame_ns == 0)
    {
        detector->first_frame_ns = now_ns;
    }
    if (now_ns - detector->first_frame_ns > CAPTURE_RANGE_DETECTION_NS)
    {
        detector->is_finished = true;
        capture_range_detector_log_verdict(detector, "finished, range stays limited");
        return false;
    }

    int outside_count = 0;
    int darkest = 255;
    int brightest = 0;
    for (int row = 0; row < RANGE_GRID_ROWS; ++row)
    {
        // Cell centers, so the grid never sits on the frame's edge rows, which some devices pad.
        const int y = (int)(((Sint64)row * 2 + 1) * frame->height / ((Sint64)RANGE_GRID_ROWS * 2));
        for (int column = 0; column < RANGE_GRID_COLUMNS; ++column)
        {
            const int x = (int)(((Sint64)column * 2 + 1) * frame->width / ((Sint64)RANGE_GRID_COLUMNS * 2));
            const int luma = capture_frame_sample(frame, x, y).luma;
            darkest = SDL_min(darkest, luma);
            brightest = SDL_max(brightest, luma);
            if (luma <= RANGE_FULL_BLACK_MAXIMUM || luma >= RANGE_FULL_WHITE_MINIMUM)
            {
                ++outside_count;
            }
        }
    }
    const int sample_count = RANGE_GRID_COLUMNS * RANGE_GRID_ROWS;
    ++detector->sampled_frame_count;
    detector->darkest_luma = SDL_min(detector->darkest_luma, darkest);
    detector->brightest_luma = SDL_max(detector->brightest_luma, brightest);
    if (brightest - darkest < RANGE_FLAT_FRAME_SPREAD)
    {
        ++detector->flat_frame_count;
        return false;
    }
    detector->peak_outside_permille = SDL_max(detector->peak_outside_permille, outside_count * 1000 / sample_count);
    if (outside_count > 0)
    {
        ++detector->outside_frame_count;
    }
    if (outside_count * 1000 < sample_count * RANGE_EVIDENCE_SAMPLE_PERMILLE)
    {
        return false;
    }
    ++detector->evidence_frame_count;
    if (detector->evidence_frame_count < RANGE_EVIDENCE_FRAMES_NEEDED)
    {
        return false;
    }
    detector->is_finished = true;
    detector->found_full_range = true;
    capture_range_detector_log_verdict(detector, "found full range");
    return true;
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
    frame->compression = CAPTURE_COMPRESSION_JPEG;
    if (!capture_parse_jpeg_quantization(data, size, frame->luma_quantization, frame->chroma_quantization))
    {
        frame->compression = CAPTURE_COMPRESSION_JPEG_ASSUMED;
        capture_default_jpeg_quantization(frame->luma_quantization, frame->chroma_quantization);
    }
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

// Replay source

bool capture_replay_source_is_container(const CaptureReplaySource* source)
{
    return source->video_chunk_count > 0;
}

Uint64 capture_replay_frame_time_ns(const SDL_CameraSpec* spec, int frame_index)
{
    // Exact per frame, so 59.94 fps does not drift the way an accumulated rounded period would.
    return (Uint64)frame_index * (Uint64)spec->framerate_denominator * SDL_NS_PER_SECOND / (Uint64)spec->framerate_numerator;
}

static bool capture_replay_append_chunk(CaptureReplayChunk** chunks, int* count, Sint64 offset, Uint32 size)
{
    // Capacity is 64, then doubles each time the count reaches a power of two.
    const bool is_full = *count == 0 || (*count >= 64 && (*count & (*count - 1)) == 0);
    if (is_full)
    {
        const int capacity = *count == 0 ? 64 : *count * 2;
        CaptureReplayChunk* grown = (CaptureReplayChunk*)SDL_realloc(*chunks, (size_t)capacity * sizeof(CaptureReplayChunk));
        if (grown == NULL)
        {
            return false;
        }
        *chunks = grown;
    }
    (*chunks)[*count].offset = offset;
    (*chunks)[*count].size = size;
    ++*count;
    return true;
}

// AVI parsing state, load time only.
typedef struct AviStreams
{
    int stream_count;
    int video_stream;
    int audio_stream;
} AviStreams;

static bool avi_read_fourcc(SDL_IOStream* file, Uint32* out_fourcc)
{
    return SDL_ReadU32LE(file, out_fourcc);
}

static bool avi_read_bytes(SDL_IOStream* file, Uint32 size, Uint8* buffer, size_t buffer_size)
{
    // Reads min(size, buffer_size) bytes and skips the rest of the chunk, including the pad byte.
    const size_t read_size = SDL_min((size_t)size, buffer_size);
    SDL_memset(buffer, 0, buffer_size);
    if (SDL_ReadIO(file, buffer, read_size) != read_size)
    {
        return false;
    }
    const Sint64 remaining = (Sint64)size - (Sint64)read_size + (Sint64)(size & 1);
    return remaining == 0 || SDL_SeekIO(file, remaining, SDL_IO_SEEK_CUR) >= 0;
}

static Uint32 avi_u32(const Uint8* bytes)
{
    return (Uint32)bytes[0] | ((Uint32)bytes[1] << 8) | ((Uint32)bytes[2] << 16) | ((Uint32)bytes[3] << 24);
}

static Uint16 avi_u16(const Uint8* bytes)
{
    return (Uint16)(bytes[0] | (bytes[1] << 8));
}

static bool avi_parse_video_format(const Uint8* header, const Uint8* format, CaptureReplaySource* source)
{
    const Uint32 scale = avi_u32(header + 20);
    const Uint32 rate = avi_u32(header + 24);
    const Sint32 width = (Sint32)avi_u32(format + 4);
    const Sint32 height = (Sint32)avi_u32(format + 8);
    const Uint32 compression = avi_u32(format + 16);
    switch (compression)
    {
    case SDL_FOURCC('N', 'V', '1', '2'):
        source->spec.format = SDL_PIXELFORMAT_NV12;
        break;
    case SDL_FOURCC('Y', 'U', 'Y', '2'):
        source->spec.format = SDL_PIXELFORMAT_YUY2;
        break;
    case SDL_FOURCC('U', 'Y', 'V', 'Y'):
        source->spec.format = SDL_PIXELFORMAT_UYVY;
        break;
    case SDL_FOURCC('M', 'J', 'P', 'G'):
        source->spec.format = SDL_PIXELFORMAT_MJPG;
        break;
    default:
        LOG_ERROR(LOG_CHANNEL_CAPTURE, "%s: video format '%c%c%c%c' is not NV12, YUY2, UYVY or MJPG", source->name,
                  (char)(compression & 0xFF), (char)((compression >> 8) & 0xFF), (char)((compression >> 16) & 0xFF),
                  (char)(compression >> 24));
        return false;
    }
    // A negative height marks top-down rows. YUV rows are always top-down, so only the size matters.
    const Sint32 absolute_height = height < 0 ? -height : height;
    if (width <= 0 || width > 16384 || absolute_height <= 0 || absolute_height > 16384 || scale == 0 || rate == 0 ||
        rate / scale > 1000 || rate > (Uint32)SDL_MAX_SINT32 || scale > (Uint32)SDL_MAX_SINT32)
    {
        LOG_ERROR(LOG_CHANNEL_CAPTURE, "%s: implausible video header %dx%d at %u/%u fps", source->name, (int)width,
                  (int)absolute_height, (unsigned)rate, (unsigned)scale);
        return false;
    }
    source->spec.width = (int)width;
    source->spec.height = (int)absolute_height;
    source->spec.framerate_numerator = (int)rate;
    source->spec.framerate_denominator = (int)scale;
    return true;
}

static bool avi_parse_audio_format(const Uint8* format, CaptureReplaySource* source)
{
    Uint16 format_tag = avi_u16(format);
    const Uint16 channel_count = avi_u16(format + 2);
    const Uint32 sample_rate = avi_u32(format + 4);
    const Uint16 bits_per_sample = avi_u16(format + 14);
    if (format_tag == 0xFFFE)
    {
        // WAVE_FORMAT_EXTENSIBLE: the real tag opens the SubFormat GUID.
        format_tag = avi_u16(format + 24);
    }
    SDL_AudioFormat audio_format = SDL_AUDIO_UNKNOWN;
    if (format_tag == 1 && bits_per_sample == 8)
    {
        audio_format = SDL_AUDIO_U8;
    }
    else if (format_tag == 1 && bits_per_sample == 16)
    {
        audio_format = SDL_AUDIO_S16LE;
    }
    else if (format_tag == 1 && bits_per_sample == 32)
    {
        audio_format = SDL_AUDIO_S32LE;
    }
    else if (format_tag == 3 && bits_per_sample == 32)
    {
        audio_format = SDL_AUDIO_F32LE;
    }
    if (audio_format == SDL_AUDIO_UNKNOWN || channel_count == 0 || channel_count > 8 || sample_rate < 8000 ||
        sample_rate > 384000)
    {
        // Video still plays. Audio is optional for a replay.
        LOG_WARNING(LOG_CHANNEL_AUDIO, "%s: audio format tag %u, %u bits, %u channels, %u Hz is not supported, playing without audio",
                    source->name, (unsigned)format_tag, (unsigned)bits_per_sample, (unsigned)channel_count,
                    (unsigned)sample_rate);
        return false;
    }
    source->audio_spec.format = audio_format;
    source->audio_spec.channels = channel_count;
    source->audio_spec.freq = (int)sample_rate;
    return true;
}

static bool avi_parse_stream_list(SDL_IOStream* file, Sint64 list_end, CaptureReplaySource* source, AviStreams* streams)
{
    Uint8 header[56];
    Uint8 format[40];
    bool has_header = false;
    bool has_format = false;
    while (SDL_TellIO(file) + 8 <= list_end)
    {
        Uint32 chunk_id = 0;
        Uint32 chunk_size = 0;
        if (!avi_read_fourcc(file, &chunk_id) || !SDL_ReadU32LE(file, &chunk_size))
        {
            return false;
        }
        if (chunk_id == SDL_FOURCC('s', 't', 'r', 'h'))
        {
            has_header = avi_read_bytes(file, chunk_size, header, sizeof(header)) && chunk_size >= 28;
        }
        else if (chunk_id == SDL_FOURCC('s', 't', 'r', 'f'))
        {
            has_format = avi_read_bytes(file, chunk_size, format, sizeof(format)) && chunk_size >= 16;
        }
        else if (SDL_SeekIO(file, (Sint64)chunk_size + (chunk_size & 1), SDL_IO_SEEK_CUR) < 0)
        {
            return false;
        }
    }
    const int stream_index = streams->stream_count++;
    if (!has_header || !has_format)
    {
        return true;
    }
    const Uint32 stream_type = avi_u32(header);
    if (stream_type == SDL_FOURCC('v', 'i', 'd', 's') && streams->video_stream < 0)
    {
        if (!avi_parse_video_format(header, format, source))
        {
            return false;
        }
        streams->video_stream = stream_index;
    }
    else if (stream_type == SDL_FOURCC('a', 'u', 'd', 's') && streams->audio_stream < 0 &&
             avi_parse_audio_format(format, source))
    {
        streams->audio_stream = stream_index;
    }
    return true;
}

// Returns the stream number of a movi data chunk id such as '00dc', or -1.
static int avi_chunk_stream(Uint32 chunk_id)
{
    const int tens = (int)(chunk_id & 0xFF) - '0';
    const int ones = (int)((chunk_id >> 8) & 0xFF) - '0';
    if (tens < 0 || tens > 9 || ones < 0 || ones > 9)
    {
        return -1;
    }
    return tens * 10 + ones;
}

// Walks a movi list, and any 'rec ' lists inside it, recording where each frame and audio chunk lies.
static bool avi_index_movi(SDL_IOStream* file, Sint64 list_end, CaptureReplaySource* source, const AviStreams* streams)
{
    while (SDL_TellIO(file) + 8 <= list_end)
    {
        Uint32 chunk_id = 0;
        Uint32 chunk_size = 0;
        if (!avi_read_fourcc(file, &chunk_id) || !SDL_ReadU32LE(file, &chunk_size))
        {
            return false;
        }
        if (chunk_id == SDL_FOURCC('L', 'I', 'S', 'T'))
        {
            // Step into the list: its chunks follow its type, inside the same movi range.
            Uint32 list_type = 0;
            if (!avi_read_fourcc(file, &list_type))
            {
                return false;
            }
            continue;
        }
        const Sint64 data_offset = SDL_TellIO(file);
        const int stream = avi_chunk_stream(chunk_id);
        const Uint32 kind = chunk_id >> 16;
        if (stream == streams->video_stream && (kind == SDL_FOURCC('d', 'c', 0, 0) || kind == SDL_FOURCC('d', 'b', 0, 0)))
        {
            if (!capture_replay_append_chunk(&source->video_chunks, &source->video_chunk_count, data_offset, chunk_size))
            {
                return false;
            }
        }
        else if (stream == streams->audio_stream && kind == SDL_FOURCC('w', 'b', 0, 0) && chunk_size > 0)
        {
            if (!capture_replay_append_chunk(&source->audio_chunks, &source->audio_chunk_count, data_offset, chunk_size))
            {
                return false;
            }
            source->audio_byte_count += chunk_size;
        }
        if (SDL_SeekIO(file, data_offset + (Sint64)chunk_size + (chunk_size & 1), SDL_IO_SEEK_SET) < 0)
        {
            return false;
        }
    }
    return true;
}

// Reads the stream headers and indexes the movi data of every RIFF section (AVI, then OpenDML AVIX).
// Ceiling: scans the movi lists instead of reading idx1 or OpenDML indexes, about 1 ms per thousand
// chunks at load. Upgrade: read the OpenDML super index if multi-hour recordings load slowly.
static bool capture_replay_load_avi(SDL_IOStream* file, CaptureReplaySource* source)
{
    AviStreams streams = {0, -1, -1};
    const Sint64 file_size = SDL_GetIOSize(file);
    while (SDL_TellIO(file) + 12 <= file_size)
    {
        Uint32 riff_id = 0;
        Uint32 riff_size = 0;
        Uint32 riff_type = 0;
        if (!avi_read_fourcc(file, &riff_id) || !SDL_ReadU32LE(file, &riff_size) || !avi_read_fourcc(file, &riff_type))
        {
            break;
        }
        const Sint64 riff_end = SDL_min(SDL_TellIO(file) - 4 + (Sint64)riff_size, file_size);
        if (riff_id != SDL_FOURCC('R', 'I', 'F', 'F') ||
            (riff_type != SDL_FOURCC('A', 'V', 'I', ' ') && riff_type != SDL_FOURCC('A', 'V', 'I', 'X')))
        {
            break;
        }
        while (SDL_TellIO(file) + 8 <= riff_end)
        {
            Uint32 chunk_id = 0;
            Uint32 chunk_size = 0;
            if (!avi_read_fourcc(file, &chunk_id) || !SDL_ReadU32LE(file, &chunk_size))
            {
                return false;
            }
            const Sint64 chunk_end = SDL_min(SDL_TellIO(file) + (Sint64)chunk_size, riff_end);
            Uint32 list_type = 0;
            if (chunk_id == SDL_FOURCC('L', 'I', 'S', 'T') && avi_read_fourcc(file, &list_type))
            {
                if (list_type == SDL_FOURCC('h', 'd', 'r', 'l'))
                {
                    // hdrl holds avih, then one strl list per stream.
                    while (SDL_TellIO(file) + 12 <= chunk_end)
                    {
                        Uint32 inner_id = 0;
                        Uint32 inner_size = 0;
                        Uint32 inner_type = 0;
                        if (!avi_read_fourcc(file, &inner_id) || !SDL_ReadU32LE(file, &inner_size))
                        {
                            return false;
                        }
                        const Sint64 inner_end = SDL_TellIO(file) + (Sint64)inner_size + (inner_size & 1);
                        if (inner_id == SDL_FOURCC('L', 'I', 'S', 'T') && avi_read_fourcc(file, &inner_type) &&
                            inner_type == SDL_FOURCC('s', 't', 'r', 'l') &&
                            !avi_parse_stream_list(file, SDL_min(inner_end, chunk_end), source, &streams))
                        {
                            return false;
                        }
                        if (SDL_SeekIO(file, inner_end, SDL_IO_SEEK_SET) < 0)
                        {
                            return false;
                        }
                    }
                }
                else if (list_type == SDL_FOURCC('m', 'o', 'v', 'i'))
                {
                    if (streams.video_stream < 0)
                    {
                        LOG_ERROR(LOG_CHANNEL_CAPTURE, "%s: no supported video stream", source->name);
                        return false;
                    }
                    if (!avi_index_movi(file, chunk_end, source, &streams))
                    {
                        return false;
                    }
                }
            }
            if (SDL_SeekIO(file, chunk_end + (chunk_size & 1), SDL_IO_SEEK_SET) < 0)
            {
                return false;
            }
        }
        if (SDL_SeekIO(file, riff_end + (riff_size & 1), SDL_IO_SEEK_SET) < 0)
        {
            break;
        }
    }
    if (source->video_chunk_count == 0)
    {
        LOG_ERROR(LOG_CHANNEL_CAPTURE, "%s: no video frames found", source->name);
        return false;
    }
    if (streams.audio_stream < 0 || source->audio_byte_count == 0)
    {
        SDL_zero(source->audio_spec);
        SDL_free(source->audio_chunks);
        source->audio_chunks = NULL;
        source->audio_chunk_count = 0;
        source->audio_byte_count = 0;
    }
    return true;
}

// name points at the file name inside path.
static bool capture_replay_load_planes(const char* path, const char* name, CaptureReplaySource* source)
{
    const char* marker = SDL_strstr(name, "_luma_");
    int width = 0;
    int height = 0;
    if (marker == NULL || SDL_sscanf(marker + 6, "%dx%d", &width, &height) != 2 || width <= 0 || height <= 0 ||
        width > 16384 || height > 16384)
    {
        LOG_ERROR(LOG_CHANNEL_CAPTURE, "%s is not an AVI, not a JPEG and not named like a --dump-yuv luma plane "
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

static bool capture_replay_load_still(const char* path, const char* name, CaptureReplaySource* source)
{
    MjpegDecoder* decoder = NULL;
    size_t file_size = 0;
    Uint8* file_data = (Uint8*)SDL_LoadFile(path, &file_size);
    bool loaded = false;
    if (file_data == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_CAPTURE, "Reading %s failed: %s", path, SDL_GetError());
        goto cleanup;
    }
    if (file_size >= 3 && file_data[0] == 0xFF && file_data[1] == 0xD8 && file_data[2] == 0xFF)
    {
        // Decoded once here to learn the size and validate the file. The capture thread decodes it again per frame.
        decoder = mjpeg_decoder_create();
        if (decoder == NULL || !mjpeg_decoder_decode(decoder, file_data, file_size, &source->planes))
        {
            LOG_ERROR(LOG_CHANNEL_CAPTURE, "%s: MJPEG decode failed", source->name);
            goto cleanup;
        }
        source->spec.format = SDL_PIXELFORMAT_MJPG;
        source->packet = file_data;
        source->packet_size = file_size;
        file_data = NULL;
    }
    else if (!capture_replay_load_planes(path, name, source))
    {
        goto cleanup;
    }
    source->spec.width = source->planes.width;
    source->spec.height = source->planes.height;
    source->spec.framerate_numerator = CAPTURE_REPLAY_STILL_FRAME_RATE;
    source->spec.framerate_denominator = 1;
    loaded = true;

cleanup:
    mjpeg_decoder_destroy(decoder);
    SDL_free(file_data);
    return loaded;
}

bool capture_replay_source_load(const char* path, CaptureReplayEnd end_behavior, CaptureReplaySource* out_source)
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
    if (SDL_strlcpy(out_source->path, path, sizeof(out_source->path)) >= sizeof(out_source->path))
    {
        LOG_ERROR(LOG_CHANNEL_CAPTURE, "Replay path is too long: %s", path);
        return false;
    }
    out_source->end_behavior = end_behavior;

    SDL_IOStream* file = SDL_IOFromFile(path, "rb");
    if (file == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_CAPTURE, "Opening %s failed: %s", path, SDL_GetError());
        goto failed;
    }
    Uint8 signature[12];
    const bool is_avi = SDL_ReadIO(file, signature, sizeof(signature)) == sizeof(signature) &&
                        SDL_memcmp(signature, "RIFF", 4) == 0 && SDL_memcmp(signature + 8, "AVI ", 4) == 0;
    if (is_avi)
    {
        if (SDL_SeekIO(file, 0, SDL_IO_SEEK_SET) < 0 || !capture_replay_load_avi(file, out_source))
        {
            LOG_ERROR(LOG_CHANNEL_CAPTURE, "%s: reading the AVI failed", name);
            goto failed;
        }
        if (out_source->spec.format == SDL_PIXELFORMAT_MJPG && !capture_has_mjpeg_support())
        {
            LOG_ERROR(LOG_CHANNEL_DECODE, "%s: MJPEG replay needs FFmpeg, and this build has none", name);
            goto failed;
        }
        if (out_source->audio_spec.freq > 0)
        {
            // The audio module sets the output side when it takes this stream as its input.
            out_source->audio_stream = SDL_CreateAudioStream(&out_source->audio_spec, &out_source->audio_spec);
            if (out_source->audio_stream == NULL)
            {
                LOG_ERROR(LOG_CHANNEL_AUDIO, "SDL_CreateAudioStream failed: %s", SDL_GetError());
                goto failed;
            }
        }
    }
    SDL_CloseIO(file);
    file = NULL;
    if (!is_avi && !capture_replay_load_still(path, name, out_source))
    {
        goto failed;
    }

    char mode_description[96];
    capture_describe_mode(&out_source->spec, mode_description, sizeof(mode_description));
    if (is_avi)
    {
        LOG_INFO(LOG_CHANNEL_CAPTURE, "Replay %s: %s, %d frames (%.2f s), audio %s%d Hz %d channels, %s at the end",
                 name, mode_description, out_source->video_chunk_count,
                 (double)capture_replay_frame_time_ns(&out_source->spec, out_source->video_chunk_count) / 1.0e9,
                 out_source->audio_stream != NULL ? "" : "none ", out_source->audio_spec.freq, out_source->audio_spec.channels,
                 end_behavior == CAPTURE_REPLAY_END_LOOP ? "loop" : "device lost");
    }
    else
    {
        LOG_INFO(LOG_CHANNEL_CAPTURE, "Replay %s: one frame, %s, chroma %dx%d", name, mode_description,
                 out_source->planes.chroma_width, out_source->planes.chroma_height);
    }
    return true;

failed:
    if (file != NULL)
    {
        SDL_CloseIO(file);
    }
    capture_replay_source_free(out_source);
    return false;
}

void capture_replay_source_free(CaptureReplaySource* source)
{
    if (source->audio_stream != NULL)
    {
        SDL_DestroyAudioStream(source->audio_stream);
    }
    SDL_free(source->video_chunks);
    SDL_free(source->audio_chunks);
    SDL_free(source->packet);
    SDL_free(source->planes.luma_plane);
    SDL_free(source->planes.chroma_plane);
    SDL_zerop(source);
}

// Reopen policy (issue #9)

Uint64 capture_next_reopen_backoff_ns(Uint64 previous_backoff_ns)
{
    if (previous_backoff_ns == 0)
    {
        return CAPTURE_REOPEN_BACKOFF_FIRST_NS;
    }
    return SDL_min(previous_backoff_ns * 2, CAPTURE_REOPEN_BACKOFF_MAX_NS);
}

// Capture thread

static bool capture_command_compare_exchange(CaptureContext* context, int expected, int desired)
{
    return atomic_compare_exchange_strong(&context->command, &expected, desired);
}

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
    // A frame the main thread has not taken yet belongs to the closed device. Showing it after the close
    // would pass a stale picture off as live (issue #9).
    capture_frame_pool_discard(&context->pool);
    if (context->camera != NULL)
    {
        SDL_CloseCamera(context->camera);
        context->camera = NULL;
        LOG_INFO(LOG_CHANNEL_CAPTURE, "Camera closed");
    }
    if (context->is_replay_open)
    {
        context->is_replay_open = false;
        if (context->replay_file != NULL)
        {
            SDL_CloseIO(context->replay_file);
            context->replay_file = NULL;
        }
        LOG_INFO(LOG_CHANNEL_CAPTURE, "Replay closed");
    }
    SDL_free(context->replay_buffer);
    context->replay_buffer = NULL;
    context->replay_buffer_capacity = 0;
    mjpeg_decoder_destroy(context->mjpeg_decoder);
    context->mjpeg_decoder = NULL;
    SDL_zero(context->active_spec);
}

static void capture_replay_rewind(CaptureContext* context, Uint64 loop_start_ns)
{
    context->replay_loop_start_ns = loop_start_ns;
    context->replay_frame_index = 0;
    context->replay_audio_chunk_index = 0;
    context->replay_audio_chunk_offset = 0;
    context->replay_audio_bytes_delivered = 0;
}

static bool capture_open_device(CaptureContext* context, const CaptureRequest* request)
{
    const bool is_replay = request->camera_id == CAPTURE_REPLAY_SOURCE_ID;
    const CaptureReplaySource* replay = context->replay_source;
    if (is_replay && replay == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_CAPTURE, "Replay requested but no replay file was loaded");
        return false;
    }
    char mode_description[96];
    capture_describe_mode(&request->spec, mode_description, sizeof(mode_description));
    const char* camera_name = is_replay ? replay->name : SDL_GetCameraName(request->camera_id);
    LOG_INFO(LOG_CHANNEL_CAPTURE, "Opening camera %u (%s) as %s", (unsigned)request->camera_id,
             camera_name != NULL ? camera_name : "unnamed", mode_description);

    context->has_logged_empty_packet = false;
    if (request->spec.format == SDL_PIXELFORMAT_MJPG)
    {
        context->mjpeg_decoder = mjpeg_decoder_create();
        if (context->mjpeg_decoder == NULL)
        {
            goto failed;
        }
    }

    if (is_replay)
    {
        if (capture_replay_source_is_container(replay))
        {
            context->replay_file = SDL_IOFromFile(replay->path, "rb");
            if (context->replay_file == NULL)
            {
                LOG_ERROR(LOG_CHANNEL_CAPTURE, "Opening %s failed: %s", replay->path, SDL_GetError());
                goto failed;
            }
        }
        if (replay->audio_stream != NULL)
        {
            // Samples left from an earlier pass would play ahead of the new first frame.
            SDL_ClearAudioStream(replay->audio_stream);
        }
        context->is_replay_open = true;
        context->active_spec = request->spec;
        context->active_is_likely_decoded = false;
        capture_replay_rewind(context, SDL_GetTicksNS());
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
    context->active_is_likely_decoded = request->is_likely_decoded;
    LOG_INFO(LOG_CHANNEL_CAPTURE, "Camera opened with driver %s", SDL_GetCurrentCameraDriver());
    return true;

failed:
    capture_close_device(context);
    return false;
}

// Converts one frame in the active format into the pool's layout. For MJPEG, size is the packet size
// (SDL stores it in an MJPEG surface's pitch). For raw formats it is the row pitch.
static bool capture_fill_slot(CaptureContext* context, const Uint8* pixels, int pitch_or_size, int width, int height,
                              SDL_Colorspace colorspace, CaptureFrame* frame)
{
    const SDL_PixelFormat format = context->active_spec.format;
    switch (format)
    {
    case SDL_PIXELFORMAT_NV12:
        if (!capture_frame_reserve(frame, width, height, (width + 1) / 2, (height + 1) / 2))
        {
            return false;
        }
        capture_convert_nv12(frame, pixels, pitch_or_size, width, height);
        capture_color_from_colorspace(colorspace, frame);
        frame->compression = CAPTURE_COMPRESSION_NONE;
        if (context->active_is_likely_decoded)
        {
            frame->compression = CAPTURE_COMPRESSION_JPEG_ASSUMED;
            capture_default_jpeg_quantization(frame->luma_quantization, frame->chroma_quantization);
        }
        return true;
    case SDL_PIXELFORMAT_YUY2:
    case SDL_PIXELFORMAT_UYVY:
        if (!capture_frame_reserve(frame, width, height, (width + 1) / 2, height))
        {
            return false;
        }
        capture_convert_packed_422(frame, pixels, pitch_or_size, width, height, format == SDL_PIXELFORMAT_YUY2);
        capture_color_from_colorspace(colorspace, frame);
        frame->compression = CAPTURE_COMPRESSION_NONE;
        return true;
    case SDL_PIXELFORMAT_MJPG:
    {
        if (!capture_mjpeg_packet_has_scan(pixels, (size_t)pitch_or_size))
        {
            // Not an error: the device repeats its last frame. Counted so Auto sees the real frame rate.
            ++context->empty_packet_count;
            if (!context->has_logged_empty_packet)
            {
                context->has_logged_empty_packet = true;
                LOG_INFO(LOG_CHANNEL_DECODE, "Skipping empty MJPEG packets: the device sends fewer real frames than its mode's rate");
            }
            return false;
        }
        PROFILE_ZONE_BEGIN(decode_zone, "Decode MJPEG");
        const bool decoded = mjpeg_decoder_decode(context->mjpeg_decoder, pixels, (size_t)pitch_or_size, frame);
        PROFILE_ZONE_END(decode_zone);
        return decoded;
    }
    default:
        return false;
    }
}

static void capture_publish(CaptureContext* context, CaptureFrame* frame, Uint64 device_timestamp_ns, Uint64 acquired_ticks_ns)
{
    frame->device_timestamp_ns = device_timestamp_ns;
    frame->acquired_ticks_ns = acquired_ticks_ns;
    frame->ready_ticks_ns = SDL_GetTicksNS();
    frame->sequence = ++context->next_sequence;
    frame->empty_packet_total = context->empty_packet_count;
    capture_frame_pool_publish(&context->pool);
    capture_post_event(context, CAPTURE_EVENT_FRAME_READY);
    // A second frame cadence beside the main thread's presents, so delivery and display line up.
    PROFILE_FRAME_MARK_NAMED("Capture");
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
    PROFILE_ZONE_BEGIN(fill_zone, "Fill frame slot");
    CaptureFrame* frame = capture_frame_pool_capture_slot(&context->pool);
    const bool filled = capture_fill_slot(context, (const Uint8*)surface->pixels, surface->pitch, surface->w, surface->h,
                                          context->active_spec.colorspace, frame);
    SDL_ReleaseCameraFrame(context->camera, surface);
    PROFILE_ZONE_END(fill_zone);
    if (filled)
    {
        capture_publish(context, frame, device_timestamp_ns, acquired_ticks_ns);
    }
    return true;
}

bool capture_replay_raw_pitch(SDL_PixelFormat format, int width, int height, Uint32 frame_size, int* out_pitch)
{
    // Rows may be padded, so the pitch comes from the frame size. NV12's chroma rows follow the luma rows.
    const int row_count = format == SDL_PIXELFORMAT_NV12 ? height + (height + 1) / 2 : height;
    const int minimum_pitch = format == SDL_PIXELFORMAT_NV12 ? ((width + 1) / 2) * 2 : ((width + 1) / 2) * 4;
    if (row_count <= 0 || frame_size % (Uint32)row_count != 0 || frame_size / (Uint32)row_count < (Uint32)minimum_pitch ||
        frame_size / (Uint32)row_count > (Uint32)SDL_MAX_SINT32)
    {
        return false;
    }
    *out_pitch = (int)(frame_size / (Uint32)row_count);
    return true;
}

bool capture_mjpeg_packet_has_scan(const Uint8* data, size_t size)
{
    if (size < 4 || data[0] != 0xFF || data[1] != 0xD8)
    {
        return true; // No start-of-image marker, so the decoder reports it.
    }
    size_t offset = 2;
    while (offset + 1 < size)
    {
        if (data[offset] != 0xFF)
        {
            return true; // Malformed header, so the decoder reports it.
        }
        const Uint8 marker = data[offset + 1];
        if (marker == 0xFF)
        {
            ++offset; // Fill byte before a marker.
            continue;
        }
        if (marker == 0xDA)
        {
            return true; // Start of scan.
        }
        if (marker == 0xD9)
        {
            return false; // End of image before any scan.
        }
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7))
        {
            offset += 2; // Markers without a length field.
            continue;
        }
        if (offset + 3 >= size)
        {
            return true; // Headers cut short, so the decoder reports it.
        }
        const size_t segment_length = ((size_t)data[offset + 2] << 8) | (size_t)data[offset + 3];
        if (segment_length < 2)
        {
            return true;
        }
        offset += 2 + segment_length;
    }
    return true; // Headers cut short, so the decoder reports it.
}

static bool capture_replay_read(CaptureContext* context, const CaptureReplayChunk* chunk, Uint32 offset, Uint32 size)
{
    if ((size_t)size > context->replay_buffer_capacity)
    {
        Uint8* grown = (Uint8*)SDL_realloc(context->replay_buffer, size);
        if (grown == NULL)
        {
            return false;
        }
        context->replay_buffer = grown;
        context->replay_buffer_capacity = size;
    }
    return SDL_SeekIO(context->replay_file, chunk->offset + (Sint64)offset, SDL_IO_SEEK_SET) >= 0 &&
           SDL_ReadIO(context->replay_file, context->replay_buffer, size) == size;
}

static bool capture_replay_fill_frame(CaptureContext* context, int frame_index, CaptureFrame* frame)
{
    const CaptureReplaySource* replay = context->replay_source;
    if (!capture_replay_source_is_container(replay))
    {
        if (replay->spec.format == SDL_PIXELFORMAT_MJPG)
        {
            return capture_fill_slot(context, replay->packet, (int)replay->packet_size, replay->spec.width,
                                     replay->spec.height, SDL_COLORSPACE_UNKNOWN, frame);
        }
        const CaptureFrame* planes = &replay->planes;
        if (!capture_frame_reserve(frame, planes->width, planes->height, planes->chroma_width, planes->chroma_height))
        {
            return false;
        }
        SDL_memcpy(frame->luma_plane, planes->luma_plane, (size_t)planes->width * (size_t)planes->height);
        SDL_memcpy(frame->chroma_plane, planes->chroma_plane, (size_t)planes->chroma_width * (size_t)planes->chroma_height * 2);
        frame->reported_range = COLOR_RANGE_UNKNOWN;
        frame->reported_matrix = COLOR_MATRIX_UNKNOWN;
        frame->compression = CAPTURE_COMPRESSION_NONE;
        return true;
    }

    const CaptureReplayChunk* chunk = &replay->video_chunks[frame_index];
    if (chunk->size == 0)
    {
        // An empty chunk repeats the previous frame in AVI. A device would send nothing new.
        return false;
    }
    if (!capture_replay_read(context, chunk, 0, chunk->size))
    {
        LOG_WARNING(LOG_CHANNEL_CAPTURE, "Replay frame %d: read failed: %s", frame_index, SDL_GetError());
        return false;
    }
    int pitch_or_size = (int)chunk->size;
    if (replay->spec.format != SDL_PIXELFORMAT_MJPG &&
        !capture_replay_raw_pitch(replay->spec.format, replay->spec.width, replay->spec.height, chunk->size, &pitch_or_size))
    {
        LOG_WARNING(LOG_CHANNEL_CAPTURE, "Replay frame %d: %u bytes does not fit %dx%d", frame_index, (unsigned)chunk->size,
                    replay->spec.width, replay->spec.height);
        return false;
    }
    return capture_fill_slot(context, context->replay_buffer, pitch_or_size, replay->spec.width, replay->spec.height,
                             SDL_COLORSPACE_UNKNOWN, frame);
}

Uint64 capture_replay_audio_bytes_at(const CaptureReplaySource* source, Uint64 media_time_ns)
{
    const Uint64 sample_frames = media_time_ns * (Uint64)source->audio_spec.freq / SDL_NS_PER_SECOND;
    return SDL_min(sample_frames * (Uint64)SDL_AUDIO_FRAMESIZE(source->audio_spec), source->audio_byte_count);
}

// Puts the file's audio up to target_bytes into the replay audio stream, the way a capture card's
// audio interface delivers the samples that belong to each frame.
static void capture_replay_push_audio(CaptureContext* context, Uint64 target_bytes)
{
    const CaptureReplaySource* replay = context->replay_source;
    if (replay->audio_stream == NULL)
    {
        return;
    }
    const int frame_size = SDL_AUDIO_FRAMESIZE(replay->audio_spec);
    while (context->replay_audio_bytes_delivered < target_bytes && context->replay_audio_chunk_index < replay->audio_chunk_count)
    {
        const CaptureReplayChunk* chunk = &replay->audio_chunks[context->replay_audio_chunk_index];
        Uint32 size = chunk->size - context->replay_audio_chunk_offset;
        size = (Uint32)SDL_min((Uint64)size, target_bytes - context->replay_audio_bytes_delivered);
        size -= size % (Uint32)frame_size;
        if (size == 0)
        {
            break;
        }
        if (!capture_replay_read(context, chunk, context->replay_audio_chunk_offset, size) ||
            !SDL_PutAudioStreamData(replay->audio_stream, context->replay_buffer, (int)size))
        {
            LOG_WARNING(LOG_CHANNEL_AUDIO, "Replay audio read failed: %s", SDL_GetError());
            context->replay_audio_bytes_delivered = target_bytes;
            break;
        }
        context->replay_audio_bytes_delivered += size;
        context->replay_audio_chunk_offset += size;
        if (context->replay_audio_chunk_offset >= chunk->size)
        {
            ++context->replay_audio_chunk_index;
            context->replay_audio_chunk_offset = 0;
        }
    }
    // With no audio output bound, nothing drains the stream. Keep at most a second, as a device's
    // driver would drop unread input.
    const int queued_bytes = SDL_GetAudioStreamQueued(replay->audio_stream);
    if (queued_bytes > replay->audio_spec.freq * frame_size)
    {
        SDL_ClearAudioStream(replay->audio_stream);
    }
}

// A capture card's audio interface hands over samples in small packets, about 10 ms after the OS
// buffers them. Replay audio goes out at the same granularity, whatever the video frame rate.
#define CAPTURE_REPLAY_AUDIO_PACKET_NS SDL_MS_TO_NS(10)

// Delivers the replay frame that is due, if any, and the audio up to now. Returns false while no frame
// is due yet.
static bool capture_poll_replay_frame(CaptureContext* context)
{
    const CaptureReplaySource* replay = context->replay_source;
    const SDL_CameraSpec* spec = &replay->spec;
    const int frame_count = capture_replay_source_is_container(replay) ? replay->video_chunk_count : 1;
    const Uint64 now_ns = SDL_GetTicksNS();

    if (context->replay_frame_index >= frame_count)
    {
        // Every frame of this pass is out. The pass ends when the last frame's time is up.
        const Uint64 pass_end_ns = context->replay_loop_start_ns + capture_replay_frame_time_ns(spec, frame_count);
        if (now_ns < pass_end_ns)
        {
            const Uint64 media_time_ns = now_ns - context->replay_loop_start_ns;
            capture_replay_push_audio(context, capture_replay_audio_bytes_at(
                                                   replay, media_time_ns - media_time_ns % CAPTURE_REPLAY_AUDIO_PACKET_NS));
            return false;
        }
        capture_replay_push_audio(context, replay->audio_byte_count);
        if (replay->end_behavior == CAPTURE_REPLAY_END_DEVICE_LOST)
        {
            LOG_INFO(LOG_CHANNEL_CAPTURE, "Replay reached the end, reporting the device as lost");
            capture_close_device(context);
            capture_post_event(context, CAPTURE_EVENT_DEVICE_LOST);
            return true;
        }
        capture_replay_rewind(context, pass_end_ns);
    }

    Uint64 due_ns = context->replay_loop_start_ns + capture_replay_frame_time_ns(spec, context->replay_frame_index);
    if (now_ns >= due_ns && now_ns - due_ns > SDL_NS_PER_SECOND)
    {
        // Stalled for over a second (a debugger break, a suspended machine). Resume from here instead
        // of racing through the backlog.
        context->replay_loop_start_ns = now_ns - capture_replay_frame_time_ns(spec, context->replay_frame_index);
        due_ns = now_ns;
    }
    const Uint64 media_time_ns = now_ns >= context->replay_loop_start_ns ? now_ns - context->replay_loop_start_ns : 0;
    capture_replay_push_audio(
        context, capture_replay_audio_bytes_at(replay, media_time_ns - media_time_ns % CAPTURE_REPLAY_AUDIO_PACKET_NS));
    if (now_ns < due_ns)
    {
        return false;
    }
    // Behind by more than a frame: skip to the newest due frame, as a device drops what was not read.
    while (context->replay_frame_index + 1 < frame_count &&
           context->replay_loop_start_ns + capture_replay_frame_time_ns(spec, context->replay_frame_index + 1) <= now_ns)
    {
        ++context->replay_frame_index;
        due_ns = context->replay_loop_start_ns + capture_replay_frame_time_ns(spec, context->replay_frame_index);
    }

    PROFILE_ZONE_BEGIN(fill_zone, "Fill frame slot from replay");
    CaptureFrame* frame = capture_frame_pool_capture_slot(&context->pool);
    const bool filled = capture_replay_fill_frame(context, context->replay_frame_index, frame);
    PROFILE_ZONE_END(fill_zone);
    if (filled)
    {
        // The due time stands in for the device timestamp, as if the frame arrived exactly on schedule.
        capture_publish(context, frame, due_ns, now_ns);
    }
    ++context->replay_frame_index;
    return true;
}

// Unfocused full rate (Windows)

// Windows can slow an unfocused or occluded process (EcoQoS) and ignore its timer resolution while it is
// hidden. In windowed play the user alt-tabs often, so the whole process opts out: capture, present and
// audio all have to keep the device rate. Linux has no equivalent switch.
static void capture_opt_out_of_power_throttling(void)
{
#ifdef _WIN32
    PROCESS_POWER_THROTTLING_STATE throttling_state;
    SDL_zero(throttling_state);
    throttling_state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    throttling_state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
#ifdef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
    throttling_state.ControlMask |= PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
#endif
    // A set control bit with a clear state bit turns that kind of throttling off.
    throttling_state.StateMask = 0;
    if (!SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &throttling_state, sizeof(throttling_state)))
    {
        // Windows 10 before 21H2 rejects the timer resolution bit, so retry with execution speed alone.
        const DWORD first_error = GetLastError();
        throttling_state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
        if (!SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &throttling_state, sizeof(throttling_state)))
        {
            LOG_WARNING(LOG_CHANNEL_DEVICE, "Power throttling opt-out failed (error %lu, then %lu), an unfocused window may drop frames",
                        (unsigned long)first_error, (unsigned long)GetLastError());
            return;
        }
        LOG_INFO(LOG_CHANNEL_DEVICE, "Opted out of Windows power throttling (execution speed only, error %lu for timer resolution)",
                 (unsigned long)first_error);
        return;
    }
    LOG_INFO(LOG_CHANNEL_DEVICE, "Opted out of Windows power throttling (execution speed and timer resolution)");
#endif
}

#ifdef _WIN32
// MMCSS raises the capture thread into the multimedia scheduling class, so a busy foreground game does not
// starve it. SDL_SetCurrentThreadPriority only calls SetThreadPriority on Windows and does not register
// MMCSS, so this is not done twice. SDL already registers its WASAPI audio thread as "Pro Audio".
// Ceiling: SDL's own camera thread, which reads Media Foundation samples, stays at HIGH priority without
// MMCSS because only the thread itself can register. Upgrade: a Media Foundation backend whose reader
// callback thread registers.
static HANDLE capture_register_thread_with_mmcss(void)
{
    DWORD task_index = 0;
    HANDLE mmcss_handle = AvSetMmThreadCharacteristicsW(L"Capture", &task_index);
    if (mmcss_handle == NULL)
    {
        LOG_WARNING(LOG_CHANNEL_DEVICE, "MMCSS registration of the capture thread failed (error %lu), it runs at normal priority",
                    (unsigned long)GetLastError());
        return NULL;
    }
    LOG_INFO(LOG_CHANNEL_DEVICE, "Capture thread registered with MMCSS task \"Capture\" (task index %lu)", (unsigned long)task_index);
    return mmcss_handle;
}
#endif

static int SDLCALL capture_thread_main(void* user_data)
{
    CaptureContext* context = (CaptureContext*)user_data;
    LOG_INFO(LOG_CHANNEL_CAPTURE, "Capture thread started");
#ifdef _WIN32
    HANDLE mmcss_handle = capture_register_thread_with_mmcss();
#endif
    for (;;)
    {
        const int command = atomic_load(&context->command);
        if (command == CAPTURE_COMMAND_QUIT)
        {
            break;
        }
        if (command == CAPTURE_COMMAND_OPEN)
        {
            const CaptureRequest request = context->pending_request;
            capture_command_compare_exchange(context, CAPTURE_COMMAND_OPEN, CAPTURE_COMMAND_NONE);
            PROFILE_ZONE_BEGIN(open_zone, "Open device");
            capture_close_device(context);
            const bool opened = capture_open_device(context, &request);
            PROFILE_ZONE_END(open_zone);
            capture_post_event(context, opened ? CAPTURE_EVENT_OPENED : CAPTURE_EVENT_OPEN_FAILED);
            continue;
        }
        if (command == CAPTURE_COMMAND_CLOSE)
        {
            capture_command_compare_exchange(context, CAPTURE_COMMAND_CLOSE, CAPTURE_COMMAND_NONE);
            PROFILE_ZONE_BEGIN(close_zone, "Close device");
            capture_close_device(context);
            PROFILE_ZONE_END(close_zone);
            capture_post_event(context, CAPTURE_EVENT_CLOSED);
            continue;
        }

        if (context->is_replay_open)
        {
            if (!capture_poll_replay_frame(context))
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
#ifdef _WIN32
    if (mmcss_handle != NULL && !AvRevertMmThreadCharacteristics(mmcss_handle))
    {
        LOG_WARNING(LOG_CHANNEL_DEVICE, "MMCSS revert failed (error %lu)", (unsigned long)GetLastError());
    }
#endif
    LOG_INFO(LOG_CHANNEL_CAPTURE, "Capture thread stopped");
    return 0;
}

// Main thread API

bool capture_start(CaptureContext* context, Uint32 wake_event_type, const CaptureReplaySource* replay_source)
{
    SDL_zerop(context);
    context->wake_event_type = wake_event_type;
    context->replay_source = replay_source;
    capture_frame_pool_init(&context->pool);
    atomic_store(&context->command, CAPTURE_COMMAND_NONE);
    capture_opt_out_of_power_throttling();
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
        atomic_store(&context->command, CAPTURE_COMMAND_QUIT);
        SDL_WaitThread(context->thread, NULL);
        context->thread = NULL;
    }
    capture_frame_pool_free(&context->pool);
}

bool capture_request_open(CaptureContext* context, SDL_CameraID camera_id, const SDL_CameraSpec* spec,
                          bool is_likely_decoded)
{
    if (atomic_load(&context->command) != CAPTURE_COMMAND_NONE)
    {
        return false;
    }
    context->pending_request.camera_id = camera_id;
    context->pending_request.spec = *spec;
    context->pending_request.is_likely_decoded = is_likely_decoded;
    atomic_store(&context->command, CAPTURE_COMMAND_OPEN);
    return true;
}

bool capture_request_close(CaptureContext* context)
{
    return capture_command_compare_exchange(context, CAPTURE_COMMAND_NONE, CAPTURE_COMMAND_CLOSE);
}

CaptureFrame* capture_take_latest_frame(CaptureContext* context)
{
    return capture_frame_pool_take_latest(&context->pool);
}

// Device claims between viewer instances (issue 64)

Uint64 capture_device_claim_key(const char* device_name, int same_name_index)
{
    // FNV-1a, 64 bit. Never 0 in practice; 0 is mapped to 1 so it can mean "nothing claimed".
    Uint64 hash = 0xcbf29ce484222325ull;
    for (const char* character = device_name; *character != '\0'; ++character)
    {
        hash = (hash ^ (Uint8)*character) * 0x100000001b3ull;
    }
    hash = (hash ^ 0xffu) * 0x100000001b3ull; // Separates the name from the index.
    hash = (hash ^ (Uint32)same_name_index) * 0x100000001b3ull;
    return hash != 0 ? hash : 1;
}

#ifdef _WIN32

static void capture_claim_name(Uint64 key, char* out_name, size_t name_size)
{
    // The Local namespace is the user's login session, so another user's viewer never blocks this one.
    SDL_snprintf(out_name, name_size, "Local\\capture-viewer-device-%016" SDL_PRIx64, key);
}

bool capture_claim_device(CaptureDeviceClaim* claim, Uint64 key)
{
    char name[64];
    capture_claim_name(key, name, sizeof(name));
    HANDLE mutex = CreateMutexA(NULL, FALSE, name);
    if (mutex == NULL)
    {
        LOG_WARNING(LOG_CHANNEL_DEVICE, "Claiming device %016" SDL_PRIx64 " failed (error %lu)", key, GetLastError());
        return false;
    }
    // The mutex is never locked: its existence is the claim, and it lasts while any handle is open.
    if (GetLastError() == ERROR_ALREADY_EXISTS)
    {
        CloseHandle(mutex);
        return false;
    }
    capture_release_device_claim(claim);
    claim->key = key;
    claim->mutex = mutex;
    return true;
}

void capture_release_device_claim(CaptureDeviceClaim* claim)
{
    if (claim->mutex != NULL)
    {
        CloseHandle((HANDLE)claim->mutex);
    }
    claim->mutex = NULL;
    claim->key = 0;
}

bool capture_is_device_claimed(Uint64 key)
{
    char name[64];
    capture_claim_name(key, name, sizeof(name));
    HANDLE mutex = OpenMutexA(SYNCHRONIZE, FALSE, name);
    if (mutex == NULL)
    {
        return false;
    }
    CloseHandle(mutex);
    return true;
}

#else

// Opens the lock file for key, creating it and its folder when missing. Returns -1 on failure.
// Always in the release's folder, not CAPTURE_VIEWER_PREFERENCES_FOLDER: a release and a local build must see
// each other's claims.
static int capture_open_claim_file(Uint64 key)
{
    char* folder = SDL_GetPrefPath(NULL, "capture-viewer");
    if (folder == NULL)
    {
        LOG_WARNING(LOG_CHANNEL_DEVICE, "No folder for device claims: %s", SDL_GetError());
        return -1;
    }
    char path[1024];
    SDL_snprintf(path, sizeof(path), "%sdevice-%016" SDL_PRIx64 ".lock", folder, key);
    SDL_free(folder);
    const int lock_file = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lock_file < 0)
    {
        LOG_WARNING(LOG_CHANNEL_DEVICE, "Opening %s failed: %s", path, strerror(errno));
    }
    return lock_file;
}

bool capture_claim_device(CaptureDeviceClaim* claim, Uint64 key)
{
    const int lock_file = capture_open_claim_file(key);
    if (lock_file < 0)
    {
        return false;
    }
    if (flock(lock_file, LOCK_EX | LOCK_NB) != 0)
    {
        close(lock_file);
        return false;
    }
    capture_release_device_claim(claim);
    claim->key = key;
    claim->lock_file = lock_file;
    return true;
}

void capture_release_device_claim(CaptureDeviceClaim* claim)
{
    if (claim->key != 0)
    {
        close(claim->lock_file); // Closing drops the flock. The file stays for the next claim.
    }
    claim->lock_file = 0;
    claim->key = 0;
}

bool capture_is_device_claimed(Uint64 key)
{
    const int lock_file = capture_open_claim_file(key);
    if (lock_file < 0)
    {
        return false;
    }
    const bool is_claimed = flock(lock_file, LOCK_EX | LOCK_NB) != 0;
    close(lock_file); // Also drops the lock this check took.
    return is_claimed;
}

#endif
