#include "install.h"

#include "log.h"
#include "update_keys.h"

#include <SDL3/SDL.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <bcrypt.h>

#include <limits.h>
#include <stdlib.h>
#include <wchar.h>
#include <wctype.h>

#define INSTALL_PATH_CAPACITY 1024
#define INSTALL_SUFFIX_CAPACITY 32
#define INSTALL_PREVIOUS_SUFFIX L".previous.exe"
#define INSTALL_FAILED_SUFFIX L".failed.exe"
#define INSTALL_NEW_SUFFIX L".new"
#define INSTALL_STATE_SUFFIX L".update"
#define INSTALL_LOCK_TIMEOUT_MS 10000
#define INSTALL_MAX_FAILURES 2

// Files

static bool install_is_ready;                       // install_stem names the exe this process was started from.
static wchar_t install_stem[INSTALL_PATH_CAPACITY]; // Its path without ".exe". People may rename it.
static BY_HANDLE_FILE_INFORMATION install_own_file; // Tells whether that path still holds the same file.
static HANDLE install_trial_mutex;                  // Held by this process while its start is on trial.

static void install_path(wchar_t* out_path, const wchar_t* suffix)
{
    // Cannot be cut: install_init refuses a path that leaves no room.
    (void)swprintf(out_path, INSTALL_PATH_CAPACITY, L"%ls%ls", install_stem, suffix);
}

