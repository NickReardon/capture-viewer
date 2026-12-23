#include "install.h"

#include "install_layout.h"
#include "log.h"
#include "update_keys.h"

#include <SDL3/SDL.h>

#define COBJMACROS
#include <bcrypt.h>
#include <initguid.h>
#include <objbase.h>
#include <propkey.h>
#include <propsys.h>
#include <shellapi.h>

#include <limits.h>
#include <wchar.h>

#define INSTALL_APP_ID L"NickReardon.CaptureViewer"
#define INSTALL_SWAP_LOCK_TIMEOUT_MS 30000
#define INSTALL_MANIFEST_NAME "update_manifest.json"
#define INSTALL_SIGNATURE_NAME "update_manifest.sig"
#define INSTALL_MANIFEST_CAPACITY ((size_t)64 * 1024)
#define INSTALL_STAGED_PACKAGE L"package.zip"
#define INSTALL_UNPACK_TIMEOUT_MS 60000
#define INSTALL_QUIRKS_MAX_SIZE ((Uint64)1024 * 1024)

static bool install_is_managed; // This process runs from an install, whose folder is install_root.

bool install_init(void)
{
    const DWORD length = GetModuleFileNameW(NULL, install_root, INSTALL_PATH_CAPACITY);
    if (length == 0 || length >= INSTALL_PATH_CAPACITY - INSTALL_PATH_RESERVE)
    {
        return false;
    }
    wchar_t* separator = wcsrchr(install_root, L'\\');
    if (separator == NULL)
    {
        return false;
    }
    *separator = L'\0';
    separator = wcsrchr(install_root, L'\\');
    if (separator == NULL || _wcsicmp(separator, L"\\current") != 0)
    {
        return false;
    }
    *separator = L'\0';
    install_is_managed = install_exists(NULL, INSTALL_APP);
    return install_is_managed;
}

static HRESULT install_set_property(IPropertyStore* store, REFPROPERTYKEY key, wchar_t* text)
{
    PROPVARIANT value;
    PropVariantInit(&value);
    value.vt = VT_LPWSTR;
    value.pwszVal = text; // SetValue copies it.
    return IPropertyStore_SetValue(store, key, &value);
}

void install_set_window_relaunch(SDL_Window* window)
{
    if (!install_is_managed)
    {
        return;
    }
    const HWND handle = (HWND)SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);
    IPropertyStore* store = NULL;
    HRESULT result = SHGetPropertyStoreForWindow(handle, &IID_IPropertyStore, (void**)&store);
    if (SUCCEEDED(result))
    {
        wchar_t app_id[] = INSTALL_APP_ID;
        wchar_t display_name[] = L"Capture Viewer";
        wchar_t command[INSTALL_PATH_CAPACITY];
        wchar_t icon[INSTALL_PATH_CAPACITY];
        (void)swprintf(command, SDL_arraysize(command), L"\"%ls\\capture_viewer.exe\"", install_root);
        (void)swprintf(icon, SDL_arraysize(icon), L"%ls\\capture_viewer.exe,0", install_root);
        // The ID goes last: Windows reads the relaunch values when it changes.
        result = install_set_property(store, &PKEY_AppUserModel_RelaunchCommand, command);
        result = SUCCEEDED(result) ? install_set_property(store, &PKEY_AppUserModel_RelaunchDisplayNameResource, display_name) : result;
        result = SUCCEEDED(result) ? install_set_property(store, &PKEY_AppUserModel_RelaunchIconResource, icon) : result;
        result = SUCCEEDED(result) ? install_set_property(store, &PKEY_AppUserModel_ID, app_id) : result;
        IPropertyStore_Release(store);
    }
    if (FAILED(result))
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "A taskbar pin will skip the launcher: setting the window properties failed (0x%08lx)",
                    (unsigned long)result);
    }
}

// Folders. Everything here runs with the install lock held, except on "staged", which only the update lock guards.

