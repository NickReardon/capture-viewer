// Windows launcher (issue #89): the capture_viewer.exe at the root of an install. It starts the app in the
// "current" folder, and before that finishes an interrupted update or puts back a version that works.
//
// install_layout.h describes the folders.
//
// Plain Win32 with the C runtime linked statically, so it runs when the app's DLLs are missing or damaged.

#include "install_layout.h"

#include <shellapi.h>

#include <stdlib.h> // _countof
#include <wchar.h>

#define LAUNCHER_COMMAND_LINE_CAPACITY 32768 // The most CreateProcess takes.
#define LAUNCHER_MAX_FAILURES 2
#define LAUNCHER_LOCK_TIMEOUT_MS 10000
#define LAUNCHER_RELEASES_URL L"https://github.com/NickReardon/capture-viewer/releases"

static bool launcher_has_error_stream;

// Repair and rollback. Both run with the install lock held.

// Puts the newest earlier version into "current", which must be free.
static bool launcher_restore_previous(void)
{
    const unsigned long number = install_highest_number(L"previous-", true);
    wchar_t name[32];
    (void)swprintf(name, _countof(name), L"previous-%lu", number);
    return number > 0 && install_rename(name, L"current");
}

static bool launcher_set_current_aside(wchar_t* out_name, size_t capacity)
{
    (void)swprintf(out_name, capacity, L"broken-%lu", install_highest_number(L"broken-", false) + 1);
    return install_rename(L"current", out_name);
}

// An update stopped between its two renames, or files were deleted. Returns false when nothing here can run.
static bool launcher_repair(void)
{
    if (install_exists(L"current", INSTALL_APP))
    {
        return true;
    }
    wchar_t broken[32];
    if (install_exists(L"current", NULL) && !launcher_set_current_aside(broken, _countof(broken)))
    {
        return false;
    }
    if (install_exists(L"staged", L"complete") && install_exists(L"staged", INSTALL_APP) &&
        install_rename(L"staged", L"current"))
    {
        return true;
    }
    return launcher_restore_previous();
}

// Swaps a version that keeps failing for the one before it. Leaves everything as it is when it cannot.
static bool launcher_roll_back(void)
{
    char version[INSTALL_VERSION_CAPACITY];
    char failures[LAUNCHER_MAX_FAILURES + 1];
    install_read_text(L"current", L"trial", version, sizeof(version));
    install_read_text(L"current", L"trial_failures", failures, sizeof(failures));
    if (version[0] == '\0' || lstrlenA(failures) < LAUNCHER_MAX_FAILURES || install_highest_number(L"previous-", true) == 0)
    {
        return false;
    }
    wchar_t broken[32];
    if (!launcher_set_current_aside(broken, _countof(broken)))
    {
        return false;
    }
    if (!launcher_restore_previous())
    {
        (void)install_rename(broken, L"current");
        return false;
    }
    (void)install_write_text(NULL, L"bad_version", version, false);
    return true;
}

// Running the app

// What follows the program name in this process's own command line, spaces included.
static const wchar_t* launcher_arguments(void)
{
    const wchar_t* cursor = GetCommandLineW();
    bool is_quoted = false;
    while (*cursor != L'\0' && (is_quoted || (*cursor != L' ' && *cursor != L'\t')))
    {
        is_quoted = *cursor == L'"' ? !is_quoted : is_quoted;
        ++cursor;
    }
    return cursor;
}

// A crash, or exit code 1 for a failed startup. abort and the app's fatal signal handler end with 3, which with
// arguments also means a test run on a slow capture mode. Exit code 2, bad arguments, is no failure.
static bool launcher_is_failed_start(DWORD exit_code, bool has_arguments)
{
    return exit_code == 1 || (exit_code == 3 && !has_arguments) || exit_code >= 0x80000000u;
}

// True lets this process live on. The app gets the same Ctrl+C and closes by itself. The handler is not
// inherited, unlike SetConsoleCtrlHandler(NULL, TRUE), which would make the app ignore Ctrl+C too.
static BOOL WINAPI launcher_ignore_console_control(DWORD control_type)
{
    return control_type == CTRL_C_EVENT || control_type == CTRL_BREAK_EVENT;
}

static bool launcher_start_app(const STARTUPINFOW* startup, PROCESS_INFORMATION* out_process)
{
    static wchar_t command_line[LAUNCHER_COMMAND_LINE_CAPACITY];
    wchar_t path[INSTALL_PATH_CAPACITY];
    install_path(path, L"current", INSTALL_APP);
    if (swprintf(command_line, _countof(command_line), L"\"%ls\"%ls", path, launcher_arguments()) < 0)
    {
        SetLastError(ERROR_FILENAME_EXCED_RANGE);
        return false;
    }
    STARTUPINFOW app_startup = *startup;
    return CreateProcessW(path, command_line, NULL, NULL, TRUE, 0, NULL, NULL, &app_startup, out_process) != 0;
}

