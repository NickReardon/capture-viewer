// Folders and files of a Windows install (issue #89).
//
// Install layout, shared by the launcher and the app:
//   capture_viewer.exe           the launcher
//   current\                     the app
//   current\version              the version, "1.2.3", only in a folder an update made
//   current\trial                only in a new version that has not started OK yet: its version, "1.2.3"
//   current\trial_failures       one byte per failed start of that version
//   staged\                      a new version, usable once staged\complete exists
//   previous-<n>\                versions replaced earlier, the highest number is the newest
//   broken-<n>\                  folders moved out of the way
//   bad_version                  a version that was rolled back, "1.2.3"
// The trial files sit inside the version's own folder, so a rename moves a version and its state together.
//
// Plain Win32 with no SDL, because the launcher links it. Windows only.
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <stdbool.h>

#define INSTALL_APP L"capture_viewer.exe"
#define INSTALL_PATH_CAPACITY 1024
// What the longest names below the root need.
#define INSTALL_PATH_RESERVE 160
#define INSTALL_VERSION_CAPACITY 20

extern wchar_t install_root[INSTALL_PATH_CAPACITY]; // Without a trailing backslash.

// Joins the root, a folder and a file, either of which may be NULL.
void install_path(wchar_t* out_path, const wchar_t* folder, const wchar_t* file);
bool install_exists(const wchar_t* folder, const wchar_t* file);
// Renames a folder in the root. On failure GetLastError tells why.
bool install_rename(const wchar_t* from, const wchar_t* to);
// Highest n among folders named <prefix><n>, or 0. With needs_app, only folders that hold the app count.
unsigned long install_highest_number(const wchar_t* prefix, bool needs_app);
// Reads a short text file. Leaves out_text empty when it is missing or empty.
void install_read_text(const wchar_t* folder, const wchar_t* file, char* out_text, DWORD capacity);
// Returns once the text is on the disk.
bool install_write_text(const wchar_t* folder, const wchar_t* file, const char* text, bool append);
// One launcher or updater changes the folders at a time. The lock is per install, so two installs do not wait for
// each other. Returns NULL when it was not free in time.
HANDLE install_lock(DWORD timeout_ms);
// Held for a whole update, so one window updates at a time. Does not wait.
HANDLE install_update_lock(void);
void install_unlock(HANDLE mutex);
