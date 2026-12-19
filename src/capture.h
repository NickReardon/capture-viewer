// Capture: device mode policy, the frame pool shared with the main thread, and the capture thread.
//
// Threading (ADR 0004): the capture thread owns the SDL camera and the MJPEG decoder. It talks to the
// main thread only through the frame pool's shared slot index (channel 1) and the command flag
// (channel 2). SDL user events posted with the wake event type carry no data. They only wake the
// main thread so it reads channel 1 without polling.
#pragma once

#include <SDL3/SDL_audio.h>
#include <SDL3/SDL_camera.h>
#include <SDL3/SDL_iostream.h>
#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_thread.h>

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>

typedef enum ColorRange
{
    COLOR_RANGE_UNKNOWN = 0,
    COLOR_RANGE_LIMITED,
    COLOR_RANGE_FULL
} ColorRange;

typedef enum ColorMatrix
{
    COLOR_MATRIX_UNKNOWN = 0,
    COLOR_MATRIX_BT601,
    COLOR_MATRIX_BT709,
    COLOR_MATRIX_BT2020
} ColorMatrix;

// How the frame's pixels were compressed before they reached us. Deblocking (render.h) only applies
// to JPEG sources.
typedef enum CaptureCompression
{
    CAPTURE_COMPRESSION_NONE = 0,
    CAPTURE_COMPRESSION_JPEG,         // Our MJPEG decode. The quantization tables come from the packet.
    CAPTURE_COMPRESSION_JPEG_ASSUMED  // NV12 the OS likely decoded from MJPEG, or a packet without usable
                                      // tables. The quantization tables are a typical quality-75 pair.
} CaptureCompression;

#define CAPTURE_JPEG_BLOCK_COEFFICIENTS 64

// One decoded frame in semi-planar layout: a full-resolution luma plane and an interleaved
// Cb/Cr plane at chroma resolution. NV12 arrives this way, YUY2, UYVY and planar MJPEG output are
// converted to it on the capture thread so the GPU path has one layout.
typedef struct CaptureFrame
{
    Uint8* luma_plane;
    Uint8* chroma_plane;
    size_t luma_capacity;
    size_t chroma_capacity;
    int width;
    int height;
    int chroma_width;
    int chroma_height;
    ColorRange reported_range;
    ColorMatrix reported_matrix;
    CaptureCompression compression;
    // JPEG quantization steps in natural (row-major) order, for the luma and the chroma components.
    // Meaningful only when compression is not NONE.
    Uint16 luma_quantization[CAPTURE_JPEG_BLOCK_COEFFICIENTS];
    Uint16 chroma_quantization[CAPTURE_JPEG_BLOCK_COEFFICIENTS];
    Uint64 device_timestamp_ns;
    Uint64 acquired_ticks_ns;
    Uint64 ready_ticks_ns;
    Uint64 sequence;
    // Empty MJPEG packets skipped since the capture thread started, counted like sequence. A device that
    // pads its real frames with empty packets delivers sequence / (sequence + this) of its mode's rate.
    Uint64 empty_packet_total;
} CaptureFrame;

#define CAPTURE_FRAME_POOL_SIZE 3

// Triple buffer. The capture thread writes its own slot, then swaps it with the shared slot. The
// main thread swaps its own slot with the shared slot only when the shared slot holds a frame it has
// not seen. Neither side ever waits and the main thread always gets the newest frame (ADR 0003).
typedef struct CaptureFramePool
{
    CaptureFrame slots[CAPTURE_FRAME_POOL_SIZE];
    atomic_int shared_slot; // Channel 1. Slot index, plus CAPTURE_FRAME_POOL_FRESH_BIT when unseen.
    int capture_slot;          // Capture thread only.
    int main_slot;             // Main thread only.
} CaptureFramePool;

#define CAPTURE_FRAME_POOL_FRESH_BIT 0x4
#define CAPTURE_FRAME_POOL_INDEX_MASK 0x3

void capture_frame_pool_init(CaptureFramePool* pool);
void capture_frame_pool_free(CaptureFramePool* pool);
CaptureFrame* capture_frame_pool_capture_slot(CaptureFramePool* pool);
void capture_frame_pool_publish(CaptureFramePool* pool);
// Returns the newest unseen frame, or NULL when nothing new arrived since the last call.
CaptureFrame* capture_frame_pool_take_latest(CaptureFramePool* pool);
// Capture thread only: marks the shared frame as seen, so the main thread never takes it. Called on close.
void capture_frame_pool_discard(CaptureFramePool* pool);

