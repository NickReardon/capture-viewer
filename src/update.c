#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L // NOLINT(bugprone-reserved-identifier): a feature test macro for popen under -std=c17.
#endif

#include "update.h"

#include <SDL3/SDL.h>

#include <cjson/cJSON.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#else
#include <errno.h>
#include <stdio.h>
#include <strings.h> // The clang analyzer maps SDL_strcasecmp to strcasecmp.
#include <sys/wait.h>
#include <unistd.h>
#endif

#define UPDATE_HOST "api.github.com"
#define UPDATE_PATH "/repos/NickReardon/capture-viewer/releases/latest" // Leaves out drafts and prereleases.
#define UPDATE_RELEASE_PAGE "https://github.com/NickReardon/capture-viewer/releases/tag/v"
#define UPDATE_USER_AGENT "capture-viewer"
#define UPDATE_ACCEPT "Accept: application/vnd.github+json"
// Release notes make up most of the answer. GitHub caps them at 125,000 characters.
#define UPDATE_RESPONSE_CAPACITY ((size_t)1024 * 1024)
#define UPDATE_INTERVAL_SECONDS ((Sint64)24 * 60 * 60)
#define UPDATE_VERSION_PART_MAX 65535

// Versions

bool update_parse_version(const char* text, ReleaseVersion* out_version)
{
    int parts[3] = {0, 0, 0};
    const char* cursor = *text == 'v' ? text + 1 : text;
    for (int part_index = 0; part_index < 3; ++part_index)
    {
        if (part_index > 0 && *cursor++ != '.')
        {
            return false;
        }
        if (*cursor < '0' || *cursor > '9')
        {
            return false;
        }
        while (*cursor >= '0' && *cursor <= '9')
        {
            parts[part_index] = parts[part_index] * 10 + (*cursor++ - '0');
            if (parts[part_index] > UPDATE_VERSION_PART_MAX)
            {
                return false;
            }
        }
    }
    if (*cursor != '\0')
    {
        return false;
    }
    out_version->major = parts[0];
    out_version->minor = parts[1];
    out_version->patch = parts[2];
    return true;
}

void update_format_version(const ReleaseVersion* version, char* out_text, size_t out_text_size)
{
    SDL_snprintf(out_text, out_text_size, "%d.%d.%d", version->major, version->minor, version->patch);
}

int update_compare_versions(const ReleaseVersion* left, const ReleaseVersion* right)
{
    if (left->major != right->major)
    {
        return left->major - right->major;
    }
    if (left->minor != right->minor)
    {
        return left->minor - right->minor;
    }
    return left->patch - right->patch;
}

void update_release_page_url(const ReleaseVersion* version, char* out_url, size_t out_url_size)
{
    char text[RELEASE_VERSION_TEXT_CAPACITY];
    update_format_version(version, text, sizeof(text));
    SDL_snprintf(out_url, out_url_size, UPDATE_RELEASE_PAGE "%s", text);
}

// Response

void update_read_release_response(int http_status, const char* body, size_t body_length, UpdateCheckResult* out_result)
{
    SDL_zerop(out_result);
    if (http_status == 404)
    {
        out_result->succeeded = true; // GitHub's answer while no release is published.
        return;
    }
    if (http_status != 200)
    {
        SDL_snprintf(out_result->error, sizeof(out_result->error), "GitHub answered with HTTP status %d", http_status);
        return;
    }
    cJSON* root = cJSON_ParseWithLength(body, body_length);
    const cJSON* tag = cJSON_GetObjectItemCaseSensitive(root, "tag_name");
    if (cJSON_IsString(tag) && update_parse_version(tag->valuestring, &out_result->newest))
    {
        out_result->succeeded = true;
    }
    else
    {
        SDL_strlcpy(out_result->error, "GitHub's answer has no release version this build can read", sizeof(out_result->error));
    }
    cJSON_Delete(root);
}

// Manifest

