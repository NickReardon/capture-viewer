// Named log channels. Every module logs through one of these so output can be filtered by area.
#pragma once

#include <SDL3/SDL_log.h>
#include <SDL3/SDL_stdinc.h>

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

// Sets every channel to Info priority (Verbose in debug builds), prefixes messages with the channel name and
// keeps them in the history. On Windows it also attaches to the console of a terminal that started the app.
void log_init(void);

// Writes the log to capture_viewer.log in the preferences folder from here on, keeping the previous run's file
// as capture_viewer.previous.log. Call once, before other threads start. Logs a warning and carries on when the
// file cannot be opened, for example while another window holds it on Windows.
void log_open_file(void);
// The log file's path, or "" when there is none.
const char* log_file_path(void);
// Appends to the log file without locks or allocation, for the exit handlers. Does nothing without a file.
void log_write_raw_to_file(const char* message);

const char* log_channel_name(int category);

// History of the newest lines, for the log panel.
// Ceiling: LOG_HISTORY_CAPACITY lines of up to LOG_ENTRY_TEXT_CAPACITY bytes (~2 MB). Older lines leave the
// panel, longer ones are cut. The log file and stderr keep everything. Upgrade: a byte ring of variable-length
// lines if history depth matters.
#define LOG_HISTORY_CAPACITY 2048
#define LOG_ENTRY_TEXT_CAPACITY 1024

typedef struct LogEntry
{
    Uint64 time_ns; // Since SDL's tick counter started.
    SDL_LogPriority priority;
    int category;
    char text[LOG_ENTRY_TEXT_CAPACITY];
} LogEntry;

// Locks the history for reading. Do not log between lock and unlock: a thread that is logging holds SDL's log
// lock and waits for this one, so logging here would deadlock.
void log_history_lock(void);
void log_history_unlock(void);
// Lines held, at most LOG_HISTORY_CAPACITY. Call with the history locked.
int log_history_count(void);
// Index 0 is the oldest line held. Call with the history locked.
const LogEntry* log_history_entry(int index);
void log_history_clear(void);

#define LOG_VERBOSE(channel, ...) SDL_LogVerbose((int)(channel), __VA_ARGS__)
#define LOG_INFO(channel, ...) SDL_LogInfo((int)(channel), __VA_ARGS__)
#define LOG_WARNING(channel, ...) SDL_LogWarn((int)(channel), __VA_ARGS__)
#define LOG_ERROR(channel, ...) SDL_LogError((int)(channel), __VA_ARGS__)