// Mode policy (ADR 0007).
bool capture_is_format_supported(SDL_PixelFormat format);
bool capture_is_format_uncompressed(SDL_PixelFormat format);
float capture_spec_frame_rate(const SDL_CameraSpec* spec);
// Exact rational comparison, so 59.94 and 60 differ.
bool capture_frame_rates_equal(const SDL_CameraSpec* left, const SDL_CameraSpec* right);
// Tolerance so 59.94 counts as 60 and a 59.95 Hz display accepts a 60 fps mode.
#define CAPTURE_FRAME_RATE_TOLERANCE 0.5f
// Platforms whose camera API lists OS-decoded NV12 beside the device's MJPEG (Windows Media Foundation).
#ifdef _WIN32
#define CAPTURE_OS_MAY_DECODE_MJPEG true
#else
#define CAPTURE_OS_MAY_DECODE_MJPEG false
#endif
// Delivered below this share of the advertised rate counts as under-delivering (ADR 0007).
#define CAPTURE_UNDER_DELIVERY_RATIO 0.8f
// True when specs[spec_index] is NV12 and the device offers MJPEG at the same resolution and frame rate,
// with no YUY2 or UYVY mode reaching that rate at that resolution (ADR 0007 "Likely decoded formats").
bool capture_is_mode_likely_decoded(const SDL_CameraSpec* specs, int spec_count, int spec_index);
// Returns the index of the preferred mode, or -1 when no mode is supported and not excluded.
// display_refresh_hz <= 0 means unknown and is treated as 60. os_may_decode_mjpeg ranks likely decoded
// NV12 as compressed, below MJPEG. excluded, when not NULL, holds spec_count flags: modes to skip, such as
// under-delivering ones. Skipping the preferred mode yields the next one in ADR 0007 order.
int capture_select_preferred_mode(const SDL_CameraSpec* specs, int spec_count, float display_refresh_hz,
                                  bool os_may_decode_mjpeg, const bool* excluded);
void capture_describe_mode(const SDL_CameraSpec* spec, char* buffer, size_t buffer_size);

// Pixel conversion into the pool's semi-planar layout. Exposed for tests.
bool capture_frame_reserve(CaptureFrame* frame, int width, int height, int chroma_width, int chroma_height);
void capture_convert_nv12(CaptureFrame* frame, const Uint8* pixels, int pitch, int width, int height);
void capture_convert_packed_422(CaptureFrame* frame, const Uint8* pixels, int pitch, int width, int height, bool luma_first);

// JPEG quantization tables of one packet: the luma table and the first chroma component's table, in
// natural (row-major) order. A grayscale packet gives its one table for both. False when the packet
// has no frame header before its scan, or names a table it does not define.
bool capture_parse_jpeg_quantization(const Uint8* data, size_t size, Uint16 out_luma[CAPTURE_JPEG_BLOCK_COEFFICIENTS],
                                     Uint16 out_chroma[CAPTURE_JPEG_BLOCK_COEFFICIENTS]);
// The JPEG standard's example tables scaled to quality 75 (IJG scaling), close to what the Genki
// ShadowCast sends. Used when the real tables are unknown.
void capture_default_jpeg_quantization(Uint16 out_luma[CAPTURE_JPEG_BLOCK_COEFFICIENTS],
                                       Uint16 out_chroma[CAPTURE_JPEG_BLOCK_COEFFICIENTS]);

// CPU-side reads of a frame the main thread holds (its pool slot), for range detection and the
// eyedropper. Coordinates are luma pixels and are clamped to the frame.
typedef struct CaptureSample
{
    Uint8 luma;
    Uint8 blue_difference;
    Uint8 red_difference;
} CaptureSample;

CaptureSample capture_frame_sample(const CaptureFrame* frame, int x, int y);

// Automatic range detection (ADR 0008). Fed the main thread's frames for a few seconds after a mode
// opens, it sets found_full_range when sampled luma clearly leaves 16-235. The caller decides what to
// do with that.
typedef struct CaptureRangeDetector
{
    Uint64 first_frame_ns;    // 0 = no frame yet since the last reset.
    int evidence_frame_count; // Frames with clear full-range values.
    // For the log line that reports the verdict.
    int sampled_frame_count;
    int flat_frame_count;
    int outside_frame_count;   // Non-flat frames with at least one sample outside.
    int darkest_luma;
    int brightest_luma;
    int peak_outside_permille; // Largest share of one frame's samples outside, in tenths of a percent.
    bool is_finished;
    bool found_full_range;
} CaptureRangeDetector;

#define CAPTURE_RANGE_DETECTION_NS (5 * SDL_NS_PER_SECOND)