static bool update_is_safe_file_name(const char* name)
{
    // The names install_layout.h gives meaning to, and the DOS devices, which Windows opens whatever the extension.
    static const char* const reserved[] = {"trial", "trial_failures", "complete", "version", "quirks_previous.json"};
    static const char* const devices[] = {"con", "prn", "aux", "nul", "com", "lpt"};
    const size_t length = SDL_strlen(name);
    if (length == 0 || length >= UPDATE_FILE_NAME_CAPACITY || name[0] == '.' || name[length - 1] == '.')
    {
        return false;
    }
    for (const char* cursor = name; *cursor != '\0'; ++cursor)
    {
        const bool is_letter = (*cursor >= 'a' && *cursor <= 'z') || (*cursor >= 'A' && *cursor <= 'Z');
        if (!is_letter && (*cursor < '0' || *cursor > '9') && *cursor != '_' && *cursor != '-' && *cursor != '.')
        {
            return false;
        }
    }
    for (size_t name_index = 0; name_index < SDL_arraysize(reserved); ++name_index)
    {
        if (SDL_strcasecmp(name, reserved[name_index]) == 0)
        {
            return false;
        }
    }
    const char* dot = SDL_strchr(name, '.');
    const size_t stem_length = dot != NULL ? (size_t)(dot - name) : length;
    for (size_t device_index = 0; device_index < SDL_arraysize(devices); ++device_index)
    {
        // "com" and "lpt" take one digit.
        const size_t device_length = device_index < 4 ? 3 : 4;
        if (stem_length == device_length && SDL_strncasecmp(name, devices[device_index], 3) == 0)
        {
            return false;
        }
    }
    return true;
}

static bool update_parse_sha256(const char* text, Uint8* out_hash)
{
    if (SDL_strlen(text) != (size_t)UPDATE_SHA256_SIZE * 2)
    {
        return false;
    }
    for (int digit_index = 0; digit_index < UPDATE_SHA256_SIZE * 2; ++digit_index)
    {
        const char digit = text[digit_index];
        int value = 0;
        if (digit >= '0' && digit <= '9')
        {
            value = digit - '0';
        }
        else if (digit >= 'a' && digit <= 'f')
        {
            value = digit - 'a' + 10;
        }
        else
        {
            return false;
        }
        Uint8* byte = &out_hash[digit_index / 2];
        *byte = (Uint8)(digit_index % 2 == 0 ? value << 4 : *byte | value);
    }
    return true;
}

static bool update_read_manifest_file(const cJSON* object, UpdateFile* out_file)
{
    const cJSON* name = cJSON_GetObjectItemCaseSensitive(object, "name");
    const cJSON* size = cJSON_GetObjectItemCaseSensitive(object, "size");
    const cJSON* hash = cJSON_GetObjectItemCaseSensitive(object, "sha256");
    if (!cJSON_IsString(name) || !cJSON_IsNumber(size) || !cJSON_IsString(hash) || !update_is_safe_file_name(name->valuestring) ||
        !(size->valuedouble >= 0.0 && size->valuedouble <= (double)UPDATE_FILE_MAX_SIZE) ||
        size->valuedouble != SDL_floor(size->valuedouble) || !update_parse_sha256(hash->valuestring, out_file->sha256))
    {
        return false;
    }
    SDL_strlcpy(out_file->name, name->valuestring, sizeof(out_file->name));
    out_file->size = (Uint64)size->valuedouble;
    return true;
}

bool update_parse_manifest(const char* text, size_t length, UpdateManifest* out_manifest)
{
    SDL_zerop(out_manifest);
    bool is_valid = false;
    cJSON* root = cJSON_ParseWithLength(text, length);
    const cJSON* format = cJSON_GetObjectItemCaseSensitive(root, "format");
    const cJSON* version = cJSON_GetObjectItemCaseSensitive(root, "version");
    const cJSON* files = cJSON_GetObjectItemCaseSensitive(root, "files");
    if (!cJSON_IsNumber(format) || format->valuedouble != 1.0 || !cJSON_IsString(version) ||
        !update_parse_version(version->valuestring, &out_manifest->version) || !cJSON_IsArray(files))
    {
        goto cleanup;
    }
    const cJSON* file = NULL;
    cJSON_ArrayForEach(file, files)
    {
        UpdateFile* entry = &out_manifest->files[out_manifest->file_count];
        if (out_manifest->file_count == UPDATE_MANIFEST_MAX_FILES || !update_read_manifest_file(file, entry))
        {
            goto cleanup;
        }
        for (int file_index = 0; file_index < out_manifest->file_count; ++file_index)
        {
            if (SDL_strcasecmp(out_manifest->files[file_index].name, entry->name) == 0)
            {
                goto cleanup;
            }
        }
        ++out_manifest->file_count;
    }
    is_valid = out_manifest->file_count > 0;

cleanup:
    cJSON_Delete(root);
    return is_valid;
}

