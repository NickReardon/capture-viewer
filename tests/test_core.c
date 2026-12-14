// Unit tests for the pure parts of the pipeline: mode policy, frame pool, pixel conversion, color
// conversion, fit rect, audio queue policy and device name matching. No device, window or GPU needed.

#include "audio.h"
#include "capture.h"
#include "render.h"
#include "settings.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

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
    const SDL_CameraSpec* pointers[16];
    for (int spec_index = 0; spec_index < count; ++spec_index)
    {
        pointers[spec_index] = &specs[spec_index];
    }
    return capture_select_preferred_mode(pointers, count, refresh_hz);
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
    EXPECT_TRUE((SDL_GetAtomicInt(&pool.shared_slot) & CAPTURE_FRAME_POOL_INDEX_MASK) != pool.main_slot);
    EXPECT_TRUE((SDL_GetAtomicInt(&pool.shared_slot) & CAPTURE_FRAME_POOL_INDEX_MASK) != pool.capture_slot);

    capture_frame_pool_capture_slot(&pool)->sequence = 3;
    capture_frame_pool_publish(&pool);
    latest = capture_frame_pool_take_latest(&pool);
    EXPECT_TRUE(latest != NULL && latest->sequence == 3);
    capture_frame_pool_free(&pool);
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

static void test_fit_rect(void)
{
    // 16:9 into a 4:3 window letterboxes top and bottom.
    SDL_FRect rect = render_compute_fit_rect(1920, 1080, 1024, 768);
    EXPECT_NEAR(rect.w, 1024, 0.0);
    EXPECT_NEAR(rect.h, 576, 0.0);
    EXPECT_NEAR(rect.x, 0, 0.0);
    EXPECT_NEAR(rect.y, 96, 0.0);
    // 16:9 into an ultrawide pillarboxes left and right, and upscales.
    rect = render_compute_fit_rect(1920, 1080, 3440, 1440);
    EXPECT_NEAR(rect.w, 2560, 0.0);
    EXPECT_NEAR(rect.h, 1440, 0.0);
    EXPECT_NEAR(rect.x, 440, 0.0);
    EXPECT_NEAR(rect.y, 0, 0.0);
    // Degenerate input fills the target.
    rect = render_compute_fit_rect(0, 0, 800, 600);
    EXPECT_NEAR(rect.w, 800, 0.0);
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
                              "--screenshot", "out.png", "--screenshot-after", "2", "--dump-yuv", "planes"};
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

    char* defaults[] = {"capture_viewer"};
    EXPECT_TRUE(settings_parse_command_line(1, defaults, &options, error_message, sizeof(error_message)));
    EXPECT_TRUE(!options.has_mode && options.audio_delay_ms == -1 && options.run_seconds == 0.0f);

    char* unknown[] = {"capture_viewer", "--bogus"};
    EXPECT_TRUE(!settings_parse_command_line(2, unknown, &options, error_message, sizeof(error_message)));
    char* missing_value[] = {"capture_viewer", "--mode"};
    EXPECT_TRUE(!settings_parse_command_line(2, missing_value, &options, error_message, sizeof(error_message)));
    char* bad_delay[] = {"capture_viewer", "--audio-delay", "900"};
    EXPECT_TRUE(!settings_parse_command_line(3, bad_delay, &options, error_message, sizeof(error_message)));
    char* dump_without_screenshot[] = {"capture_viewer", "--dump-yuv", "planes"};
    EXPECT_TRUE(!settings_parse_command_line(3, dump_without_screenshot, &options, error_message, sizeof(error_message)));
    char* input_frame[] = {"capture_viewer", "--input-frame", "frame.mjpg"};
    EXPECT_TRUE(settings_parse_command_line(3, input_frame, &options, error_message, sizeof(error_message)));
    EXPECT_TRUE(SDL_strcmp(options.input_frame_path, "frame.mjpg") == 0);
    char* input_frame_with_device[] = {"capture_viewer", "--input-frame", "frame.mjpg", "--device", "ShadowCast"};
    EXPECT_TRUE(!settings_parse_command_line(5, input_frame_with_device, &options, error_message, sizeof(error_message)));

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