void capture_range_detector_reset(CaptureRangeDetector* detector);
// Returns true only on the call that first sets found_full_range.
bool capture_range_detector_add_frame(CaptureRangeDetector* detector, const CaptureFrame* frame, Uint64 now_ns);

// Lost device and no-signal recovery (issue #9). After a loss, a failed open or a stall, the main thread
// retries the open after a backoff that starts here and doubles up to the cap. A frame resets it.
#define CAPTURE_REOPEN_BACKOFF_FIRST_NS SDL_MS_TO_NS(250)
#define CAPTURE_REOPEN_BACKOFF_MAX_NS (5 * SDL_NS_PER_SECOND)
// previous_backoff_ns 0 gives the first delay.
Uint64 capture_next_reopen_backoff_ns(Uint64 previous_backoff_ns);

typedef enum CaptureCommand
{
    CAPTURE_COMMAND_NONE = 0,
    CAPTURE_COMMAND_OPEN,
    CAPTURE_COMMAND_CLOSE,
    CAPTURE_COMMAND_QUIT
} CaptureCommand;

// Codes carried in SDL_UserEvent.code for the wake event type.
typedef enum CaptureEventCode
{
    CAPTURE_EVENT_FRAME_READY = 1,
    CAPTURE_EVENT_OPENED,
    CAPTURE_EVENT_OPEN_FAILED,
    CAPTURE_EVENT_CLOSED,
    CAPTURE_EVENT_DEVICE_LOST
} CaptureEventCode;

typedef struct CaptureRequest
{
    SDL_CameraID camera_id;
    SDL_CameraSpec spec;
    bool is_likely_decoded; // NV12 the OS likely decodes from MJPEG (capture_is_mode_likely_decoded).
} CaptureRequest;

typedef struct MjpegDecoder MjpegDecoder;

// Replay source: a recorded file played through the normal capture path in place of a device, for
// development and CI without a capture card. It appears in the device catalog under
// CAPTURE_REPLAY_SOURCE_ID with its one mode. Three kinds of file load:
// - AVI with NV12, YUY2, UYVY or MJPEG video and optional PCM audio. The capture thread reads each
//   frame from disk at the file's frame rate, and puts the audio recorded alongside each frame into
//   audio_stream, which the audio module drains like a recording device (audio.h).
// - One raw MJPEG packet (detected by its JPEG start marker), repeated at 60 fps.
// - Planes written by --dump-yuv, given the luma file (<prefix>_luma_<W>x<H>.raw with
//   <prefix>_cbcr_<CW>x<CH>.raw beside it), repeated at 60 fps.
// Raw AVI frames and dumped planes carry no color metadata, so Auto color falls back to ADR 0008 defaults.
#define CAPTURE_REPLAY_SOURCE_ID ((SDL_CameraID)0xFFFFFFFFu)
#define CAPTURE_REPLAY_STILL_FRAME_RATE 60

typedef enum CaptureReplayEnd
{
    CAPTURE_REPLAY_END_LOOP = 0,
    CAPTURE_REPLAY_END_DEVICE_LOST // Close and post CAPTURE_EVENT_DEVICE_LOST, as an unplugged device does.
} CaptureReplayEnd;

typedef struct CaptureReplayChunk
{
    Sint64 offset; // Of the chunk data in the file.
    Uint32 size;
} CaptureReplayChunk;

// Loaded by the main thread before the capture thread starts and never changed until it stops, so the
// capture thread reads it without a channel. audio_stream is SDL's own locked queue (see audio.h).
typedef struct CaptureReplaySource
{
    char name[128];  // File name without directories.
    char path[1024];
    SDL_CameraSpec spec; // As recorded. MJPG for MJPEG, NV12 for dumped planes whatever their chroma size.
    CaptureReplayEnd end_behavior;

    // AVI: chunk index into the file, read on the capture thread.
    CaptureReplayChunk* video_chunks;
    int video_chunk_count;
    CaptureReplayChunk* audio_chunks;
    int audio_chunk_count;
    Uint64 audio_byte_count;
    SDL_AudioSpec audio_spec;      // freq 0 when there is no audio.
    SDL_AudioStream* audio_stream; // File format in, AUDIO_SAMPLE_RATE stereo float out. NULL without audio.

    // Single frame, held in memory.
    Uint8* packet;  // MJPEG only, the file's bytes.
    size_t packet_size;
    CaptureFrame planes; // Dumped planes. For an MJPEG packet, its load-time decode.
} CaptureReplaySource;

bool capture_replay_source_load(const char* path, CaptureReplayEnd end_behavior, CaptureReplaySource* out_source);
void capture_replay_source_free(CaptureReplaySource* source);
bool capture_replay_source_is_container(const CaptureReplaySource* source);

