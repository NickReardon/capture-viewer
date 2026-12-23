// Logging: one output function that sends every line to stderr, the debugger on Windows, the log file and the
// history the log panel reads.
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L // NOLINT(bugprone-reserved-identifier): a feature test macro for O_CLOEXEC under -std=c17.
#endif

#include "log.h"
#include "profile.h"

#include <SDL3/SDL.h>

#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#define LOG_LINE_CAPACITY (LOG_ENTRY_TEXT_CAPACITY + 64)

typedef struct LogHistory
{
    SDL_Mutex* mutex;
    LogEntry entries[LOG_HISTORY_CAPACITY];
    int first; // Index of the oldest line in entries.
    int count;
} LogHistory;

// Process lifetime: lines are logged until the very end, so neither the mutex nor the file is ever released.
static LogHistory log_history;
static char log_file_path_text[1024];
#ifdef _WIN32
static HANDLE log_file = INVALID_HANDLE_VALUE;
#else
static int log_file = -1;
#endif

const char* log_channel_name(int category)
{
    switch (category)
    {
    case LOG_CHANNEL_CAPTURE:
        return "Capture";
    case LOG_CHANNEL_DECODE:
        return "Decode";
    case LOG_CHANNEL_RENDER:
        return "Render";
    case LOG_CHANNEL_AUDIO:
        return "Audio";
    case LOG_CHANNEL_DEVICE:
        return "Device";
    case LOG_CHANNEL_DIAGNOSTICS:
        return "Diagnostics";
    default:
        return "SDL";
    }
}

// The same prefixes as SDL's default output, so stderr reads as it did before.
static const char* log_priority_prefix(SDL_LogPriority priority)
{
    switch (priority)
    {
    case SDL_LOG_PRIORITY_TRACE:
        return "TRACE";
    case SDL_LOG_PRIORITY_VERBOSE:
        return "VERBOSE";
    case SDL_LOG_PRIORITY_DEBUG:
        return "DEBUG";
    case SDL_LOG_PRIORITY_INFO:
        return "INFO";
    case SDL_LOG_PRIORITY_WARN:
        return "WARN";
    case SDL_LOG_PRIORITY_ERROR:
        return "ERROR";
    case SDL_LOG_PRIORITY_CRITICAL:
        return "CRITICAL";
    default:
        return "LOG";
    }
}

static void log_write_to_file(const char* text, size_t length)
{
#ifdef _WIN32
    if (log_file != INVALID_HANDLE_VALUE)
    {
        DWORD written = 0;
        (void)WriteFile(log_file, text, (DWORD)length, &written, NULL);
    }
#else
    if (log_file >= 0)
    {
        (void)!write(log_file, text, length);
    }
#endif
}

// Async-signal-safe: only write or WriteFile on a handle that is set once at startup.
void log_write_raw_to_file(const char* message)
{
    log_write_to_file(message, strlen(message));
}

static void log_history_append(Uint64 time_ns, int category, SDL_LogPriority priority, const char* message)
{
    SDL_LockMutex(log_history.mutex);
    LogEntry* entry;
    if (log_history.count < LOG_HISTORY_CAPACITY)
    {
        entry = &log_history.entries[(log_history.first + log_history.count) % LOG_HISTORY_CAPACITY];
        ++log_history.count;
    }
    else
    {
        // Full: the newest line takes the oldest line's slot.
        entry = &log_history.entries[log_history.first];
        log_history.first = (log_history.first + 1) % LOG_HISTORY_CAPACITY;
    }
    entry->time_ns = time_ns;
    entry->priority = priority;
    entry->category = category;
    SDL_strlcpy(entry->text, message, sizeof(entry->text));
    SDL_UnlockMutex(log_history.mutex);
}

// SDL calls this with its own log lock held, so calls never overlap and each line is written whole.
static void SDLCALL log_output(void* user_data, int category, SDL_LogPriority priority, const char* message)
{
    (void)user_data;
    const Uint64 time_ns = SDL_GetTicksNS();
    char line[LOG_LINE_CAPACITY];
    SDL_snprintf(line, sizeof(line), "%s: [%s] %s\n", log_priority_prefix(priority), log_channel_name(category), message);
    fputs(line, stderr);
#ifdef _WIN32
    // Visual Studio's Output window, where a GUI app's log shows while debugging.
    OutputDebugStringA(line);
#endif
    char stamped[LOG_LINE_CAPACITY + 16];
    const int stamped_length = SDL_snprintf(stamped, sizeof(stamped), "%10.3f %s", (double)time_ns / (double)SDL_NS_PER_SECOND, line);
    if (stamped_length > 0)
    {
        log_write_to_file(stamped, SDL_min((size_t)stamped_length, sizeof(stamped) - 1));
    }
    log_history_append(time_ns, category, priority, message);
    // Puts the line on the profiler timeline at the moment it was logged. The length leaves out the newline.
    PROFILE_MESSAGE(line, SDL_strlen(line) - 1);
}

