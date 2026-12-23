#include "install_layout.h"

#include <stdlib.h>
#include <wchar.h>
#include <wctype.h>

wchar_t install_root[INSTALL_PATH_CAPACITY];

void install_path(wchar_t* out_path, const wchar_t* folder, const wchar_t* file)
{
    // Cannot be cut: both programs refuse a root that leaves less than INSTALL_PATH_RESERVE.
    (void)swprintf(out_path, INSTALL_PATH_CAPACITY, L"%ls%ls%ls%ls%ls", install_root, folder != NULL ? L"\\" : L"",
                   folder != NULL ? folder : L"", file != NULL ? L"\\" : L"", file != NULL ? file : L"");
}

bool install_exists(const wchar_t* folder, const wchar_t* file)
{
    wchar_t path[INSTALL_PATH_CAPACITY];
    install_path(path, folder, file);
    return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

bool install_rename(const wchar_t* from, const wchar_t* to)
{
    wchar_t from_path[INSTALL_PATH_CAPACITY];
    wchar_t to_path[INSTALL_PATH_CAPACITY];
    install_path(from_path, from, NULL);
    install_path(to_path, to, NULL);
    // A virus scanner or the search indexer can hold a new file open for a moment.
    for (int attempt = 0; attempt < 10; ++attempt)
    {
        if (MoveFileExW(from_path, to_path, MOVEFILE_WRITE_THROUGH))
        {
            return true;
        }
        const DWORD error = GetLastError();
        if (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION)
        {
            return false;
        }
        Sleep(50);
    }
    return false;
}

unsigned long install_highest_number(const wchar_t* prefix, bool needs_app)
{
    wchar_t pattern[64];
    wchar_t path[INSTALL_PATH_CAPACITY];
    (void)swprintf(pattern, _countof(pattern), L"%ls*", prefix);
    install_path(path, pattern, NULL);
    WIN32_FIND_DATAW found;
    unsigned long highest = 0;
    const HANDLE search = FindFirstFileW(path, &found);
    if (search == INVALID_HANDLE_VALUE)
    {
        return 0;
    }
    do
    {
        wchar_t* end = NULL;
        const unsigned long number = wcstoul(found.cFileName + wcslen(prefix), &end, 10);
        if (*end == L'\0' && number > highest && (!needs_app || install_exists(found.cFileName, INSTALL_APP)))
        {
            highest = number;
        }
    } while (FindNextFileW(search, &found));
    FindClose(search);
    return highest;
}

void install_read_text(const wchar_t* folder, const wchar_t* file, char* out_text, DWORD capacity)
{
    wchar_t path[INSTALL_PATH_CAPACITY];
    install_path(path, folder, file);
    DWORD length = 0;
    const HANDLE handle = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (handle != INVALID_HANDLE_VALUE)
    {
        if (!ReadFile(handle, out_text, capacity - 1, &length, NULL))
        {
            length = 0;
        }
        CloseHandle(handle);
    }
    out_text[length] = '\0';
}

bool install_write_text(const wchar_t* folder, const wchar_t* file, const char* text, bool append)
{
    wchar_t path[INSTALL_PATH_CAPACITY];
    install_path(path, folder, file);
    const HANDLE handle = CreateFileW(path, append ? FILE_APPEND_DATA : GENERIC_WRITE, FILE_SHARE_READ, NULL,
                                      append ? OPEN_ALWAYS : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (handle == INVALID_HANDLE_VALUE)
    {
        return false;
    }
    DWORD written = 0;
    const DWORD length = (DWORD)lstrlenA(text);
    const bool is_written = WriteFile(handle, text, length, &written, NULL) && written == length && FlushFileBuffers(handle);
    CloseHandle(handle);
    return is_written;
}

static HANDLE install_lock_named(const wchar_t* purpose, DWORD timeout_ms)
{
    // FNV-1a over the lower-case root, because a mutex name cannot hold a path.
    unsigned long long hash = 14695981039346656037ull;
    for (const wchar_t* cursor = install_root; *cursor != L'\0'; ++cursor)
    {
        hash = (hash ^ (unsigned long long)towlower(*cursor)) * 1099511628211ull;
    }
    wchar_t name[64];
    (void)swprintf(name, _countof(name), L"Local\\CaptureViewer%ls-%016llx", purpose, hash);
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

HANDLE install_lock(DWORD timeout_ms)
{
    return install_lock_named(L"Install", timeout_ms);
}

HANDLE install_update_lock(void)
{
    return install_lock_named(L"Update", 0);
}

void install_unlock(HANDLE mutex)
{
    if (mutex != NULL)
    {
        ReleaseMutex(mutex);
        CloseHandle(mutex);
    }
}