bool update_check_is_due(Sint64 now_seconds, Sint64 last_check_seconds)
{
    return last_check_seconds <= 0 || now_seconds < last_check_seconds ||
           now_seconds - last_check_seconds >= UPDATE_INTERVAL_SECONDS;
}

// Request. Runs on the worker thread, blocking. Returns false with a message in error when no complete answer
// arrived. Otherwise *out_body holds the body, freed with SDL_free.

#if defined(_WIN32)

bool update_http_get(const wchar_t* host, const wchar_t* path, const wchar_t* headers, size_t capacity, char** out_body,
                     size_t* out_length, int* out_http_status, char* error, size_t error_size)
{
    error[0] = '\0';
    bool succeeded = false;
    const char* step = "WinHttpOpen";
    HINTERNET connection = NULL;
    HINTERNET request = NULL;
    char* body = NULL;
    size_t length = 0;
    DWORD status = 0;
    DWORD status_size = sizeof(status);
    // Uses the system's proxy settings. WinHTTP checks the certificate and refuses a redirect from HTTPS to HTTP.
    HINTERNET session = WinHttpOpen(L"" UPDATE_USER_AGENT, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0);
    if (session == NULL)
    {
        goto cleanup;
    }
    step = "WinHttpSetTimeouts";
    if (!WinHttpSetTimeouts(session, 10000, 10000, 10000, 10000))
    {
        goto cleanup;
    }
    step = "WinHttpConnect";
    connection = WinHttpConnect(session, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (connection == NULL)
    {
        goto cleanup;
    }
    step = "WinHttpOpenRequest";
    request = WinHttpOpenRequest(connection, L"GET", path, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                 WINHTTP_FLAG_SECURE);
    if (request == NULL)
    {
        goto cleanup;
    }
    step = "WinHttpSendRequest";
    if (!WinHttpSendRequest(request, headers, headers != NULL ? (DWORD)-1 : 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0))
    {
        goto cleanup;
    }
    step = "WinHttpReceiveResponse";
    if (!WinHttpReceiveResponse(request, NULL))
    {
        goto cleanup;
    }
    step = "WinHttpQueryHeaders";
    if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                             &status, &status_size, WINHTTP_NO_HEADER_INDEX))
    {
        goto cleanup;
    }
    body = (char*)SDL_malloc(capacity);
    if (body == NULL)
    {
        SDL_strlcpy(error, "out of memory", error_size);
        goto cleanup;
    }
    for (;;)
    {
        DWORD received = 0;
        step = "WinHttpReadData";
        if (!WinHttpReadData(request, body + length, (DWORD)(capacity - length), &received))
        {
            goto cleanup;
        }
        if (received == 0)
        {
            break;
        }
        length += received;
        if (length == capacity)
        {
            SDL_strlcpy(error, "the answer is too large", error_size);
            goto cleanup;
        }
    }
    *out_body = body;
    *out_length = length;
    *out_http_status = (int)status;
    body = NULL;
    succeeded = true;

cleanup:
    if (!succeeded && error[0] == '\0')
    {
        SDL_snprintf(error, error_size, "%s failed with error %lu", step, GetLastError());
    }
    SDL_free(body);
    if (request != NULL)
    {
        WinHttpCloseHandle(request);
    }
    if (connection != NULL)
    {
        WinHttpCloseHandle(connection);
    }
    if (session != NULL)
    {
        WinHttpCloseHandle(session);
    }
    return succeeded;
}

static bool update_fetch(char** out_body, size_t* out_length, int* out_http_status, char* error, size_t error_size)
{
    return update_http_get(L"" UPDATE_HOST, L"" UPDATE_PATH, L"" UPDATE_ACCEPT, UPDATE_RESPONSE_CAPACITY, out_body, out_length,
                           out_http_status, error, error_size);
}

#else

