// The app's side of a Windows install, whose folders install_layout.h describes: installing an update (issue #82) and
// reporting that a new version started. Windows only.
#pragma once

#include "update.h"

#include <SDL3/SDL_video.h>

// A new version is on trial until its main loop has run this long.
#define INSTALL_TRIAL_NS (5 * SDL_NS_PER_SECOND)
#define INSTALL_ERROR_CAPACITY 256
#define INSTALL_PUBLIC_KEY_SIZE 64 // ECDSA P-256, x then y.
#define INSTALL_SIGNATURE_SIZE 64  // r then s.

typedef struct InstallPublicKey
{
    Uint8 point[INSTALL_PUBLIC_KEY_SIZE];
} InstallPublicKey;

// Finds the install this process runs from. Returns false outside one, such as in a build folder, and then the
// other calls do nothing.
bool install_init(void);
// Makes a taskbar pin of this window start the launcher rather than the exe in "current".
void install_set_window_relaunch(SDL_Window* window);
// Ends the trial, so the launcher no longer rolls this version back. Without a trial it deletes older versions.
void install_record_started_ok(const ReleaseVersion* version);
// True for a version the launcher rolled back, and for older ones.
bool install_is_bad_version(const ReleaseVersion* version);

// True when this build can install updates: it runs from an install and has a public key.
bool install_is_available(void);
// Downloads a release and swaps it in on a worker thread, one at a time. Main thread only.
bool install_start(const ReleaseVersion* own_version, const ReleaseVersion* wanted);
// Returns true once per install, when it has ended. out_error is a sentence for the user when it failed.
bool install_take_result(bool* out_succeeded, char* out_error, size_t error_size);
// Call before SDL_Quit. Does not wait for an install in flight.
void install_abandon(void);
// Starts the installed version. Call when this window's settings are saved and its device is free.
bool install_start_launcher(void);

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
// Exposed for tests.
bool install_verify_signature(const void* data, size_t length, const void* signature, size_t signature_length,
                              const InstallPublicKey* keys, int key_count);
