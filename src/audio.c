#include "audio.h"

#include "log.h"

#include <SDL3/SDL.h>

int audio_bytes_for_ms(int milliseconds, int bytes_per_frame)
{
    const Sint64 frames = (Sint64)AUDIO_SAMPLE_RATE * milliseconds / 1000;
    return (int)(frames * bytes_per_frame);
}

AudioQueueAction audio_decide_queue_action(int queued_bytes, int target_bytes, int tolerance_bytes)
{
    if (queued_bytes > target_bytes + tolerance_bytes)
    {
        return AUDIO_QUEUE_DROP_CHUNK;
    }
    if (queued_bytes < target_bytes - tolerance_bytes || queued_bytes == 0)
    {
        return AUDIO_QUEUE_PAD_THEN_APPEND;
    }
    return AUDIO_QUEUE_APPEND;
}

bool audio_input_burst_mutes(AudioContext* context, int received_bytes, Uint64 now_ns)
{
    const Uint64 window_ns = (Uint64)AUDIO_BURST_WINDOW_MS * SDL_NS_PER_MS;
    if (context->burst_window_start_ns == 0 || now_ns - context->burst_window_start_ns >= window_ns)
    {
        context->burst_window_start_ns = now_ns;
        context->burst_window_bytes = 0;
    }
    context->burst_window_bytes += received_bytes;
    const int elapsed_ms = (int)((now_ns - context->burst_window_start_ns) / SDL_NS_PER_MS);
    const int allowed_ms = elapsed_ms * AUDIO_BURST_RATE_PERCENT / 100 + AUDIO_BURST_SLACK_MS;
    if (context->burst_window_bytes > audio_bytes_for_ms(allowed_ms, context->bytes_per_frame))
    {
        context->mute_until_ns = now_ns + (Uint64)AUDIO_BURST_MUTE_HOLD_MS * SDL_NS_PER_MS;
    }
    const bool is_muted = now_ns < context->mute_until_ns;
    if (is_muted != context->is_input_muted)
    {
        context->is_input_muted = is_muted;
        if (is_muted)
        {
            LOG_WARNING(LOG_CHANNEL_AUDIO, "Input arrives faster than real time, playing silence until it settles");
        }
        else
        {
            LOG_INFO(LOG_CHANNEL_AUDIO, "Input back to real time, unmuted");
        }
    }
    return is_muted;
}

static bool audio_reserve_scratch(AudioContext* context, int size)
{
    if (size <= context->scratch_capacity)
    {
        return true;
    }
    Uint8* scratch_buffer = (Uint8*)SDL_realloc(context->scratch_buffer, (size_t)size);
    if (scratch_buffer == NULL)
    {
        return false;
    }
    context->scratch_buffer = scratch_buffer;
    context->scratch_capacity = size;
    return true;
}

// Runs each time new input is available: on SDL's recording device thread, or for the replay input on
// the capture thread inside SDL_PutAudioStreamData, under the stream's lock.
static void SDLCALL audio_recording_callback(void* user_data, SDL_AudioStream* stream, int additional_amount, int total_amount)
{
    (void)additional_amount;
    (void)total_amount;
    AudioContext* context = (AudioContext*)user_data;

    const int available = SDL_GetAudioStreamAvailable(stream);
    if (available <= 0 || !audio_reserve_scratch(context, available))
    {
        return;
    }
    const int received = SDL_GetAudioStreamData(stream, context->scratch_buffer, available);
    if (received <= 0)
    {
        return;
    }
    if (audio_input_burst_mutes(context, received, SDL_GetTicksNS()))
    {
        // F32 silence is all zero bits.
        SDL_memset(context->scratch_buffer, 0, (size_t)received);
    }

    // Ceiling: drop and pad in whole chunks, which is audible as a click when the input and output
    // clocks drift apart far enough to cross the tolerance. Upgrade: resampling drift correction (#10).
    const int target_bytes = atomic_load(&context->target_queued_bytes);
    const int tolerance_bytes = audio_bytes_for_ms(AUDIO_TOLERANCE_MS, context->bytes_per_frame);
    const int queued_bytes = SDL_GetAudioStreamQueued(context->playback_stream);
    const AudioQueueAction action = audio_decide_queue_action(queued_bytes, target_bytes, tolerance_bytes);

    if (action == AUDIO_QUEUE_DROP_CHUNK)
    {
        ++context->dropped_chunk_count;
    }
    else
    {
        if (action == AUDIO_QUEUE_PAD_THEN_APPEND)
        {
            int silence_bytes = target_bytes - queued_bytes;
            silence_bytes -= silence_bytes % context->bytes_per_frame;
            if (silence_bytes > 0 && audio_reserve_scratch(context, received + silence_bytes))
            {
                // F32 silence is all zero bits. Place it after the received samples in the scratch buffer.
                SDL_memset(context->scratch_buffer + received, 0, (size_t)silence_bytes);
                SDL_PutAudioStreamData(context->playback_stream, context->scratch_buffer + received, silence_bytes);
                ++context->inserted_silence_count;
            }
        }
        SDL_PutAudioStreamData(context->playback_stream, context->scratch_buffer, received);
    }

    const Uint64 now_ms = SDL_GetTicks();
    if (now_ms - context->last_report_ticks_ms >= 5000 && (context->dropped_chunk_count > 0 || context->inserted_silence_count > 1))
    {
        LOG_INFO(LOG_CHANNEL_AUDIO, "Queue corrections in the last 5 s: %llu dropped chunks, %llu silence pads",
                 (unsigned long long)context->dropped_chunk_count, (unsigned long long)context->inserted_silence_count);
        context->dropped_chunk_count = 0;
        context->inserted_silence_count = 0;
        context->last_report_ticks_ms = now_ms;
    }
}

