// In-app updates of the Windows release, which is one exe (issue #82). Windows only.
//
// Files beside capture_viewer.exe, named after it:
//   capture_viewer.previous.exe  the version before the last update
//   capture_viewer.update        one line about the last update, see install_read_state. Gone once it started OK
//   capture_viewer.new           a download on its way in
//   capture_viewer.failed.exe    a version that was taken out again, deleted at the next start
//
// A new version is on trial until its main loop has run for INSTALL_TRIAL_NS. When it crashes or fails before that
// twice in a row, its next start puts the previous version back.
// Ceiling: a version that crashes before main cannot do that. Then people start capture_viewer.previous.exe. Upgrade: a
// launcher that watches the app.
#pragma once

#include "update.h"

#define INSTALL_TRIAL_NS (5 * SDL_NS_PER_SECOND)
#define INSTALL_ERROR_CAPACITY 256
#define INSTALL_ASSET_NAME "capture_viewer.exe"
#define INSTALL_PUBLIC_KEY_SIZE 64 // ECDSA P-256, x then y.
#define INSTALL_SIGNATURE_SIZE 64  // r then s.
#define INSTALL_SHA256_SIZE 32
// Ceiling: the download gets a buffer of this size, whatever the exe's size. Upgrade: size it from Content-Length.
#define INSTALL_DOWNLOAD_CAPACITY ((size_t)64 * 1024 * 1024)

typedef struct InstallPublicKey
{
    Uint8 point[INSTALL_PUBLIC_KEY_SIZE];
} InstallPublicKey;

// Finds the exe this process runs from. The other calls do nothing when it returns false.
bool install_init(void);
// Call before anything that can fail. Returns false when it put the previous version back and started it, and then this
// process must end.
bool install_begin_start(const ReleaseVersion* own_version);
// Ends the trial.
void install_record_started_ok(const ReleaseVersion* own_version);
// Call when the app was closed normally, so closing it within the trial does not count as a failed start.
void install_record_closed(void);
// True for a version that was taken out again, and for older ones.
bool install_is_bad_version(const ReleaseVersion* version);

// True when this build can install updates: an official release, not started from the kept previous version.
bool install_is_available(void);
// Downloads a release and swaps it in on a worker thread, one at a time. Main thread only.
bool install_start(const ReleaseVersion* own_version, const ReleaseVersion* wanted);
// Returns true once per install, when it has ended. out_error is a sentence for the user when it failed.
bool install_take_result(bool* out_succeeded, char* out_error, size_t error_size);
// Call before SDL_Quit. Does not wait for an install in flight.
void install_abandon(void);
// Starts the installed version. Call when this window's settings are saved and its device is free.
bool install_restart(void);

// Where an update comes from. Tests replace it.
typedef struct InstallSource
{
    // Fetches one of the version's release files. The caller frees *out_body with SDL_free. A file of capacity bytes
    // or more fails.
    bool (*fetch)(void* user_data, const ReleaseVersion* version, const char* name, size_t capacity, char** out_body, size_t* out_length,
                  char* error, size_t error_size);
    const InstallPublicKey* keys; // A signature by any of them is valid.
    int key_count;
    void (*on_step)(void* user_data, const char* step); // NULL, or called between steps so tests can stop there.
    void* user_data;
} InstallSource;

// Blocking. What install_start runs on its thread.
bool install_update(const InstallSource* source, const ReleaseVersion* own_version, const ReleaseVersion* wanted, char* error, size_t error_size);
// A release's exe ends with its signature, which Windows ignores. It is for this line about the exe as it was built,
// without the signature: "<SHA-256 in hex>  capture_viewer.exe <version>" and a line feed. The version keeps an old
// signed exe from passing as a newer one. tools/update_signing.py signs. Exposed for tests.
// Ceiling: Windows code signing (issue #15) also wants the end of the file. Upgrade: put these bytes inside the
// certificate table then, or check that signature instead.
bool install_verify_exe(const char* exe, size_t length, const ReleaseVersion* version, const InstallPublicKey* keys, int key_count);
// Acts as if this process was started from another exe.
void install_set_exe_for_tests(const char* path);