// True after a short wait when the last call failed because something holds a file open. A virus scanner or the search
// indexer does that with new files for a moment.
static bool install_should_retry(int attempt)
{
    const DWORD error = GetLastError();
    if (attempt >= 10 || (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION && error != ERROR_DIR_NOT_EMPTY))
    {
        return false;
    }
    Sleep(50);
    SetLastError(error);
    return true;
}

// Deletes a folder in the root. What another window still uses stays for next time.
static bool install_delete_folder(const wchar_t* folder)
{
    wchar_t path[INSTALL_PATH_CAPACITY];
    if (wcslen(folder) > INSTALL_PATH_RESERVE / 2)
    {
        return false;
    }
    // First, so a folder deleted halfway never looks complete.
    install_path(path, folder, L"complete");
    (void)DeleteFileW(path);
    install_path(path, folder, L"*");
    WIN32_FIND_DATAW found;
    const HANDLE search = FindFirstFileW(path, &found);
    if (search != INVALID_HANDLE_VALUE)
    {
        do
        {
            if (wcslen(found.cFileName) >= INSTALL_PATH_RESERVE / 2)
            {
                continue;
            }
            install_path(path, folder, found.cFileName);
            if ((found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
            {
                (void)DeleteFileW(path);
            }
            else if ((found.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
            {
                (void)RemoveDirectoryW(path); // The link, not what it leads to.
            }
            else if (wcscmp(found.cFileName, L".") != 0 && wcscmp(found.cFileName, L"..") != 0)
            {
                // Not part of this layout, but it must not block every later update.
                wchar_t subfolder[INSTALL_PATH_RESERVE * 2];
                (void)swprintf(subfolder, SDL_arraysize(subfolder), L"%ls\\%ls", folder, found.cFileName);
                (void)install_delete_folder(subfolder);
            }
        } while (FindNextFileW(search, &found));
        FindClose(search);
    }
    install_path(path, folder, NULL);
    return RemoveDirectoryW(path) || GetLastError() == ERROR_FILE_NOT_FOUND;
}

static bool install_delete_staged(void)
{
    bool is_deleted = install_delete_folder(L"staged");
    for (int attempt = 0; !is_deleted && install_should_retry(attempt); ++attempt)
    {
        is_deleted = install_delete_folder(L"staged");
    }
    return is_deleted;
}

// Keeps the newest earlier version, so there is always one to go back to by hand.
static void install_delete_old_versions(void)
{
    const unsigned long newest = install_highest_number(L"previous-", true);
    static const wchar_t* const prefixes[] = {L"previous-", L"broken-"};
    for (int prefix_index = 0; prefix_index < 2; ++prefix_index)
    {
        wchar_t path[INSTALL_PATH_CAPACITY];
        wchar_t pattern[32];
        (void)swprintf(pattern, SDL_arraysize(pattern), L"%ls*", prefixes[prefix_index]);
        install_path(path, pattern, NULL);
        WIN32_FIND_DATAW found;
        const HANDLE search = FindFirstFileW(path, &found);
        if (search == INVALID_HANDLE_VALUE)
        {
            continue;
        }
        do
        {
            wchar_t* end = NULL;
            const unsigned long number = wcstoul(found.cFileName + wcslen(prefixes[prefix_index]), &end, 10);
            if (*end == L'\0' && number > 0 && (prefix_index == 1 || number != newest))
            {
                (void)install_delete_folder(found.cFileName);
            }
        } while (FindNextFileW(search, &found));
        FindClose(search);
    }
}

void install_record_started_ok(const ReleaseVersion* version)
{
    // Skipped while a launcher or an update has the lock. The next start does it.
    const HANDLE lock = install_is_managed ? install_lock(0) : NULL;
    if (lock == NULL)
    {
        return;
    }
    char trial_version[INSTALL_VERSION_CAPACITY];
    install_read_text(L"current", L"trial", trial_version, sizeof(trial_version));
    if (trial_version[0] == '\0')
    {
        install_delete_old_versions();
        install_unlock(lock);
        return;
    }
    // An update may have swapped the folder since this process started, and then the trial is another version's.
    char own_version[RELEASE_VERSION_TEXT_CAPACITY];
    update_format_version(version, own_version, sizeof(own_version));
    if (SDL_strcmp(trial_version, own_version) == 0)
    {
        wchar_t path[INSTALL_PATH_CAPACITY];
        install_path(path, L"current", L"trial_failures");
        (void)DeleteFileW(path);
        install_path(path, L"current", L"trial");
        if (DeleteFileW(path))
        {
            LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Version %s started OK, its trial after the update is over", own_version);
        }
        else
        {
            LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Version %s started OK, but recording that failed with error %lu", own_version,
                        GetLastError());
        }
    }
    install_unlock(lock);
}

bool install_is_bad_version(const ReleaseVersion* version)
{
    char text[INSTALL_VERSION_CAPACITY];
    ReleaseVersion bad_version;
    if (!install_is_managed)
    {
        return false;
    }
    install_read_text(NULL, L"bad_version", text, sizeof(text));
    return update_parse_version(text, &bad_version) && update_compare_versions(version, &bad_version) <= 0;
}

// Checks

static bool install_hash(const void* data, size_t length, Uint8* out_hash)
{
    return length <= ULONG_MAX && BCryptHash(BCRYPT_SHA256_ALG_HANDLE, NULL, 0, (PUCHAR)data, (ULONG)length, out_hash, UPDATE_SHA256_SIZE) >= 0;
}

bool install_verify_signature(const void* data, size_t length, const void* signature, size_t signature_length,
                              const InstallPublicKey* keys, int key_count)
{
    Uint8 hash[UPDATE_SHA256_SIZE];
    if (signature_length != INSTALL_SIGNATURE_SIZE || !install_hash(data, length, hash))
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

// Install

static void install_step(const InstallSource* source, const char* name)
{
    if (source->on_step != NULL)
    {
        source->on_step(source->user_data, name);
    }
}

// The whole file, or NULL when it is missing, larger than maximum_size or unreadable. Freed with SDL_free.
static char* install_read_file(const wchar_t* folder, const wchar_t* name, Uint64 maximum_size, size_t* out_length)
{
    wchar_t path[INSTALL_PATH_CAPACITY];
    install_path(path, folder, name);
    char* data = NULL;
    LARGE_INTEGER size;
    DWORD length = 0;
    const HANDLE handle = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL, NULL);
    if (handle == INVALID_HANDLE_VALUE)
    {
        return NULL;
    }
    if (GetFileSizeEx(handle, &size) && (Uint64)size.QuadPart <= maximum_size && size.QuadPart < MAXDWORD)
    {
        data = (char*)SDL_malloc((size_t)size.QuadPart + 1);
        if (data != NULL && (!ReadFile(handle, data, (DWORD)size.QuadPart, &length, NULL) || length != (DWORD)size.QuadPart))
        {
            SDL_free(data);
            data = NULL;
        }
    }
    CloseHandle(handle);
    *out_length = length;
    return data;
}

// Returns once the data is on the disk, so the complete marker written after it never vouches for lost data.
static bool install_write_staged_file(const wchar_t* name, const void* data, size_t length)
{
    wchar_t path[INSTALL_PATH_CAPACITY];
    install_path(path, L"staged", name);
    const HANDLE handle = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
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

static bool install_fetch_manifest(const InstallSource* source, const ReleaseVersion* wanted, UpdateManifest* out_manifest, char* error,
                                   size_t error_size)
{
    bool succeeded = false;
    char* text = NULL;
    char* signature = NULL;
    size_t text_length = 0;
    size_t signature_length = 0;
    if (!source->fetch(source->user_data, wanted, INSTALL_MANIFEST_NAME, INSTALL_MANIFEST_CAPACITY, &text, &text_length, error, error_size) ||
        !source->fetch(source->user_data, wanted, INSTALL_SIGNATURE_NAME, INSTALL_SIGNATURE_SIZE + 1, &signature, &signature_length, error,
                       error_size))
    {
        goto cleanup;
    }
    // Nothing in the manifest is read before this.
    if (!install_verify_signature(text, text_length, signature, signature_length, source->keys, source->key_count))
    {
        SDL_strlcpy(error, "The update's signature is not valid, so it was not installed.", error_size);
        goto cleanup;
    }
    if (!update_parse_manifest(text, text_length, out_manifest))
    {
        SDL_strlcpy(error, "This version cannot read the update's description. Install it from the release page.", error_size);
        goto cleanup;
    }
    // An old signed manifest served in place of the new one.
    if (update_compare_versions(&out_manifest->version, wanted) != 0)
    {
        SDL_strlcpy(error, "The update's description is for another version, so it was not installed.", error_size);
        goto cleanup;
    }
    succeeded = true;

cleanup:
    SDL_free(text);
    SDL_free(signature);
    return succeeded;
}

// Runs the tar.exe that is part of Windows since version 1803. It reads zip files, and leaves out paths that lead out
// of the folder. Everything goes into "staged" without folders, because the app's folder has none.
static bool install_unpack(char* error, size_t error_size)
{
    bool succeeded = false;
    wchar_t staged[INSTALL_PATH_CAPACITY];
    wchar_t program[MAX_PATH + 16];
    // Relative names, because tar.exe does not take every character in an argument.
    wchar_t command_line[] = L"tar.exe -xf " INSTALL_STAGED_PACKAGE L" --strip-components 2 */current/*";
    STARTUPINFOW startup;
    PROCESS_INFORMATION process;
    DWORD exit_code = 1;
    install_path(staged, L"staged", NULL);
    ZeroMemory(&startup, sizeof(startup));
    startup.cb = sizeof(startup);
    const UINT length = GetSystemDirectoryW(program, MAX_PATH);
    if (length == 0 || length >= MAX_PATH)
    {
        SDL_strlcpy(error, "The Windows folder was not found, so the update could not be unpacked.", error_size);
        return false;
    }
    (void)wcscat_s(program, SDL_arraysize(program), L"\\tar.exe");
    if (!CreateProcessW(program, command_line, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, staged, &startup, &process))
    {
        SDL_snprintf(error, error_size, "Windows could not unpack the update (error %lu). Install it from the release page.", GetLastError());
        return false;
    }
    if (WaitForSingleObject(process.hProcess, INSTALL_UNPACK_TIMEOUT_MS) != WAIT_OBJECT_0)
    {
        (void)TerminateProcess(process.hProcess, 1);
        (void)WaitForSingleObject(process.hProcess, INSTALL_UNPACK_TIMEOUT_MS);
    }
    (void)GetExitCodeProcess(process.hProcess, &exit_code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    succeeded = exit_code == 0 && install_exists(L"staged", INSTALL_APP);
    if (!succeeded)
    {
        SDL_snprintf(error, error_size, "The update could not be unpacked (tar.exe ended with %lu), so it was not installed.", exit_code);
    }
    return succeeded;
}

// Returns once the unpacked files are on the disk, so the complete marker written after it never vouches for lost data.
static bool install_flush_staged(void)
{
    wchar_t path[INSTALL_PATH_CAPACITY];
    WIN32_FIND_DATAW found;
    install_path(path, L"staged", L"*");
    const HANDLE search = FindFirstFileW(path, &found);
    bool is_flushed = search != INVALID_HANDLE_VALUE;
    if (!is_flushed)
    {
        return false;
    }
    do
    {
        if ((found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
        {
            install_path(path, L"staged", found.cFileName);
            HANDLE handle = INVALID_HANDLE_VALUE;
            int attempt = 0;
            do
            {
                handle = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                                     FILE_ATTRIBUTE_NORMAL, NULL);
            } while (handle == INVALID_HANDLE_VALUE && install_should_retry(attempt++));
            is_flushed = handle != INVALID_HANDLE_VALUE && FlushFileBuffers(handle);
            if (handle != INVALID_HANDLE_VALUE)
            {
                CloseHandle(handle);
            }
        }
    } while (is_flushed && FindNextFileW(search, &found));
    FindClose(search);
    return is_flushed;
}

// The one file people edit. Its old content stays beside the new one.
static bool install_keep_quirks(void)
{
    size_t old_length = 0;
    size_t new_length = 0;
    char* old_data = install_read_file(L"current", L"quirks.json", INSTALL_QUIRKS_MAX_SIZE, &old_length);
    char* new_data = install_read_file(L"staged", L"quirks.json", INSTALL_QUIRKS_MAX_SIZE, &new_length);
    const bool is_same = old_data == NULL || (new_data != NULL && old_length == new_length && SDL_memcmp(old_data, new_data, old_length) == 0);
    const bool is_kept = is_same || install_write_staged_file(L"quirks_previous.json", old_data, old_length);
    SDL_free(old_data);
    SDL_free(new_data);
    return is_kept;
}

// Downloads the release's zip, checks it and fills "staged" with the app's folder from it.
static bool install_stage_package(const InstallSource* source, const UpdateManifest* manifest, char* error, size_t error_size)
{
    bool succeeded = false;
    char* package = NULL;
    size_t length = 0;
    Uint8 hash[UPDATE_SHA256_SIZE];
    wchar_t package_path[INSTALL_PATH_CAPACITY];
    install_path(package_path, L"staged", INSTALL_STAGED_PACKAGE);
    if (!source->fetch(source->user_data, &manifest->version, manifest->package_name, (size_t)manifest->package_size + 1, &package, &length,
                       error, error_size))
    {
        goto cleanup;
    }
    // Nothing is unpacked before this.
    if (length != manifest->package_size || !install_hash(package, length, hash) ||
        SDL_memcmp(hash, manifest->package_sha256, sizeof(hash)) != 0)
    {
        SDL_strlcpy(error, "The update arrived damaged or changed, so it was not installed.", error_size);
        goto cleanup;
    }
    if (!install_write_staged_file(INSTALL_STAGED_PACKAGE, package, length))
    {
        SDL_snprintf(error, error_size, "The update could not be written (error %lu).", GetLastError());
        goto cleanup;
    }
    install_step(source, "downloaded");
    if (!install_unpack(error, error_size))
    {
        goto cleanup;
    }
    install_step(source, "unpacked");
    bool is_package_deleted = DeleteFileW(package_path);
    for (int attempt = 0; !is_package_deleted && install_should_retry(attempt); ++attempt)
    {
        is_package_deleted = DeleteFileW(package_path);
    }
    if (!is_package_deleted || !install_keep_quirks() || !install_flush_staged())
    {
        SDL_snprintf(error, error_size, "The update could not be written (error %lu).", GetLastError());
        goto cleanup;
    }
    succeeded = true;

cleanup:
    SDL_free(package);
    return succeeded;
}

// Swaps "staged" in. Changes nothing when it fails.
static bool install_swap(const InstallSource* source, const char* version, char* error, size_t error_size)
{
    bool succeeded = false;
    const HANDLE lock = install_lock(INSTALL_SWAP_LOCK_TIMEOUT_MS);
    if (lock == NULL)
    {
        SDL_strlcpy(error, "Another window is changing the installed files. Try again.", error_size);
        return false;
    }
    wchar_t previous[32];
    (void)swprintf(previous, SDL_arraysize(previous), L"previous-%lu", install_highest_number(L"previous-", false) + 1);
    if (!install_rename(L"current", previous))
    {
        SDL_snprintf(error, error_size, "Another program is using the installed files (error %lu). Nothing was changed, try again.",
                     GetLastError());
        goto cleanup;
    }
    install_step(source, "swapping");
    if (!install_rename(L"staged", L"current"))
    {
        const DWORD rename_error = GetLastError();
        // A launcher that stopped waiting for the lock may have put it in already.
        char installed[INSTALL_VERSION_CAPACITY];
        install_read_text(L"current", L"version", installed, sizeof(installed));
        if (SDL_strcmp(installed, version) != 0)
        {
            (void)install_rename(previous, L"current");
            SDL_snprintf(error, error_size, "The new version could not be put in place (error %lu). Try again.", rename_error);
            goto cleanup;
        }
    }
    succeeded = true;

cleanup:
    install_unlock(lock);
    return succeeded;
}

bool install_update(const InstallSource* source, const ReleaseVersion* own_version, const ReleaseVersion* wanted, char* error, size_t error_size)
{
    bool succeeded = false;
    bool owns_staged = false;
    UpdateManifest manifest;
    wchar_t staged[INSTALL_PATH_CAPACITY];
    char version[RELEASE_VERSION_TEXT_CAPACITY];
    char installed[INSTALL_VERSION_CAPACITY];
    ReleaseVersion installed_version = *own_version;
    update_format_version(wanted, version, sizeof(version));
    install_path(staged, L"staged", NULL);
    error[0] = '\0';

    // One window updates at a time. Separate from the install lock, which launchers must not wait for this long.
    const HANDLE update_lock = install_update_lock();
    if (update_lock == NULL)
    {
        SDL_strlcpy(error, "Another window is installing an update.", error_size);
        return false;
    }
    // Another window may have installed it while this one kept running.
    install_read_text(L"current", L"version", installed, sizeof(installed));
    (void)update_parse_version(installed, &installed_version);
    if (update_compare_versions(wanted, own_version) > 0 && update_compare_versions(&installed_version, wanted) >= 0)
    {
        succeeded = true;
        goto cleanup;
    }
    if (update_compare_versions(wanted, own_version) <= 0)
    {
        SDL_snprintf(error, error_size, "Version %s is not newer than this one.", version);
        goto cleanup;
    }
    owns_staged = true;
    if (!install_delete_staged() || !CreateDirectoryW(staged, NULL))
    {
        SDL_snprintf(error, error_size, "The app's folder cannot be written to (error %lu). Install from the release page.", GetLastError());
        goto cleanup;
    }
    install_step(source, "created");
    if (!install_fetch_manifest(source, wanted, &manifest, error, error_size))
    {
        goto cleanup;
    }
    install_step(source, "verified");
    if (!install_stage_package(source, &manifest, error, error_size))
    {
        goto cleanup;
    }
    // The marker is written last: until it is there, a launcher does not use the folder.
    if (!install_write_text(L"staged", L"version", version, false) || !install_write_text(L"staged", L"trial", version, false) ||
        !install_write_text(L"staged", L"complete", "", false))
    {
        SDL_snprintf(error, error_size, "The update could not be written (error %lu).", GetLastError());
        goto cleanup;
    }
    install_step(source, "complete");
    succeeded = install_swap(source, version, error, error_size);
    install_step(source, "swapped");

cleanup:
    if (!succeeded && owns_staged)
    {
        (void)install_delete_staged();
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
// point is safe, the next start finishes or drops it.
static int SDLCALL install_thread_main(void* data)
{
    InstallJob* job = (InstallJob*)data;
    const InstallSource source = {install_fetch_from_github, install_public_keys, INSTALL_PUBLIC_KEY_COUNT, NULL, NULL};
    job->succeeded = install_update(&source, &job->own_version, &job->wanted, job->error, sizeof(job->error));
    return 0;
}

bool install_is_available(void)
{
    return install_is_managed && INSTALL_PUBLIC_KEY_COUNT > 0;
}

bool install_start(const ReleaseVersion* own_version, const ReleaseVersion* wanted)
{
    if (install_thread == NULL && install_is_available())
    {
        // Windows does not rename a folder that is a process's current one, which "current" is after a direct start.
        (void)SetCurrentDirectoryW(install_root);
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

bool install_start_launcher(void)
{
    // No arguments: main turns saved settings off when there are any.
    wchar_t path[INSTALL_PATH_CAPACITY];
    wchar_t command_line[INSTALL_PATH_CAPACITY + 2];
    STARTUPINFOW startup;
    PROCESS_INFORMATION process;
    ZeroMemory(&startup, sizeof(startup));
    startup.cb = sizeof(startup);
    install_path(path, NULL, INSTALL_APP);
    (void)swprintf(command_line, SDL_arraysize(command_line), L"\"%ls\"", path);
    if (!CreateProcessW(path, command_line, NULL, NULL, FALSE, 0, NULL, install_root, &startup, &process))
    {
        return false;
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}
