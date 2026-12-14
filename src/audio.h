// Audio: plays the capture device's audio input on an output device with an adjustable delay.
//
// Threading (ADR 0004): SDL's recording device thread runs audio_recording_callback, which moves
// captured samples into the playback stream. The only value it reads from the main thread is the
// target queue size (channel 3). For a replay file the input is the replay source's SDL audio stream
// instead of a device: the capture thread puts samples into it, and the same callback runs on the
// capture thread inside SDL's stream lock.
//
// Video is the master clock. The playback queue is held near a target of AUDIO_BASE_BUFFER_MS plus the
// user's delay: a chunk is dropped when the queue runs long and silence is added when it runs dry.
#pragma once

#include <SDL3/SDL_atomic.h>
#include <SDL3/SDL_audio.h>

#include <stdbool.h>

#define AUDIO_SAMPLE_RATE 48000
#define AUDIO_CHANNEL_COUNT 2
#define AUDIO_BASE_BUFFER_MS 20
#define AUDIO_TOLERANCE_MS 20
#define AUDIO_MAX_DELAY_MS 500

// Recording device id that selects the replay input. Real ids count up from small numbers.
#define AUDIO_REPLAY_INPUT_ID ((SDL_AudioDeviceID)0xFFFFFFF0u)

typedef struct AudioContext
{
    SDL_AudioStream* recording_stream;
    SDL_AudioStream* playback_stream;
    SDL_AtomicInt target_queued_bytes; // Channel 3.
    int bytes_per_frame;
    SDL_AudioStream* replay_input; // Set once before the first open, owned by the replay source. May be NULL.
    bool is_replay_input_bound;

    // Input thread only: SDL's recording thread, or the capture thread for the replay input.
    Uint8* scratch_buffer;
    int scratch_capacity;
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
