// Unit tests for the pure parts of the pipeline: mode policy, frame pool, pixel conversion, color
// conversion, fit rect, audio queue policy, device name matching, the log history and the replay source,
// including the capture thread playing a replay file. No device, window or GPU needed.

#include "audio.h"
#include "capture.h"
#include "embedded_files.h"
#include "log.h"
#include "render.h"
#include "settings.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#ifdef CAPTURE_VIEWER_REQUIRE_LGPL_FFMPEG
#include <libavcodec/avcodec.h>
#endif

#include <stdio.h>

static int failure_count = 0;

#define EXPECT_TRUE(condition)                                                    \
    do                                                                            \
    {                                                                             \
        if (!(condition))                                                         \
        {                                                                         \
            fprintf(stderr, "%s:%d: expected %s\n", __FILE__, __LINE__, #condition); \
            ++failure_count;                                                      \
        }                                                                         \
    } while (0)

#define EXPECT_NEAR(actual, expected, tolerance) EXPECT_TRUE(SDL_fabs((double)(actual) - (double)(expected)) <= (tolerance))

static SDL_CameraSpec make_spec(SDL_PixelFormat format, int width, int height, int frame_rate)
{
    SDL_CameraSpec spec;
    SDL_zero(spec);
    spec.format = format;
    spec.width = width;
    spec.height = height;
    spec.framerate_numerator = frame_rate;
    spec.framerate_denominator = 1;
    return spec;
}

static int select_mode(const SDL_CameraSpec* specs, int count, float refresh_hz)
{
    return capture_select_preferred_mode(specs, count, refresh_hz, false, NULL);
}

static void test_mode_policy(void)
{
    // Typical USB 3 card: uncompressed 1080p60 beats MJPEG 1080p60 and 4K30.
    {
        const SDL_CameraSpec specs[] = {
            make_spec(SDL_PIXELFORMAT_MJPG, 3840, 2160, 30),
            make_spec(SDL_PIXELFORMAT_MJPG, 1920, 1080, 60),
            make_spec(SDL_PIXELFORMAT_YUY2, 1920, 1080, 60),
            make_spec(SDL_PIXELFORMAT_NV12, 1920, 1080, 60),
            make_spec(SDL_PIXELFORMAT_NV12, 1280, 720, 60),
        };
        EXPECT_TRUE(select_mode(specs, 5, 60.0f) == 3);
    }
    // Frame rate before resolution: uncompressed 720p60 beats uncompressed 1080p30.
    {
        const SDL_CameraSpec specs[] = {
            make_spec(SDL_PIXELFORMAT_YUY2, 1920, 1080, 30),
            make_spec(SDL_PIXELFORMAT_YUY2, 1280, 720, 60),
        };
        EXPECT_TRUE(select_mode(specs, 2, 60.0f) == 1);
    }
    // Never above the display refresh: 1080p120 only on a 120 Hz display.
    {
        const SDL_CameraSpec specs[] = {
            make_spec(SDL_PIXELFORMAT_NV12, 1920, 1080, 120),
            make_spec(SDL_PIXELFORMAT_NV12, 1920, 1080, 60),
        };
        EXPECT_TRUE(select_mode(specs, 2, 60.0f) == 1);
        EXPECT_TRUE(select_mode(specs, 2, 144.0f) == 0);
        EXPECT_TRUE(select_mode(specs, 2, 0.0f) == 1);
    }
    // 59.94 counts as 60 for the uncompressed rule.
    {
        SDL_CameraSpec specs[] = {
            make_spec(SDL_PIXELFORMAT_MJPG, 1920, 1080, 60),
            make_spec(SDL_PIXELFORMAT_YUY2, 1280, 720, 60),
        };
        specs[1].framerate_numerator = 60000;
        specs[1].framerate_denominator = 1001;
        EXPECT_TRUE(select_mode(specs, 2, 60.0f) == 1);
    }
    // USB 2 dongle: uncompressed only at 5 fps, so MJPEG 1080p60 is chosen when FFmpeg is built in.
    {
        const SDL_CameraSpec specs[] = {
            make_spec(SDL_PIXELFORMAT_YUY2, 1920, 1080, 5),
            make_spec(SDL_PIXELFORMAT_MJPG, 1920, 1080, 60),
        };
        EXPECT_TRUE(select_mode(specs, 2, 60.0f) == (capture_has_mjpeg_support() ? 1 : 0));
    }
    // Unsupported formats are never chosen.
    {
        const SDL_CameraSpec specs[] = {make_spec(SDL_PIXELFORMAT_XRGB8888, 1920, 1080, 60)};
        EXPECT_TRUE(select_mode(specs, 1, 60.0f) == -1);
        EXPECT_TRUE(select_mode(specs, 0, 60.0f) == -1);
    }
    // Every mode above the display limit: the slowest wins.
    {
        const SDL_CameraSpec specs[] = {
            make_spec(SDL_PIXELFORMAT_NV12, 1920, 1080, 240),
            make_spec(SDL_PIXELFORMAT_NV12, 1920, 1080, 120),
        };
        EXPECT_TRUE(select_mode(specs, 2, 60.0f) == 1);
    }
}

// Genki ShadowCast (original) on Windows, from its --list-modes on PR 36: Media Foundation lists NV12
// beside every MJPEG mode (decoded by Windows), and the card's raw YUY2 is slow at these sizes. A subset
// of its 132 modes: every 60 fps size down to 720p, plus a few others.
static const SDL_CameraSpec* shadowcast_modes(int* out_count)
{
    static SDL_CameraSpec modes[24];
    static const int sizes[][3] = {{1920, 1080, 60}, {1920, 1080, 30}, {1600, 1200, 60}, {1280, 1024, 60}, {1280, 960, 60},
                                   {1360, 768, 60},  {1280, 720, 60},  {1280, 720, 30},  {640, 480, 60}};
    int count = 0;
    for (size_t size_index = 0; size_index < SDL_arraysize(sizes); ++size_index)
    {
        // NV12 first, as the catalog sorts raw formats first, so ties are settled by rank, not position.
        modes[count++] = make_spec(SDL_PIXELFORMAT_NV12, sizes[size_index][0], sizes[size_index][1], sizes[size_index][2]);
        modes[count++] = make_spec(SDL_PIXELFORMAT_MJPG, sizes[size_index][0], sizes[size_index][1], sizes[size_index][2]);
    }
    modes[count++] = make_spec(SDL_PIXELFORMAT_YUY2, 1920, 1080, 5);
    modes[count++] = make_spec(SDL_PIXELFORMAT_YUY2, 1280, 720, 10);
    *out_count = count;
    return modes;
}

static int find_spec(const SDL_CameraSpec* specs, int count, SDL_PixelFormat format, int width, int height, int frame_rate)
{
    for (int spec_index = 0; spec_index < count; ++spec_index)
    {
        const SDL_CameraSpec* spec = &specs[spec_index];
        if (spec->format == format && spec->width == width && spec->height == height &&
            spec->framerate_numerator == frame_rate * spec->framerate_denominator)
        {
            return spec_index;
        }
    }
    return -1;
}

static void test_decoded_format_ranking(void)
{
    int count = 0;
    const SDL_CameraSpec* modes = shadowcast_modes(&count);
    // Every NV12 mode has an MJPEG twin and YUY2 never reaches its rate, so all are likely decoded.
    for (int mode_index = 0; mode_index < count; ++mode_index)
    {
        EXPECT_TRUE(capture_is_mode_likely_decoded(modes, count, mode_index) == (modes[mode_index].format == SDL_PIXELFORMAT_NV12));
    }
    // Decoded NV12 ranks below MJPEG at the same mode. Without FFmpeg, MJPEG is unsupported and the decoded
    // NV12 is the only way to get 1080p60.
    const SDL_PixelFormat expected_format = capture_has_mjpeg_support() ? SDL_PIXELFORMAT_MJPG : SDL_PIXELFORMAT_NV12;
    EXPECT_TRUE(capture_select_preferred_mode(modes, count, 60.0f, true, NULL) ==
                find_spec(modes, count, expected_format, 1920, 1080, 60));
    // On platforms that never decode for the device, NV12 is raw and wins as before.
    EXPECT_TRUE(capture_select_preferred_mode(modes, count, 60.0f, false, NULL) ==
                find_spec(modes, count, SDL_PIXELFORMAT_NV12, 1920, 1080, 60));

    // A packed raw mode at the full rate means the device sends raw video, so NV12 stays uncompressed.
    {
        const SDL_CameraSpec specs[] = {
            make_spec(SDL_PIXELFORMAT_MJPG, 1920, 1080, 60),
            make_spec(SDL_PIXELFORMAT_NV12, 1920, 1080, 60),
            make_spec(SDL_PIXELFORMAT_YUY2, 1920, 1080, 60),
        };
        EXPECT_TRUE(!capture_is_mode_likely_decoded(specs, 3, 1));
        EXPECT_TRUE(capture_select_preferred_mode(specs, 3, 60.0f, true, NULL) == 1);
    }
    // MJPEG at another rate is no twin: NV12 1080p60 beside MJPEG 1080p30 is raw.
    {
        const SDL_CameraSpec specs[] = {
            make_spec(SDL_PIXELFORMAT_MJPG, 1920, 1080, 30),
            make_spec(SDL_PIXELFORMAT_NV12, 1920, 1080, 60),
        };
        EXPECT_TRUE(!capture_is_mode_likely_decoded(specs, 2, 1));
        EXPECT_TRUE(!capture_is_mode_likely_decoded(specs, 2, 0));
    }
    // A raw 60 fps mode elsewhere keeps rule 1: uncompressed 720p60 beats MJPEG and decoded NV12 at 1080p60.
    {
        const SDL_CameraSpec specs[] = {
            make_spec(SDL_PIXELFORMAT_MJPG, 1920, 1080, 60),
            make_spec(SDL_PIXELFORMAT_NV12, 1920, 1080, 60),
            make_spec(SDL_PIXELFORMAT_YUY2, 1280, 720, 60),
        };
        EXPECT_TRUE(capture_select_preferred_mode(specs, 3, 60.0f, true, NULL) == 2);
        // Excluding it gives the next mode in order, compressed 1080p60, not another raw pick.
        const bool excluded[] = {false, false, true};
        EXPECT_TRUE(capture_select_preferred_mode(specs, 3, 60.0f, true, excluded) ==
                    (capture_has_mjpeg_support() ? 0 : 1));
        const bool all_excluded[] = {true, true, true};
        EXPECT_TRUE(capture_select_preferred_mode(specs, 3, 60.0f, true, all_excluded) == -1);
    }
}

// Runs Auto's delivered rate check over a mode list, with each mode delivering delivered(mode) fps, and
// records the sequence of opened modes. Returns the number of opens.
static int run_auto_probe(CameraEntry* camera, SettingsStore* store, float (*delivered)(const SDL_CameraSpec*),
                          int* out_opened, int opened_capacity)
{
    device_catalog_update_auto_mode(camera, store, 60.0f);
    int demotion_count = 0;
    int open_count = 0;
    // Bounded: three demotions plus one settle, so more than five opens is a failure.
    while (open_count < opened_capacity && camera->preferred_mode_index >= 0)
    {
        const int mode_index = camera->preferred_mode_index;
        out_opened[open_count++] = mode_index;
        if (!settings_auto_mode_measured(store, camera, mode_index, delivered(&camera->modes[mode_index]), 60.0f,
                                         &demotion_count))
        {
            break;
        }
    }
    return open_count;
}

// ShadowCast, measured on PR 36: every 60 fps size from 1360x768 up arrives at about 30 fps, 1280x720@60 at 59.9.
static float shadowcast_delivered(const SDL_CameraSpec* mode)
{
    const bool is_slow = mode->framerate_numerator == 60 && mode->width * mode->height >= 1360 * 768;
    return is_slow ? 29.9f : capture_spec_frame_rate(mode) - 0.1f;
}

// A card where only 1080p60 is slow.
static float delivered_1080p_slow(const SDL_CameraSpec* mode)
{
    return mode->height == 1080 && mode->framerate_numerator == 60 ? 30.1f : capture_spec_frame_rate(mode);
}

static float delivered_always_slow(const SDL_CameraSpec* mode)
{
    // Every mode under-delivers, the larger ones less, so the best measured is the first one tried.
    return capture_spec_frame_rate(mode) * 0.5f + (float)mode->height / 1000.0f;
}

static void test_auto_demotion_sequence(void)
{
    int count = 0;
    const SDL_CameraSpec* shadowcast = shadowcast_modes(&count);
    SDL_CameraSpec modes[24];
    SDL_memcpy(modes, shadowcast, sizeof(SDL_CameraSpec) * (size_t)count);
    CameraEntry camera;
    SDL_zero(camera);
    SDL_strlcpy(camera.name, "ShadowCast", sizeof(camera.name));
    camera.modes = modes;
    camera.mode_count = count;
    camera.os_may_decode_mjpeg = true;
    const SDL_PixelFormat format = capture_has_mjpeg_support() ? SDL_PIXELFORMAT_MJPG : SDL_PIXELFORMAT_NV12;
    const SDL_PixelFormat twin_format = capture_has_mjpeg_support() ? SDL_PIXELFORMAT_NV12 : SDL_PIXELFORMAT_MJPG;
    int opened[8];
    SDL_memset(opened, 0xFF, sizeof(opened)); // -1 in every entry, so an open that never happened fails.

    // The real ShadowCast: 1080p60 is slow, and its pixel rate rules out 1600x1200 and 1280x1024 unmeasured.
    // 1280x960 and 1360x768 are measured slow, and 720p60, the fourth open, holds at its full rate.
    {
        SettingsStore store;
        settings_store_init(&store, NULL);
        const int open_count = run_auto_probe(&camera, &store, shadowcast_delivered, opened, 8);
        EXPECT_TRUE(open_count == 4);
        EXPECT_TRUE(opened[0] == find_spec(modes, count, format, 1920, 1080, 60));
        EXPECT_TRUE(opened[1] == find_spec(modes, count, format, 1280, 960, 60));
        EXPECT_TRUE(opened[2] == find_spec(modes, count, format, 1360, 768, 60));
        EXPECT_TRUE(opened[3] == find_spec(modes, count, format, 1280, 720, 60));
        // Each measured mode is marked with its decoded twin. Predicted modes are not marked.
        EXPECT_TRUE(store.slow_mode_count == 6);
        EXPECT_TRUE(settings_store_find_slow_mode(&store, "ShadowCast",
                                                  &modes[find_spec(modes, count, twin_format, 1920, 1080, 60)]) != NULL);
        EXPECT_TRUE(settings_store_find_slow_mode(&store, "ShadowCast",
                                                  &modes[find_spec(modes, count, format, 1600, 1200, 60)]) == NULL);
        EXPECT_TRUE(settings_store_predicts_slow(&store, "ShadowCast", &modes[find_spec(modes, count, format, 1600, 1200, 60)]));
        EXPECT_TRUE(!settings_store_predicts_slow(&store, "Other device", &modes[opened[0]]));

        // The marks persist for the session: the next open goes straight to 720p60.
        device_catalog_update_auto_mode(&camera, &store, 60.0f);
        EXPECT_TRUE(camera.preferred_mode_index == opened[3]);
        // Re-test clears them and Auto starts over at 1080p60.
        EXPECT_TRUE(settings_store_forget_slow_modes(&store, "ShadowCast"));
        EXPECT_TRUE(!settings_store_forget_slow_modes(&store, "ShadowCast"));
        device_catalog_update_auto_mode(&camera, &store, 60.0f);
        EXPECT_TRUE(camera.preferred_mode_index == opened[0]);
        settings_store_free(&store);
    }
    // Only 1080p60 slow: one demotion. 1600x1200 and 1280x1024 are predicted slow, 1280x960 holds.
    {
        SettingsStore store;
        settings_store_init(&store, NULL);
        const int open_count = run_auto_probe(&camera, &store, delivered_1080p_slow, opened, 8);
        EXPECT_TRUE(open_count == 2);
        EXPECT_TRUE(opened[1] == find_spec(modes, count, format, 1280, 960, 60));
        EXPECT_TRUE(store.slow_mode_count == 2);
        settings_store_free(&store);
    }
    // Everything slow: at most three demotions, then settle on the best measured mode, which holds.
    {
        SettingsStore store;
        settings_store_init(&store, NULL);
        const int open_count = run_auto_probe(&camera, &store, delivered_always_slow, opened, 8);
        EXPECT_TRUE(open_count >= 2 && open_count <= 5);
        EXPECT_TRUE(opened[0] == find_spec(modes, count, format, 1920, 1080, 60));
        // 1080p60 delivered 31.08 fps, more than any other slow mode. Its re-measure settles again on itself.
        EXPECT_TRUE(open_count >= 2 && opened[open_count - 1] == opened[0]);
        settings_store_free(&store);
    }
    // A mode at its advertised rate is never marked.
    {
        SettingsStore store;
        settings_store_init(&store, NULL);
        device_catalog_update_auto_mode(&camera, &store, 60.0f);
        int demotion_count = 0;
        const int mode_index = camera.preferred_mode_index;
        EXPECT_TRUE(!settings_auto_mode_measured(&store, &camera, mode_index, 48.5f, 60.0f, &demotion_count));
        EXPECT_TRUE(store.slow_mode_count == 0 && demotion_count == 0);
        settings_store_free(&store);
    }
}

static void test_frame_pool(void)
{
    CaptureFramePool pool;
    capture_frame_pool_init(&pool);
    EXPECT_TRUE(capture_frame_pool_take_latest(&pool) == NULL);

    capture_frame_pool_capture_slot(&pool)->sequence = 1;
    capture_frame_pool_publish(&pool);
    capture_frame_pool_capture_slot(&pool)->sequence = 2;
    capture_frame_pool_publish(&pool);

    // Only the newest frame is handed out, and only once.
    const CaptureFrame* latest = capture_frame_pool_take_latest(&pool);
    EXPECT_TRUE(latest != NULL && latest->sequence == 2);
    EXPECT_TRUE(capture_frame_pool_take_latest(&pool) == NULL);

    // The three slots stay distinct.
    EXPECT_TRUE(pool.capture_slot != pool.main_slot);
    EXPECT_TRUE((atomic_load(&pool.shared_slot) & CAPTURE_FRAME_POOL_INDEX_MASK) != pool.main_slot);
    EXPECT_TRUE((atomic_load(&pool.shared_slot) & CAPTURE_FRAME_POOL_INDEX_MASK) != pool.capture_slot);

    capture_frame_pool_capture_slot(&pool)->sequence = 3;
    capture_frame_pool_publish(&pool);
    latest = capture_frame_pool_take_latest(&pool);
    EXPECT_TRUE(latest != NULL && latest->sequence == 3);

    // A close discards an untaken frame, so it never shows after the device is gone (issue #9).
    capture_frame_pool_capture_slot(&pool)->sequence = 4;
    capture_frame_pool_publish(&pool);
    capture_frame_pool_discard(&pool);
    EXPECT_TRUE(capture_frame_pool_take_latest(&pool) == NULL);
    capture_frame_pool_capture_slot(&pool)->sequence = 5;
    capture_frame_pool_publish(&pool);
    latest = capture_frame_pool_take_latest(&pool);
    EXPECT_TRUE(latest != NULL && latest->sequence == 5);
    capture_frame_pool_free(&pool);
}

static void test_reopen_backoff(void)
{
    // 250 ms, doubling to the 5 s cap (issue #9).
    const Uint64 expected_ms[] = {250, 500, 1000, 2000, 4000, 5000, 5000};
    Uint64 backoff_ns = 0;
    for (size_t step = 0; step < SDL_arraysize(expected_ms); ++step)
    {
        backoff_ns = capture_next_reopen_backoff_ns(backoff_ns);
        EXPECT_TRUE(backoff_ns == SDL_MS_TO_NS(expected_ms[step]));
    }
}

static void test_pixel_conversion(void)
{
    CaptureFrame frame;
    SDL_zero(frame);

    // 4x2 YUY2 with a padded pitch.
    const Uint8 yuy2[2][12] = {
        {10, 100, 11, 200, 12, 101, 13, 201, 0xEE, 0xEE, 0xEE, 0xEE},
        {20, 110, 21, 210, 22, 111, 23, 211, 0xEE, 0xEE, 0xEE, 0xEE},
    };
    EXPECT_TRUE(capture_frame_reserve(&frame, 4, 2, 2, 2));
    capture_convert_packed_422(&frame, &yuy2[0][0], 12, 4, 2, true);
    EXPECT_TRUE(frame.luma_plane[0] == 10 && frame.luma_plane[3] == 13 && frame.luma_plane[4] == 20);
    EXPECT_TRUE(frame.chroma_plane[0] == 100 && frame.chroma_plane[1] == 200 && frame.chroma_plane[2] == 101);
    EXPECT_TRUE(frame.chroma_plane[4] == 110 && frame.chroma_plane[7] == 211);

    // UYVY: U Y0 V Y1.
    const Uint8 uyvy[4] = {100, 10, 200, 11};
    EXPECT_TRUE(capture_frame_reserve(&frame, 2, 1, 1, 1));
    capture_convert_packed_422(&frame, uyvy, 4, 2, 1, false);
    EXPECT_TRUE(frame.luma_plane[0] == 10 && frame.luma_plane[1] == 11);
    EXPECT_TRUE(frame.chroma_plane[0] == 100 && frame.chroma_plane[1] == 200);

    // 4x2 NV12 with pitch 6: two luma rows, then one interleaved chroma row.
    const Uint8 nv12[3][6] = {
        {1, 2, 3, 4, 0xEE, 0xEE},
        {5, 6, 7, 8, 0xEE, 0xEE},
        {50, 60, 51, 61, 0xEE, 0xEE},
    };
    EXPECT_TRUE(capture_frame_reserve(&frame, 4, 2, 2, 1));
    capture_convert_nv12(&frame, &nv12[0][0], 6, 4, 2);
    EXPECT_TRUE(frame.luma_plane[3] == 4 && frame.luma_plane[4] == 5 && frame.luma_plane[7] == 8);
    EXPECT_TRUE(frame.chroma_plane[0] == 50 && frame.chroma_plane[3] == 61);

    SDL_free(frame.luma_plane);
    SDL_free(frame.chroma_plane);
}

static void convert_pixel(const RenderColorConversion* conversion, float luma, float blue, float red, float* out_rgb)
{
    const float input[4] = {luma / 255.0f, blue / 255.0f, red / 255.0f, 1.0f};
    const float* rows[3] = {conversion->red_row, conversion->green_row, conversion->blue_row};
    for (int channel = 0; channel < 3; ++channel)
    {
        out_rgb[channel] = 0.0f;
        for (int component = 0; component < 4; ++component)
        {
            out_rgb[channel] += rows[channel][component] * input[component];
        }
    }
}

static void test_color_conversion(void)
{
    RenderColorConversion conversion;
    float rgb[3];

    // Limited range: 16 is black, 235 is white, neutral chroma is gray.
    render_compute_color_conversion(COLOR_MATRIX_BT709, COLOR_RANGE_LIMITED, &conversion);
    convert_pixel(&conversion, 16.0f, 128.0f, 128.0f, rgb);
    EXPECT_NEAR(rgb[0], 0.0, 1e-4);
    EXPECT_NEAR(rgb[1], 0.0, 1e-4);
    EXPECT_NEAR(rgb[2], 0.0, 1e-4);
    convert_pixel(&conversion, 235.0f, 128.0f, 128.0f, rgb);
    EXPECT_NEAR(rgb[0], 1.0, 1e-4);
    EXPECT_NEAR(rgb[1], 1.0, 1e-4);
    EXPECT_NEAR(rgb[2], 1.0, 1e-4);
    // BT.709 limited red (Y 63, Cb 102, Cr 240) maps close to pure red.
    convert_pixel(&conversion, 63.0f, 102.0f, 240.0f, rgb);
    EXPECT_NEAR(rgb[0], 1.0, 0.01);
    EXPECT_NEAR(rgb[1], 0.0, 0.01);
    EXPECT_NEAR(rgb[2], 0.0, 0.01);

    // Full range BT.601 (JPEG): 0 is black, 255 white, pure red is Y 76, Cb 85, Cr 255.
    render_compute_color_conversion(COLOR_MATRIX_BT601, COLOR_RANGE_FULL, &conversion);
    convert_pixel(&conversion, 0.0f, 128.0f, 128.0f, rgb);
    EXPECT_NEAR(rgb[1], 0.0, 1e-4);
    convert_pixel(&conversion, 255.0f, 128.0f, 128.0f, rgb);
    EXPECT_NEAR(rgb[1], 1.0, 1e-4);
    convert_pixel(&conversion, 76.0f, 85.0f, 255.0f, rgb);
    EXPECT_NEAR(rgb[0], 1.0, 0.01);
    EXPECT_NEAR(rgb[1], 0.0, 0.01);
    EXPECT_NEAR(rgb[2], 0.0, 0.01);
}

static bool float_rows_equal(const float* left, const float* right)
{
    for (int column = 0; column < 4; ++column)
    {
        if (left[column] != right[column])
        {
            return false;
        }
    }
    return true;
}

static bool color_conversions_equal(const RenderColorConversion* left, const RenderColorConversion* right)
{
    return float_rows_equal(left->red_row, right->red_row) && float_rows_equal(left->green_row, right->green_row) &&
           float_rows_equal(left->blue_row, right->blue_row) && float_rows_equal(left->gamma_row, right->gamma_row);
}

// Applies a conversion's rows and gamma to one YCbCr sample (0-255), as the present shader does.
static void apply_conversion(const RenderColorConversion* conversion, float luma, float blue_difference, float red_difference,
                             float out_rgb[3])
{
    render_convert_sample(conversion, luma, blue_difference, red_difference, out_rgb);
    for (int channel = 0; channel < 3; ++channel)
    {
        out_rgb[channel] = SDL_powf(out_rgb[channel], conversion->gamma_row[0]);
    }
}

static void test_picture_adjustments(void)
{
    RenderColorConversion plain;
    render_compute_color_conversion(COLOR_MATRIX_BT709, COLOR_RANGE_LIMITED, &plain);
    EXPECT_TRUE(plain.gamma_row[0] == 1.0f);

    // Defaults leave the conversion bit-identical.
    PictureAdjustments picture;
    picture_adjustments_set_defaults(&picture);
    EXPECT_TRUE(picture_adjustments_are_default(&picture));
    RenderColorConversion adjusted = plain;
    render_apply_picture_adjustments(&picture, COLOR_MATRIX_BT709, &adjusted);
    EXPECT_TRUE(color_conversions_equal(&adjusted, &plain));

    // Limited-range mid gray (126, 128, 128) and an in-gamut orange-red (100, 110, 160).
    float gray[3];
    float orange[3];
    render_convert_sample(&plain, 126.0f, 128.0f, 128.0f, gray);
    render_convert_sample(&plain, 100.0f, 110.0f, 160.0f, orange);

    // A red gain scales only red.
    picture.red_gain = 1.5f;
    adjusted = plain;
    render_apply_picture_adjustments(&picture, COLOR_MATRIX_BT709, &adjusted);
    float result[3];
    apply_conversion(&adjusted, 126.0f, 128.0f, 128.0f, result);
    EXPECT_NEAR(result[0], gray[0] * 1.5f, 1e-4);
    EXPECT_NEAR(result[1], gray[1], 1e-4);
    EXPECT_NEAR(result[2], gray[2], 1e-4);

    // Saturation 0 turns orange-red into gray at its BT.709 luma.
    picture_adjustments_set_defaults(&picture);
    picture.saturation = 0.0f;
    adjusted = plain;
    render_apply_picture_adjustments(&picture, COLOR_MATRIX_BT709, &adjusted);
    apply_conversion(&adjusted, 100.0f, 110.0f, 160.0f, result);
    const float orange_luma = 0.2126f * orange[0] + 0.7152f * orange[1] + 0.0722f * orange[2];
    EXPECT_NEAR(result[0], orange_luma, 1e-4);
    EXPECT_NEAR(result[1], orange_luma, 1e-4);
    EXPECT_NEAR(result[2], orange_luma, 1e-4);
    // Saturation leaves gray alone.
    apply_conversion(&adjusted, 126.0f, 128.0f, 128.0f, result);
    EXPECT_NEAR(result[1], gray[1], 1e-4);

    // Contrast pivots on mid gray, brightness adds.
    picture_adjustments_set_defaults(&picture);
    picture.contrast = 2.0f;
    picture.brightness = 0.1f;
    adjusted = plain;
    render_apply_picture_adjustments(&picture, COLOR_MATRIX_BT709, &adjusted);
    apply_conversion(&adjusted, 126.0f, 128.0f, 128.0f, result);
    EXPECT_NEAR(result[1], (gray[1] - 0.5f) * 2.0f + 0.5f + 0.1f, 1e-4);

    // Gamma 2 sets the exponent to 1/2 and leaves the rows alone.
    picture_adjustments_set_defaults(&picture);
    picture.gamma = 2.0f;
    adjusted = plain;
    render_apply_picture_adjustments(&picture, COLOR_MATRIX_BT709, &adjusted);
    EXPECT_TRUE(float_rows_equal(adjusted.red_row, plain.red_row));
    EXPECT_NEAR(adjusted.gamma_row[0], 0.5, 1e-6);

    // Clamping brings file values into range.
    picture.red_gain = 9.0f;
    picture.contrast = -1.0f;
    picture.gamma = 0.0f;
    picture_adjustments_clamp(&picture);
    EXPECT_TRUE(picture.red_gain == PICTURE_GAIN_MAX && picture.contrast == 0.0f && picture.gamma == PICTURE_GAMMA_MIN);
}

static void test_eyedropper_gains(void)
{
    // A yellow-tinted light gray, as the ShadowCast shows white: gains make it neutral at the same luma.
    const float tinted[3] = {200.0f / 255.0f, 195.0f / 255.0f, 160.0f / 255.0f};
    float gains[3] = {0.0f, 0.0f, 0.0f};
    EXPECT_TRUE(picture_compute_neutral_gains(tinted, COLOR_MATRIX_BT709, gains) == PICTURE_NEUTRAL_OK);
    const float corrected[3] = {tinted[0] * gains[0], tinted[1] * gains[1], tinted[2] * gains[2]};
    const float luma_before = 0.2126f * tinted[0] + 0.7152f * tinted[1] + 0.0722f * tinted[2];
    const float luma_after = 0.2126f * corrected[0] + 0.7152f * corrected[1] + 0.0722f * corrected[2];
    // Within 1 level of 255.
    EXPECT_NEAR(corrected[0] * 255.0f, corrected[1] * 255.0f, 1.0);
    EXPECT_NEAR(corrected[2] * 255.0f, corrected[1] * 255.0f, 1.0);
    EXPECT_NEAR(luma_after * 255.0f, luma_before * 255.0f, 1.0);

    // Through the real path: the gains in the conversion make the patch's YCbCr come out gray.
    RenderColorConversion conversion;
    render_compute_color_conversion(COLOR_MATRIX_BT709, COLOR_RANGE_LIMITED, &conversion);
    float patch[3];
    render_convert_sample(&conversion, 170.0f, 110.0f, 135.0f, patch);
    EXPECT_TRUE(picture_compute_neutral_gains(patch, COLOR_MATRIX_BT709, gains) == PICTURE_NEUTRAL_OK);
    PictureAdjustments picture;
    picture_adjustments_set_defaults(&picture);
    picture.red_gain = gains[0];
    picture.green_gain = gains[1];
    picture.blue_gain = gains[2];
    render_apply_picture_adjustments(&picture, COLOR_MATRIX_BT709, &conversion);
    float neutral[3];
    render_convert_sample(&conversion, 170.0f, 110.0f, 135.0f, neutral);
    EXPECT_NEAR(neutral[0] * 255.0f, neutral[1] * 255.0f, 1.0);
    EXPECT_NEAR(neutral[2] * 255.0f, neutral[1] * 255.0f, 1.0);

    // Refused: a channel at 250 or above, or luma under 40.
    const float clipped[3] = {252.0f / 255.0f, 240.0f / 255.0f, 230.0f / 255.0f};
    EXPECT_TRUE(picture_compute_neutral_gains(clipped, COLOR_MATRIX_BT709, gains) == PICTURE_NEUTRAL_CLIPPED);
    const float dark[3] = {35.0f / 255.0f, 38.0f / 255.0f, 30.0f / 255.0f};
    EXPECT_TRUE(picture_compute_neutral_gains(dark, COLOR_MATRIX_BT709, gains) == PICTURE_NEUTRAL_TOO_DARK);
    // An extreme tint is clamped to the gain range.
    const float blue_starved[3] = {200.0f / 255.0f, 200.0f / 255.0f, 20.0f / 255.0f};
    EXPECT_TRUE(picture_compute_neutral_gains(blue_starved, COLOR_MATRIX_BT709, gains) == PICTURE_NEUTRAL_OK);
    EXPECT_TRUE(gains[2] == PICTURE_GAIN_MAX);
}

static void expect_rect(SDL_FRect rect, float x, float y, float w, float h)
{
    EXPECT_NEAR(rect.x, x, 0.0);
    EXPECT_NEAR(rect.y, y, 0.0);
    EXPECT_NEAR(rect.w, w, 0.0);
    EXPECT_NEAR(rect.h, h, 0.0);
}

static void test_fit_rect(void)
{
    // Fit: 16:9 into a 4:3 window letterboxes top and bottom.
    expect_rect(render_compute_fit_rect(RENDER_FIT_MODE_FIT, 1920, 1080, 1024, 768), 0, 96, 1024, 576);
    // 16:9 into an ultrawide pillarboxes left and right, and upscales.
    expect_rect(render_compute_fit_rect(RENDER_FIT_MODE_FIT, 1920, 1080, 3440, 1440), 440, 0, 2560, 1440);
    // Degenerate input fills the target in every mode.
    expect_rect(render_compute_fit_rect(RENDER_FIT_MODE_FIT, 0, 0, 800, 600), 0, 0, 800, 600);
    expect_rect(render_compute_fit_rect(RENDER_FIT_MODE_NATIVE, 640, 480, 0, 0), 0, 0, 0, 0);

    // Fill: covers the window, cropping the sides that overflow (centered, so negative x).
    expect_rect(render_compute_fit_rect(RENDER_FIT_MODE_FILL, 1920, 1080, 1024, 768), -171, 0, 1365, 768);
    expect_rect(render_compute_fit_rect(RENDER_FIT_MODE_FILL, 1920, 1080, 3440, 1440), 0, -248, 3440, 1935);
    // Same aspect: Fill equals Fit.
    expect_rect(render_compute_fit_rect(RENDER_FIT_MODE_FILL, 1280, 720, 1920, 1080), 0, 0, 1920, 1080);

    // Stretch: the whole window, aspect ignored.
    expect_rect(render_compute_fit_rect(RENDER_FIT_MODE_STRETCH, 1920, 1080, 1024, 768), 0, 0, 1024, 768);

    // Integer: largest whole scale that fits, centered.
    expect_rect(render_compute_fit_rect(RENDER_FIT_MODE_INTEGER, 640, 360, 1920, 1080), 0, 0, 1920, 1080);
    expect_rect(render_compute_fit_rect(RENDER_FIT_MODE_INTEGER, 640, 360, 1900, 1080), 310, 180, 1280, 720);
    expect_rect(render_compute_fit_rect(RENDER_FIT_MODE_INTEGER, 320, 240, 1280, 720), 160, 0, 960, 720);
    expect_rect(render_compute_fit_rect(RENDER_FIT_MODE_INTEGER, 64, 36, 1280, 720), 0, 0, 1280, 720);
    // Does not fit at 1x: falls back to Fit.
    expect_rect(render_compute_fit_rect(RENDER_FIT_MODE_INTEGER, 1920, 1080, 1280, 720), 0, 0, 1280, 720);
    expect_rect(render_compute_fit_rect(RENDER_FIT_MODE_INTEGER, 1920, 1080, 1024, 768), 0, 96, 1024, 576);

    // 1:1: source pixels, centered, cropped when the window is smaller.
    expect_rect(render_compute_fit_rect(RENDER_FIT_MODE_NATIVE, 640, 480, 1280, 720), 320, 120, 640, 480);
    expect_rect(render_compute_fit_rect(RENDER_FIT_MODE_NATIVE, 1920, 1080, 1280, 720), -320, -180, 1920, 1080);
    // Odd leftover: the extra pixel goes right and bottom, like Fit.
    expect_rect(render_compute_fit_rect(RENDER_FIT_MODE_NATIVE, 640, 480, 641, 481), 0, 0, 640, 480);

    // Tokens round trip.
    for (int fit_index = 0; fit_index < RENDER_FIT_MODE_COUNT; ++fit_index)
    {
        RenderFitMode parsed = RENDER_FIT_MODE_COUNT;
        EXPECT_TRUE(settings_parse_fit_mode_token(settings_fit_mode_token((RenderFitMode)fit_index), &parsed) &&
                    parsed == (RenderFitMode)fit_index);
    }
    RenderFitMode fit_mode = RENDER_FIT_MODE_FIT;
    EXPECT_TRUE(!settings_parse_fit_mode_token("zoom", &fit_mode) && fit_mode == RENDER_FIT_MODE_FIT);
}

static float test_bits_to_float(Uint32 bits)
{
    float value;
    SDL_memcpy(&value, &bits, sizeof(value));
    return value;
}

static void test_fsr_scaling(void)
{
    // FSR 1 only when the fit rectangle enlarges the frame, never for bilinear or a missing frame.
    RenderScaling fsr;
    SDL_zero(fsr);
    fsr.filter = RENDER_FILTER_FSR1;
    fsr.sharpness_stops = RENDER_FSR_SHARPNESS_DEFAULT_STOPS;
    RenderScaling bilinear = fsr;
    bilinear.filter = RENDER_FILTER_BILINEAR;
    EXPECT_TRUE(render_uses_fsr(&fsr, 1280, 720, 2560.0f, 1440.0f));
    EXPECT_TRUE(render_uses_fsr(&fsr, 1280, 720, 1281.0f, 721.0f));
    EXPECT_TRUE(!render_uses_fsr(&fsr, 1280, 720, 1280.0f, 720.0f));
    EXPECT_TRUE(!render_uses_fsr(&fsr, 1920, 1080, 1280.0f, 720.0f));
    EXPECT_TRUE(!render_uses_fsr(&bilinear, 1280, 720, 2560.0f, 1440.0f));
    EXPECT_TRUE(!render_uses_fsr(NULL, 1280, 720, 2560.0f, 1440.0f));
    EXPECT_TRUE(!render_uses_fsr(&fsr, 0, 0, 2560.0f, 1440.0f));

    // AMD's FsrEasuCon for 720p to 1440p, worked by hand.
    Uint32 constants[16];
    render_compute_easu_constants(1280.0f, 720.0f, 2560.0f, 1440.0f, constants);
    const double expected[14] = {0.5,           0.5,          -0.25,         -0.25,         1.0 / 1280.0, 1.0 / 720.0,
                                 1.0 / 1280.0,  -1.0 / 720.0, -1.0 / 1280.0, 2.0 / 720.0,   1.0 / 1280.0, 2.0 / 720.0,
                                 0.0,           4.0 / 720.0};
    for (int constant_index = 0; constant_index < 14; ++constant_index)
    {
        EXPECT_NEAR(test_bits_to_float(constants[constant_index]), expected[constant_index], 1e-9);
    }
    EXPECT_TRUE(constants[14] == 0u && constants[15] == 0u);

    RenderFilter filter = RENDER_FILTER_BILINEAR;
    EXPECT_TRUE(settings_parse_filter_token("FSR1", &filter) && filter == RENDER_FILTER_FSR1);
    EXPECT_TRUE(SDL_strcmp(settings_filter_token(filter), "fsr1") == 0);
    EXPECT_TRUE(settings_parse_filter_token("bilinear", &filter) && filter == RENDER_FILTER_BILINEAR);
    EXPECT_TRUE(settings_parse_filter_token("Nearest", &filter) && filter == RENDER_FILTER_NEAREST);
    EXPECT_TRUE(SDL_strcmp(settings_filter_token(filter), "nearest") == 0);
    EXPECT_TRUE(settings_parse_filter_token("lanczos", &filter) && filter == RENDER_FILTER_LANCZOS);
    EXPECT_TRUE(!settings_parse_filter_token("bicubic", &filter));
}

static void test_cleanup_constants(void)
{
    // The ShadowCast's luma table starts 8, 6, 5 and its chroma table 1, 9 with 9 below the DC.
    Uint16 luma[CAPTURE_JPEG_BLOCK_COEFFICIENTS];
    Uint16 chroma[CAPTURE_JPEG_BLOCK_COEFFICIENTS];
    for (int index = 0; index < CAPTURE_JPEG_BLOCK_COEFFICIENTS; ++index)
    {
        luma[index] = 50;
        chroma[index] = 50;
    }
    luma[0] = 8;
    luma[1] = 6;
    luma[8] = 6;
    chroma[0] = 1;
    chroma[1] = 9;
    chroma[8] = 9;

    RenderCleanupConstants constants;
    render_compute_cleanup_constants(luma, 1.0f, 0.5f, 1280, 720, &constants);
    // Half a quantization step in 0-1 units.
    EXPECT_NEAR(constants.thresholds[0], 4.0 / 255.0, 1e-7);
    EXPECT_NEAR(constants.thresholds[1], 3.0 / 255.0, 1e-7);
    EXPECT_NEAR(constants.thresholds[63], 25.0 / 255.0, 1e-7);
    EXPECT_NEAR(constants.edge_alpha, 8.0 / 255.0, 1e-7);
    EXPECT_NEAR(constants.edge_beta, 4.0 / 255.0, 1e-7);
    EXPECT_NEAR(constants.history_weight, 0.45, 1e-6);
    EXPECT_NEAR(constants.motion_threshold, 6.0 / 255.0, 1e-7);
    EXPECT_TRUE(constants.plane_width == 1280 && constants.plane_height == 720 && constants.shift_count == 0);

    // Chroma's coarse AC steps set the edge threshold, not its fine DC step. Strength scales and clamps.
    render_compute_cleanup_constants(chroma, 2.0f, 1.0f, 640, 720, &constants);
    EXPECT_NEAR(constants.edge_alpha, 18.0 / 255.0, 1e-7);
    EXPECT_NEAR(constants.thresholds[1], 9.0 / 255.0, 1e-7);
    EXPECT_NEAR(constants.history_weight, 0.9, 1e-6);
    render_compute_cleanup_constants(chroma, 10.0f, 5.0f, 640, 720, &constants);
    EXPECT_NEAR(constants.thresholds[1], RENDER_DEBLOCK_STRENGTH_MAX * 4.5 / 255.0, 1e-7);
    EXPECT_NEAR(constants.history_weight, 0.9, 1e-6);

    // The struct must match the shader's constant buffer: 16 float4s, then two 16-byte rows.
    EXPECT_TRUE(sizeof(RenderCleanupConstants) == 288);

    RenderDeblock deblock = RENDER_DEBLOCK_OFF;
    EXPECT_TRUE(settings_parse_deblock_token("DCT-High", &deblock) && deblock == RENDER_DEBLOCK_DCT_HIGH);
    EXPECT_TRUE(SDL_strcmp(settings_deblock_token(RENDER_DEBLOCK_DCT_FAST), "dct-fast") == 0);
    EXPECT_TRUE(settings_parse_deblock_token("edge", &deblock) && deblock == RENDER_DEBLOCK_EDGE);
    EXPECT_TRUE(!settings_parse_deblock_token("strong", &deblock));
    EXPECT_TRUE(SDL_strcmp(render_deblock_name(RENDER_DEBLOCK_OFF), "Off") == 0);

    Settings defaults;
    settings_set_defaults(&defaults);
    EXPECT_TRUE(defaults.scaling.deblock == RENDER_DEBLOCK_OFF && !defaults.scaling.temporal_denoise &&
                !defaults.scaling.sharpen);
    Settings changed = defaults;
    EXPECT_TRUE(render_scaling_equals(&defaults.scaling, &changed.scaling));
    changed.scaling.temporal_strength = 0.75f;
    EXPECT_TRUE(!render_scaling_equals(&defaults.scaling, &changed.scaling));
}

static void test_audio_queue_policy(void)
{
    const int bytes_per_frame = 8; // F32 stereo.
    EXPECT_TRUE(audio_bytes_for_ms(10, bytes_per_frame) == 480 * 8);
    const int target = audio_bytes_for_ms(AUDIO_BASE_BUFFER_MS + 40, bytes_per_frame);
    const int tolerance = audio_bytes_for_ms(AUDIO_TOLERANCE_MS, bytes_per_frame);
    EXPECT_TRUE(audio_decide_queue_action(0, target, tolerance) == AUDIO_QUEUE_PAD_THEN_APPEND);
    EXPECT_TRUE(audio_decide_queue_action(target, target, tolerance) == AUDIO_QUEUE_APPEND);
    EXPECT_TRUE(audio_decide_queue_action(target + tolerance + 8, target, tolerance) == AUDIO_QUEUE_DROP_CHUNK);
    EXPECT_TRUE(audio_decide_queue_action(target - tolerance - 8, target, tolerance) == AUDIO_QUEUE_PAD_THEN_APPEND);
}

static void test_mode_picker(void)
{
    // Sorted best first, as the catalog stores them.
    SDL_CameraSpec modes[] = {
        make_spec(SDL_PIXELFORMAT_NV12, 1920, 1080, 60),
        make_spec(SDL_PIXELFORMAT_MJPG, 1920, 1080, 60),
        make_spec(SDL_PIXELFORMAT_NV12, 1920, 1080, 30),
        make_spec(SDL_PIXELFORMAT_NV12, 1280, 720, 60),
        make_spec(SDL_PIXELFORMAT_MJPG, 1280, 720, 30),
    };
    CameraEntry camera;
    SDL_zero(camera);
    camera.modes = modes;
    camera.mode_count = (int)SDL_arraysize(modes);

    // Exact match keeps everything.
    EXPECT_TRUE(settings_find_mode(&camera, 1920, 1080, &modes[2], SDL_PIXELFORMAT_NV12) == 2);
    // Format not offered at that rate: the best format at that rate.
    EXPECT_TRUE(settings_find_mode(&camera, 1280, 720, &modes[4], SDL_PIXELFORMAT_NV12) == 4);
    // Frame rate not offered at that resolution: the best mode at that resolution.
    SDL_CameraSpec rate_120 = make_spec(SDL_PIXELFORMAT_NV12, 0, 0, 120);
    EXPECT_TRUE(settings_find_mode(&camera, 1280, 720, &rate_120, SDL_PIXELFORMAT_NV12) == 3);
    // 59.94 and 60 are different rates.
    SDL_CameraSpec rate_5994 = make_spec(SDL_PIXELFORMAT_NV12, 0, 0, 60);
    rate_5994.framerate_numerator = 60000;
    rate_5994.framerate_denominator = 1001;
    EXPECT_TRUE(settings_find_mode(&camera, 1920, 1080, &rate_5994, SDL_PIXELFORMAT_MJPG) == 0);
    // Resolution not offered.
    EXPECT_TRUE(settings_find_mode(&camera, 640, 480, NULL, SDL_PIXELFORMAT_UNKNOWN) == -1);
}

static void test_command_line(void)
{
    char error_message[128];
    CommandLineOptions options;

    char* full_arguments[] = {"capture_viewer", "--device", "ShadowCast", "--mode", "1280x720@59.94:mjpeg", "--range",
                              "full", "--matrix", "709", "--audio-delay", "40", "--no-overlay", "--run-seconds", "10",
                              "--screenshot", "out.png", "--screenshot-after", "2", "--dump-yuv", "planes",
                              "--screenshot-window", "window.png", "--filter", "fsr1", "--deblock", "dct-fast",
                              "--deblock-strength", "1.5", "--temporal-denoise", "0.3", "--sharpen", "0.5", "--fit", "1:1"};
    EXPECT_TRUE(settings_parse_command_line((int)SDL_arraysize(full_arguments), full_arguments, &options, error_message,
                                            sizeof(error_message)));
    EXPECT_TRUE(SDL_strcmp(options.device_name, "ShadowCast") == 0);
    EXPECT_TRUE(options.has_mode && options.mode.width == 1280 && options.mode.height == 720);
    EXPECT_NEAR(options.mode.frame_rate, 59.94, 1e-4);
    EXPECT_TRUE(options.mode.format == SDL_PIXELFORMAT_MJPG);
    EXPECT_TRUE(options.range == COLOR_RANGE_FULL && options.matrix == COLOR_MATRIX_BT709);
    EXPECT_TRUE(options.audio_delay_ms == 40 && options.hide_overlay);
    EXPECT_NEAR(options.run_seconds, 10.0, 1e-6);
    EXPECT_NEAR(options.screenshot_after_seconds, 2.0, 1e-6);
    EXPECT_TRUE(SDL_strcmp(options.screenshot_path, "out.png") == 0 && SDL_strcmp(options.dump_yuv_path, "planes") == 0);
    EXPECT_TRUE(SDL_strcmp(options.window_screenshot_path, "window.png") == 0);
    EXPECT_TRUE(options.has_filter && options.filter == RENDER_FILTER_FSR1);
    EXPECT_TRUE(options.has_fit_mode && options.fit_mode == RENDER_FIT_MODE_NATIVE);
    EXPECT_TRUE(options.has_deblock && options.deblock == RENDER_DEBLOCK_DCT_FAST);
    EXPECT_NEAR(options.deblock_strength, 1.5, 1e-6);
    EXPECT_NEAR(options.temporal_strength, 0.3, 1e-6);
    EXPECT_NEAR(options.sharpen_stops, 0.5, 1e-6);

    char* defaults[] = {"capture_viewer"};
    EXPECT_TRUE(settings_parse_command_line(1, defaults, &options, error_message, sizeof(error_message)));
    EXPECT_TRUE(!options.has_mode && options.audio_delay_ms == -1 && options.run_seconds == 0.0f && !options.has_filter &&
                !options.has_fit_mode);
    EXPECT_TRUE(!options.has_deblock && options.deblock_strength == 0.0f && options.temporal_strength == 0.0f &&
                options.sharpen_stops < 0.0f);
    char* bad_deblock[] = {"capture_viewer", "--deblock", "strong"};
    EXPECT_TRUE(!settings_parse_command_line(3, bad_deblock, &options, error_message, sizeof(error_message)));
    char* bad_temporal[] = {"capture_viewer", "--temporal-denoise", "0"};
    EXPECT_TRUE(!settings_parse_command_line(3, bad_temporal, &options, error_message, sizeof(error_message)));

    char* unknown[] = {"capture_viewer", "--bogus"};
    EXPECT_TRUE(!settings_parse_command_line(2, unknown, &options, error_message, sizeof(error_message)));
    char* missing_value[] = {"capture_viewer", "--mode"};
    EXPECT_TRUE(!settings_parse_command_line(2, missing_value, &options, error_message, sizeof(error_message)));
    char* bad_filter[] = {"capture_viewer", "--filter", "bicubic"};
    EXPECT_TRUE(!settings_parse_command_line(3, bad_filter, &options, error_message, sizeof(error_message)));
    char* bad_fit[] = {"capture_viewer", "--fit", "zoom"};
    EXPECT_TRUE(!settings_parse_command_line(3, bad_fit, &options, error_message, sizeof(error_message)));
    char* bad_delay[] = {"capture_viewer", "--audio-delay", "900"};
    EXPECT_TRUE(!settings_parse_command_line(3, bad_delay, &options, error_message, sizeof(error_message)));
    char* dump_without_screenshot[] = {"capture_viewer", "--dump-yuv", "planes"};
    EXPECT_TRUE(!settings_parse_command_line(3, dump_without_screenshot, &options, error_message, sizeof(error_message)));
    char* input_frame[] = {"capture_viewer", "--input-frame", "frame.mjpg"};
    EXPECT_TRUE(settings_parse_command_line(3, input_frame, &options, error_message, sizeof(error_message)));
    EXPECT_TRUE(SDL_strcmp(options.replay_path, "frame.mjpg") == 0 && options.replay_end == CAPTURE_REPLAY_END_LOOP);
    char* replay[] = {"capture_viewer", "--replay", "capture.avi", "--replay-end", "lost"};
    EXPECT_TRUE(settings_parse_command_line(5, replay, &options, error_message, sizeof(error_message)));
    EXPECT_TRUE(SDL_strcmp(options.replay_path, "capture.avi") == 0 && options.replay_end == CAPTURE_REPLAY_END_DEVICE_LOST);
    char* recoveries[] = {"capture_viewer", "--replay", "capture.avi", "--replay-end", "lost", "--run-recoveries", "50"};
    EXPECT_TRUE(settings_parse_command_line(7, recoveries, &options, error_message, sizeof(error_message)));
    EXPECT_TRUE(options.run_recovery_count == 50);
    char* fractional_recoveries[] = {"capture_viewer", "--run-recoveries", "2.5"};
    EXPECT_TRUE(!settings_parse_command_line(3, fractional_recoveries, &options, error_message, sizeof(error_message)));
    char* bad_replay_end[] = {"capture_viewer", "--replay", "capture.avi", "--replay-end", "stop"};
    EXPECT_TRUE(!settings_parse_command_line(5, bad_replay_end, &options, error_message, sizeof(error_message)));
    char* replay_with_device[] = {"capture_viewer", "--replay", "capture.avi", "--device", "ShadowCast"};
    EXPECT_TRUE(!settings_parse_command_line(5, replay_with_device, &options, error_message, sizeof(error_message)));

    ModeRequest request;
    EXPECT_TRUE(settings_parse_mode_request("@60", &request) && request.width == 0 && request.frame_rate == 60.0f);
    EXPECT_TRUE(settings_parse_mode_request(":NV12", &request) && request.format == SDL_PIXELFORMAT_NV12);
    EXPECT_TRUE(!settings_parse_mode_request("1280", &request));
    EXPECT_TRUE(!settings_parse_mode_request("1280x720:H264", &request));
    EXPECT_TRUE(!settings_parse_mode_request("", &request));

    SDL_CameraSpec modes[] = {
        make_spec(SDL_PIXELFORMAT_NV12, 1920, 1080, 60),
        make_spec(SDL_PIXELFORMAT_MJPG, 1920, 1080, 60),
        make_spec(SDL_PIXELFORMAT_NV12, 1280, 720, 60),
        make_spec(SDL_PIXELFORMAT_NV12, 1280, 720, 60),
    };
    modes[3].framerate_numerator = 60000;
    modes[3].framerate_denominator = 1001;
    CameraEntry camera;
    SDL_zero(camera);
    camera.modes = modes;
    camera.mode_count = (int)SDL_arraysize(modes);
    settings_parse_mode_request(":MJPEG", &request);
    EXPECT_TRUE(settings_match_mode_request(&camera, &request) == 1);
    settings_parse_mode_request("1280x720@59.94", &request);
    EXPECT_TRUE(settings_match_mode_request(&camera, &request) == 3);
    settings_parse_mode_request("1280x720@60", &request);
    EXPECT_TRUE(settings_match_mode_request(&camera, &request) == 2);
    settings_parse_mode_request("640x480", &request);
    EXPECT_TRUE(settings_match_mode_request(&camera, &request) == -1);
}

static void test_ui_scale(void)
{
    // Windows or X11 at 200%: density 1, the display scale carries the setting.
    EXPECT_NEAR(settings_effective_ui_scale(2.0f, 1.0f, 1.0f), 2.0, 1e-6);
    // Retina or Wayland at 2x: the framebuffer scale covers it, no second scale.
    EXPECT_NEAR(settings_effective_ui_scale(2.0f, 2.0f, 1.0f), 1.0, 1e-6);
    // Wayland at 150% with a 2x buffer: 0.75 of the density left for the UI. Never below the floor.
    EXPECT_NEAR(settings_effective_ui_scale(1.5f, 2.0f, 1.0f), 0.75, 1e-6);
    EXPECT_NEAR(settings_effective_ui_scale(0.5f, 2.0f, 1.0f), UI_SCALE_MIN, 1e-6);
    // The user's multiplier stacks on the OS scale.
    EXPECT_NEAR(settings_effective_ui_scale(1.5f, 1.0f, 1.25f), 1.875, 1e-6);
    // SDL returns 0 on failure, and a bad multiplier falls back to 1.
    EXPECT_NEAR(settings_effective_ui_scale(0.0f, 0.0f, 1.0f), 1.0, 1e-6);
    EXPECT_NEAR(settings_effective_ui_scale(2.0f, 1.0f, 0.0f), 2.0, 1e-6);
    EXPECT_NEAR(settings_effective_ui_scale(2.0f, 1.0f, 50.0f), 2.0, 1e-6);
}

static void test_screenshot_file_path(void)
{
    SDL_DateTime time;
    SDL_zero(time);
    time.year = 2026;
    time.month = 3;
    time.day = 7;
    time.hour = 9;
    time.minute = 5;
    time.second = 4;
    time.nanosecond = 42999999;
    char path[128];
#ifdef SDL_PLATFORM_WINDOWS
    const char* expected = "shots\\capture-viewer_2026-03-07_09-05-04-042.png";
#else
    const char* expected = "shots/capture-viewer_2026-03-07_09-05-04-042.png";
#endif
    EXPECT_TRUE(settings_screenshot_file_path("shots", &time, path, sizeof(path)) && SDL_strcmp(path, expected) == 0);
    // An existing trailing separator of either kind is kept, not doubled.
    EXPECT_TRUE(settings_screenshot_file_path("shots/", &time, path, sizeof(path)) &&
                SDL_strcmp(path, "shots/capture-viewer_2026-03-07_09-05-04-042.png") == 0);
    EXPECT_TRUE(settings_screenshot_file_path("C:\\shots\\", &time, path, sizeof(path)) &&
                SDL_strcmp(path, "C:\\shots\\capture-viewer_2026-03-07_09-05-04-042.png") == 0);
    char small[16];
    EXPECT_TRUE(!settings_screenshot_file_path("shots", &time, small, sizeof(small)));
}

// Device claims between instances (issue 64). A second claim in the same process stands in for
// another instance: a named mutex and an flock on a separate open file both refuse it.
static void test_device_claims(void)
{
    const Uint64 first_key = capture_device_claim_key("Claim Test Device", 0);
    const Uint64 second_key = capture_device_claim_key("Claim Test Device", 1);
    EXPECT_TRUE(first_key != 0 && first_key != second_key);
    EXPECT_TRUE(first_key == capture_device_claim_key("Claim Test Device", 0));

    CaptureDeviceClaim claim;
    CaptureDeviceClaim other_claim;
    SDL_zero(claim);
    SDL_zero(other_claim);
    EXPECT_TRUE(!capture_is_device_claimed(first_key));
    EXPECT_TRUE(capture_claim_device(&claim, first_key) && claim.key == first_key);
    EXPECT_TRUE(capture_is_device_claimed(first_key));
    EXPECT_TRUE(!capture_claim_device(&other_claim, first_key) && other_claim.key == 0);

    // Moving to another device releases the first.
    EXPECT_TRUE(capture_claim_device(&claim, second_key) && claim.key == second_key);
    EXPECT_TRUE(!capture_is_device_claimed(first_key) && capture_is_device_claimed(second_key));
    // A refused claim keeps the one already held.
    EXPECT_TRUE(capture_claim_device(&other_claim, first_key));
    EXPECT_TRUE(!capture_claim_device(&claim, first_key) && claim.key == second_key);
    EXPECT_TRUE(capture_is_device_claimed(second_key));

    capture_release_device_claim(&claim);
    capture_release_device_claim(&other_claim);
    EXPECT_TRUE(!capture_is_device_claimed(first_key) && !capture_is_device_claimed(second_key));
}

static void test_device_name_matching(void)
{
    EXPECT_TRUE(device_names_match("Game Capture HD60 X", "Digital Audio Interface (Game Capture HD60 X)"));
    EXPECT_TRUE(device_names_match("USB3.0 Capture: USB3.0 Capture", "USB3.0 Capture"));
    EXPECT_TRUE(!device_names_match("Integrated Webcam", "Microphone Array (Realtek Audio)"));
    EXPECT_TRUE(!device_names_match("", "Anything"));
}

// Settings persistence and profiles (issue #11)

static bool write_text_file(const char* path, const char* text)
{
    return SDL_SaveFile(path, text, SDL_strlen(text));
}

static bool path_exists(const char* path)
{
    return SDL_GetPathInfo(path, NULL);
}

// A fresh folder under the test binary's folder, so runs never touch the user's settings.
static void settings_test_paths(const char* name, char* folder, size_t folder_size, char* path, size_t path_size)
{
    const char* base = SDL_GetBasePath();
    SDL_snprintf(folder, folder_size, "%ssettings_test_%s/", base != NULL ? base : "./", name);
    SDL_RemovePath(folder); // Fails when not empty, the files below are removed one by one first.
    SDL_CreateDirectory(folder);
    SDL_snprintf(path, path_size, "%ssettings.json", folder);
    char extra[640];
    SDL_RemovePath(path);
    SDL_snprintf(extra, sizeof(extra), "%s.%" SDL_PRIu64 ".tmp", path, (Uint64)SDL_GetCurrentThreadID());
    SDL_RemovePath(extra);
    SDL_snprintf(extra, sizeof(extra), "%s.bak", path);
    SDL_RemovePath(extra);
}

static void test_settings_round_trip(void)
{
    char folder[512];
    char path[600];
    settings_test_paths("round_trip", folder, sizeof(folder), path, sizeof(path));

    SettingsStore store;
    Settings settings;
    settings_store_init(&store, path);
    settings_set_defaults(&settings);
    // Missing file: defaults, not an error.
    EXPECT_TRUE(!settings_store_load(&store, &settings));
    EXPECT_TRUE(settings.overlay_visible && store.profile_count == 0);

    SDL_strlcpy(store.video_device_name, "Cam Link 4K", sizeof(store.video_device_name));
    SDL_strlcpy(store.audio_output_name, "Speakers", sizeof(store.audio_output_name));
    settings.audio_input_follows_camera = false;
    settings.overlay_visible = false;
    settings.fullscreen = true;
    settings.exclusive_fullscreen = true;
    settings.ui_scale = 1.5f;
    settings.hide_button_ignores_mouse_seconds = 1.25f;
    settings.check_for_updates = false;
    settings.include_prereleases = true;
    settings.include_panels_in_screenshots = true;
    settings.panels[PANEL_LOG] = (PanelLayout){true, 45, true, 1.0f, 0.25f, 640.0f, 300.0f};
    settings.log_panel_visible = true;
    settings.notes_panel_visible = true; // Not kept, so it does not come back.
    store.notes_marks.pins[0] = (NotesKey){"Zelda", ""};
    store.notes_marks.pins[1] = (NotesKey){"Zelda", "Shrines"};
    store.notes_marks.pin_count = 2;
    store.notes_marks.recents[0] = (NotesKey){"Zelda", "Shrines"};
    store.notes_marks.recent_count = 1;
    store.newest_release = (ReleaseVersion){1, 20, 3};
    SDL_strlcpy(settings.screenshot_folder, "D:/Shots", sizeof(settings.screenshot_folder));
    settings.scaling.filter = RENDER_FILTER_FSR1;
    settings.scaling.fit_mode = RENDER_FIT_MODE_INTEGER;
    settings.scaling.sharpness_stops = 0.75f;
    settings.scaling.sharpen = true;
    settings.scaling.deblock = RENDER_DEBLOCK_DCT_HIGH;
    settings.scaling.deblock_strength = 1.75f;
    settings.scaling.temporal_denoise = true;
    settings.scaling.temporal_strength = 0.25f;
    settings.profile_request = PROFILE_REQUEST_NONE;
    // Two profiles through the public path: a device switch, an edit (creates one), save as new.
    SDL_CameraSpec modes[] = {make_spec(SDL_PIXELFORMAT_NV12, 1920, 1080, 60), make_spec(SDL_PIXELFORMAT_MJPG, 3840, 2160, 30)};
    modes[1].colorspace = SDL_COLORSPACE_BT709_LIMITED; // Reported by SDL, not saved in the file.
    CameraEntry camera;
    SDL_zero(camera);
    camera.id = 7;
    SDL_strlcpy(camera.name, "Cam Link 4K", sizeof(camera.name));
    camera.modes = modes;
    camera.mode_count = (int)SDL_arraysize(modes);
    DeviceCatalog catalog;
    SDL_zero(catalog);
    catalog.cameras = &camera;
    catalog.camera_count = 1;

    Settings previous = settings;
    settings.camera_id = 7;
    settings_store_apply_changes(&store, &settings, &previous, &catalog, false, 0);
    previous = settings;
    settings.manual_mode = modes[1];
    settings.range_override = COLOR_RANGE_FULL;
    settings.matrix_override = COLOR_MATRIX_BT601;
    settings.audio_delay_ms = 120;
    settings.picture.red_gain = 0.875f;
    settings.picture.gamma = 1.25f;
    settings_store_apply_changes(&store, &settings, &previous, &catalog, false, 0);
    previous = settings;
    settings.profile_request = PROFILE_REQUEST_SAVE_AS_NEW;
    settings_store_apply_changes(&store, &settings, &previous, &catalog, false, 0);
    EXPECT_TRUE(store.profile_count == 2);
    // A slow mark, saved per device beside the profiles.
    EXPECT_TRUE(settings_store_mark_slow_mode(&store, &camera, 1, 14.5f));
    EXPECT_TRUE(store.slow_mode_count == 1);
    EXPECT_TRUE(settings_store_save(&store, &settings));
    EXPECT_TRUE(!store.is_dirty);
    const Uint64 saved_counter = store.use_counter;
    settings_store_free(&store);

    SettingsStore loaded_store;
    Settings loaded;
    settings_store_init(&loaded_store, path);
    settings_set_defaults(&loaded);
    EXPECT_TRUE(settings_store_load(&loaded_store, &loaded));
    EXPECT_TRUE(SDL_strcmp(loaded_store.video_device_name, "Cam Link 4K") == 0);
    EXPECT_TRUE(SDL_strcmp(loaded_store.audio_output_name, "Speakers") == 0);
    EXPECT_TRUE(!loaded.audio_input_follows_camera && !loaded.overlay_visible);
    EXPECT_TRUE(loaded.fullscreen && loaded.exclusive_fullscreen);
    EXPECT_NEAR(loaded.ui_scale, 1.5, 1e-6);
    EXPECT_NEAR(loaded.hide_button_ignores_mouse_seconds, 1.25, 1e-6);
    EXPECT_TRUE(!loaded.check_for_updates && loaded.include_prereleases);
    EXPECT_TRUE(loaded.include_panels_in_screenshots);
    const PanelLayout* log_layout = &loaded.panels[PANEL_LOG];
    EXPECT_TRUE(loaded.log_panel_visible && log_layout->is_kept_on_screen && log_layout->opacity_percent == 45);
    EXPECT_TRUE(log_layout->has_place && log_layout->anchor_x == 1.0f && log_layout->anchor_y == 0.25f);
    EXPECT_TRUE(log_layout->width == 640.0f && log_layout->height == 300.0f);
    EXPECT_TRUE(!loaded.panels[PANEL_SETTINGS].is_kept_on_screen && !loaded.panels[PANEL_SETTINGS].has_place);
    const NotesMarks* marks = &loaded_store.notes_marks;
    EXPECT_TRUE(!loaded.notes_panel_visible && marks->pin_count == 2 && marks->recent_count == 1);
    EXPECT_TRUE(SDL_strcmp(marks->pins[0].section, "Zelda") == 0 && marks->pins[0].page[0] == '\0');
    EXPECT_TRUE(SDL_strcmp(marks->pins[1].page, "Shrines") == 0 && SDL_strcmp(marks->recents[0].page, "Shrines") == 0);
    // The log is kept, the settings window is closed. An unkept panel shows only with the hover controls.
    EXPECT_TRUE(settings_is_panel_shown(&loaded, PANEL_LOG, false) && !settings_is_panel_shown(&loaded, PANEL_SETTINGS, true));
    loaded.panels[PANEL_LOG].is_kept_on_screen = false;
    EXPECT_TRUE(!settings_is_panel_shown(&loaded, PANEL_LOG, false) && settings_is_panel_shown(&loaded, PANEL_LOG, true));
    EXPECT_TRUE(update_compare_versions(&loaded_store.newest_release, &(ReleaseVersion){1, 20, 3}) == 0);
    EXPECT_TRUE(SDL_strcmp(loaded.screenshot_folder, "D:/Shots") == 0);
    EXPECT_TRUE(loaded.scaling.filter == RENDER_FILTER_FSR1 && loaded.scaling.fit_mode == RENDER_FIT_MODE_INTEGER);
    EXPECT_NEAR(loaded.scaling.sharpness_stops, 0.75, 1e-6);
    EXPECT_TRUE(loaded.scaling.sharpen && loaded.scaling.deblock == RENDER_DEBLOCK_DCT_HIGH && loaded.scaling.temporal_denoise);
    EXPECT_NEAR(loaded.scaling.deblock_strength, 1.75, 1e-6);
    EXPECT_NEAR(loaded.scaling.temporal_strength, 0.25, 1e-6);
    EXPECT_TRUE(loaded_store.use_counter == saved_counter);
    EXPECT_TRUE(loaded_store.profile_count == 2);
    // Matched without the colorspace SDL reports, which the file does not keep.
    const SlowMode* slow_mode = settings_store_find_slow_mode(&loaded_store, "Cam Link 4K", &modes[1]);
    EXPECT_TRUE(loaded_store.slow_mode_count == 1 && slow_mode != NULL);
    EXPECT_TRUE(slow_mode != NULL && SDL_fabsf(slow_mode->delivered_frame_rate - 14.5f) < 0.01f);
    EXPECT_TRUE(settings_store_find_slow_mode(&loaded_store, "Cam Link 4K", &modes[0]) == NULL);
    if (loaded_store.profile_count == 2)
    {
        const DeviceProfile* first = &loaded_store.profiles[0];
        const DeviceProfile* second = &loaded_store.profiles[1];
        EXPECT_TRUE(SDL_strcmp(first->name, "Cam Link 4K") == 0 && SDL_strcmp(second->name, "Cam Link 4K 2") == 0);
        EXPECT_TRUE(SDL_strcmp(first->device_name, "Cam Link 4K") == 0);
        EXPECT_TRUE(first->manual_mode.format == SDL_PIXELFORMAT_MJPG && first->manual_mode.width == 3840 &&
                    first->manual_mode.height == 2160 && first->manual_mode.framerate_numerator == 30 &&
                    first->manual_mode.framerate_denominator == 1);
        EXPECT_TRUE(first->range_override == COLOR_RANGE_FULL && first->matrix_override == COLOR_MATRIX_BT601);
        EXPECT_TRUE(first->audio_delay_ms == 120 && second->audio_delay_ms == 120);
        EXPECT_TRUE(first->picture.red_gain == 0.875f && first->picture.gamma == 1.25f && first->picture.blue_gain == 1.0f);
        EXPECT_TRUE(second->last_used > first->last_used);
    }
    // Applying a loaded profile takes the device's own spec, so the mode matches what the catalog offers.
    Settings applied;
    settings_set_defaults(&applied);
    const Settings applied_previous = applied;
    applied.camera_id = 7;
    settings_store_apply_changes(&loaded_store, &applied, &applied_previous, &catalog, true, 0);
    EXPECT_TRUE(applied.active_profile_index == 1);
    EXPECT_TRUE(SDL_memcmp(&applied.manual_mode, &modes[1], sizeof(SDL_CameraSpec)) == 0);
    settings_store_free(&loaded_store);
}

// Removes what a failed earlier run left. Only for folders the tests made.
static void remove_test_folder(const char* folder)
{
    int count = 0;
    char** names = SDL_GlobDirectory(folder, NULL, 0, &count);
    // Contents come after their folder, so backwards.
    for (int index = count - 1; index >= 0; --index)
    {
        char path[2048];
        SDL_snprintf(path, sizeof(path), "%s/%s", folder, names[index]);
        SDL_RemovePath(path);
    }
    SDL_free(names);
    SDL_RemovePath(folder);
}

static bool is_note_text(const char* folder, const char* relative_path, const char* expected)
{
    char path[2048];
    SDL_snprintf(path, sizeof(path), "%s/%s", folder, relative_path);
    char* text = (char*)SDL_LoadFile(path, NULL);
    const bool is_equal = text != NULL && SDL_strcmp(text, expected) == 0;
    SDL_free(text);
    return is_equal;
}

// Stands in for typing in the text field.
static void type_note(Notes* notes, const char* text)
{
    SDL_free(notes->text);
    notes->text = SDL_strdup(text);
    notes->text_capacity = SDL_strlen(text) + 1;
    notes_mark_edited(notes, 0);
}

static void notes_test_folder(const char* name, char* folder, size_t folder_size)
{
    const char* base = SDL_GetBasePath();
    SDL_snprintf(folder, folder_size, "%snotes_test_%s", base != NULL ? base : "./", name);
    remove_test_folder(folder);
}

static void test_notes_pages(void)
{
    char folder[512];
    notes_test_folder("pages", folder, sizeof(folder));
    static NotesMarks marks;
    Notes notes;
    notes_init(&notes, folder, &marks);
    notes_poll(&notes, 1);
    EXPECT_TRUE(notes.section_count == 0 && notes.text == NULL);

    EXPECT_TRUE(notes_add_section(&notes, "  Zelda "));
    EXPECT_TRUE(notes_add_section(&notes, "Metroid"));
    const char* const bad_names[] = {"", "  ", "a/b", "a\\b", "..", ".x", "x.", "a:b", "nul", "Com1.x", "deleted", "zelda", "tab\t"};
    for (size_t index = 0; index < SDL_arraysize(bad_names); ++index)
    {
        EXPECT_TRUE(!notes_add_section(&notes, bad_names[index]) && notes.message[0] != '\0');
    }
    EXPECT_TRUE(notes.section_count == 2 && SDL_strcmp(notes.sections[0].name, "Metroid") == 0);

    EXPECT_TRUE(notes_add_page(&notes, "Zelda", "Shrines"));
    EXPECT_TRUE(notes_add_page(&notes, "Zelda", "Armor ## 2"));
    EXPECT_TRUE(!notes_add_page(&notes, "Zelda", "shrines"));
    EXPECT_TRUE(!notes_add_page(&notes, "Gone", "Page"));
    EXPECT_TRUE(notes.text != NULL && SDL_strcmp(notes.open.page, "Armor ## 2") == 0);

    // A page switch saves, and the delay holds without one.
    type_note(&notes, "Pok\xC3\xA9mon\nline 2");
    notes_save_if_due(&notes, NOTES_SAVE_DELAY_NS - 1, false);
    EXPECT_TRUE(notes.is_dirty);
    const NotesKey shrines = {"Zelda", "Shrines"};
    EXPECT_TRUE(notes_open_page(&notes, &shrines) && !notes.is_dirty);
    EXPECT_TRUE(is_note_text(folder, "Zelda/Armor ## 2.md", "Pok\xC3\xA9mon\nline 2"));
    type_note(&notes, "one");
    notes_save_if_due(&notes, NOTES_SAVE_DELAY_NS, false);
    EXPECT_TRUE(is_note_text(folder, "Zelda/Shrines.md", "one"));
    type_note(&notes, "two");
    notes_save_if_due(&notes, 0, true); // The panel closed.
    EXPECT_TRUE(is_note_text(folder, "Zelda/Shrines.md", "two"));

    // Pins go first, then names. Recents hold the last opened first.
    EXPECT_TRUE(SDL_strcmp(notes.sections[1].pages[0], "Armor ## 2") == 0);
    const NotesKey zelda = {"Zelda", ""};
    notes_set_pinned(&notes, &zelda, true);
    notes_set_pinned(&notes, &shrines, true);
    EXPECT_TRUE(SDL_strcmp(notes.sections[0].name, "Zelda") == 0 && SDL_strcmp(notes.sections[0].pages[0], "Shrines") == 0);
    EXPECT_TRUE(marks.pin_count == 2 && marks.recent_count == 2 && notes.marks_changed);
    EXPECT_TRUE(SDL_strcmp(marks.recents[0].page, "Shrines") == 0 && SDL_strcmp(marks.recents[1].page, "Armor ## 2") == 0);

    // Renames keep the open page, its unsaved text, pins and recents in step, also when only the case changes.
    type_note(&notes, "three");
    EXPECT_TRUE(!notes_rename(&notes, &shrines, "ARMOR ## 2"));
    EXPECT_TRUE(notes_rename(&notes, &shrines, "shrines"));
    EXPECT_TRUE(notes_rename(&notes, &zelda, "Zelda TotK"));
    EXPECT_TRUE(SDL_strcmp(notes.open.section, "Zelda TotK") == 0 && SDL_strcmp(notes.open.page, "shrines") == 0);
    EXPECT_TRUE(is_note_text(folder, "Zelda TotK/shrines.md", "three"));
    EXPECT_TRUE(notes_is_pinned(&notes, &notes.open) && SDL_strcmp(marks.recents[1].section, "Zelda TotK") == 0);

    // Deleting keeps the files, and does not replace ones deleted before.
    const NotesKey page = notes.open;
    type_note(&notes, "four");
    EXPECT_TRUE(notes_delete(&notes, &page));
    EXPECT_TRUE(notes.text == NULL && marks.pin_count == 1 && marks.recent_count == 1);
    EXPECT_TRUE(is_note_text(folder, "Deleted/Zelda TotK - shrines.md", "four"));
    EXPECT_TRUE(notes_add_page(&notes, "Zelda TotK", "shrines") && notes_delete(&notes, &page));
    EXPECT_TRUE(is_note_text(folder, "Deleted/Zelda TotK - shrines (2).md", ""));
    const NotesKey section = {"Zelda TotK", ""};
    EXPECT_TRUE(notes_delete(&notes, &section));
    EXPECT_TRUE(marks.pin_count == 0 && marks.recent_count == 0 && notes.section_count == 1);
    EXPECT_TRUE(is_note_text(folder, "Deleted/Zelda TotK/Armor ## 2.md", "Pok\xC3\xA9mon\nline 2"));

    // Recents keep the newest NOTES_RECENT_CAPACITY.
    for (int number = 0; number < NOTES_RECENT_CAPACITY + 2; ++number)
    {
        char name[16];
        SDL_snprintf(name, sizeof(name), "Page %d", number);
        EXPECT_TRUE(notes_add_page(&notes, "Metroid", name));
    }
    EXPECT_TRUE(marks.recent_count == NOTES_RECENT_CAPACITY && SDL_strcmp(marks.recents[0].page, "Page 6") == 0);
    EXPECT_TRUE(SDL_strcmp(marks.recents[NOTES_RECENT_CAPACITY - 1].page, "Page 2") == 0);
    notes_free(&notes);
    remove_test_folder(folder);
}

static void test_notes_changed_elsewhere(void)
{
    char folder[512];
    notes_test_folder("elsewhere", folder, sizeof(folder));
    static NotesMarks first_marks;
    static NotesMarks second_marks;
    Notes first;
    Notes second;
    notes_init(&first, folder, &first_marks);
    EXPECT_TRUE(notes_add_section(&first, "Games") && notes_add_page(&first, "Games", "Page"));
    type_note(&first, "start");
    EXPECT_TRUE(notes_save(&first));

    // The first poll opens the last page that still exists.
    second_marks.recents[0] = (NotesKey){"Games", "Gone"};
    second_marks.recents[1] = (NotesKey){"Games", "Page"};
    second_marks.recent_count = 2;
    notes_init(&second, folder, &second_marks);
    Uint64 now_ns = 1;
    notes_poll(&second, now_ns);
    EXPECT_TRUE(second.text != NULL && SDL_strcmp(second.text, "start") == 0);

    // Unedited, a page follows its file.
    type_note(&first, "from first");
    EXPECT_TRUE(notes_save(&first));
    now_ns += NOTES_POLL_INTERVAL_NS;
    notes_poll(&second, now_ns);
    EXPECT_TRUE(SDL_strcmp(second.text, "from first") == 0 && !second.is_dirty);

    // Edited in both: the first save stands, and the second goes to a copy, which stays open.
    type_note(&first, "first again");
    type_note(&second, "second");
    EXPECT_TRUE(notes_save(&first) && notes_save(&second));
    EXPECT_TRUE(is_note_text(folder, "Games/Page.md", "first again") && is_note_text(folder, "Games/Page (copy).md", "second"));
    EXPECT_TRUE(SDL_strcmp(second.open.page, "Page (copy)") == 0 && second.message[0] != '\0');
    type_note(&second, "second more");
    EXPECT_TRUE(notes_save(&second) && is_note_text(folder, "Games/Page (copy).md", "second more"));

    // Deleted elsewhere: an unedited page closes, an edited one is written again.
    const NotesKey section = {"Games", ""};
    type_note(&first, "kept");
    EXPECT_TRUE(notes_delete(&second, &section));
    EXPECT_TRUE(notes_save(&first) && is_note_text(folder, "Games/Page.md", "kept"));
    EXPECT_TRUE(notes_delete(&second, &section));
    notes_poll(&first, 1);
    notes_poll(&first, 1 + NOTES_POLL_INTERVAL_NS);
    EXPECT_TRUE(first.text == NULL && first.message[0] != '\0');

    // Other editors: a byte order mark and CRLF are read, other encodings are refused and left alone.
    EXPECT_TRUE(notes_add_section(&first, "Games"));
    char path[1024];
    SDL_snprintf(path, sizeof(path), "%s/Games/Notepad.md", folder);
    EXPECT_TRUE(write_text_file(path, "\xEF\xBB\xBF" "a\r\nb\rc \xEF\xBF\xBD"));
    const NotesKey notepad = {"Games", "Notepad"};
    EXPECT_TRUE(notes_open_page(&first, &notepad) && SDL_strcmp(first.text, "a\nb\nc \xEF\xBF\xBD") == 0);
    SDL_snprintf(path, sizeof(path), "%s/Games/Ansi.md", folder);
    EXPECT_TRUE(write_text_file(path, "caf\xE9"));
    const NotesKey ansi = {"Games", "Ansi"};
    EXPECT_TRUE(!notes_open_page(&first, &ansi) && SDL_strcmp(first.open.page, "Notepad") == 0);

    // Tasks of other editors, and lines that only look like one.
    const char* const open_tasks[] = {"- [ ] a", "* [ ]", "  + [ ] b", "12. [ ] c", "3) [ ] d", "\t- [ ] e"};
    for (size_t index = 0; index < SDL_arraysize(open_tasks); ++index)
    {
        NotesTask task;
        EXPECT_TRUE(notes_parse_task(open_tasks[index], SDL_strlen(open_tasks[index]), &task) && !task.is_done);
    }
    const char* const other_lines[] = {"", "-", "- a", "-[ ] a", "- [] a", "- [y] a", "- [ ]a", "[ ] a", "- [x", "1 [ ] a", "a - [ ] b"};
    for (size_t index = 0; index < SDL_arraysize(other_lines); ++index)
    {
        NotesTask task;
        EXPECT_TRUE(!notes_parse_task(other_lines[index], SDL_strlen(other_lines[index]), &task));
    }

    // A save that fails keeps the text, refuses to leave the page, and works once the cause is gone.
    SDL_snprintf(path, sizeof(path), "%s/Games/Notepad.md", folder);
    EXPECT_TRUE(SDL_RemovePath(path) && SDL_CreateDirectory(path));
    type_note(&first, "typed");
    notes_save_if_due(&first, 0, true);
    EXPECT_TRUE(first.is_dirty && first.save_error[0] != '\0' && first.next_save_ns > 0);
    EXPECT_TRUE(!notes_add_section(&first, "Other") && SDL_strcmp(first.text, "typed") == 0);
    EXPECT_TRUE(SDL_RemovePath(path));
    notes_save_if_due(&first, first.next_save_ns, false);
    EXPECT_TRUE(!first.is_dirty && first.save_error[0] == '\0' && is_note_text(folder, "Games/Notepad.md", "typed"));

    notes_free(&first);
    notes_free(&second);
    remove_test_folder(folder);
}

static void test_notes_checklist(void)
{
    char folder[512];
    notes_test_folder("checklist", folder, sizeof(folder));
    static NotesMarks marks;
    Notes notes;
    notes_init(&notes, folder, &marks);
    EXPECT_TRUE(notes_add_section(&notes, "Games") && notes_add_page(&notes, "Games", "Todo") && !notes.is_checklist);

    EXPECT_TRUE(!notes_add_task(&notes, "   ", 0) && !notes.is_dirty);
    EXPECT_TRUE(notes_add_task(&notes, "first", 0) && notes_add_task(&notes, " second", 0));
    EXPECT_TRUE(SDL_strcmp(notes.text, "- [ ] first\n- [ ] second") == 0 && notes.is_dirty);
    notes_toggle_task(&notes, 3, 0);
    EXPECT_TRUE(notes_save(&notes) && is_note_text(folder, "Games/Todo.md", "- [x] first\n- [ ] second"));
    notes_toggle_task(&notes, 3, 0);
    EXPECT_TRUE(SDL_strcmp(notes.text, "- [ ] first\n- [ ] second") == 0);

    // New items stay in the list when text follows it.
    type_note(&notes, "Head\n- [X] a\n\nafter");
    EXPECT_TRUE(notes_add_task(&notes, "b", 0) && SDL_strcmp(notes.text, "Head\n- [X] a\n- [ ] b\n\nafter") == 0);
    type_note(&notes, "Only text");
    EXPECT_TRUE(notes_add_task(&notes, "b", 0) && SDL_strcmp(notes.text, "Only text\n- [ ] b") == 0);

    // A page with tasks opens as a checklist, one without opens as text.
    const NotesKey todo = {"Games", "Todo"};
    EXPECT_TRUE(notes_add_page(&notes, "Games", "Text") && !notes.is_checklist);
    EXPECT_TRUE(notes_open_page(&notes, &todo) && notes.is_checklist);

    // Pages of the first test builds are renamed, and never over a page that exists.
    char path[1024];
    SDL_snprintf(path, sizeof(path), "%s/Games/Old.txt", folder);
    EXPECT_TRUE(write_text_file(path, "old"));
    SDL_snprintf(path, sizeof(path), "%s/Games/Text.TXT", folder);
    EXPECT_TRUE(write_text_file(path, "other"));
    notes_poll(&notes, 1);
    const NotesKey old_page = {"Games", "Old"};
    EXPECT_TRUE(notes_has_page(&notes, &old_page) && notes.sections[0].page_count == 4);
    EXPECT_TRUE(is_note_text(folder, "Games/Old.md", "old") && is_note_text(folder, "Games/Text.md", ""));
    EXPECT_TRUE(is_note_text(folder, "Games/Text (copy).md", "other") && !SDL_GetPathInfo(path, NULL));

    notes_free(&notes);
    remove_test_folder(folder);
}

static void test_settings_corrupt_and_interrupted_files(void)
{
    char folder[512];
    char path[600];
    char backup_path[620];
    char temporary_path[640];
    settings_test_paths("corrupt", folder, sizeof(folder), path, sizeof(path));
    SDL_snprintf(backup_path, sizeof(backup_path), "%s.bak", path);
    SDL_snprintf(temporary_path, sizeof(temporary_path), "%s.%" SDL_PRIu64 ".tmp", path,
                 (Uint64)SDL_GetCurrentThreadID());

    // Truncated JSON, as a write without the temporary file could leave: kept as .bak, defaults used.
    EXPECT_TRUE(write_text_file(path, "{\"version\": 1, \"profiles\": [{\"name\": \"Half"));
    SettingsStore store;
    Settings settings;
    settings_store_init(&store, path);
    settings_set_defaults(&settings);
    EXPECT_TRUE(!settings_store_load(&store, &settings));
    EXPECT_TRUE(path_exists(backup_path) && !path_exists(path));
    EXPECT_TRUE(store.profile_count == 0 && settings.overlay_visible && SDL_strcmp(store.path, path) == 0);
    settings_store_free(&store);

    // A crash between writing the temporary file and the rename leaves the old file whole. Its
    // leftover is ignored on load, and the next save's own temporary file is gone after the rename.
    EXPECT_TRUE(write_text_file(path, "{\"version\": 1, \"video_device\": \"Old\", \"overlay_visible\": false}"));
    char leftover_path[640];
    SDL_snprintf(leftover_path, sizeof(leftover_path), "%s.1.tmp", path); // Another process's crash.
    EXPECT_TRUE(write_text_file(leftover_path, "{\"version\": 1, \"video_dev"));
    settings_store_init(&store, path);
    settings_set_defaults(&settings);
    EXPECT_TRUE(settings_store_load(&store, &settings));
    EXPECT_TRUE(SDL_strcmp(store.video_device_name, "Old") == 0 && !settings.overlay_visible);
    SDL_strlcpy(store.video_device_name, "New", sizeof(store.video_device_name));
    EXPECT_TRUE(settings_store_save(&store, &settings));
    EXPECT_TRUE(!path_exists(temporary_path));
    SDL_RemovePath(leftover_path);
    settings_store_free(&store);
    settings_store_init(&store, path);
    settings_set_defaults(&settings);
    EXPECT_TRUE(settings_store_load(&store, &settings));
    EXPECT_TRUE(SDL_strcmp(store.video_device_name, "New") == 0);
    settings_store_free(&store);

    // Valid JSON with bad fields: those fields keep defaults, the rest loads, the file is not moved.
    EXPECT_TRUE(write_text_file(path, "{\"video_device\": 5, \"overlay_visible\": false, "
                                      "\"hide_button_ignores_mouse_seconds\": -1, \"profiles\": ["
                                      "{\"name\": \"A\", \"device\": \"Dev\", \"range\": \"sideways\", \"matrix\": \"709\","
                                      " \"audio_delay_ms\": 9000, \"mode\": {\"width\": 1920}},"
                                      " 42]}"));
    SDL_RemovePath(backup_path);
    settings_store_init(&store, path);
    settings_set_defaults(&settings);
    EXPECT_TRUE(settings_store_load(&store, &settings));
    EXPECT_NEAR(settings.hide_button_ignores_mouse_seconds, 3.5, 1e-6);
    EXPECT_TRUE(!path_exists(backup_path));
    EXPECT_TRUE(store.video_device_name[0] == '\0' && !settings.overlay_visible);
    EXPECT_TRUE(store.profile_count == 1);
    if (store.profile_count == 1)
    {
        const DeviceProfile* profile = &store.profiles[0];
        EXPECT_TRUE(profile->range_override == COLOR_RANGE_UNKNOWN && profile->matrix_override == COLOR_MATRIX_BT709);
        EXPECT_TRUE(profile->audio_delay_ms == 0 && profile->manual_mode.format == SDL_PIXELFORMAT_UNKNOWN);
    }
    settings_store_free(&store);

    // Not an object at all is corrupt too.
    EXPECT_TRUE(write_text_file(path, "[1, 2, 3]"));
    settings_store_init(&store, path);
    EXPECT_TRUE(!settings_store_load(&store, &settings));
    EXPECT_TRUE(path_exists(backup_path));
    settings_store_free(&store);
}

// Two instances share one settings file (issue 64). Each save keeps the other's edits.
static DeviceProfile* find_profile(SettingsStore* store, const char* name)
{
    for (int profile_index = 0; profile_index < store->profile_count; ++profile_index)
    {
        if (SDL_strcmp(store->profiles[profile_index].name, name) == 0)
        {
            return &store->profiles[profile_index];
        }
    }
    return NULL;
}

static void remove_profile(SettingsStore* store, const char* name)
{
    DeviceProfile* profile = find_profile(store, name);
    if (profile != NULL)
    {
        const int profile_index = (int)(profile - store->profiles);
        SDL_memmove(profile, profile + 1, (size_t)(store->profile_count - profile_index - 1) * sizeof(DeviceProfile));
        --store->profile_count;
    }
}

static void test_settings_two_instances(void)
{
    char folder[512];
    char path[600];
    settings_test_paths("two_instances", folder, sizeof(folder), path, sizeof(path));
    EXPECT_TRUE(write_text_file(path, "{\"version\": 1, \"screenshot_folder\": \"S0\", \"profile_use_counter\": 3,"
                                      " \"profiles\": ["
                                      "{\"name\": \"Card A\", \"device\": \"Card A\", \"last_used\": 1, \"audio_delay_ms\": 10},"
                                      "{\"name\": \"Card B\", \"device\": \"Card B\", \"last_used\": 2, \"audio_delay_ms\": 20},"
                                      "{\"name\": \"Old\", \"device\": \"Card A\", \"last_used\": 3, \"audio_delay_ms\": 30}]}"));

    SettingsStore first_store;
    SettingsStore second_store;
    Settings first;
    Settings second;
    settings_store_init(&first_store, path);
    settings_store_init(&second_store, path);
    settings_set_defaults(&first);
    settings_set_defaults(&second);
    EXPECT_TRUE(settings_store_load(&first_store, &first));
    EXPECT_TRUE(settings_store_load(&second_store, &second));
    EXPECT_TRUE(first_store.profile_count == 3 && second_store.profile_count == 3);

    // Nothing changed on disk: a save writes this instance's values as they are.
    first.overlay_visible = false;
    EXPECT_TRUE(settings_store_save(&first_store, &first));

    // The first instance edits its card's profile and deletes one. The second edits its own card's
    // profile, a field and renames Old, starting from the file as it was before the first saved.
    find_profile(&first_store, "Card A")->audio_delay_ms = 111;
    remove_profile(&first_store, "Old");
    first_store.use_counter = 5;
    EXPECT_TRUE(settings_store_save(&first_store, &first));
    find_profile(&second_store, "Card B")->audio_delay_ms = 222;
    SDL_strlcpy(second.screenshot_folder, "S1", sizeof(second.screenshot_folder));
    DeviceProfile* renamed = find_profile(&second_store, "Old");
    EXPECT_TRUE(renamed != NULL);
    if (renamed != NULL)
    {
        SDL_strlcpy(renamed->name, "New", sizeof(renamed->name));
    }
    EXPECT_TRUE(settings_store_save(&second_store, &second));

    // The second instance renamed Old to New: its own edit (New) wins, and the first's delete of the
    // unchanged Old stands.
    SettingsStore check_store;
    Settings check;
    settings_store_init(&check_store, path);
    settings_set_defaults(&check);
    EXPECT_TRUE(settings_store_load(&check_store, &check));
    EXPECT_TRUE(check_store.profile_count == 3);
    EXPECT_TRUE(find_profile(&check_store, "Card A") != NULL && find_profile(&check_store, "Card A")->audio_delay_ms == 111);
    EXPECT_TRUE(find_profile(&check_store, "Card B") != NULL && find_profile(&check_store, "Card B")->audio_delay_ms == 222);
    EXPECT_TRUE(find_profile(&check_store, "New") != NULL && find_profile(&check_store, "Old") == NULL);
    EXPECT_TRUE(!check.overlay_visible && SDL_strcmp(check.screenshot_folder, "S1") == 0);
    EXPECT_TRUE(check_store.use_counter == 5);
    settings_store_free(&check_store);

    // A later save from the first instance, which still holds the old Card B and S0 in memory, keeps
    // the second's values because the first never changed them.
    first.fullscreen = true;
    EXPECT_TRUE(settings_store_save(&first_store, &first));
    settings_store_init(&check_store, path);
    settings_set_defaults(&check);
    EXPECT_TRUE(settings_store_load(&check_store, &check));
    EXPECT_TRUE(check_store.profile_count == 3 && find_profile(&check_store, "New") != NULL);
    EXPECT_TRUE(find_profile(&check_store, "Card B") != NULL && find_profile(&check_store, "Card B")->audio_delay_ms == 222);
    EXPECT_TRUE(check.fullscreen && SDL_strcmp(check.screenshot_folder, "S1") == 0);
    settings_store_free(&check_store);

    settings_store_free(&first_store);
    settings_store_free(&second_store);
    SDL_RemovePath(path);
    SDL_RemovePath(folder);
}

static void test_settings_profiles(void)
{
    SDL_CameraSpec card_modes[] = {make_spec(SDL_PIXELFORMAT_NV12, 1920, 1080, 60), make_spec(SDL_PIXELFORMAT_NV12, 1280, 720, 60)};
    card_modes[1].colorspace = SDL_COLORSPACE_BT709_LIMITED; // Not saved in the file, must still match.
    SDL_CameraSpec webcam_modes[] = {make_spec(SDL_PIXELFORMAT_MJPG, 1280, 720, 30)};
    CameraEntry cameras[3];
    SDL_zeroa(cameras);
    cameras[0].id = 1;
    SDL_strlcpy(cameras[0].name, "Game Capture 4K X", sizeof(cameras[0].name));
    cameras[0].modes = card_modes;
    cameras[0].mode_count = 2;
    cameras[1].id = 2;
    SDL_strlcpy(cameras[1].name, "Webcam", sizeof(cameras[1].name));
    cameras[1].modes = webcam_modes;
    cameras[1].mode_count = 1;
    cameras[2] = cameras[0]; // A second identical card.
    cameras[2].id = 3;
    AudioDeviceEntry outputs[] = {{10, "Speakers"}, {11, "Headphones"}};
    DeviceCatalog catalog;
    SDL_zero(catalog);
    catalog.cameras = cameras;
    catalog.camera_count = 3;
    catalog.playback_devices = outputs;
    catalog.playback_device_count = 2;

    SettingsStore store;
    settings_store_init(&store, "unused");
    Settings settings;
    settings_set_defaults(&settings);
    Settings previous = settings;
#define APPLY(record_device_names)                                                                          \
    do                                                                                                       \
    {                                                                                                        \
        settings_store_apply_changes(&store, &settings, &previous, &catalog, record_device_names, 1000); \
        previous = settings;                                                                                 \
    } while (0)

    // A device with no profile: per-device values reset, nothing created until an edit.
    settings.audio_delay_ms = 55;
    settings.camera_id = 1;
    APPLY(true);
    EXPECT_TRUE(settings.active_profile_index == -1 && settings.audio_delay_ms == 0 && store.profile_count == 0);
    EXPECT_TRUE(SDL_strcmp(store.video_device_name, "Game Capture 4K X") == 0);

    // The first edit creates a profile named after the device and bound to it.
    settings.audio_delay_ms = 80;
    APPLY(true);
    EXPECT_TRUE(store.profile_count == 1 && settings.active_profile_index == 0);
    EXPECT_TRUE(SDL_strcmp(store.profiles[0].device_name, "Game Capture 4K X") == 0 && store.profiles[0].audio_delay_ms == 80);
    EXPECT_TRUE(store.is_dirty);

    // Later edits write back, rename renames.
    settings.manual_mode = card_modes[1];
    SDL_strlcpy(settings.profile_name, "Console", sizeof(settings.profile_name));
    APPLY(true);
    EXPECT_TRUE(SDL_memcmp(&store.profiles[0].manual_mode, &card_modes[1], sizeof(SDL_CameraSpec)) == 0);
    EXPECT_TRUE(SDL_strcmp(store.profiles[0].name, "Console") == 0);

    // Save as new: a copy with a free name, now active and most recent.
    settings.profile_request = PROFILE_REQUEST_SAVE_AS_NEW;
    APPLY(true);
    EXPECT_TRUE(store.profile_count == 2 && settings.active_profile_index == 1);
    EXPECT_TRUE(SDL_strcmp(store.profiles[1].name, "Console 2") == 0 && settings.profile_request == PROFILE_REQUEST_NONE);
    settings.audio_delay_ms = 140;
    APPLY(true);
    EXPECT_TRUE(store.profiles[1].audio_delay_ms == 140 && store.profiles[0].audio_delay_ms == 80);

    settings.picture.saturation = 1.5f;
    APPLY(true);
    EXPECT_TRUE(store.profiles[1].picture.saturation == 1.5f && store.profiles[0].picture.saturation == 1.0f);

    // Switching away and back applies the most recently used profile for that device.
    settings.camera_id = 2;
    APPLY(true);
    EXPECT_TRUE(settings.active_profile_index == -1 && settings.audio_delay_ms == 0 && settings.manual_mode.format == 0);
    EXPECT_TRUE(picture_adjustments_are_default(&settings.picture));
    settings.camera_id = 1;
    APPLY(true);
    EXPECT_TRUE(settings.active_profile_index == 1 && settings.audio_delay_ms == 140);
    EXPECT_TRUE(settings.picture.saturation == 1.5f);
    EXPECT_TRUE(SDL_strcmp(settings.profile_name, "Console 2") == 0);

    // Picking the other profile loads it and makes it the most recent for this device.
    settings.active_profile_index = 0;
    APPLY(true);
    EXPECT_TRUE(settings.audio_delay_ms == 80 && SDL_memcmp(&settings.manual_mode, &card_modes[1], sizeof(SDL_CameraSpec)) == 0);
    EXPECT_TRUE(settings_store_pick_profile(&store, "Game Capture 4K X") == 0);

    // The identical second card gets the same profile, and using a profile on it rebinds that profile.
    settings.camera_id = 3;
    APPLY(true);
    EXPECT_TRUE(settings.active_profile_index == 0 && settings.audio_delay_ms == 80);

    // A profile mode the device does not offer falls back to Auto, the profile keeps it.
    settings.camera_id = 2;
    APPLY(true);
    settings.active_profile_index = 0;
    APPLY(true);
    EXPECT_TRUE(settings.manual_mode.format == SDL_PIXELFORMAT_UNKNOWN && settings.audio_delay_ms == 80);
    EXPECT_TRUE(store.profiles[0].manual_mode.format == SDL_PIXELFORMAT_NV12);
    EXPECT_TRUE(SDL_strcmp(store.profiles[0].device_name, "Webcam") == 0);

    // Delete removes the active profile and keeps the live values.
    settings.profile_request = PROFILE_REQUEST_DELETE;
    APPLY(true);
    EXPECT_TRUE(store.profile_count == 1 && settings.active_profile_index == -1 && settings.audio_delay_ms == 80);
    EXPECT_TRUE(SDL_strcmp(store.profiles[0].name, "Console 2") == 0);

    // Device names: the user's change is recorded, the app's fallback is not.
    settings.audio_output_id = 11;
    APPLY(true);
    EXPECT_TRUE(SDL_strcmp(store.audio_output_name, "Headphones") == 0);
    settings.audio_output_id = 0;
    settings.camera_id = 1;
    APPLY(false);
    EXPECT_TRUE(SDL_strcmp(store.audio_output_name, "Headphones") == 0 && SDL_strcmp(store.video_device_name, "Webcam") == 0);
    // Choosing system default on purpose is recorded as an empty name.
    settings.audio_output_id = 11;
    APPLY(true);
    settings.audio_output_id = 0;
    APPLY(true);
    EXPECT_TRUE(store.audio_output_name[0] == '\0');
    // Window mode is global: a change marks the file dirty and leaves the profile alone.
    store.is_dirty = false;
    settings.exclusive_fullscreen = true;
    APPLY(false);
    EXPECT_TRUE(store.is_dirty && store.profiles[settings.active_profile_index].audio_delay_ms == settings.audio_delay_ms);
#undef APPLY

    // Debounced save: not before the delay. The path is invalid, so the failed save clears the flag.
    store.is_dirty = false;
    settings_store_mark_dirty(&store, 1000);
    settings_store_save_if_due(&store, &settings, 1000 + SETTINGS_SAVE_DELAY_NS - 1);
    EXPECT_TRUE(store.is_dirty);
    settings_store_free(&store);
}

static void test_replay_still(void)
{
    CaptureReplaySource source;

    // Planes as --dump-yuv writes them, round-tripped exactly. Written to the working directory.
    Uint8 luma[6 * 4];
    Uint8 chroma[3 * 2 * 2];
    for (size_t index = 0; index < sizeof(luma); ++index)
    {
        luma[index] = (Uint8)(index * 7);
    }
    for (size_t index = 0; index < sizeof(chroma); ++index)
    {
        chroma[index] = (Uint8)(200 - index);
    }
    EXPECT_TRUE(SDL_SaveFile("still_test_luma_6x4.raw", luma, sizeof(luma)));
    EXPECT_TRUE(SDL_SaveFile("still_test_cbcr_3x2.raw", chroma, sizeof(chroma)));
    EXPECT_TRUE(capture_replay_source_load("still_test_luma_6x4.raw", CAPTURE_REPLAY_END_LOOP, &source));
    EXPECT_TRUE(source.spec.format == SDL_PIXELFORMAT_NV12 && source.spec.width == 6 && source.spec.height == 4);
    EXPECT_TRUE(source.spec.framerate_numerator == CAPTURE_REPLAY_STILL_FRAME_RATE);
    EXPECT_TRUE(!capture_replay_source_is_container(&source) && source.audio_stream == NULL);
    EXPECT_TRUE(source.planes.chroma_width == 3 && source.planes.chroma_height == 2);
    EXPECT_TRUE(source.planes.luma_plane != NULL && SDL_memcmp(source.planes.luma_plane, luma, sizeof(luma)) == 0);
    EXPECT_TRUE(source.planes.chroma_plane != NULL && SDL_memcmp(source.planes.chroma_plane, chroma, sizeof(chroma)) == 0);
    EXPECT_TRUE(SDL_strcmp(source.name, "still_test_luma_6x4.raw") == 0);

    // The replay source becomes the first catalog entry with its one mode, which Auto picks.
    DeviceCatalog catalog;
    SDL_zero(catalog);
    EXPECT_TRUE(device_catalog_add_replay_source(&catalog, &source));
    const CameraEntry* entry = device_catalog_find_camera(&catalog, CAPTURE_REPLAY_SOURCE_ID);
    EXPECT_TRUE(entry == &catalog.cameras[0] && entry->mode_count == 1 && entry->preferred_mode_index == 0);
    EXPECT_TRUE(entry != NULL && SDL_strcmp(entry->name, "File: still_test_luma_6x4.raw") == 0);
    // No audio, so no audio entry.
    EXPECT_TRUE(device_catalog_add_replay_audio(&catalog, &source) && catalog.recording_device_count == 0);
    device_catalog_free(&catalog);
    capture_replay_source_free(&source);

    // Wrong luma size, missing chroma file and an unrecognized name all fail cleanly.
    EXPECT_TRUE(SDL_SaveFile("still_test_luma_8x4.raw", luma, sizeof(luma)));
    EXPECT_TRUE(!capture_replay_source_load("still_test_luma_8x4.raw", CAPTURE_REPLAY_END_LOOP, &source));
    EXPECT_TRUE(SDL_SaveFile("still_lone_luma_6x4.raw", luma, sizeof(luma)));
    EXPECT_TRUE(!capture_replay_source_load("still_lone_luma_6x4.raw", CAPTURE_REPLAY_END_LOOP, &source));
    EXPECT_TRUE(SDL_SaveFile("still_unnamed.raw", luma, sizeof(luma)));
    EXPECT_TRUE(!capture_replay_source_load("still_unnamed.raw", CAPTURE_REPLAY_END_LOOP, &source));
    EXPECT_TRUE(!capture_replay_source_load("still_does_not_exist.mjpg", CAPTURE_REPLAY_END_LOOP, &source));
    EXPECT_TRUE(source.planes.luma_plane == NULL && source.packet == NULL);

    // A capture card style MJPEG packet: 4:2:2, full range, flat mid gray. Decoding needs FFmpeg.
    const char* mjpeg_path = CAPTURE_VIEWER_TEST_DATA_DIR "/still_gray_64x32_422.mjpg";
    const bool mjpeg_loaded = capture_replay_source_load(mjpeg_path, CAPTURE_REPLAY_END_LOOP, &source);
    EXPECT_TRUE(mjpeg_loaded == capture_has_mjpeg_support());
    if (mjpeg_loaded)
    {
        EXPECT_TRUE(source.spec.format == SDL_PIXELFORMAT_MJPG && source.spec.width == 64 && source.spec.height == 32);
        EXPECT_TRUE(source.planes.chroma_width == 32 && source.planes.chroma_height == 32);
        EXPECT_TRUE(source.planes.reported_range == COLOR_RANGE_FULL);
        EXPECT_TRUE(source.packet != NULL && source.packet_size > 0);
        int largest_error = 0;
        for (size_t index = 0; index < (size_t)64 * 32; ++index)
        {
            largest_error = SDL_max(largest_error, SDL_abs((int)source.planes.luma_plane[index] - 128));
        }
        for (size_t index = 0; index < (size_t)32 * 32 * 2; ++index)
        {
            largest_error = SDL_max(largest_error, SDL_abs((int)source.planes.chroma_plane[index] - 128));
        }
        EXPECT_TRUE(largest_error <= 1);
        capture_replay_source_free(&source);
    }
}

static void test_jpeg_quantization(void)
{
    Uint16 luma[CAPTURE_JPEG_BLOCK_COEFFICIENTS];
    Uint16 chroma[CAPTURE_JPEG_BLOCK_COEFFICIENTS];

    // A hand-built header: an 8-bit table in slot 0 (zigzag index i holds i + 1), a 16-bit table in slot 1
    // (zigzag index i holds 300 + i), and a frame header whose luma uses slot 0 and chroma slot 1.
    Uint8 packet[2 + (4 + 1 + 64) + (4 + 1 + 128) + (2 + 2 + 6 + 3 * 3) + 4];
    size_t length = 0;
    packet[length++] = 0xFF;
    packet[length++] = 0xD8;
    packet[length++] = 0xFF;
    packet[length++] = 0xDB;
    packet[length++] = 0x00;
    packet[length++] = 2 + 1 + 64;
    packet[length++] = 0x00;
    for (int index = 0; index < 64; ++index)
    {
        packet[length++] = (Uint8)(index + 1);
    }
    packet[length++] = 0xFF;
    packet[length++] = 0xDB;
    packet[length++] = 0x00;
    packet[length++] = 2 + 1 + 128;
    packet[length++] = 0x11;
    for (int index = 0; index < 64; ++index)
    {
        packet[length++] = (Uint8)((300 + index) >> 8);
        packet[length++] = (Uint8)((300 + index) & 0xFF);
    }
    const Uint8 frame_header[] = {0xFF, 0xC0, 0x00, 17,   8,    0x00, 0x10, 0x00, 0x10, 3,
                                  1,    0x21, 0,    2,    0x11, 1,    3,    0x11, 1};
    SDL_memcpy(packet + length, frame_header, sizeof(frame_header));
    length += sizeof(frame_header);
    const Uint8 scan_start[] = {0xFF, 0xDA, 0x00, 0x02};
    SDL_memcpy(packet + length, scan_start, sizeof(scan_start));
    length += sizeof(scan_start);
    EXPECT_TRUE(length == sizeof(packet));

    EXPECT_TRUE(capture_parse_jpeg_quantization(packet, length, luma, chroma));
    // Zigzag index 1 is natural index 1, zigzag 2 is natural 8, zigzag 63 is natural 63.
    EXPECT_TRUE(luma[0] == 1 && luma[1] == 2 && luma[8] == 3 && luma[63] == 64);
    EXPECT_TRUE(chroma[0] == 300 && chroma[1] == 301 && chroma[8] == 302 && chroma[63] == 363);

    // Truncated inside the second table, and a frame header naming an undefined slot, both fail.
    EXPECT_TRUE(!capture_parse_jpeg_quantization(packet, 40 + 64, luma, chroma));
    packet[2 + 69 + 133 + 12] = 0x02; // Luma component's slot -> 2.
    EXPECT_TRUE(!capture_parse_jpeg_quantization(packet, length, luma, chroma));
    EXPECT_TRUE(!capture_parse_jpeg_quantization(packet, 1, luma, chroma));

    // The committed card-style packet: one table that every component uses.
    size_t file_size = 0;
    Uint8* file = (Uint8*)SDL_LoadFile(CAPTURE_VIEWER_TEST_DATA_DIR "/still_gray_64x32_422.mjpg", &file_size);
    EXPECT_TRUE(file != NULL);
    if (file != NULL)
    {
        EXPECT_TRUE(capture_parse_jpeg_quantization(file, file_size, luma, chroma));
        EXPECT_TRUE(luma[0] == 8 && luma[1] == 4 && luma[8] == 4 && luma[63] == 20);
        EXPECT_TRUE(SDL_memcmp(luma, chroma, sizeof(luma)) == 0);
        SDL_free(file);
    }

    // Quality 75: half the standard's example steps.
    capture_default_jpeg_quantization(luma, chroma);
    EXPECT_TRUE(luma[0] == 8 && luma[1] == 6 && luma[63] == 50);
    EXPECT_TRUE(chroma[0] == 9 && chroma[63] == 50);
}

static void test_replay_timing_helpers(void)
{
    // 59.94 fps: frame 60000 lands exactly on 1001 s, with no accumulated rounding.
    const SDL_CameraSpec ntsc = make_spec(SDL_PIXELFORMAT_NV12, 1920, 1080, 60);
    SDL_CameraSpec spec = ntsc;
    spec.framerate_numerator = 60000;
    spec.framerate_denominator = 1001;
    EXPECT_TRUE(capture_replay_frame_time_ns(&spec, 0) == 0);
    EXPECT_TRUE(capture_replay_frame_time_ns(&spec, 1) == 16683333);
    EXPECT_TRUE(capture_replay_frame_time_ns(&spec, 60000) == 1001 * SDL_NS_PER_SECOND);

    // NV12 64x36 packed tightly, then with rows padded to 80 bytes. YUY2 needs 2 bytes per pixel.
    int pitch = 0;
    EXPECT_TRUE(capture_replay_raw_pitch(SDL_PIXELFORMAT_NV12, 64, 36, 64 * 54, &pitch) && pitch == 64);
    EXPECT_TRUE(capture_replay_raw_pitch(SDL_PIXELFORMAT_NV12, 64, 36, 80 * 54, &pitch) && pitch == 80);
    EXPECT_TRUE(!capture_replay_raw_pitch(SDL_PIXELFORMAT_NV12, 64, 36, 64 * 36, &pitch));
    EXPECT_TRUE(capture_replay_raw_pitch(SDL_PIXELFORMAT_YUY2, 64, 36, 128 * 36, &pitch) && pitch == 128);
    EXPECT_TRUE(!capture_replay_raw_pitch(SDL_PIXELFORMAT_YUY2, 64, 36, 64 * 36, &pitch));
    EXPECT_TRUE(!capture_replay_raw_pitch(SDL_PIXELFORMAT_YUY2, 64, 36, 128 * 36 + 1, &pitch));

    // 48 kHz stereo 16-bit: 4 bytes per sample frame, whole frames only, capped at the file's audio.
    CaptureReplaySource source;
    SDL_zero(source);
    source.audio_spec.format = SDL_AUDIO_S16LE;
    source.audio_spec.channels = 2;
    source.audio_spec.freq = 48000;
    source.audio_byte_count = 96000;
    EXPECT_TRUE(capture_replay_audio_bytes_at(&source, SDL_NS_PER_SECOND / 100) == 1920);
    EXPECT_TRUE(capture_replay_audio_bytes_at(&source, 10000) == 0);
    EXPECT_TRUE(capture_replay_audio_bytes_at(&source, 30000) == 4);
    EXPECT_TRUE(capture_replay_audio_bytes_at(&source, 10 * SDL_NS_PER_SECOND) == 96000);
}

// Issue #55: the ShadowCast pads 1080p60 with 4-byte start-then-end-of-image packets between real frames.
static void test_mjpeg_empty_packets(void)
{
    const Uint8 empty[] = {0xFF, 0xD8, 0xFF, 0xD9};
    EXPECT_TRUE(!capture_mjpeg_packet_has_scan(empty, sizeof(empty)));
    // Headers but no scan, with a fill byte before the end-of-image marker.
    const Uint8 headers_only[] = {0xFF, 0xD8, 0xFF, 0xDB, 0x00, 0x04, 0x00, 0x00, 0xFF, 0xFF, 0xD9};
    EXPECT_TRUE(!capture_mjpeg_packet_has_scan(headers_only, sizeof(headers_only)));
    // A real frame's header walk reaches start-of-scan, also through a restart-interval segment.
    const Uint8 with_scan[] = {0xFF, 0xD8, 0xFF, 0xDD, 0x00, 0x04, 0x00, 0x10, 0xFF, 0xDA, 0x00, 0x02, 0x12, 0xFF, 0xD9};
    EXPECT_TRUE(capture_mjpeg_packet_has_scan(with_scan, sizeof(with_scan)));
    // Malformed or cut-short packets go to the decoder, which reports them.
    const Uint8 not_jpeg[] = {0x00, 0x00, 0xFF, 0xD9};
    EXPECT_TRUE(capture_mjpeg_packet_has_scan(not_jpeg, sizeof(not_jpeg)));
    const Uint8 cut_short[] = {0xFF, 0xD8, 0xFF, 0xDB, 0x00, 0x43, 0x00};
    EXPECT_TRUE(capture_mjpeg_packet_has_scan(cut_short, sizeof(cut_short)));
    const Uint8 bad_length[] = {0xFF, 0xD8, 0xFF, 0xDB, 0x00, 0x01, 0xFF, 0xD9};
    EXPECT_TRUE(capture_mjpeg_packet_has_scan(bad_length, sizeof(bad_length)));
    EXPECT_TRUE(capture_mjpeg_packet_has_scan(empty, 2));
}

static void test_replay_avi_load(void)
{
    // Files from tools/generate_test_frames.sh: 0.5 s of testsrc2 at 64x36.
    CaptureReplaySource source;
    EXPECT_TRUE(capture_replay_source_load(CAPTURE_VIEWER_TEST_DATA_DIR "/replay_nv12_64x36_30fps_tone.avi",
                                           CAPTURE_REPLAY_END_LOOP, &source));
    EXPECT_TRUE(source.spec.format == SDL_PIXELFORMAT_NV12 && source.spec.width == 64 && source.spec.height == 36);
    EXPECT_TRUE(source.spec.framerate_numerator == 30 && source.spec.framerate_denominator == 1);
    EXPECT_TRUE(source.video_chunk_count == 15);
    for (int frame_index = 0; frame_index < source.video_chunk_count; ++frame_index)
    {
        EXPECT_TRUE(source.video_chunks[frame_index].size == 64 * 54);
    }
    EXPECT_TRUE(source.audio_stream != NULL && source.audio_spec.freq == 48000 && source.audio_spec.channels == 2);
    EXPECT_TRUE(source.audio_spec.format == SDL_AUDIO_S16LE && source.audio_byte_count == 96000);

    // The audio input entry shares the video entry's name, so "Match video device" pairs them.
    DeviceCatalog catalog;
    SDL_zero(catalog);
    EXPECT_TRUE(device_catalog_add_replay_source(&catalog, &source) && device_catalog_add_replay_audio(&catalog, &source));
    EXPECT_TRUE(catalog.recording_device_count == 1 && catalog.recording_devices[0].id == AUDIO_REPLAY_INPUT_ID);
    EXPECT_TRUE(device_catalog_match_recording_device(&catalog, catalog.cameras[0].name) == AUDIO_REPLAY_INPUT_ID);
    device_catalog_free(&catalog);
    capture_replay_source_free(&source);

    EXPECT_TRUE(capture_replay_source_load(CAPTURE_VIEWER_TEST_DATA_DIR "/replay_yuy2_64x36_30fps.avi",
                                           CAPTURE_REPLAY_END_LOOP, &source));
    EXPECT_TRUE(source.spec.format == SDL_PIXELFORMAT_YUY2 && source.video_chunk_count == 15);
    EXPECT_TRUE(source.audio_stream == NULL && source.audio_chunk_count == 0);
    capture_replay_source_free(&source);

    const bool mjpeg_loaded = capture_replay_source_load(CAPTURE_VIEWER_TEST_DATA_DIR "/replay_mjpeg_64x36_60fps.avi",
                                                         CAPTURE_REPLAY_END_LOOP, &source);
    EXPECT_TRUE(mjpeg_loaded == capture_has_mjpeg_support());
    if (mjpeg_loaded)
    {
        EXPECT_TRUE(source.spec.format == SDL_PIXELFORMAT_MJPG && source.spec.framerate_numerator == 60);
        EXPECT_TRUE(source.video_chunk_count == 30);
        capture_replay_source_free(&source);
    }

    // A truncated AVI loads the frames it holds. A file cut inside the headers fails cleanly.
    size_t file_size = 0;
    Uint8* file_data = (Uint8*)SDL_LoadFile(CAPTURE_VIEWER_TEST_DATA_DIR "/replay_yuy2_64x36_30fps.avi", &file_size);
    EXPECT_TRUE(file_data != NULL && file_size > 40000);
    if (file_data != NULL)
    {
        EXPECT_TRUE(SDL_SaveFile("replay_truncated.avi", file_data, 40000));
        EXPECT_TRUE(capture_replay_source_load("replay_truncated.avi", CAPTURE_REPLAY_END_LOOP, &source));
        EXPECT_TRUE(source.video_chunk_count > 0 && source.video_chunk_count < 15);
        capture_replay_source_free(&source);
        EXPECT_TRUE(SDL_SaveFile("replay_headers_only.avi", file_data, 200));
        EXPECT_TRUE(!capture_replay_source_load("replay_headers_only.avi", CAPTURE_REPLAY_END_LOOP, &source));
        SDL_free(file_data);
    }
}

// Runs the capture thread on a replay file and collects what reaches the main thread's side of the pool.
typedef struct ReplayRunResult
{
    int frame_count;
    Uint64 last_sequence;
    int distinct_frame_count; // Consecutive frames whose luma differs.
    bool saw_device_lost;
    int audio_bytes_available;
} ReplayRunResult;

static ReplayRunResult run_replay(const char* path, CaptureReplayEnd end_behavior, Uint64 run_ns)
{
    ReplayRunResult result;
    SDL_zero(result);
    CaptureReplaySource source;
    if (!capture_replay_source_load(path, end_behavior, &source))
    {
        ++failure_count;
        return result;
    }
    const Uint32 wake_event_type = SDL_RegisterEvents(1);
    CaptureContext capture;
    EXPECT_TRUE(capture_start(&capture, wake_event_type, &source));
    EXPECT_TRUE(capture_request_open(&capture, CAPTURE_REPLAY_SOURCE_ID, &source.spec, false));
    Uint8 previous_luma[64 * 36];
    SDL_zeroa(previous_luma);
    const Uint64 end_ns = SDL_GetTicksNS() + run_ns;
    while (SDL_GetTicksNS() < end_ns)
    {
        SDL_Event event;
        while (SDL_PollEvent(&event))
        {
            if (event.type == wake_event_type && event.user.code == CAPTURE_EVENT_DEVICE_LOST)
            {
                result.saw_device_lost = true;
            }
        }
        const CaptureFrame* frame = capture_take_latest_frame(&capture);
        if (frame != NULL)
        {
            ++result.frame_count;
            result.last_sequence = frame->sequence;
            EXPECT_TRUE(frame->width == 64 && frame->height == 36);
            if (SDL_memcmp(previous_luma, frame->luma_plane, sizeof(previous_luma)) != 0)
            {
                ++result.distinct_frame_count;
                SDL_memcpy(previous_luma, frame->luma_plane, sizeof(previous_luma));
            }
        }
        SDL_Delay(1);
    }
    capture_stop(&capture);
    if (source.audio_stream != NULL)
    {
        result.audio_bytes_available = SDL_GetAudioStreamAvailable(source.audio_stream);
    }
    capture_replay_source_free(&source);
    return result;
}

static void test_replay_playback(void)
{
    // 0.4 s of a 30 fps file: about 12 frames, each published once, through the frame pool. testsrc2
    // repeats some frames, so only part of them differ. Timing tolerance covers a loaded CI machine.
    const char* nv12_path = CAPTURE_VIEWER_TEST_DATA_DIR "/replay_nv12_64x36_30fps_tone.avi";
    const ReplayRunResult looped = run_replay(nv12_path, CAPTURE_REPLAY_END_LOOP, SDL_MS_TO_NS(400));
    EXPECT_TRUE(looped.last_sequence >= 10 && looped.last_sequence <= 14);
    EXPECT_TRUE(looped.frame_count >= 5 && looped.distinct_frame_count >= 3);
    EXPECT_TRUE(!looped.saw_device_lost);
    // Audio follows the frames: about 0.4 s of 48 kHz stereo, held in the stream because nothing drains it.
    const int bytes_per_second = 48000 * 2 * 2;
    EXPECT_TRUE(looped.audio_bytes_available >= bytes_per_second * 3 / 10);
    EXPECT_TRUE(looped.audio_bytes_available <= bytes_per_second / 2);

    // Past the end it loops: 0.8 s of a 0.5 s file keeps delivering.
    const ReplayRunResult past_end = run_replay(nv12_path, CAPTURE_REPLAY_END_LOOP, SDL_MS_TO_NS(800));
    EXPECT_TRUE(past_end.last_sequence >= 20 && !past_end.saw_device_lost);

    // With --replay-end lost, the 15 frames play, then the device is reported lost.
    const ReplayRunResult lost = run_replay(CAPTURE_VIEWER_TEST_DATA_DIR "/replay_yuy2_64x36_30fps.avi",
                                            CAPTURE_REPLAY_END_DEVICE_LOST, SDL_MS_TO_NS(800));
    EXPECT_TRUE(lost.last_sequence == 15 && lost.saw_device_lost);
}

static void test_frame_sample(void)
{
    CaptureFrame frame;
    SDL_zero(frame);
    // 4x2 luma with 2x1 chroma (4:2:0 of a 4x2 frame).
    EXPECT_TRUE(capture_frame_reserve(&frame, 4, 2, 2, 1));
    for (int index = 0; index < 8; ++index)
    {
        frame.luma_plane[index] = (Uint8)(10 + index);
    }
    const Uint8 chroma[4] = {100, 200, 101, 201};
    SDL_memcpy(frame.chroma_plane, chroma, sizeof(chroma));

    CaptureSample sample = capture_frame_sample(&frame, 3, 1);
    EXPECT_TRUE(sample.luma == 17 && sample.blue_difference == 101 && sample.red_difference == 201);
    sample = capture_frame_sample(&frame, 1, 0);
    EXPECT_TRUE(sample.luma == 11 && sample.blue_difference == 100 && sample.red_difference == 200);
    // Clamped to the frame.
    sample = capture_frame_sample(&frame, -5, 99);
    EXPECT_TRUE(sample.luma == 14 && sample.blue_difference == 100);

    SDL_free(frame.luma_plane);
    SDL_free(frame.chroma_plane);
}

// Fills luma with a left-to-right ramp from low to high.
static void fill_luma_ramp(CaptureFrame* frame, int low, int high)
{
    for (int row = 0; row < frame->height; ++row)
    {
        for (int column = 0; column < frame->width; ++column)
        {
            frame->luma_plane[row * frame->width + column] = (Uint8)(low + (high - low) * column / (frame->width - 1));
        }
    }
}

static int feed_detector(CaptureRangeDetector* detector, const CaptureFrame* frame, int frame_count, Uint64* now_ns)
{
    int found_count = 0;
    for (int index = 0; index < frame_count; ++index)
    {
        *now_ns += SDL_NS_PER_SECOND / 60;
        found_count += capture_range_detector_add_frame(detector, frame, *now_ns) ? 1 : 0;
    }
    return found_count;
}

static void test_range_detection(void)
{
    CaptureFrame frame;
    SDL_zero(frame);
    EXPECT_TRUE(capture_frame_reserve(&frame, 64, 36, 32, 36));
    SDL_memset(frame.chroma_plane, 128, (size_t)frame.chroma_width * (size_t)frame.chroma_height * 2);
    CaptureRangeDetector detector;
    Uint64 now_ns = SDL_NS_PER_SECOND;

    // Limited range content is never full range, even at its extremes.
    capture_range_detector_reset(&detector);
    fill_luma_ramp(&frame, 16, 235);
    EXPECT_TRUE(feed_detector(&detector, &frame, 400, &now_ns) == 0);
    EXPECT_TRUE(detector.is_finished && !detector.found_full_range);

    // Full range content is found once, after enough evidence frames.
    capture_range_detector_reset(&detector);
    fill_luma_ramp(&frame, 0, 255);
    EXPECT_TRUE(feed_detector(&detector, &frame, 9, &now_ns) == 0);
    EXPECT_TRUE(feed_detector(&detector, &frame, 50, &now_ns) == 1);
    EXPECT_TRUE(detector.is_finished && detector.found_full_range);

    // Mostly mid-tone content with a few true black pixels, as measured on the ShadowCast: 0.6% of
    // samples at 0 is evidence, 0.26% is not.
    capture_range_detector_reset(&detector);
    fill_luma_ramp(&frame, 40, 200);
    for (int index = 0; index < 6; ++index)
    {
        frame.luma_plane[(size_t)index * 101] = 0;
    }
    EXPECT_TRUE(feed_detector(&detector, &frame, 400, &now_ns) == 0);
    capture_range_detector_reset(&detector);
    for (int index = 0; index < 14; ++index)
    {
        frame.luma_plane[(size_t)index * 101] = 0;
    }
    EXPECT_TRUE(feed_detector(&detector, &frame, 50, &now_ns) == 1);

    // A flat black frame, such as a no-signal screen, is not evidence.
    capture_range_detector_reset(&detector);
    SDL_memset(frame.luma_plane, 0, (size_t)frame.width * (size_t)frame.height);
    EXPECT_TRUE(feed_detector(&detector, &frame, 100, &now_ns) == 0);
    EXPECT_TRUE(!detector.found_full_range);

    // Evidence after the detection window is ignored.
    capture_range_detector_reset(&detector);
    fill_luma_ramp(&frame, 16, 235);
    feed_detector(&detector, &frame, 1, &now_ns);
    now_ns += CAPTURE_RANGE_DETECTION_NS + 1;
    fill_luma_ramp(&frame, 0, 255);
    EXPECT_TRUE(feed_detector(&detector, &frame, 50, &now_ns) == 0);

    SDL_free(frame.luma_plane);
    SDL_free(frame.chroma_plane);
}

static void test_device_quirks(void)
{
    const char text[] =
        "{\"version\": 1, \"devices\": ["
        "{\"device\": \"ShadowCast\", \"format\": \"YUY2\", \"range\": \"full\"},"
        "{\"device\": \"Card\", \"matrix\": \"709\"},"
        "{\"device\": \"Card\", \"range\": \"limited\", \"matrix\": \"601\"},"
        "{\"device\": \"\", \"range\": \"full\"},"
        "{\"device\": \"Bad\", \"range\": \"sideways\"},"
        "{\"device\": \"Nothing\"},"
        "{\"device\": \"Auto\", \"range\": \"auto\"}"
        "]}";
    DeviceQuirks quirks;
    EXPECT_TRUE(device_quirks_parse(&quirks, text, sizeof(text) - 1));
    EXPECT_TRUE(quirks.count == 3);

    ColorRange range;
    ColorMatrix matrix;
    device_quirks_find_color(&quirks, "Genki SHADOWCAST", SDL_PIXELFORMAT_YUY2, &range, &matrix);
    EXPECT_TRUE(range == COLOR_RANGE_FULL && matrix == COLOR_MATRIX_UNKNOWN);
    device_quirks_find_color(&quirks, "Genki ShadowCast", SDL_PIXELFORMAT_MJPG, &range, &matrix);
    EXPECT_TRUE(range == COLOR_RANGE_UNKNOWN && matrix == COLOR_MATRIX_UNKNOWN);
    // Range and matrix resolve separately, first entry that sets each one wins.
    device_quirks_find_color(&quirks, "Capture Card", SDL_PIXELFORMAT_NV12, &range, &matrix);
    EXPECT_TRUE(range == COLOR_RANGE_LIMITED && matrix == COLOR_MATRIX_BT709);
    device_quirks_free(&quirks);
    EXPECT_TRUE(quirks.entries == NULL && quirks.count == 0);

    EXPECT_TRUE(!device_quirks_parse(&quirks, "[1, 2]", 6));
    EXPECT_TRUE(quirks.count == 0);
    EXPECT_TRUE(device_quirks_parse(&quirks, "{}", 2) && quirks.count == 0);

    // The shipped file parses and keeps every entry.
    EXPECT_TRUE(device_quirks_load(&quirks, CAPTURE_VIEWER_QUIRKS_FILE));
    EXPECT_TRUE(quirks.count >= 1);
    device_quirks_find_color(&quirks, "ShadowCast", SDL_PIXELFORMAT_YUY2, &range, &matrix);
    EXPECT_TRUE(range == COLOR_RANGE_FULL);
    device_quirks_free(&quirks);
    EXPECT_TRUE(!device_quirks_load(&quirks, "does_not_exist_quirks.json"));
    EXPECT_TRUE(device_quirks_parse(&quirks, embedded_quirks, SDL_strlen(embedded_quirks)) && quirks.count >= 1);
    device_quirks_free(&quirks);
}

static bool embedded_licenses_contain(const char* text)
{
    for (int index = 0; index < embedded_license_count; ++index)
    {
        if (SDL_strstr(embedded_licenses[index].text, text) != NULL)
        {
            return true;
        }
    }
    return false;
}

// What the licenses ask to ship with the software, without the source code vcpkg adds to SDL's (issue #101).
// Fonts go from data/fonts through CMakeLists.txt into the executable byte by byte.
static void test_embedded_fonts(void)
{
    const EmbeddedFont* const fonts[] = {&embedded_font_text, &embedded_font_title, &embedded_font_monospace};
    const char true_type_start[] = {0, 1, 0, 0};
    for (size_t font_index = 0; font_index < SDL_arraysize(fonts); ++font_index)
    {
        EXPECT_TRUE(fonts[font_index]->size > 100000);
        EXPECT_TRUE(SDL_memcmp(fonts[font_index]->data, true_type_start, sizeof(true_type_start)) == 0);
    }
}

static void test_embedded_licenses(void)
{
    EXPECT_TRUE(embedded_license_count >= 2);
    EXPECT_TRUE(SDL_strcmp(embedded_licenses[0].name, "Capture Viewer") == 0);
    EXPECT_TRUE(embedded_licenses_contain("Permission is hereby granted"));
    EXPECT_TRUE(embedded_licenses_contain("releases/tag/ffmpeg-"));
    EXPECT_TRUE(embedded_licenses_contain("The Inter Project Authors"));
    EXPECT_TRUE(embedded_licenses_contain("The JetBrains Mono Project Authors"));
    EXPECT_TRUE(!embedded_licenses_contain("#ifndef"));
    EXPECT_TRUE(!embedded_licenses_contain("#define"));
    for (int index = 0; index < embedded_license_count; ++index)
    {
        const char* text = embedded_licenses[index].text;
        // Only vcpkg's text for SDL names its files. A system SDL has no license section.
        if (SDL_strcmp(embedded_licenses[index].name, "SDL 3") == 0 && SDL_strstr(text, "stb_image.h:") != NULL)
        {
            EXPECT_TRUE(SDL_strstr(text, "Copyright (c) 2017 Sean Barrett") != NULL);
            EXPECT_TRUE(SDL_strstr(text, "SPDX-License-Identifier: MIT") != NULL);
            EXPECT_TRUE(SDL_strstr(text, "SPDX-License-Identifier: Apache-2.0") != NULL);
        }
    }
#ifdef CAPTURE_VIEWER_REQUIRE_LGPL_FFMPEG
    EXPECT_TRUE(embedded_licenses_contain("GNU LESSER GENERAL PUBLIC LICENSE"));
#endif
}

// The log panel's history (issue #79): once full, the newest lines replace the oldest, and long lines are cut.
// The file must be where the app says it is. Uses the folder of development builds.
static void test_log_file(void)
{
    log_open_file();
    SDL_PathInfo info;
    EXPECT_TRUE(log_file_path()[0] != '\0' && SDL_GetPathInfo(log_file_path(), &info) && info.type == SDL_PATHTYPE_FILE && info.size > 0);
}

static void test_log_history(void)
{
    log_init();
    log_history_clear();
    const int logged_count = LOG_HISTORY_CAPACITY + 5;
    for (int line_index = 0; line_index < logged_count; ++line_index)
    {
        LOG_INFO(LOG_CHANNEL_CAPTURE, "history line %d", line_index);
    }
    LOG_WARNING(LOG_CHANNEL_AUDIO, "history last line");
    log_history_lock();
    EXPECT_TRUE(log_history_count() == LOG_HISTORY_CAPACITY);
    const LogEntry* oldest = log_history_entry(0);
    EXPECT_TRUE(oldest != NULL && SDL_strcmp(oldest->text, "history line 6") == 0);
    EXPECT_TRUE(oldest != NULL && oldest->category == LOG_CHANNEL_CAPTURE && oldest->priority == SDL_LOG_PRIORITY_INFO);
    const LogEntry* newest = log_history_entry(LOG_HISTORY_CAPACITY - 1);
    EXPECT_TRUE(newest != NULL && SDL_strcmp(newest->text, "history last line") == 0);
    EXPECT_TRUE(newest != NULL && newest->category == LOG_CHANNEL_AUDIO && newest->priority == SDL_LOG_PRIORITY_WARN);
    EXPECT_TRUE(oldest != NULL && newest != NULL && newest->time_ns >= oldest->time_ns);
    EXPECT_TRUE(log_history_entry(LOG_HISTORY_CAPACITY) == NULL);
    log_history_unlock();

    log_history_clear();
    static char long_line[LOG_ENTRY_TEXT_CAPACITY * 2];
    SDL_memset(long_line, 'x', sizeof(long_line) - 1);
    LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "%s", long_line);
    log_history_lock();
    EXPECT_TRUE(log_history_count() == 1);
    EXPECT_TRUE(log_history_count() == 1 && SDL_strlen(log_history_entry(0)->text) == LOG_ENTRY_TEXT_CAPACITY - 1);
    log_history_unlock();
    log_history_clear();
}

