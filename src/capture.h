// Capture: device mode policy, the frame pool shared with the main thread, and the capture thread.
//
// Threading (ADR 0004): the capture thread owns the SDL camera and the MJPEG decoder. It talks to the
// main thread only through the frame pool's shared slot index (channel 1) and the command flag
// (channel 2). SDL user events posted with the wake event type carry no data. They only wake the
// main thread so it reads channel 1 without polling.
#pragma once

#include <SDL3/SDL_atomic.h>
#include <SDL3/SDL_camera.h>
#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_thread.h>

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
    Uint64 device_timestamp_ns;
    Uint64 acquired_ticks_ns;
    Uint64 ready_ticks_ns;
    Uint64 sequence;
} CaptureFrame;

#define CAPTURE_FRAME_POOL_SIZE 3

// Triple buffer. The capture thread writes its own slot, then swaps it with the shared slot. The
// main thread swaps its own slot with the shared slot only when the shared slot holds a frame it has
// not seen. Neither side ever waits and the main thread always gets the newest frame (ADR 0003).
typedef struct CaptureFramePool
{
    CaptureFrame slots[CAPTURE_FRAME_POOL_SIZE];
    SDL_AtomicInt shared_slot; // Channel 1. Slot index, plus CAPTURE_FRAME_POOL_FRESH_BIT when unseen.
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

// Mode policy (ADR 0007).
bool capture_is_format_supported(SDL_PixelFormat format);
bool capture_is_format_uncompressed(SDL_PixelFormat format);
float capture_spec_frame_rate(const SDL_CameraSpec* spec);
// Returns the index of the preferred mode, or -1 when no mode is supported. display_refresh_hz <= 0
// means unknown and is treated as 60.
int capture_select_preferred_mode(const SDL_CameraSpec* const* specs, int spec_count, float display_refresh_hz);
void capture_describe_mode(const SDL_CameraSpec* spec, char* buffer, size_t buffer_size);

// Pixel conversion into the pool's semi-planar layout. Exposed for tests.
bool capture_frame_reserve(CaptureFrame* frame, int width, int height, int chroma_width, int chroma_height);
void capture_convert_nv12(CaptureFrame* frame, const Uint8* pixels, int pitch, int width, int height);
void capture_convert_packed_422(CaptureFrame* frame, const Uint8* pixels, int pitch, int width, int height, bool luma_first);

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
} CaptureRequest;

typedef struct MjpegDecoder MjpegDecoder;

// Still source: one captured frame from a file, replayed through the normal capture path in place of
// a device. It appears in the device catalog under CAPTURE_STILL_SOURCE_ID. Every tick the capture
// thread publishes it again, decoding an MJPEG packet each time the way a device frame would be.
// Ceiling: one frame looped at a fixed 60 fps. Upgrade: the replay backend (#7) with recorded timing.
#define CAPTURE_STILL_SOURCE_ID ((SDL_CameraID)0xFFFFFFFFu)
#define CAPTURE_STILL_SOURCE_FRAME_RATE 60

typedef struct CaptureStillSource
{
    char name[128];       // File name without directories.
    SDL_CameraSpec spec;  // MJPG for a packet, NV12 for dumped planes (whatever their chroma size).
    Uint8* packet;        // MJPEG only, the file's bytes.
    size_t packet_size;
    CaptureFrame planes;  // Decoded at load for MJPEG, read from the files for dumped planes.
} CaptureStillSource;

// Loads a raw MJPEG packet (detected by its JPEG start marker) or planes written by --dump-yuv,
// given the path of the luma file (<prefix>_luma_<W>x<H>.raw, with <prefix>_cbcr_<CW>x<CH>.raw beside it).
// Dumped planes carry no color metadata, so Auto color falls back to ADR 0008 defaults.
bool capture_still_source_load(const char* path, CaptureStillSource* out_source);
void capture_still_source_free(CaptureStillSource* source);

typedef struct CaptureContext
{
    SDL_Thread* thread;
    Uint32 wake_event_type;

    // Channel 2. Only the main thread moves it away from NONE, only the capture thread moves OPEN or
    // CLOSE back to NONE. QUIT is final.
    SDL_AtomicInt command;
    // Written by the main thread only while command is NONE, read by the capture thread after it sees OPEN.
    CaptureRequest pending_request;

    CaptureFramePool pool;

    // Set before the thread starts and never changed, so the thread reads it without a channel. NULL
    // when no still source was given.
    const CaptureStillSource* still_source;

    // Capture thread only.
    SDL_Camera* camera;
    SDL_CameraSpec active_spec;
    MjpegDecoder* mjpeg_decoder;
    bool is_still_source_open;
    Uint64 next_still_frame_ns;
    Uint64 next_sequence;
} CaptureContext;

// still_source may be NULL. It must outlive capture_stop.
bool capture_start(CaptureContext* context, Uint32 wake_event_type, const CaptureStillSource* still_source);
void capture_stop(CaptureContext* context);
// Returns false when an earlier command is still pending. The caller retries on a later frame.
bool capture_request_open(CaptureContext* context, SDL_CameraID camera_id, const SDL_CameraSpec* spec);
bool capture_request_close(CaptureContext* context);
CaptureFrame* capture_take_latest_frame(CaptureContext* context);
bool capture_has_mjpeg_support(void);