// Pure helpers, exposed for tests.
// When frame_index is due, counted from frame 0 of a pass.
Uint64 capture_replay_frame_time_ns(const SDL_CameraSpec* spec, int frame_index);
// Audio bytes the file holds up to media_time_ns, in whole sample frames, capped at the audio length.
Uint64 capture_replay_audio_bytes_at(const CaptureReplaySource* source, Uint64 media_time_ns);
// Row pitch of a raw NV12, YUY2 or UYVY frame of frame_size bytes. False when the size does not fit.
bool capture_replay_raw_pitch(SDL_PixelFormat format, int width, int height, Uint32 frame_size, int* out_pitch);
// False when an MJPEG packet reaches its end-of-image marker before any image scan, such as the 4-byte
// start-then-end-of-image packets the Genki ShadowCast sends between real frames at 1080p60 (issue #55).
// Anything malformed counts as having a scan, so the decoder still reports it.
bool capture_mjpeg_packet_has_scan(const Uint8* data, size_t size);

typedef struct CaptureContext
{
    SDL_Thread* thread;
    Uint32 wake_event_type;

    // Channel 2. Only the main thread moves it away from NONE, only the capture thread moves OPEN or
    // CLOSE back to NONE. QUIT is final.
    atomic_int command;
    // Written by the main thread only while command is NONE, read by the capture thread after it sees OPEN.
    CaptureRequest pending_request;

    CaptureFramePool pool;

    // Set before the thread starts and never changed, so the thread reads it without a channel. NULL
    // when no replay source was given.
    const CaptureReplaySource* replay_source;

    // Capture thread only.
    SDL_Camera* camera;
    SDL_CameraSpec active_spec;
    bool active_is_likely_decoded;
    MjpegDecoder* mjpeg_decoder;
    Uint64 next_sequence;
    Uint64 empty_packet_count;     // Since the thread started.
    bool has_logged_empty_packet;  // Since the last open.
    // Replay playback, capture thread only.
    bool is_replay_open;
    SDL_IOStream* replay_file;
    Uint8* replay_buffer;
    size_t replay_buffer_capacity;
    int replay_frame_index;        // Next frame to deliver.
    Uint64 replay_loop_start_ns;   // When frame 0 of the current pass was due.
    int replay_audio_chunk_index;  // Audio read position.
    Uint32 replay_audio_chunk_offset;
    Uint64 replay_audio_bytes_delivered; // In this pass.
} CaptureContext;

// replay_source may be NULL. It must outlive capture_stop.
bool capture_start(CaptureContext* context, Uint32 wake_event_type, const CaptureReplaySource* replay_source);
void capture_stop(CaptureContext* context);
// Returns false when an earlier command is still pending. The caller retries on a later frame.
// is_likely_decoded marks NV12 frames of this mode as JPEG_ASSUMED.
bool capture_request_open(CaptureContext* context, SDL_CameraID camera_id, const SDL_CameraSpec* spec,
                          bool is_likely_decoded);
bool capture_request_close(CaptureContext* context);
CaptureFrame* capture_take_latest_frame(CaptureContext* context);
bool capture_has_mjpeg_support(void);

// Device claims between viewer instances (issue 64)
//
// Several instances may run at once, each on its own video device. An instance claims the device it
// opens, so another instance does not open it too: on Windows a second open of a camera can succeed
// through camera sharing and then deliver frames it cannot decode. The claim is a named mutex on
// Windows and an flock on a lock file in the settings folder elsewhere. The OS drops both when the
// process exits, crashed or not.

typedef struct CaptureDeviceClaim
{
    Uint64 key; // 0 = nothing claimed.
#ifdef _WIN32
    void* mutex;
#else
    int lock_file; // Valid only while key is not 0.
#endif
} CaptureDeviceClaim;

// Identifies a device across processes by its name and its position among devices with that name.
// Ceiling: two identical units are told apart only by SDL's enumeration order, which every process
// sees the same while nothing is plugged in or out. Upgrade: a per-unit ID, if SDL ever exposes one.
Uint64 capture_device_claim_key(const char* device_name, int same_name_index);
// Claims key, then releases the earlier claim. Returns false and keeps the earlier claim when another
// instance holds key or the claim could not be made.
bool capture_claim_device(CaptureDeviceClaim* claim, Uint64 key);
void capture_release_device_claim(CaptureDeviceClaim* claim);
// True when some instance holds key. The caller's own claim reads as held too, so callers skip their
// own key.
bool capture_is_device_claimed(Uint64 key);