// Reads one answer and returns whether it was accepted.
static bool read_release_answer(int http_status, const char* body, bool include_prereleases, ReleaseVersion* out_newest)
{
    UpdateCheckResult result;
    update_read_release_response(http_status, body, SDL_strlen(body), include_prereleases, &result);
    EXPECT_TRUE(result.succeeded == (result.error[0] == '\0'));
    *out_newest = result.newest;
    return result.succeeded;
}

static bool read_release(int http_status, const char* body, ReleaseVersion* out_newest)
{
    return read_release_answer(http_status, body, false, out_newest);
}

// The update check's version rules and reading of GitHub's answer (issue #87). No network.
static void test_update_check(void)
{
    ReleaseVersion version = {7, 7, 7};
    static const char* const rejected[] = {"", "v", "1", "1.2", "1.2.", "1.2.3.4", "1.2.3-beta", "1.2.3 ", " 1.2.3", "V1.2.3",
                                           "vv1.2.3", "-1.2.3", "1.+2.3", "1..3", "65536.0.0", "1.2.99999999999999999999"};
    for (size_t text_index = 0; text_index < SDL_arraysize(rejected); ++text_index)
    {
        EXPECT_TRUE(!update_parse_version(rejected[text_index], &version));
    }
    EXPECT_TRUE(version.major == 7 && version.minor == 7 && version.patch == 7);
    EXPECT_TRUE(update_parse_version("v0.10.2", &version));
    EXPECT_TRUE(version.major == 0 && version.minor == 10 && version.patch == 2);

    ReleaseVersion older;
    EXPECT_TRUE(update_parse_version("0.9.12", &older) && update_compare_versions(&older, &version) < 0);
    EXPECT_TRUE(update_compare_versions(&version, &older) > 0 && update_compare_versions(&version, &version) == 0);

    char url[RELEASE_PAGE_URL_CAPACITY];
    update_release_page_url(&version, url, sizeof(url));
    EXPECT_TRUE(SDL_strcmp(url, "https://github.com/NickReardon/capture-viewer/releases/tag/v0.10.2") == 0);

    ReleaseVersion newest;
    EXPECT_TRUE(read_release(200, "{\"tag_name\": \"v0.2.0\", \"html_url\": \"https://example.com\"}", &newest));
    EXPECT_TRUE(newest.major == 0 && newest.minor == 2 && newest.patch == 0);
    // Nothing published yet is an answer, not a failure.
    EXPECT_TRUE(read_release(404, "{\"message\": \"Not Found\"}", &newest));
    EXPECT_TRUE(update_compare_versions(&newest, &(ReleaseVersion){0}) == 0);
    EXPECT_TRUE(!read_release(403, "{\"tag_name\": \"v0.2.0\"}", &newest));
    EXPECT_TRUE(!read_release(200, "", &newest));
    EXPECT_TRUE(!read_release(200, "<html>Sign in to this network</html>", &newest));
    EXPECT_TRUE(!read_release(200, "[]", &newest));
    EXPECT_TRUE(!read_release(200, "{\"tag_name\": 2}", &newest));
    EXPECT_TRUE(!read_release(200, "{\"tag_name\": \"nightly\"}", &newest));

    // With pre-releases (issue #104) the answer is a list. The highest version counts, wherever it stands and whether
    // it is a pre-release or not. FFmpeg's source and other tags are skipped.
    EXPECT_TRUE(read_release_answer(200,
                                    "[{\"tag_name\": \"ffmpeg-9.1-2\", \"prerelease\": true},"
                                    " {\"tag_name\": \"v0.2.9\", \"prerelease\": false},"
                                    " {\"tag_name\": \"v0.2.10\", \"prerelease\": true},"
                                    " {\"tag_name\": 3}, {}, 4, {\"tag_name\": \"v0.2.3\"}]",
                                    true, &newest));
    EXPECT_TRUE(update_compare_versions(&newest, &(ReleaseVersion){0, 2, 10}) == 0);
    EXPECT_TRUE(read_release_answer(200, "[{\"tag_name\": \"v0.3.0\", \"prerelease\": false}, {\"tag_name\": \"v0.2.10\", \"prerelease\": true}]",
                                    true, &newest));
    EXPECT_TRUE(update_compare_versions(&newest, &(ReleaseVersion){0, 3, 0}) == 0);
    EXPECT_TRUE(read_release_answer(200, "[{\"tag_name\": \"ffmpeg-9.1-2\", \"prerelease\": true}]", true, &newest));
    EXPECT_TRUE(update_compare_versions(&newest, &(ReleaseVersion){0}) == 0);
    EXPECT_TRUE(read_release_answer(200, "[]", true, &newest));
    EXPECT_TRUE(!read_release_answer(200, "{\"tag_name\": \"v0.2.0\"}", true, &newest));
    EXPECT_TRUE(!read_release_answer(200, "[{\"tag_name\": \"v0.2.0\"}", true, &newest)); // Cut off.
    EXPECT_TRUE(!read_release_answer(403, "[]", true, &newest));
}

