// Update check (issue #87): asks GitHub for the newest published release on a worker thread.
//
// The answer is trusted for three numbers only. The notice and the release page address are built from them and
// a compiled-in URL, so nothing the server sends is shown, opened or run.
#pragma once

#include <SDL3/SDL_stdinc.h>

#include <stdbool.h>

// All zero = unknown.
typedef struct ReleaseVersion
{
    int major;
    int minor;
    int patch;
} ReleaseVersion;

// Room for "65535.65535.65535".
#define RELEASE_VERSION_TEXT_CAPACITY 20
#define RELEASE_PAGE_URL_CAPACITY 128

// Reads exactly "1.2.3" or "v1.2.3", each number at most 65535. Leaves out_version unchanged on failure.
bool update_parse_version(const char* text, ReleaseVersion* out_version);
void update_format_version(const ReleaseVersion* version, char* out_text, size_t out_text_size);
// Below 0, 0 or above 0, like strcmp.
int update_compare_versions(const ReleaseVersion* left, const ReleaseVersion* right);
// The release's page on GitHub.
void update_release_page_url(const ReleaseVersion* version, char* out_url, size_t out_url_size);

typedef struct UpdateCheckResult
{
    bool succeeded;
    ReleaseVersion newest; // Unknown when nothing is published yet.
    char error[256];       // Set when the check failed.
} UpdateCheckResult;

// Turns GitHub's answer into a result. Exposed for tests.
void update_read_release_response(int http_status, const char* body, size_t body_length, UpdateCheckResult* out_result);

// Seconds since the Unix epoch. last_check_seconds 0 = never. A last check in the future, from a clock that was
// set back, counts as due.
bool update_check_is_due(Sint64 now_seconds, Sint64 last_check_seconds);

// The signed list of a release's files (issue #82). install.c checks the signature first.
#define UPDATE_MANIFEST_MAX_FILES 128
#define UPDATE_FILE_NAME_CAPACITY 64
#define UPDATE_FILE_MAX_SIZE ((Uint64)256 * 1024 * 1024)
#define UPDATE_SHA256_SIZE 32

typedef struct UpdateFile
{
    char name[UPDATE_FILE_NAME_CAPACITY];
    Uint64 size;
    Uint8 sha256[UPDATE_SHA256_SIZE];
} UpdateFile;

typedef struct UpdateManifest
{
    ReleaseVersion version;
    UpdateFile files[UPDATE_MANIFEST_MAX_FILES];
    int file_count;
} UpdateManifest;

// Refuses the whole manifest when anything in it is not as expected. File names must be plain names that Windows
// takes literally and that install_layout.h does not use itself.
bool update_parse_manifest(const char* text, size_t length, UpdateManifest* out_manifest);

#if defined(_WIN32)
// One blocking HTTPS GET, following redirects to other HTTPS addresses. Fails unless the whole answer arrived and is
// smaller than capacity. The caller frees *out_body with SDL_free. Logs nothing, any thread.
bool update_http_get(const wchar_t* host, const wchar_t* path, const wchar_t* headers, size_t capacity, char** out_body,
                     size_t* out_length, int* out_http_status, char* error, size_t error_size);
#endif

// One check at a time per process. Main thread only.
bool update_check_start(void);
bool update_check_is_running(void);
// Returns true once per check, when it has ended.
bool update_check_take_result(UpdateCheckResult* out_result);
// Call before SDL_Quit. Does not wait for a check in flight, so a dead network never delays closing the app.
void update_check_abandon(void);
