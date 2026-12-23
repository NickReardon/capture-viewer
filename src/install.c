#include "install.h"

#include "log.h"

#include <SDL3/SDL.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#define COBJMACROS
#include <windows.h>
#include <initguid.h>
#include <objbase.h>
#include <propkey.h>
#include <propsys.h>
#include <shellapi.h>

#include <wchar.h>

#define INSTALL_PATH_CAPACITY 1024
#define INSTALL_APP_ID L"NickReardon.CaptureViewer"

static wchar_t install_root[INSTALL_PATH_CAPACITY]; // Without a trailing backslash. Empty outside an install.

void install_init(void)
{
    wchar_t path[INSTALL_PATH_CAPACITY];
    const DWORD length = GetModuleFileNameW(NULL, path, INSTALL_PATH_CAPACITY);
    // Leaves room for the names this file joins to the root.
    if (length == 0 || length >= INSTALL_PATH_CAPACITY - 96)
    {
        return;
    }
    wchar_t* separator = wcsrchr(path, L'\\');
    if (separator == NULL)
    {
        return;
    }
    *separator = L'\0';
    separator = wcsrchr(path, L'\\');
    if (separator == NULL || _wcsicmp(separator, L"\\current") != 0)
    {
        return;
    }
    *separator = L'\0';
    wchar_t launcher[INSTALL_PATH_CAPACITY];
    (void)swprintf(launcher, SDL_arraysize(launcher), L"%ls\\capture_viewer.exe", path);
    if (GetFileAttributesW(launcher) == INVALID_FILE_ATTRIBUTES)
    {
        return;
    }
    (void)wcscpy_s(install_root, SDL_arraysize(install_root), path);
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
    if (install_root[0] == L'\0')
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

void install_record_started_ok(const ReleaseVersion* version)
{
    if (install_root[0] == L'\0')
    {
        return;
    }
    wchar_t path[INSTALL_PATH_CAPACITY];
    (void)swprintf(path, SDL_arraysize(path), L"%ls\\current\\trial", install_root);
    const HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
    {
        return; // Not on trial.
    }
    char text[RELEASE_VERSION_TEXT_CAPACITY] = "";
    DWORD length = 0;
    (void)ReadFile(file, text, sizeof(text) - 1, &length, NULL);
    CloseHandle(file);
    // An update may have swapped the folder since this process started, and then the trial is another version's.
    char own_version[RELEASE_VERSION_TEXT_CAPACITY];
    update_format_version(version, own_version, sizeof(own_version));
    if (SDL_strcmp(text, own_version) != 0)
    {
        return;
    }
    if (!DeleteFileW(path) && GetLastError() != ERROR_FILE_NOT_FOUND)
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Version %s started OK, but recording that failed with error %lu", own_version,
                    GetLastError());
        return;
    }
    (void)swprintf(path, SDL_arraysize(path), L"%ls\\current\\trial_failures", install_root);
    (void)DeleteFileW(path);
    LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Version %s started OK, its trial after the update is over", own_version);
}
