#include "diagnostics.h"

#include "log.h"

#include <signal.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dbghelp.h>
#include <io.h>
#include <stdio.h>
#else
#include <unistd.h>
#endif

// A process that vanishes without the "Shutting down" line died on one of these paths, and each one
// writes a last line first. Handlers write straight to stderr and the log file, because the process may be
// in no state to run SDL's logging.

static volatile sig_atomic_t diagnostics_clean_exit = 0;

void diagnostics_write_raw(const char* message)
{
#ifdef _WIN32
    // stderr's descriptor, which is not 2 when log_init reopened it on a parent's console.
    (void)_write(_fileno(stderr), message, (unsigned int)strlen(message));
#else
    (void)!write(STDERR_FILENO, message, strlen(message));
#endif
    log_write_raw_to_file(message); // NOLINT(bugprone-signal-handler): only calls write or WriteFile.
}

void diagnostics_mark_clean_exit(void)
{
    diagnostics_clean_exit = 1;
}

static void diagnostics_signal_handler(int signal_number)
{
    switch (signal_number)
    {
    case SIGABRT:
        diagnostics_write_raw("[Diagnostics] Fatal: abort (failed assert or runtime error)\n");
        break;
    case SIGSEGV:
        diagnostics_write_raw("[Diagnostics] Fatal: segmentation fault\n");
        break;
    case SIGFPE:
        diagnostics_write_raw("[Diagnostics] Fatal: floating point exception\n");
        break;
    case SIGILL:
        diagnostics_write_raw("[Diagnostics] Fatal: illegal instruction\n");
        break;
    default:
        diagnostics_write_raw("[Diagnostics] Fatal signal\n");
        break;
    }
    signal(signal_number, SIG_DFL);
    raise(signal_number);
}

static void diagnostics_at_exit(void)
{
    if (!diagnostics_clean_exit)
    {
        diagnostics_write_raw("[Diagnostics] Process exiting outside the normal shutdown path\n");
    }
}

#ifdef _WIN32
static LONG WINAPI diagnostics_unhandled_exception_filter(EXCEPTION_POINTERS* exception_pointers)
{
    char message[192];
    snprintf(message, sizeof(message),
             "[Diagnostics] Fatal: unhandled exception 0x%08lx at %p, writing capture_viewer_crash.dmp\n",
             (unsigned long)exception_pointers->ExceptionRecord->ExceptionCode,
             exception_pointers->ExceptionRecord->ExceptionAddress);
    diagnostics_write_raw(message);

    HANDLE dump_file = CreateFileA("capture_viewer_crash.dmp", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                                   FILE_ATTRIBUTE_NORMAL, NULL);
    if (dump_file != INVALID_HANDLE_VALUE)
    {
        MINIDUMP_EXCEPTION_INFORMATION exception_information;
        exception_information.ThreadId = GetCurrentThreadId();
        exception_information.ExceptionPointers = exception_pointers;
        exception_information.ClientPointers = FALSE;
        MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), dump_file, MiniDumpWithThreadInfo,
                          &exception_information, NULL, NULL);
        CloseHandle(dump_file);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static BOOL WINAPI diagnostics_console_control_handler(DWORD control_type)
{
    if (control_type == CTRL_CLOSE_EVENT)
    {
        // Closing the console window ends the process within seconds, without a quit event.
        diagnostics_write_raw("[Diagnostics] Console window closed, the process is ending\n");
    }
    else if (control_type == CTRL_LOGOFF_EVENT || control_type == CTRL_SHUTDOWN_EVENT)
    {
        diagnostics_write_raw("[Diagnostics] Windows logoff or shutdown, the process is ending\n");
    }
    // Ctrl+C and Ctrl+Break go on to SDL, which turns them into a quit event.
    return FALSE;
}
#endif

void diagnostics_install_exit_handlers(void)
{
    signal(SIGABRT, diagnostics_signal_handler);
    signal(SIGSEGV, diagnostics_signal_handler);
    signal(SIGFPE, diagnostics_signal_handler);
    signal(SIGILL, diagnostics_signal_handler);
    atexit(diagnostics_at_exit);
#ifdef _WIN32
    SetUnhandledExceptionFilter(diagnostics_unhandled_exception_filter);
    SetConsoleCtrlHandler(diagnostics_console_control_handler, TRUE);
#endif
}