static bool install_exists(const wchar_t* suffix)
{
    wchar_t path[INSTALL_PATH_CAPACITY];
    install_path(path, suffix);
    return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

static void install_delete(const wchar_t* suffix)
{
    wchar_t path[INSTALL_PATH_CAPACITY];
    install_path(path, suffix);
    (void)DeleteFileW(path);
}

// Replaces the target. Works on the exe of a running process, but not onto one. On failure GetLastError tells why.
static bool install_rename(const wchar_t* from, const wchar_t* to)
{
    wchar_t from_path[INSTALL_PATH_CAPACITY];
    wchar_t to_path[INSTALL_PATH_CAPACITY];
    install_path(from_path, from);
    install_path(to_path, to);
    // A virus scanner or the search indexer can hold a new file open for a moment.
    for (int attempt = 0;; ++attempt)
    {
        if (MoveFileExW(from_path, to_path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        {
            return true;
        }
        const DWORD error = GetLastError();
        if (attempt >= 10 || (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION))
        {
            return false;
        }
        Sleep(50);
    }
}

// Returns once the data is on the disk. On failure GetLastError tells why.
static bool install_write(const wchar_t* suffix, const void* data, size_t length)
{
    wchar_t path[INSTALL_PATH_CAPACITY];
    install_path(path, suffix);
    const HANDLE handle = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (handle == INVALID_HANDLE_VALUE)
    {
        return false;
    }
    DWORD written = 0;
    const bool is_written = WriteFile(handle, data, (DWORD)length, &written, NULL) && written == length && FlushFileBuffers(handle);
    const DWORD error = GetLastError();
    CloseHandle(handle);
    SetLastError(error);
    return is_written;
}

static bool install_read_file_identity(BY_HANDLE_FILE_INFORMATION* out_identity)
{
    wchar_t path[INSTALL_PATH_CAPACITY];
    install_path(path, L".exe");
    const HANDLE handle = CreateFileW(path, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL, NULL);
    if (handle == INVALID_HANDLE_VALUE)
    {
        return false;
    }
    const bool is_read = GetFileInformationByHandle(handle, out_identity) != 0;
    CloseHandle(handle);
    return is_read;
}

// True once another window has put a new version in place of the exe this process runs.
static bool install_is_replaced(void)
{
    BY_HANDLE_FILE_INFORMATION identity;
    return install_read_file_identity(&identity) &&
           (identity.nFileIndexLow != install_own_file.nFileIndexLow || identity.nFileIndexHigh != install_own_file.nFileIndexHigh);
}

// The lock is per exe, so two copies of the app do not wait for each other. Returns NULL when it was not free in time.
static HANDLE install_lock(const wchar_t* purpose, DWORD timeout_ms)
{
    // FNV-1a over the lower-case path, because a mutex name cannot hold a path.
    unsigned long long hash = 14695981039346656037ull;
    for (const wchar_t* cursor = install_stem; *cursor != L'\0'; ++cursor)
    {
        hash = (hash ^ (unsigned long long)towlower(*cursor)) * 1099511628211ull;
    }
    wchar_t name[64];
    (void)swprintf(name, SDL_arraysize(name), L"Local\\CaptureViewer%ls-%016llx", purpose, hash);
    const HANDLE mutex = CreateMutexW(NULL, FALSE, name);
    if (mutex == NULL)
    {
        return NULL;
    }
    const DWORD result = WaitForSingleObject(mutex, timeout_ms);
    if (result != WAIT_OBJECT_0 && result != WAIT_ABANDONED)
    {
        CloseHandle(mutex);
        return NULL;
    }
    return mutex;
}

static void install_unlock(HANDLE mutex)
{
    if (mutex != NULL)
    {
        ReleaseMutex(mutex);
        CloseHandle(mutex);
    }
}

// Guards the state file and the renames.
static HANDLE install_lock_files(DWORD timeout_ms)
{
    return install_lock(L"Files", timeout_ms);
}

bool install_init(void)
{
    install_is_ready = false;
    const DWORD length = GetModuleFileNameW(NULL, install_stem, INSTALL_PATH_CAPACITY);
    if (length < 4 || length >= INSTALL_PATH_CAPACITY - INSTALL_SUFFIX_CAPACITY || _wcsicmp(install_stem + length - 4, L".exe") != 0)
    {
        return false;
    }
    install_stem[length - 4] = L'\0';
    // Someone started the kept version. When an update was cut off between its two renames, it is the only one left and
    // takes its old name back. Otherwise it runs as it is and installs nothing.
    static const wchar_t kept_suffix[] = L".previous";
    const size_t kept_length = SDL_arraysize(kept_suffix) - 1;
    const size_t stem_length = length - 4;
    if (stem_length > kept_length && _wcsicmp(install_stem + stem_length - kept_length, kept_suffix) == 0)
    {
        install_stem[stem_length - kept_length] = L'\0';
        const HANDLE lock = install_lock_files(INSTALL_LOCK_TIMEOUT_MS);
        const bool is_restored = lock != NULL && !install_exists(L".exe") && install_rename(INSTALL_PREVIOUS_SUFFIX, L".exe");
        install_unlock(lock);
        if (!is_restored)
        {
            return false;
        }
    }
    install_is_ready = install_read_file_identity(&install_own_file);
    return install_is_ready;
}

void install_set_exe_for_tests(const char* path)
{
    (void)MultiByteToWideChar(CP_ACP, 0, path, -1, install_stem, INSTALL_PATH_CAPACITY);
    install_stem[wcslen(install_stem) - 4] = L'\0';
    install_is_ready = install_read_file_identity(&install_own_file);
}

// State

typedef enum InstallStateKind
{
    INSTALL_STATE_NONE = 0,
    INSTALL_STATE_TRIAL, // The version was put in place and has not started OK yet.
    INSTALL_STATE_FAILED // The version was taken out again.
} InstallStateKind;

typedef struct InstallState
{
    InstallStateKind kind;
    ReleaseVersion version;
    int failure_count;
    bool is_running; // A start of it has not reported back.
} InstallState;

// One line: the kind, the version, the failures and whether a start is running, such as "trial 1.2.3 0 1". Anything
// else, such as a file cut short by a power cut, counts as no state.
static InstallState install_read_state(void)
{
    InstallState state;
    char text[64];
    char kind[16];
    char version[RELEASE_VERSION_TEXT_CAPACITY];
    int is_running = 0;
    DWORD length = 0;
    wchar_t path[INSTALL_PATH_CAPACITY];
    SDL_zero(state);
    install_path(path, INSTALL_STATE_SUFFIX);
    const HANDLE handle = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (handle == INVALID_HANDLE_VALUE)
    {
        return state;
    }
    if (!ReadFile(handle, text, sizeof(text) - 1, &length, NULL))
    {
        length = 0;
    }
    CloseHandle(handle);
    text[length] = '\0';
    if (SDL_sscanf(text, "%15s %19s %d %d", kind, version, &state.failure_count, &is_running) == 4 &&
        update_parse_version(version, &state.version))
    {
        state.is_running = is_running != 0;
        state.kind = SDL_strcmp(kind, "trial") == 0    ? INSTALL_STATE_TRIAL
                     : SDL_strcmp(kind, "failed") == 0 ? INSTALL_STATE_FAILED
                                                       : INSTALL_STATE_NONE;
    }
    return state;
}

static bool install_write_state(const InstallState* state)
{
    char text[64];
    char version[RELEASE_VERSION_TEXT_CAPACITY];
    update_format_version(&state->version, version, sizeof(version));
    SDL_snprintf(text, sizeof(text), "%s %s %d %d\n", state->kind == INSTALL_STATE_FAILED ? "failed" : "trial", version, state->failure_count,
                 state->is_running ? 1 : 0);
    return install_write(INSTALL_STATE_SUFFIX, text, SDL_strlen(text));
}

// Starting

static bool install_start_exe(const wchar_t* arguments)
{
    wchar_t path[INSTALL_PATH_CAPACITY];
    STARTUPINFOW startup;
    PROCESS_INFORMATION process;
    install_path(path, L".exe");
    ZeroMemory(&startup, sizeof(startup));
    startup.cb = sizeof(startup);
    const size_t capacity = wcslen(path) + wcslen(arguments) + 3;
    wchar_t* command_line = (wchar_t*)SDL_malloc(capacity * sizeof(wchar_t));
    if (command_line == NULL)
    {
        return false;
    }
    (void)swprintf(command_line, capacity, L"\"%ls\"%ls", path, arguments);
    const bool is_started = CreateProcessW(path, command_line, NULL, NULL, FALSE, 0, NULL, NULL, &startup, &process) != 0;
    SDL_free(command_line);
    if (is_started)
    {
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
    }
    return is_started;
}

bool install_restart(void)
{
    // No arguments: main turns saved settings off when there are any.
    return install_start_exe(L"");
}

// What follows the program name in this process's own command line, spaces included.
static const wchar_t* install_own_arguments(void)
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

// Swaps this version for the one before it. Changes nothing when it cannot.
static bool install_roll_back(const ReleaseVersion* own_version)
{
    if (!install_exists(INSTALL_PREVIOUS_SUFFIX))
    {
        return false;
    }
    // First, so a roll back that is cut off is repeated at the next start.
    const InstallState state = {INSTALL_STATE_FAILED, *own_version, INSTALL_MAX_FAILURES, false};
    if (!install_write_state(&state) || !install_rename(L".exe", INSTALL_FAILED_SUFFIX))
    {
        return false;
    }
    if (!install_rename(INSTALL_PREVIOUS_SUFFIX, L".exe"))
    {
        (void)install_rename(INSTALL_FAILED_SUFFIX, L".exe");
        return false;
    }
    return true;
}

bool install_begin_start(const ReleaseVersion* own_version)
{
    if (!install_is_ready || !install_exists(INSTALL_STATE_SUFFIX))
    {
        return true;
    }
    const HANDLE lock = install_lock_files(INSTALL_LOCK_TIMEOUT_MS);
    if (lock == NULL)
    {
        return true;
    }
    bool is_rolled_back = false;
    InstallState state = install_read_state();
    // The state is about another version when an update was cut off before its renames, or after a roll back.
    if (state.kind != INSTALL_STATE_NONE && update_compare_versions(&state.version, own_version) == 0)
    {
        // Free when no other window of this version is within its first seconds. Then a start that never reported back
        // has crashed, and otherwise it may be that window's.
        install_trial_mutex = install_lock(L"Trial", 0);
        if (install_trial_mutex != NULL)
        {
            state.failure_count += state.is_running ? 1 : 0;
            if (state.kind == INSTALL_STATE_FAILED || state.failure_count >= INSTALL_MAX_FAILURES)
            {
                is_rolled_back = install_roll_back(own_version);
            }
            if (!is_rolled_back)
            {
                state.kind = INSTALL_STATE_TRIAL;
                state.is_running = true;
                (void)install_write_state(&state);
            }
        }
    }
    install_unlock(lock);
    if (!is_rolled_back)
    {
        return true;
    }
    LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "This version failed to start %d times, going back to the one before", INSTALL_MAX_FAILURES);
    install_unlock(install_trial_mutex);
    install_trial_mutex = NULL;
    if (!install_start_exe(install_own_arguments()))
    {
        LOG_ERROR(LOG_CHANNEL_DIAGNOSTICS, "The earlier version did not start (error %lu), open the app again", GetLastError());
    }
    return false;
}

void install_record_started_ok(const ReleaseVersion* own_version)
{
    // Skipped while an update has the lock. The next start does it.
    const HANDLE lock = install_is_ready ? install_lock_files(0) : NULL;
    if (lock == NULL)
    {
        return;
    }
    // An update may have replaced the exe since this process started, and then the state is about that version.
    const InstallState state = install_read_state();
    if (state.kind != INSTALL_STATE_NONE && update_compare_versions(&state.version, own_version) == 0)
    {
        install_delete(INSTALL_STATE_SUFFIX);
        LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "This version started OK, its trial after the update is over");
    }
    install_delete(INSTALL_FAILED_SUFFIX);
    install_unlock(install_trial_mutex);
    install_trial_mutex = NULL;
    // Left by an update that was cut off.
    const HANDLE update_lock = install_lock(L"Update", 0);
    if (update_lock != NULL)
    {
        install_delete(INSTALL_NEW_SUFFIX);
        install_unlock(update_lock);
    }
    install_unlock(lock);
}

void install_record_closed(void)
{
    if (install_trial_mutex == NULL)
    {
        return;
    }
    const HANDLE lock = install_lock_files(INSTALL_LOCK_TIMEOUT_MS);
    if (lock != NULL)
    {
        InstallState state = install_read_state();
        if (state.kind == INSTALL_STATE_TRIAL && state.is_running && !install_is_replaced())
        {
            state.is_running = false;
            (void)install_write_state(&state);
        }
        install_unlock(lock);
    }
    install_unlock(install_trial_mutex);
    install_trial_mutex = NULL;
}

bool install_is_bad_version(const ReleaseVersion* version)
{
    if (!install_is_ready)
    {
        return false;
    }
    const InstallState state = install_read_state();
    return state.kind == INSTALL_STATE_FAILED && update_compare_versions(version, &state.version) <= 0;
}

// Checks

static bool install_hash(const void* data, size_t length, Uint8* out_hash)
{
    return length <= ULONG_MAX && BCryptHash(BCRYPT_SHA256_ALG_HANDLE, NULL, 0, (PUCHAR)data, (ULONG)length, out_hash, INSTALL_SHA256_SIZE) >= 0;
}

// The signature is INSTALL_SIGNATURE_SIZE bytes.
static bool install_verify_signature(const void* data, size_t length, const void* signature, const InstallPublicKey* keys, int key_count)
{
    Uint8 hash[INSTALL_SHA256_SIZE];
    if (!install_hash(data, length, hash))
    {
        return false;
    }
    bool is_valid = false;
    for (int key_index = 0; key_index < key_count && !is_valid; ++key_index)
    {
        struct
        {
            BCRYPT_ECCKEY_BLOB header;
            Uint8 point[INSTALL_PUBLIC_KEY_SIZE];
        } blob;
        blob.header.dwMagic = BCRYPT_ECDSA_PUBLIC_P256_MAGIC;
        blob.header.cbKey = INSTALL_PUBLIC_KEY_SIZE / 2;
        SDL_memcpy(blob.point, keys[key_index].point, sizeof(blob.point));
        BCRYPT_KEY_HANDLE key = NULL;
        if (BCryptImportKeyPair(BCRYPT_ECDSA_P256_ALG_HANDLE, NULL, BCRYPT_ECCPUBLIC_BLOB, &key, (PUCHAR)&blob, sizeof(blob), 0) >= 0)
        {
            is_valid = BCryptVerifySignature(key, NULL, hash, sizeof(hash), (PUCHAR)signature, INSTALL_SIGNATURE_SIZE, 0) >= 0;
            BCryptDestroyKey(key);
        }
    }
    return is_valid;
}

bool install_verify_exe(const char* exe, size_t length, const ReleaseVersion* version, const InstallPublicKey* keys, int key_count)
{
    if (length <= INSTALL_SIGNATURE_SIZE)
    {
        return false;
    }
    const size_t built_length = length - INSTALL_SIGNATURE_SIZE;
    Uint8 hash[INSTALL_SHA256_SIZE];
    if (!install_hash(exe, built_length, hash))
    {
        return false;
    }
    char text[INSTALL_SHA256_SIZE * 2 + 1];
    char version_text[RELEASE_VERSION_TEXT_CAPACITY];
    char signed_line[sizeof(text) + 64];
    for (int byte_index = 0; byte_index < INSTALL_SHA256_SIZE; ++byte_index)
    {
        SDL_snprintf(text + (size_t)byte_index * 2, 3, "%02x", hash[byte_index]);
    }
    update_format_version(version, version_text, sizeof(version_text));
    SDL_snprintf(signed_line, sizeof(signed_line), "%s  " INSTALL_ASSET_NAME " %s\n", text, version_text);
    return install_verify_signature(signed_line, SDL_strlen(signed_line), exe + built_length, keys, key_count);
}

// Install

static void install_step(const InstallSource* source, const char* name)
{
    if (source->on_step != NULL)
    {
        source->on_step(source->user_data, name);
    }
}

// Puts the new exe in place. Changes nothing when it fails.
//
// Ceiling: Windows has no way to replace a running exe in one step. A power cut between the two renames leaves only the
// kept version, which takes its name back when someone opens it (install_init). Upgrade: a launcher that repairs it.
static bool install_swap(const InstallSource* source, const ReleaseVersion* wanted, char* error, size_t error_size)
{
    bool succeeded = false;
    const HANDLE lock = install_lock_files(INSTALL_LOCK_TIMEOUT_MS);
    if (lock == NULL)
    {
        SDL_strlcpy(error, "Another window is changing the installed files. Try again.", error_size);
        return false;
    }
    // First, so the new version never runs without a trial. The old one ignores it.
    const InstallState old_state = install_read_state();
    const InstallState state = {INSTALL_STATE_TRIAL, *wanted, 0, false};
    if (!install_write_state(&state))
    {
        SDL_snprintf(error, error_size, "The update could not be written (error %lu).", GetLastError());
        goto cleanup;
    }
    install_step(source, "recorded");
    if (!install_rename(L".exe", INSTALL_PREVIOUS_SUFFIX))
    {
        SDL_snprintf(error, error_size, "The app's file is in use (error %lu). Close other Capture Viewer windows and try again.", GetLastError());
        goto cleanup;
    }
    install_step(source, "swapping");
    if (!install_rename(INSTALL_NEW_SUFFIX, L".exe"))
    {
        SDL_snprintf(error, error_size, "The new version could not be put in place (error %lu). Try again.", GetLastError());
        (void)install_rename(INSTALL_PREVIOUS_SUFFIX, L".exe");
        goto cleanup;
    }
    succeeded = true;

cleanup:
    if (!succeeded && old_state.kind != INSTALL_STATE_NONE)
    {
        (void)install_write_state(&old_state);
    }
    else if (!succeeded)
    {
        install_delete(INSTALL_STATE_SUFFIX);
    }
    install_unlock(lock);
    return succeeded;
}

bool install_update(const InstallSource* source, const ReleaseVersion* own_version, const ReleaseVersion* wanted, char* error, size_t error_size)
{
    bool succeeded = false;
    bool owns_new_file = false;
    char* exe = NULL;
    size_t length = 0;
    error[0] = '\0';

    // One window updates at a time. Separate from the files lock, which a starting app must not wait for this long.
    const HANDLE update_lock = install_lock(L"Update", 0);
    if (update_lock == NULL)
    {
        SDL_strlcpy(error, "Another window is installing an update.", error_size);
        return false;
    }
    if (install_is_replaced())
    {
        succeeded = true; // Another window installed an update while this one kept running.
        goto cleanup;
    }
    if (update_compare_versions(wanted, own_version) <= 0)
    {
        SDL_strlcpy(error, "The release is not newer than this version.", error_size);
        goto cleanup;
    }
    if (!source->fetch(source->user_data, wanted, INSTALL_ASSET_NAME, INSTALL_DOWNLOAD_CAPACITY, &exe, &length, error, error_size))
    {
        goto cleanup;
    }
    // Nothing is written before this.
    if (!install_verify_exe(exe, length, wanted, source->keys, source->key_count))
    {
        SDL_strlcpy(error, "The update's signature is not valid, so it was not installed.", error_size);
        goto cleanup;
    }
    install_step(source, "verified");
    owns_new_file = true;
    if (!install_write(INSTALL_NEW_SUFFIX, exe, length))
    {
        SDL_snprintf(error, error_size, "The app's folder cannot be written to (error %lu). Download the new version from the release page.",
                     GetLastError());
        goto cleanup;
    }
    install_step(source, "written");
    succeeded = install_swap(source, wanted, error, error_size);
    install_step(source, "swapped");

cleanup:
    SDL_free(exe);
    if (!succeeded && owns_new_file)
    {
        install_delete(INSTALL_NEW_SUFFIX);
    }
    install_unlock(update_lock);
    return succeeded;
}

// Worker thread. Handed over by joining it, like the check in update.c.

static SDL_Thread* install_thread;

typedef struct InstallJob
{
    ReleaseVersion own_version;
    ReleaseVersion wanted;
    bool succeeded;
    char error[INSTALL_ERROR_CAPACITY];
} InstallJob;

static InstallJob install_job; // Static, because an install abandoned at exit may still write to it.

static bool install_fetch_from_github(void* user_data, const ReleaseVersion* version, const char* name, size_t capacity, char** out_body,
                                      size_t* out_length, char* error, size_t error_size)
{
    (void)user_data;
    wchar_t path[256];
    int http_status = 0;
    char detail[192];
    (void)swprintf(path, SDL_arraysize(path), L"/NickReardon/capture-viewer/releases/download/v%d.%d.%d/%hs", version->major, version->minor,
                   version->patch, name);
    if (!update_http_get(L"github.com", path, NULL, capacity, out_body, out_length, &http_status, detail, sizeof(detail)))
    {
        SDL_snprintf(error, error_size, "Downloading %s failed: %s", name, detail);
        return false;
    }
    if (http_status != 200)
    {
        SDL_snprintf(error, error_size, "Downloading %s failed: GitHub answered with HTTP status %d", name, http_status);
        SDL_free(*out_body);
        *out_body = NULL;
        return false;
    }
    return true;
}

// Never logs and calls only SDL functions without state: an abandoned install outlives SDL_Quit. Stopping it at any
// point leaves an exe that runs, see install_swap.
static int SDLCALL install_thread_main(void* data)
{
    InstallJob* job = (InstallJob*)data;
    const InstallSource source = {install_fetch_from_github, install_public_keys, INSTALL_PUBLIC_KEY_COUNT, NULL, NULL};
    job->succeeded = install_update(&source, &job->own_version, &job->wanted, job->error, sizeof(job->error));
    return 0;
}

bool install_is_available(void)
{
#ifdef CAPTURE_VIEWER_CAN_UPDATE
    return install_is_ready;
#else
    return false;
#endif
}

bool install_start(const ReleaseVersion* own_version, const ReleaseVersion* wanted)
{
    if (install_thread == NULL && install_is_available())
    {
        install_job.own_version = *own_version;
        install_job.wanted = *wanted;
        install_thread = SDL_CreateThread(install_thread_main, "InstallUpdate", &install_job);
    }
    return install_thread != NULL;
}

bool install_take_result(bool* out_succeeded, char* out_error, size_t error_size)
{
    if (install_thread == NULL || SDL_GetThreadState(install_thread) != SDL_THREAD_COMPLETE)
    {
        return false;
    }
    SDL_WaitThread(install_thread, NULL);
    install_thread = NULL;
    *out_succeeded = install_job.succeeded;
    SDL_strlcpy(out_error, install_job.error, error_size);
    return true;
}

void install_abandon(void)
{
    if (install_thread != NULL)
    {
        SDL_DetachThread(install_thread);
        install_thread = NULL;
    }
}