// The curl command rather than a linked library, so the check adds no dependency. Without it there is no notice.
// popen rather than SDL_Process, whose state SDL_Quit frees while an abandoned check still uses it.
static bool update_fetch(char** out_body, size_t* out_length, int* out_http_status, char* error, size_t error_size)
{
    // Constant text only, since a shell reads it. The HTTP status goes on a line of its own after the body.
    static const char command[] =
        "exec curl --silent --location --proto =https --max-time 30 --user-agent " UPDATE_USER_AGENT
        " --header '" UPDATE_ACCEPT "' --write-out '\\n%{http_code}' https://" UPDATE_HOST UPDATE_PATH " 2>/dev/null";
    bool succeeded = false;
    size_t length = 0;
    int exit_status = 0;
    char* output = (char*)SDL_malloc(UPDATE_RESPONSE_CAPACITY + 1);
    FILE* pipe = output != NULL ? popen(command, "r") : NULL;
    if (pipe == NULL)
    {
        SDL_strlcpy(error, "the curl command did not start", error_size);
        goto cleanup;
    }
    // read rather than fread, which holds the stream's lock while it waits. exit takes that lock too, so an
    // abandoned check would keep the app from closing.
    for (;;)
    {
        const ssize_t received = read(fileno(pipe), output + length, UPDATE_RESPONSE_CAPACITY - length);
        if (received < 0 && errno == EINTR)
        {
            continue;
        }
        if (received <= 0)
        {
            break;
        }
        length += (size_t)received;
    }
    output[length] = '\0';
    exit_status = pclose(pipe);
    if (length == UPDATE_RESPONSE_CAPACITY)
    {
        SDL_strlcpy(error, "the answer is too large", error_size);
        goto cleanup;
    }
    if (!WIFEXITED(exit_status) || WEXITSTATUS(exit_status) != 0)
    {
        // 127 is the shell's "command not found".
        SDL_snprintf(error, error_size, "curl failed with exit code %d", WIFEXITED(exit_status) ? WEXITSTATUS(exit_status) : -1);
        goto cleanup;
    }
    char* status_line = SDL_strrchr(output, '\n');
    if (status_line == NULL)
    {
        SDL_strlcpy(error, "curl reported no HTTP status", error_size);
        goto cleanup;
    }
    *out_http_status = SDL_atoi(status_line + 1);
    *out_length = (size_t)(status_line - output);
    *out_body = output;
    output = NULL;
    succeeded = true;

cleanup:
    SDL_free(output);
    return succeeded;
}

#endif

// Worker thread
//
// The result is handed over by joining the ended thread, so no state is shared while both threads run and ADR
// 0004's three channels stay three. It is static because a check abandoned at exit may still write to it.

static SDL_Thread* update_thread;
static UpdateCheckResult update_thread_result;

// An abandoned check outlives SDL_Quit, so this thread never logs and calls only SDL functions without state.
static int SDLCALL update_thread_main(void* data)
{
    UpdateCheckResult* result = (UpdateCheckResult*)data;
    char error[sizeof(result->error)] = "";
    char* body = NULL;
    size_t length = 0;
    int http_status = 0;
    if (update_fetch(&body, &length, &http_status, error, sizeof(error)))
    {
        update_read_release_response(http_status, body, length, result);
        SDL_free(body);
    }
    else
    {
        SDL_zerop(result);
        SDL_strlcpy(result->error, error, sizeof(result->error));
    }
    return 0;
}

bool update_check_start(void)
{
    if (update_thread == NULL)
    {
        update_thread = SDL_CreateThread(update_thread_main, "UpdateCheck", &update_thread_result);
    }
    return update_thread != NULL;
}

bool update_check_is_running(void)
{
    return update_thread != NULL;
}

bool update_check_take_result(UpdateCheckResult* out_result)
{
    if (update_thread == NULL || SDL_GetThreadState(update_thread) != SDL_THREAD_COMPLETE)
    {
        return false;
    }
    SDL_WaitThread(update_thread, NULL);
    update_thread = NULL;
    *out_result = update_thread_result;
    return true;
}

void update_check_abandon(void)
{
    if (update_thread != NULL)
    {
        SDL_DetachThread(update_thread); // Frees an ended thread. The process exit stops one still waiting.
        update_thread = NULL;
    }
}
