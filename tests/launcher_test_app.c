// Stands in for the app in tests/test_launcher.c. Reads "behavior" beside its own exe:
//   exit <n>   ends with exit code n
//   crash      writes through a null pointer
//   echo       prints its command line tail to stdout and "error" to stderr, copies stdin, ends with 0
//   ctrl-c     raises Ctrl+C for its console, ends with 42 when its own handler saw it
// Each run first appends the first character of "id" beside the exe to "runs" in the install's root.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static volatile LONG control_seen = 0;

static BOOL WINAPI note_control(DWORD control_type)
{
    (void)control_type;
    InterlockedExchange(&control_seen, 1);
    return TRUE;
}

static void read_beside(const char* folder, const char* name, char* out_text, size_t capacity)
{
    char path[1024];
    (void)snprintf(path, sizeof(path), "%s\\%s", folder, name);
    out_text[0] = '\0';
    FILE* file = fopen(path, "rb");
    if (file != NULL)
    {
        out_text[fread(out_text, 1, capacity - 1, file)] = '\0';
        (void)fclose(file);
    }
}

int WINAPI WinMain(HINSTANCE instance, HINSTANCE previous_instance, LPSTR arguments, int show_command)
{
    (void)instance;
    (void)previous_instance;
    (void)show_command;
    char folder[1024];
    (void)GetModuleFileNameA(NULL, folder, sizeof(folder));
    *strrchr(folder, '\\') = '\0';
    char id[8];
    char behavior[64];
    read_beside(folder, "id", id, sizeof(id));
    read_beside(folder, "behavior", behavior, sizeof(behavior));

    // One append per run, so several at once never lose one.
    char runs_path[1100];
    (void)snprintf(runs_path, sizeof(runs_path), "%s\\..\\runs", folder);
    const HANDLE runs = CreateFileA(runs_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, 0, NULL);
    DWORD written = 0;
    (void)WriteFile(runs, id, 1, &written, NULL);
    CloseHandle(runs);

    if (strcmp(behavior, "crash") == 0)
    {
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
        RaiseException(EXCEPTION_ACCESS_VIOLATION, EXCEPTION_NONCONTINUABLE, 0, NULL);
    }
    if (strcmp(behavior, "echo") == 0)
    {
        char input[256];
        const HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
        (void)WriteFile(output, arguments, (DWORD)strlen(arguments), &written, NULL);
        (void)WriteFile(output, "|", 1, &written, NULL);
        DWORD length = 0;
        while (ReadFile(GetStdHandle(STD_INPUT_HANDLE), input, sizeof(input), &length, NULL) && length > 0)
        {
            (void)WriteFile(output, input, length, &written, NULL);
        }
        (void)WriteFile(GetStdHandle(STD_ERROR_HANDLE), "error", 5, &written, NULL);
        return 0;
    }
    if (strcmp(behavior, "ctrl-c") == 0)
    {
        if (!AttachConsole(ATTACH_PARENT_PROCESS))
        {
            return 40;
        }
        (void)SetConsoleCtrlHandler(note_control, TRUE);
        if (!GenerateConsoleCtrlEvent(CTRL_C_EVENT, 0))
        {
            return 41;
        }
        Sleep(500);
        return control_seen != 0 ? 42 : 43;
    }
    return strncmp(behavior, "exit ", 5) == 0 ? atoi(behavior + 5) : 0;
}
