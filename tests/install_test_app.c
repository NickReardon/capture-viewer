// Stands in for the app in tests/test_install.c. The tests make versions of it by adding a record to the end of the exe:
// "TESTAPP <version> <behavior>", filled up with spaces, and in a release the signature after it. Behaviors:
//   ok      runs through its trial
//   close   is closed within its trial
//   fail    ends during startup, as after a crash
//   wait    stays within its trial until the event named after its process ID is set, then as "close"
// Each run that gets past install_begin_start adds "<version> <arguments>;" to the file named in INSTALL_TEST_RUNS.
#include "install.h"

#include "install_test_record.h"

#include <SDL3/SDL.h>

#include <windows.h>

#include <stdio.h>

static bool read_record(ReleaseVersion* out_version, char* out_behavior)
{
    char path[1024];
    char version[RELEASE_VERSION_TEXT_CAPACITY];
    size_t length = 0;
    (void)GetModuleFileNameA(NULL, path, sizeof(path));
    char* exe = (char*)SDL_LoadFile(path, &length);
    bool is_found = false;
    for (size_t from_the_end = TEST_RECORD_SIZE; exe != NULL && !is_found && from_the_end <= TEST_RECORD_SIZE + INSTALL_SIGNATURE_SIZE;
         from_the_end += INSTALL_SIGNATURE_SIZE)
    {
        char record[TEST_RECORD_SIZE + 1];
        SDL_memcpy(record, exe + length - from_the_end, TEST_RECORD_SIZE);
        record[TEST_RECORD_SIZE] = '\0';
        is_found = SDL_sscanf(record, "TESTAPP %19s %15s", version, out_behavior) == 2 && update_parse_version(version, out_version);
    }
    SDL_free(exe);
    return is_found;
}

int main(int argc, char* argv[])
{
    ReleaseVersion version = {0};
    char behavior[16] = "";
    char line[64];
    char name[64];
    if (!read_record(&version, behavior))
    {
        return 90;
    }
    if (install_init() && !install_begin_start(&version))
    {
        return 0;
    }
    (void)SDL_snprintf(line, sizeof(line), "%d.%d.%d%s%s;", version.major, version.minor, version.patch, argc > 1 ? " " : "", argc > 1 ? argv[1] : "");
    const HANDLE runs = CreateFileA(SDL_getenv("INSTALL_TEST_RUNS"), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, 0, NULL);
    DWORD written = 0;
    (void)WriteFile(runs, line, (DWORD)SDL_strlen(line), &written, NULL);
    CloseHandle(runs);
    if (SDL_strcmp(behavior, "fail") == 0)
    {
        (void)TerminateProcess(GetCurrentProcess(), 1);
    }
    if (SDL_strcmp(behavior, "wait") == 0)
    {
        (void)SDL_snprintf(name, sizeof(name), "Local\\InstallTest-%lu", GetCurrentProcessId());
        const HANDLE event = CreateEventA(NULL, TRUE, FALSE, name);
        (void)WaitForSingleObject(event, 60000);
        CloseHandle(event);
    }
    if (SDL_strcmp(behavior, "ok") == 0)
    {
        install_record_started_ok(&version);
    }
    install_record_closed();
    return install_is_available() ? 91 : 0; // Only official releases may update themselves.
}
