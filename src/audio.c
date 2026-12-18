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

double audio_drift_controller_update(AudioDriftController* controller, double error_ms, double elapsed_seconds, bool is_in_range)
{
    if (!is_in_range)
    {
        // The fallback just moved the queue by a whole chunk or more, so the filtered error is stale. Hold
        // the learned drift and start filtering again from the next in-range sample.
        controller->has_filtered_error = false;
        controller->filtered_error_ms = 0.0;
        return 1.0 + controller->integral_offset;
    }
    if (!controller->has_filtered_error)
    {
        controller->filtered_error_ms = error_ms;
        controller->has_filtered_error = true;
    }
    else
    {
        // One-pole low-pass. The raw error swings by a device period and an input chunk depending on when
        // the sample lands, which would otherwise reach the ratio as wobble.
        const double smoothing = elapsed_seconds / (AUDIO_DRIFT_FILTER_SECONDS + elapsed_seconds);
        controller->filtered_error_ms += smoothing * (error_ms - controller->filtered_error_ms);
    }

    const double proportional = AUDIO_DRIFT_PROPORTIONAL_GAIN * controller->filtered_error_ms;
    const double integral = controller->integral_offset + proportional * elapsed_seconds / AUDIO_DRIFT_INTEGRAL_SECONDS;
    // Clamping the integral to the same limit as the output keeps it from winding up while saturated.
    controller->integral_offset = SDL_clamp(integral, -AUDIO_DRIFT_MAX_RATIO_OFFSET, AUDIO_DRIFT_MAX_RATIO_OFFSET);
    const double offset = SDL_clamp(proportional + controller->integral_offset, -AUDIO_DRIFT_MAX_RATIO_OFFSET,
                                    AUDIO_DRIFT_MAX_RATIO_OFFSET);
    return 1.0 + offset;
}

static void audio_reset_drift_report(AudioContext* context)
{
    context->dropped_chunk_count = 0;
    context->inserted_silence_count = 0;
    context->report_min_error_bytes = SDL_MAX_SINT32;
    context->report_max_error_bytes = SDL_MIN_SINT32;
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

    const int target_bytes = atomic_load(&context->target_queued_bytes);
    const int tolerance_bytes = audio_bytes_for_ms(AUDIO_TOLERANCE_MS, context->bytes_per_frame);
    const int queued_bytes = SDL_GetAudioStreamQueued(context->playback_stream);
    const AudioQueueAction action = audio_decide_queue_action(queued_bytes, target_bytes, tolerance_bytes);

    // Drift correction. A ratio above 1 makes the playback stream consume its queue faster. SDL applies the
    // ratio to the input rate in whole Hz, so the effective ratio moves in steps of about 21 ppm and the
    // controller alternates between neighboring steps when the drift falls between them.
    const Uint64 now_ns = SDL_GetTicksNS();
    double elapsed_seconds = 0.0;
    if (context->last_callback_ticks_ns != 0)
    {
        // A long gap means a stall, which the fallback handles. Cap it so it cannot swing the integral.
        elapsed_seconds = SDL_min((double)(now_ns - context->last_callback_ticks_ns) / (double)SDL_NS_PER_SECOND, 0.25);
    }
    context->last_callback_ticks_ns = now_ns;
    const int error_bytes = queued_bytes - target_bytes;
    const double error_ms = (double)error_bytes * 1000.0 / ((double)AUDIO_SAMPLE_RATE * context->bytes_per_frame);
    const float ratio = (float)audio_drift_controller_update(&context->drift_controller, error_ms, elapsed_seconds,
                                                             action == AUDIO_QUEUE_APPEND);
    if (ratio != context->applied_ratio && SDL_SetAudioStreamFrequencyRatio(context->playback_stream, ratio))
    {
        context->applied_ratio = ratio;
    }
    context->report_min_error_bytes = SDL_min(context->report_min_error_bytes, error_bytes);
    context->report_max_error_bytes = SDL_max(context->report_max_error_bytes, error_bytes);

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

    const Uint64 now_ms = now_ns / SDL_NS_PER_MS;
    if (now_ms - context->last_report_ticks_ms >= 5000)
    {
        const double bytes_per_ms = (double)AUDIO_SAMPLE_RATE * context->bytes_per_frame / 1000.0;
        LOG_VERBOSE(LOG_CHANNEL_AUDIO, "Drift: ratio %+.0f ppm, queue error %+.1f to %+.1f ms around target %.1f ms",
                    ((double)context->applied_ratio - 1.0) * 1.0e6, context->report_min_error_bytes / bytes_per_ms,
                    context->report_max_error_bytes / bytes_per_ms, target_bytes / bytes_per_ms);
        if (context->dropped_chunk_count > 0 || context->inserted_silence_count > 1)
        {
            LOG_INFO(LOG_CHANNEL_AUDIO, "Queue corrections in the last 5 s: %llu dropped chunks, %llu silence pads",
                     (unsigned long long)context->dropped_chunk_count, (unsigned long long)context->inserted_silence_count);
        }
        audio_reset_drift_report(context);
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
    // A new device pair has its own drift, so the controller starts over.
    SDL_zero(context->drift_controller);
    context->applied_ratio = 1.0f;
    context->last_callback_ticks_ns = 0;
    audio_reset_drift_report(context);
}