// Keeps what this process was started with, such as "Run: Minimized" in a shortcut, and redirected streams.
static void launcher_read_startup(STARTUPINFOW* out_startup)
{
    static const DWORD stream_ids[] = {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE};
    GetStartupInfoW(out_startup);
    out_startup->lpReserved = NULL;
    out_startup->cbReserved2 = 0;
    out_startup->lpReserved2 = NULL;
    out_startup->dwFlags &= ~(DWORD)STARTF_USESTDHANDLES;
    HANDLE streams[_countof(stream_ids)];
    for (int stream_index = 0; stream_index < (int)_countof(stream_ids); ++stream_index)
    {
        streams[stream_index] = GetStdHandle(stream_ids[stream_index]);
        if (streams[stream_index] == INVALID_HANDLE_VALUE || GetFileType(streams[stream_index]) == FILE_TYPE_UNKNOWN)
        {
            streams[stream_index] = NULL;
            continue;
        }
        (void)SetHandleInformation(streams[stream_index], HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
        out_startup->dwFlags |= STARTF_USESTDHANDLES;
    }
    out_startup->hStdInput = streams[0];
    out_startup->hStdOutput = streams[1];
    out_startup->hStdError = streams[2];
    launcher_has_error_stream = streams[2] != NULL;
}

// Scripts read stderr, everyone else gets a message box.
static void launcher_report(const wchar_t* text, bool offer_download)
{
    if (launcher_has_error_stream)
    {
        char line[1024];
        const int length = WideCharToMultiByte(CP_UTF8, 0, text, -1, line, sizeof(line) - 1, NULL, NULL);
        DWORD written = 0;
        if (length > 0)
        {
            line[length - 1] = '\n';
            (void)WriteFile(GetStdHandle(STD_ERROR_HANDLE), line, (DWORD)length, &written, NULL);
        }
        return;
    }
    const UINT buttons = offer_download ? MB_OKCANCEL : MB_OK;
    if (MessageBoxW(NULL, text, L"Capture Viewer", buttons | MB_ICONERROR | MB_SETFOREGROUND) == IDOK && offer_download)
    {
        (void)ShellExecuteW(NULL, L"open", LAUNCHER_RELEASES_URL, NULL, NULL, SW_SHOWNORMAL);
    }
}

static bool launcher_find_root(void)
{
    const DWORD length = GetModuleFileNameW(NULL, install_root, INSTALL_PATH_CAPACITY);
    if (length == 0 || length >= INSTALL_PATH_CAPACITY - INSTALL_PATH_RESERVE)
    {
        return false;
    }
    wchar_t* last_separator = wcsrchr(install_root, L'\\');
    if (last_separator == NULL)
    {
        return false;
    }
    *last_separator = L'\0';
    return true;
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE previous_instance, PWSTR arguments, int show_command)
{
    (void)instance;
    (void)previous_instance;
    (void)show_command;
    STARTUPINFOW startup;
    launcher_read_startup(&startup);
    // After reading the streams: attaching fills in missing ones. The app attaches to its parent's console,
    // which is this process's, so a terminal that started the launcher shows the app's output.
    if (AttachConsole(ATTACH_PARENT_PROCESS))
    {
        (void)SetConsoleCtrlHandler(launcher_ignore_console_control, TRUE);
    }
    if (!launcher_find_root())
    {
        launcher_report(L"Capture Viewer cannot start from this folder. Its path is too long.", false);
        return 1;
    }

    DWORD exit_code = 1;
    // Twice at most: a second failure rolls back and starts the restored version at once.
    for (int run_index = 0; run_index < 2; ++run_index)
    {
        HANDLE lock = install_lock(LAUNCHER_LOCK_TIMEOUT_MS);
        // Without the lock another process is changing the folders. Starting what is there is all that is safe.
        const bool is_ready = lock != NULL ? launcher_repair() : install_exists(L"current", INSTALL_APP);
        if (!is_ready)
        {
            install_unlock(lock);
            launcher_report(L"Capture Viewer's files are missing and there is no earlier version to go back to.\n\n"
                            L"Download it again and extract it over this folder. Your settings are kept.",
                            true);
            return 1;
        }
        if (lock != NULL)
        {
            (void)launcher_roll_back(); // In case the launcher was closed before it could.
        }
        char trial_version[INSTALL_VERSION_CAPACITY];
        install_read_text(L"current", L"trial", trial_version, sizeof(trial_version));
        PROCESS_INFORMATION process;
        const bool is_started = launcher_start_app(&startup, &process);
        const DWORD start_error = GetLastError();
        install_unlock(lock);

        if (is_started)
        {
            CloseHandle(process.hThread);
            (void)WaitForSingleObject(process.hProcess, INFINITE);
            (void)GetExitCodeProcess(process.hProcess, &exit_code);
            CloseHandle(process.hProcess);
        }
        if (is_started && !launcher_is_failed_start(exit_code, arguments[0] != L'\0'))
        {
            return (int)exit_code;
        }

        // Counted only while the same version is still on trial: another window may have started it fine, or
        // another launcher may have replaced it.
        bool is_rolled_back = false;
        lock = trial_version[0] != '\0' ? install_lock(LAUNCHER_LOCK_TIMEOUT_MS) : NULL;
        if (lock != NULL)
        {
            char current_version[INSTALL_VERSION_CAPACITY];
            install_read_text(L"current", L"trial", current_version, sizeof(current_version));
            if (lstrcmpA(current_version, trial_version) == 0)
            {
                // A folder that cannot be written cannot be updated either, so there is no trial to count.
                (void)install_write_text(L"current", L"trial_failures", "x", true);
                is_rolled_back = launcher_roll_back();
            }
            install_unlock(lock);
        }
        if (is_rolled_back)
        {
            continue;
        }
        if (!is_started)
        {
            wchar_t text[256];
            (void)swprintf(text, _countof(text), L"Windows could not start Capture Viewer (error %lu).", start_error);
            launcher_report(text, false);
        }
        return (int)exit_code;
    }
    return (int)exit_code;
}
