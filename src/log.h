// Named log channels. Every module logs through one of these so output can be filtered by area.
#pragma once

#include <SDL3/SDL_log.h>

typedef enum LogChannel
{
    LOG_CHANNEL_CAPTURE = SDL_LOG_CATEGORY_CUSTOM,
    LOG_CHANNEL_DECODE,
    LOG_CHANNEL_RENDER,
    LOG_CHANNEL_AUDIO,
    LOG_CHANNEL_DEVICE,
    LOG_CHANNEL_DIAGNOSTICS,
    LOG_CHANNEL_END
} LogChannel;

// Sets every channel to Info priority (Verbose in debug builds) and prefixes messages with the channel name.
void log_init(void);

#define LOG_VERBOSE(channel, ...) SDL_LogVerbose((int)(channel), __VA_ARGS__)
#define LOG_INFO(channel, ...) SDL_LogInfo((int)(channel), __VA_ARGS__)
#define LOG_WARNING(channel, ...) SDL_LogWarn((int)(channel), __VA_ARGS__)
#define LOG_ERROR(channel, ...) SDL_LogError((int)(channel), __VA_ARGS__)