#ifdef CAPTURE_VIEWER_REQUIRE_LGPL_FFMPEG
// ADR 0002 and 0006: a GPL or nonfree FFmpeg could not ship with the app.
static void test_ffmpeg_license(void)
{
    EXPECT_TRUE(SDL_strstr(avcodec_configuration(), "--enable-gpl") == NULL);
    EXPECT_TRUE(SDL_strstr(avcodec_configuration(), "--enable-nonfree") == NULL);
    EXPECT_TRUE(SDL_strncmp(avcodec_license(), "LGPL", 4) == 0);
}
#endif

int main(int argc, char* argv[])
{
    (void)argc;
    (void)argv;
    test_log_history();
    test_log_file();
#ifdef CAPTURE_VIEWER_REQUIRE_LGPL_FFMPEG
    test_ffmpeg_license();
#endif
    test_update_check();
    test_mode_policy();
    test_decoded_format_ranking();
    test_auto_demotion_sequence();
    test_frame_pool();
    test_reopen_backoff();
    test_pixel_conversion();
    test_frame_sample();
    test_range_detection();
    test_color_conversion();
    test_picture_adjustments();
    test_eyedropper_gains();
    test_fit_rect();
    test_fsr_scaling();
    test_cleanup_constants();
    test_audio_queue_policy();
    test_mode_picker();
    test_command_line();
    test_ui_scale();
    test_screenshot_file_path();
    test_device_name_matching();
    test_device_claims();
    test_settings_round_trip();
    test_settings_corrupt_and_interrupted_files();
    test_notes_pages();
    test_notes_changed_elsewhere();
    test_notes_checklist();
    test_settings_two_instances();
    test_settings_profiles();
    test_device_quirks();
    test_embedded_licenses();
    test_embedded_fonts();
    test_replay_still();
    test_jpeg_quantization();
    test_replay_timing_helpers();
    test_mjpeg_empty_packets();
    test_replay_avi_load();
    if (SDL_Init(SDL_INIT_EVENTS))
    {
        test_replay_playback();
        SDL_Quit();
    }
    else
    {
        fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        ++failure_count;
    }
    if (failure_count > 0)
    {
        fprintf(stderr, "%d expectation(s) failed\n", failure_count);
        return 1;
    }
    printf("All tests passed\n");
    return 0;
}