static void test_device_name_matching(void)
{
    EXPECT_TRUE(device_names_match("Game Capture HD60 X", "Digital Audio Interface (Game Capture HD60 X)"));
    EXPECT_TRUE(device_names_match("USB3.0 Capture: USB3.0 Capture", "USB3.0 Capture"));
    EXPECT_TRUE(!device_names_match("Integrated Webcam", "Microphone Array (Realtek Audio)"));
    EXPECT_TRUE(!device_names_match("", "Anything"));
}

static void test_still_source(void)
{
    CaptureStillSource source;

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
    EXPECT_TRUE(capture_still_source_load("still_test_luma_6x4.raw", &source));
    EXPECT_TRUE(source.spec.format == SDL_PIXELFORMAT_NV12 && source.spec.width == 6 && source.spec.height == 4);
    EXPECT_TRUE(source.spec.framerate_numerator == CAPTURE_STILL_SOURCE_FRAME_RATE);
    EXPECT_TRUE(source.planes.chroma_width == 3 && source.planes.chroma_height == 2);
    EXPECT_TRUE(source.planes.luma_plane != NULL && SDL_memcmp(source.planes.luma_plane, luma, sizeof(luma)) == 0);
    EXPECT_TRUE(source.planes.chroma_plane != NULL && SDL_memcmp(source.planes.chroma_plane, chroma, sizeof(chroma)) == 0);
    EXPECT_TRUE(SDL_strcmp(source.name, "still_test_luma_6x4.raw") == 0);

    // The still source becomes the first catalog entry with its one mode, which Auto picks.
    DeviceCatalog catalog;
    SDL_zero(catalog);
    EXPECT_TRUE(device_catalog_add_still_source(&catalog, &source));
    const CameraEntry* entry = device_catalog_find_camera(&catalog, CAPTURE_STILL_SOURCE_ID);
    EXPECT_TRUE(entry == &catalog.cameras[0] && entry->mode_count == 1 && entry->preferred_mode_index == 0);
    EXPECT_TRUE(entry != NULL && SDL_strcmp(entry->name, "File: still_test_luma_6x4.raw") == 0);
    device_catalog_free(&catalog);
    capture_still_source_free(&source);

    // Wrong luma size, missing chroma file and an unrecognized name all fail cleanly.
    EXPECT_TRUE(SDL_SaveFile("still_test_luma_8x4.raw", luma, sizeof(luma)));
    EXPECT_TRUE(!capture_still_source_load("still_test_luma_8x4.raw", &source));
    EXPECT_TRUE(SDL_SaveFile("still_lone_luma_6x4.raw", luma, sizeof(luma)));
    EXPECT_TRUE(!capture_still_source_load("still_lone_luma_6x4.raw", &source));
    EXPECT_TRUE(SDL_SaveFile("still_unnamed.raw", luma, sizeof(luma)));
    EXPECT_TRUE(!capture_still_source_load("still_unnamed.raw", &source));
    EXPECT_TRUE(!capture_still_source_load("still_does_not_exist.mjpg", &source));
    EXPECT_TRUE(source.planes.luma_plane == NULL && source.packet == NULL);

    // A capture card style MJPEG packet: 4:2:2, full range, flat mid gray. Decoding needs FFmpeg.
    const char* mjpeg_path = CAPTURE_VIEWER_TEST_DATA_DIR "/still_gray_64x32_422.mjpg";
    const bool mjpeg_loaded = capture_still_source_load(mjpeg_path, &source);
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
        capture_still_source_free(&source);
    }
}

int main(int argc, char* argv[])
{
    (void)argc;
    (void)argv;
    test_mode_policy();
    test_frame_pool();
    test_pixel_conversion();
    test_color_conversion();
    test_fit_rect();
    test_audio_queue_policy();
    test_mode_picker();
    test_command_line();
    test_device_name_matching();
    test_still_source();
    if (failure_count > 0)
    {
        fprintf(stderr, "%d expectation(s) failed\n", failure_count);
        return 1;
    }
    printf("All tests passed\n");
    return 0;
}
