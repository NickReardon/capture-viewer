// Audio: plays the capture device's audio input on an output device with an adjustable delay.
//
// Threading (ADR 0004): SDL's recording device thread runs audio_recording_callback, which moves
// captured samples into the playback stream. The only value it reads from the main thread is the
// target queue size (channel 3). For a replay file the input is the replay source's SDL audio stream
// instead of a device: the capture thread puts samples into it, and the same callback runs on the
// capture thread inside SDL's stream lock.
//
// Video is the master clock. The playback queue is held near a target of AUDIO_BASE_BUFFER_MS plus the
// user's delay. Steady clock drift between input and output is absorbed by nudging the playback stream's
// resample ratio (AudioDriftController). Only when the queue leaves the tolerance band, after a delay
// change, a stall or drift beyond the ratio limit, is a chunk dropped or silence added.
#pragma once

#include <SDL3/SDL_audio.h>

#include <stdatomic.h>
#include <stdbool.h>

#define AUDIO_SAMPLE_RATE 48000
#define AUDIO_CHANNEL_COUNT 2
#define AUDIO_BASE_BUFFER_MS 20
#define AUDIO_TOLERANCE_MS 20
#define AUDIO_MAX_DELAY_MS 500

// Drift correction tuning. With the proportional gain the queue error decays with a time constant of
// 1 / (1000 * gain) = 10 s, slow enough that the pitch change is far below audibility. The integral term
// absorbs a steady drift so the queue settles on target instead of a fixed offset from it. The limit,
// 0.5% (about 9 cents), is many times the drift between two crystal clocks (typically under 0.03%).
#define AUDIO_DRIFT_FILTER_SECONDS 1.0
#define AUDIO_DRIFT_PROPORTIONAL_GAIN 1.0e-4 // Ratio offset per ms of queue error.
#define AUDIO_DRIFT_INTEGRAL_SECONDS 40.0
#define AUDIO_DRIFT_MAX_RATIO_OFFSET 0.005

// Recording device id that selects the replay input. Real ids count up from small numbers.
#define AUDIO_REPLAY_INPUT_ID ((SDL_AudioDeviceID)0xFFFFFFF0u)

// Proportional-integral controller from queue error to playback resample ratio. Input thread only.
typedef struct AudioDriftController
{
    double filtered_error_ms;
    double integral_offset; // Ratio offset learned from steady drift. Kept across delay changes.
    bool has_filtered_error;
} AudioDriftController;

typedef struct AudioContext
{
    SDL_AudioStream* recording_stream;
    SDL_AudioStream* playback_stream;
    atomic_int target_queued_bytes; // Channel 3.
    int bytes_per_frame;
    SDL_AudioStream* replay_input; // Set once before the first open, owned by the replay source. May be NULL.
    bool is_replay_input_bound;

    // Input thread only: SDL's recording thread, or the capture thread for the replay input.
    Uint8* scratch_buffer;
    int scratch_capacity;
    AudioDriftController drift_controller;
    float applied_ratio;
    Uint64 last_callback_ticks_ns;
    int report_min_error_bytes;
    int report_max_error_bytes;
    Uint64 dropped_chunk_count;
    Uint64 inserted_silence_count;
    Uint64 last_report_ticks_ms;
} AudioContext;

// recording_device 0 means no input, and nothing is opened. AUDIO_REPLAY_INPUT_ID means the replay input.
// playback_device 0 means the system default.
bool audio_open(AudioContext* context, SDL_AudioDeviceID recording_device, SDL_AudioDeviceID playback_device, int delay_ms);
void audio_close(AudioContext* context);
// Call before the first audio_open. The stream must outlive every audio_close.
void audio_set_replay_input(AudioContext* context, SDL_AudioStream* replay_input);
void audio_set_delay_ms(AudioContext* context, int delay_ms);
bool audio_is_open(const AudioContext* context);

// Pure helpers, exposed for tests.
int audio_bytes_for_ms(int milliseconds, int bytes_per_frame);

typedef enum AudioQueueAction
{
    AUDIO_QUEUE_APPEND,
    AUDIO_QUEUE_DROP_CHUNK,
    AUDIO_QUEUE_PAD_THEN_APPEND
} AudioQueueAction;

AudioQueueAction audio_decide_queue_action(int queued_bytes, int target_bytes, int tolerance_bytes);

// Returns the playback frequency ratio for a queue error (queued minus target) measured elapsed_seconds
// after the previous call. Pass is_in_range false when the fallback dropped or padded: the controller then
// discards its filtered error and holds the learned drift, so the step does not wind up the integral.
double audio_drift_controller_update(AudioDriftController* controller, double error_ms, double elapsed_seconds, bool is_in_range);