#ifdef _WIN32
// The executable is a GUI app, which starts with no console. Started from a terminal, it borrows that
// terminal's console so --help, --list-modes and the log print there. A stream the parent redirected (ctest's
// pipes, a file) already has a handle and is kept.
static void log_attach_parent_console(void)
{
    const bool is_output_missing = GetFileType(GetStdHandle(STD_OUTPUT_HANDLE)) == FILE_TYPE_UNKNOWN;
    const bool is_error_missing = GetFileType(GetStdHandle(STD_ERROR_HANDLE)) == FILE_TYPE_UNKNOWN;
    if ((!is_output_missing && !is_error_missing) || !AttachConsole(ATTACH_PARENT_PROCESS))
    {
        return;
    }
    FILE* stream = NULL;
    if (is_output_missing)
    {
        (void)freopen_s(&stream, "CONOUT$", "w", stdout);
    }
    if (is_error_missing)
    {
        (void)freopen_s(&stream, "CONOUT$", "w", stderr);
    }
}
#endif

void log_init(void)
{
#ifdef _WIN32
    log_attach_parent_console();
#endif
#ifdef NDEBUG
    const SDL_LogPriority priority = SDL_LOG_PRIORITY_INFO;
#else
    const SDL_LogPriority priority = SDL_LOG_PRIORITY_VERBOSE;
#endif
    for (int channel = LOG_CHANNEL_CAPTURE; channel < LOG_CHANNEL_END; ++channel)
    {
        SDL_SetLogPriority(channel, priority);
    }
    if (log_history.mutex == NULL)
    {
        log_history.mutex = SDL_CreateMutex();
    }
    SDL_SetLogOutputFunction(log_output, NULL);
}

void log_open_file(void)
{
    char* folder = SDL_GetPrefPath(NULL, CAPTURE_VIEWER_PREFERENCES_FOLDER);
    if (folder == NULL)
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "No log file: preferences folder unavailable (%s)", SDL_GetError());
        return;
    }
    char path[sizeof(log_file_path_text)];
    char previous_path[sizeof(log_file_path_text)];
    SDL_snprintf(path, sizeof(path), "%scapture_viewer.log", folder);
    SDL_snprintf(previous_path, sizeof(previous_path), "%scapture_viewer.previous.log", folder);
    SDL_free(folder);

    bool is_open = false;
#ifdef _WIN32
    // Not SDL_iconv_utf8_ucs2, whose byte order is not the one Windows uses.
    wchar_t* path_wide = (wchar_t*)SDL_iconv_string("UTF-16LE", "UTF-8", path, SDL_strlen(path) + 1);
    wchar_t* previous_path_wide = (wchar_t*)SDL_iconv_string("UTF-16LE", "UTF-8", previous_path, SDL_strlen(previous_path) + 1);
    if (path_wide == NULL || previous_path_wide == NULL)
    {
        goto cleanup;
    }
    // Fails while another window has the file open, and then opening it below fails too: that window keeps
    // the file and this one logs to the panel and stderr only.
    (void)MoveFileExW(path_wide, previous_path_wide, MOVEFILE_REPLACE_EXISTING);
    log_file = CreateFileW(path_wide, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    is_open = log_file != INVALID_HANDLE_VALUE;
cleanup:
    SDL_free(path_wide);
    SDL_free(previous_path_wide);
#else
    // Another window writing the file keeps writing to it under the previous name.
    (void)rename(path, previous_path);
    log_file = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    is_open = log_file >= 0;
#endif
    if (!is_open)
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "No log file: cannot open %s (in use by another window?)", path);
        return;
    }
    SDL_strlcpy(log_file_path_text, path, sizeof(log_file_path_text));
    LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Log file: %s", path);
}

const char* log_file_path(void)
{
    return log_file_path_text;
}

void log_history_lock(void)
{
    SDL_LockMutex(log_history.mutex);
}

void log_history_unlock(void)
{
    SDL_UnlockMutex(log_history.mutex);
}

int log_history_count(void)
{
    return log_history.count;
}

const LogEntry* log_history_entry(int index)
{
    if (index < 0 || index >= log_history.count)
    {
        return NULL;
    }
    return &log_history.entries[(log_history.first + index) % LOG_HISTORY_CAPACITY];
}

void log_history_clear(void)
{
    SDL_LockMutex(log_history.mutex);
    log_history.first = 0;
    log_history.count = 0;
    SDL_UnlockMutex(log_history.mutex);
}