bool audio_is_open(const AudioContext* context)
{
    return context->recording_stream != NULL || context->is_replay_input_bound;
}

void audio_set_replay_input(AudioContext* context, SDL_AudioStream* replay_input)
{
    context->replay_input = replay_input;
}

void audio_set_delay_ms(AudioContext* context, int delay_ms)
{
    const int clamped_delay = SDL_clamp(delay_ms, 0, AUDIO_MAX_DELAY_MS);
    atomic_store(&context->target_queued_bytes,
                     audio_bytes_for_ms(AUDIO_BASE_BUFFER_MS + clamped_delay, context->bytes_per_frame));
}

bool audio_open(AudioContext* context, SDL_AudioDeviceID recording_device, SDL_AudioDeviceID playback_device, int delay_ms)
{
    audio_close(context);
    if (recording_device == 0)
    {
        return true;
    }

    const SDL_AudioSpec spec = {SDL_AUDIO_F32, AUDIO_CHANNEL_COUNT, AUDIO_SAMPLE_RATE};
    context->bytes_per_frame = SDL_AUDIO_FRAMESIZE(spec);
    audio_set_delay_ms(context, delay_ms);

    const SDL_AudioDeviceID playback_target = playback_device != 0 ? playback_device : SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK;
    context->playback_stream = SDL_OpenAudioDeviceStream(playback_target, &spec, NULL, NULL);
    if (context->playback_stream == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_AUDIO, "Opening playback device failed: %s", SDL_GetError());
        goto failed;
    }
    // Streams open paused. Start playback first so the first captured chunk has somewhere to go.
    if (!SDL_ResumeAudioStreamDevice(context->playback_stream))
    {
        LOG_ERROR(LOG_CHANNEL_AUDIO, "Resuming the playback device failed: %s", SDL_GetError());
        goto failed;
    }

    if (recording_device == AUDIO_REPLAY_INPUT_ID)
    {
        if (context->replay_input == NULL)
        {
            LOG_ERROR(LOG_CHANNEL_AUDIO, "Replay audio selected but the replay file has no audio");
            goto failed;
        }
        // The replay stream converts from the file's format to ours. Setting the callback takes the
        // stream's lock, so from here on the capture thread's puts feed this context.
        if (!SDL_SetAudioStreamFormat(context->replay_input, NULL, &spec) ||
            !SDL_SetAudioStreamPutCallback(context->replay_input, audio_recording_callback, context))
        {
            LOG_ERROR(LOG_CHANNEL_AUDIO, "Binding the replay audio failed: %s", SDL_GetError());
            goto failed;
        }
        context->is_replay_input_bound = true;
        LOG_INFO(LOG_CHANNEL_AUDIO, "Audio open: input replay file -> output '%s', delay %d ms",
                 SDL_GetAudioDeviceName(SDL_GetAudioStreamDevice(context->playback_stream)), delay_ms);
        return true;
    }

    context->recording_stream = SDL_OpenAudioDeviceStream(recording_device, &spec, audio_recording_callback, context);
    if (context->recording_stream == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_AUDIO, "Opening recording device failed: %s", SDL_GetError());
        goto failed;
    }
    if (!SDL_ResumeAudioStreamDevice(context->recording_stream))
    {
        LOG_ERROR(LOG_CHANNEL_AUDIO, "Resuming the recording device failed: %s", SDL_GetError());
        goto failed;
    }

    int playback_buffer_frames = 0;
    int recording_buffer_frames = 0;
    SDL_AudioSpec playback_device_spec;
    SDL_AudioSpec recording_device_spec;
    SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(context->playback_stream), &playback_device_spec, &playback_buffer_frames);
    SDL_GetAudioDeviceFormat(recording_device, &recording_device_spec, &recording_buffer_frames);
    LOG_INFO(LOG_CHANNEL_AUDIO, "Audio open: input '%s' %d Hz, %d frame buffer -> output '%s' %d Hz, %d frame buffer, delay %d ms",
             SDL_GetAudioDeviceName(recording_device), recording_device_spec.freq, recording_buffer_frames,
             SDL_GetAudioDeviceName(SDL_GetAudioStreamDevice(context->playback_stream)), playback_device_spec.freq,
             playback_buffer_frames, delay_ms);
    return true;

failed:
    audio_close(context);
    return false;
}

void audio_close(AudioContext* context)
{
    // Stopping the input first ends the callback before the playback stream goes away. Clearing the
    // replay callback waits on the stream's lock, so no capture-thread call is still inside it.
    if (context->recording_stream != NULL)
    {
        SDL_DestroyAudioStream(context->recording_stream);
        context->recording_stream = NULL;
    }
    if (context->is_replay_input_bound)
    {
        SDL_SetAudioStreamPutCallback(context->replay_input, NULL, NULL);
        context->is_replay_input_bound = false;
    }
    if (context->playback_stream != NULL)
    {
        SDL_DestroyAudioStream(context->playback_stream);
        context->playback_stream = NULL;
    }
    SDL_free(context->scratch_buffer);
    context->scratch_buffer = NULL;
    context->scratch_capacity = 0;
    context->dropped_chunk_count = 0;
    context->inserted_silence_count = 0;
    context->burst_window_start_ns = 0;
    context->burst_window_bytes = 0;
    context->mute_until_ns = 0;
    context->is_input_muted = false;
}
