// Updates a stand-in app from releases made up in memory, with keys made for the run (issue #82).
// Usage: install_tests <install_test_app.exe>
// With a further "stop <step>" it updates the app it is a copy of, and ends itself at that step.
#include "install.h"

#include "install_test_record.h"

#include <SDL3/SDL.h>

#include <windows.h>

#include <bcrypt.h>

#include <stdio.h>
#include <stdlib.h>

#define PATH_CAPACITY 512
#define STOPPED_EXIT_CODE 99
#define RUN_TIMEOUT_MS 60000

static char* app_exe; // The stand-in app without a record.
static size_t app_length;
static char folder[PATH_CAPACITY]; // Of the install under test.
static int failure_count = 0;

#define EXPECT_TRUE(condition)                                                          \
    do                                                                                  \
    {                                                                                   \
        if (!(condition))                                                               \
        {                                                                               \
            fprintf(stderr, "%s:%d: expected %s\n", __FILE__, __LINE__, #condition);    \
            ++failure_count;                                                            \
        }                                                                               \
    } while (0)

// The made-up release

typedef struct TestKey
{
    BCRYPT_KEY_HANDLE handle;
    InstallPublicKey public_key;
} TestKey;

typedef struct TestRelease
{
    char* exe;
    size_t length;
    bool is_missing;               // The download fails, as with a lost connection.
    size_t corrupted_from_the_end; // This byte arrives with one bit changed, 1 = the last. 0 = none.
    int fetch_count;
    const char* stop_step; // NULL = run to the end.
} TestRelease;

static TestKey main_key;
static TestKey spare_key;
static TestKey unknown_key;

static void make_key(TestKey* key)
{
    BCRYPT_ALG_HANDLE algorithm = NULL;
    struct
    {
        BCRYPT_ECCKEY_BLOB header;
        Uint8 point[INSTALL_PUBLIC_KEY_SIZE];
    } blob;
    ULONG length = 0;
    EXPECT_TRUE(BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_ECDSA_P256_ALGORITHM, NULL, 0) >= 0);
    EXPECT_TRUE(BCryptGenerateKeyPair(algorithm, &key->handle, 256, 0) >= 0 && BCryptFinalizeKeyPair(key->handle, 0) >= 0);
    EXPECT_TRUE(BCryptExportKey(key->handle, NULL, BCRYPT_ECCPUBLIC_BLOB, (PUCHAR)&blob, sizeof(blob), &length, 0) >= 0);
    SDL_memcpy(key->public_key.point, blob.point, sizeof(blob.point));
}

static void hash_data(const void* data, size_t length, Uint8* out_hash)
{
    BCRYPT_ALG_HANDLE algorithm = NULL;
    EXPECT_TRUE(BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, NULL, 0) >= 0);
    EXPECT_TRUE(BCryptHash(algorithm, NULL, 0, (PUCHAR)data, (ULONG)length, out_hash, INSTALL_SHA256_SIZE) >= 0);
    BCryptCloseAlgorithmProvider(algorithm, 0);
}

// Appends the signature like tools/update_signing.py. The zip must be unsigned.
// An app of this version, unsigned.
static char* make_app(const char* version, const char* behavior, size_t* out_length)
{
    char record[TEST_RECORD_SIZE + 1];
    char* exe = (char*)SDL_malloc(app_length + TEST_RECORD_SIZE + INSTALL_SIGNATURE_SIZE);
    char text[TEST_RECORD_SIZE + 1];
    (void)SDL_snprintf(text, sizeof(text), "TESTAPP %s %s", version, behavior);
    (void)SDL_snprintf(record, sizeof(record), "%-64s", text);
    SDL_memcpy(exe, app_exe, app_length);
    SDL_memcpy(exe + app_length, record, TEST_RECORD_SIZE);
    *out_length = app_length + TEST_RECORD_SIZE;
    return exe;
}

// Adds the signature like tools/update_signing.py.
static void sign_release(TestRelease* release, const char* version, const TestKey* key)
{
    Uint8 hash[INSTALL_SHA256_SIZE];
    char line[256];
    ULONG length = 0;
    hash_data(release->exe, release->length, hash);
    for (int byte_index = 0; byte_index < INSTALL_SHA256_SIZE; ++byte_index)
    {
        (void)SDL_snprintf(line + (size_t)byte_index * 2, 3, "%02x", hash[byte_index]);
    }
    SDL_strlcat(line, "  capture_viewer.exe ", sizeof(line));
    SDL_strlcat(line, version, sizeof(line));
    SDL_strlcat(line, "\n", sizeof(line));
    hash_data(line, SDL_strlen(line), hash);
    EXPECT_TRUE(BCryptSignHash(key->handle, NULL, hash, sizeof(hash), (PUCHAR)release->exe + release->length, INSTALL_SIGNATURE_SIZE, &length,
                               0) >= 0);
    release->length += length;
}

static void make_release(TestRelease* release, const char* version, const char* behavior, const TestKey* key)
{
    SDL_zerop(release);
    release->exe = make_app(version, behavior, &release->length);
    if (key != NULL)
    {
        sign_release(release, version, key);
    }
}

static bool fetch_test_file(void* user_data, const ReleaseVersion* version, const char* name, size_t capacity, char** out_body,
                            size_t* out_length, char* error, size_t error_size)
{
    TestRelease* release = (TestRelease*)user_data;
    (void)version;
    ++release->fetch_count;
    if (SDL_strcmp(name, "capture_viewer.exe") != 0 || release->length >= capacity || release->is_missing)
    {
        SDL_strlcpy(error, "not available", error_size);
        return false;
    }
    *out_body = (char*)SDL_malloc(release->length);
    SDL_memcpy(*out_body, release->exe, release->length);
    if (release->corrupted_from_the_end > 0)
    {
        (*out_body)[release->length - release->corrupted_from_the_end] ^= 1;
    }
    *out_length = release->length;
    return true;
}

static void stop_at_step(void* user_data, const char* step)
{
    const TestRelease* release = (const TestRelease*)user_data;
    if (release->stop_step != NULL && SDL_strcmp(step, release->stop_step) == 0)
    {
        (void)TerminateProcess(GetCurrentProcess(), STOPPED_EXIT_CODE);
    }
}

static bool update_to(TestRelease* release, ReleaseVersion wanted, char* error, size_t error_size)
{
    const InstallPublicKey keys[] = {main_key.public_key, spare_key.public_key};
    const InstallSource source = {fetch_test_file, keys, 2, stop_at_step, release};
    const ReleaseVersion own_version = {0, 1, 0};
    return install_update(&source, &own_version, &wanted, error, error_size);
}

// The install. This test program updates it the way the app does: as a process that was started from its exe.

static char* install_file(const char* name)
{
    static char paths[4][PATH_CAPACITY + 64];
    static int path_index = 0;
    path_index = (path_index + 1) % 4;
    (void)SDL_snprintf(paths[path_index], sizeof(paths[0]), "%s\\%s", folder, name);
    return paths[path_index];
}

static bool exists(const char* name)
{
    return GetFileAttributesA(install_file(name)) != INVALID_FILE_ATTRIBUTES;
}

static void save_app(const char* name, const char* version, const char* behavior)
{
    size_t length = 0;
    char* exe = make_app(version, behavior, &length);
    EXPECT_TRUE(SDL_SaveFile(install_file(name), exe, length));
    SDL_free(exe);
}

static void save_text(const char* name, const char* text)
{
    EXPECT_TRUE(SDL_SaveFile(install_file(name), text, SDL_strlen(text)));
}

static bool text_is(const char* name, const char* expected)
{
    size_t length = 0;
    char* text = (char*)SDL_LoadFile(install_file(name), &length);
    const bool is_same = text != NULL ? SDL_strcmp(text, expected) == 0 : expected[0] == '\0';
    if (!is_same)
    {
        fprintf(stderr, "%s is '%s', expected '%s'\n", name, text != NULL ? text : "missing", expected);
    }
    SDL_free(text);
    return is_same;
}

// The version in the record, "" for a missing file.
static bool version_is(const char* name, const char* expected)
{
    size_t length = 0;
    char* exe = (char*)SDL_LoadFile(install_file(name), &length);
    char version[RELEASE_VERSION_TEXT_CAPACITY] = "";
    if (exe != NULL)
    {
        const size_t offset = app_length;
        EXPECT_TRUE(length == app_length + TEST_RECORD_SIZE || length == app_length + TEST_RECORD_SIZE + INSTALL_SIGNATURE_SIZE);
        (void)SDL_sscanf(exe + offset, "TESTAPP %19s", version);
        SDL_free(exe);
    }
    if (SDL_strcmp(version, expected) != 0)
    {
        fprintf(stderr, "%s is version '%s', expected '%s'\n", name, version, expected);
        return false;
    }
    return true;
}

static HANDLE start_program(const char* name, const char* arguments, DWORD* out_process_id)
{
    char command_line[PATH_CAPACITY * 2];
    STARTUPINFOA startup;
    PROCESS_INFORMATION process;
    SDL_zero(startup);
    SDL_zero(process);
    startup.cb = sizeof(startup);
    (void)SDL_snprintf(command_line, sizeof(command_line), "\"%s\"%s%s", install_file(name), arguments[0] != '\0' ? " " : "", arguments);
    if (!CreateProcessA(NULL, command_line, NULL, NULL, FALSE, 0, NULL, NULL, &startup, &process))
    {
        fprintf(stderr, "%s did not start (error %lu)\n", name, GetLastError());
        ++failure_count;
        return NULL;
    }
    CloseHandle(process.hThread);
    if (out_process_id != NULL)
    {
        *out_process_id = process.dwProcessId;
    }
    return process.hProcess;
}

static DWORD finish_program(HANDLE process)
{
    DWORD exit_code = 0;
    EXPECT_TRUE(WaitForSingleObject(process, RUN_TIMEOUT_MS) == WAIT_OBJECT_0);
    (void)GetExitCodeProcess(process, &exit_code);
    CloseHandle(process);
    return exit_code;
}

static DWORD run_program(const char* name, const char* arguments)
{
    return finish_program(start_program(name, arguments, NULL));
}

// After a roll back the version that ended has started another process, so this waits for what that one writes.
static bool runs_become(const char* expected)
{
    for (int attempt = 0; attempt < 200; ++attempt)
    {
        size_t length = 0;
        char* text = (char*)SDL_LoadFile(install_file("runs"), &length);
        const bool is_same = text != NULL && SDL_strcmp(text, expected) == 0;
        SDL_free(text);
        if (is_same)
        {
            return true;
        }
        Sleep(50);
    }
    return text_is("runs", expected);
}

// Version 0.1.0, as downloaded. The space tests quoting.
static void new_install(void)
{
    static int folder_index = 0;
    char temporary[MAX_PATH];
    (void)GetTempPathA(sizeof(temporary), temporary);
    (void)SDL_snprintf(folder, sizeof(folder), "%scapture viewer update %lu-%llu-%d", temporary, GetCurrentProcessId(), GetTickCount64(),
                       folder_index++);
    EXPECT_TRUE(CreateDirectoryA(folder, NULL));
    save_app("capture_viewer.exe", "0.1.0", "ok");
    (void)SetEnvironmentVariableA("INSTALL_TEST_RUNS", install_file("runs"));
    install_set_exe_for_tests(install_file("capture_viewer.exe"));
}

static void delete_install(void)
{
    int count = 0;
    char** names = SDL_GlobDirectory(folder, NULL, 0, &count);
    for (int name_index = 0; name_index < count; ++name_index)
    {
        // Windows frees the exe of a process that has just ended a moment later.
        for (int attempt = 0; attempt < 40 && !DeleteFileA(install_file(names[name_index])); ++attempt)
        {
            Sleep(50);
        }
    }
    SDL_free(names);
    EXPECT_TRUE(RemoveDirectoryA(folder));
}

static bool is_unchanged(void)
{
    return version_is("capture_viewer.exe", "0.1.0") && !exists("capture_viewer.previous.exe") && !exists("capture_viewer.new") &&
           !exists("capture_viewer.update");
}

// Tests

static void test_signature(void)
{
    const InstallPublicKey keys[] = {main_key.public_key, spare_key.public_key};
    const ReleaseVersion version = {0, 2, 0};
    const ReleaseVersion other_version = {0, 2, 1};
    static TestRelease release;
    make_release(&release, "0.2.0", "ok", &main_key);
    EXPECT_TRUE(install_verify_exe(release.exe, release.length, &version, keys, 2));
    EXPECT_TRUE(!install_verify_exe(release.exe, release.length, &other_version, keys, 2));
    EXPECT_TRUE(!install_verify_exe(release.exe, release.length, &version, keys, 0));
    EXPECT_TRUE(!install_verify_exe(release.exe, release.length, &version, &keys[1], 1));
    EXPECT_TRUE(!install_verify_exe(release.exe, release.length - 1, &version, keys, 2));
    EXPECT_TRUE(!install_verify_exe(release.exe, release.length - INSTALL_SIGNATURE_SIZE, &version, keys, 2));
    for (size_t length = 0; length < 200; ++length)
    {
        EXPECT_TRUE(!install_verify_exe(release.exe, length, &version, keys, 2));
    }
    SDL_memset(release.exe + release.length - INSTALL_SIGNATURE_SIZE, 0, INSTALL_SIGNATURE_SIZE);
    EXPECT_TRUE(!install_verify_exe(release.exe, release.length, &version, keys, 2));
    SDL_free(release.exe);
}

static void test_update(void)
{
    static TestRelease release;
    char error[INSTALL_ERROR_CAPACITY];
    const ReleaseVersion version = {0, 2, 0};
    for (int key_index = 0; key_index < 2; ++key_index)
    {
        new_install();
        make_release(&release, "0.2.0", "ok", key_index == 0 ? &main_key : &spare_key);
        EXPECT_TRUE(update_to(&release, version, error, sizeof(error)));
        EXPECT_TRUE(version_is("capture_viewer.exe", "0.2.0") && version_is("capture_viewer.previous.exe", "0.1.0"));
        EXPECT_TRUE(text_is("capture_viewer.update", "trial 0.2.0 0 0\n") && !exists("capture_viewer.new"));
        // The window that installed it, or another one of the old version, asks again. Nothing is downloaded.
        EXPECT_TRUE(update_to(&release, version, error, sizeof(error)) && release.fetch_count == 1);
        EXPECT_TRUE(run_program("capture_viewer.exe", "") == 0 && text_is("runs", "0.2.0;"));
        EXPECT_TRUE(!exists("capture_viewer.update") && version_is("capture_viewer.previous.exe", "0.1.0"));
        // The kept version still runs by hand and leaves everything as it is.
        EXPECT_TRUE(run_program("capture_viewer.previous.exe", "") == 0 && text_is("runs", "0.2.0;0.1.0;"));
        EXPECT_TRUE(version_is("capture_viewer.exe", "0.2.0") && version_is("capture_viewer.previous.exe", "0.1.0"));
        SDL_free(release.exe);
        delete_install();
    }

    // While the old version runs, as in every real update. The next update replaces the kept version.
    DWORD process_id = 0;
    char name[64];
    new_install();
    save_app("capture_viewer.exe", "0.1.0", "wait");
    install_set_exe_for_tests(install_file("capture_viewer.exe"));
    const HANDLE process = start_program("capture_viewer.exe", "", &process_id);
    EXPECT_TRUE(runs_become("0.1.0;"));
    make_release(&release, "0.2.0", "ok", &main_key);
    EXPECT_TRUE(update_to(&release, version, error, sizeof(error)) && run_program("capture_viewer.exe", "") == 0);
    SDL_free(release.exe);
    install_set_exe_for_tests(install_file("capture_viewer.exe"));
    make_release(&release, "0.3.0", "ok", &main_key);
    const ReleaseVersion next_version = {0, 3, 0};
    EXPECT_TRUE(!update_to(&release, next_version, error, sizeof(error)) && SDL_strstr(error, "in use") != NULL);
    EXPECT_TRUE(version_is("capture_viewer.exe", "0.2.0") && !exists("capture_viewer.new") && !exists("capture_viewer.update"));
    (void)SDL_snprintf(name, sizeof(name), "Local\\InstallTest-%lu", process_id);
    const HANDLE event = CreateEventA(NULL, TRUE, FALSE, name);
    (void)SetEvent(event);
    EXPECT_TRUE(finish_program(process) == 0);
    CloseHandle(event);
    EXPECT_TRUE(update_to(&release, next_version, error, sizeof(error)));
    EXPECT_TRUE(version_is("capture_viewer.exe", "0.3.0") && version_is("capture_viewer.previous.exe", "0.2.0"));
    SDL_free(release.exe);
    delete_install();
}

static void test_trial(void)
{
    static TestRelease release;
    char error[INSTALL_ERROR_CAPACITY];
    const ReleaseVersion version = {0, 2, 0};
    const ReleaseVersion newer_version = {0, 2, 1};

    // Fails twice. The third start puts the old version back and runs it with the same arguments.
    new_install();
    make_release(&release, "0.2.0", "fail", &main_key);
    EXPECT_TRUE(update_to(&release, version, error, sizeof(error)));
    EXPECT_TRUE(run_program("capture_viewer.exe", "") == 1 && run_program("capture_viewer.exe", "") == 1);
    EXPECT_TRUE(version_is("capture_viewer.exe", "0.2.0") && run_program("capture_viewer.exe", "--one") == 0);
    EXPECT_TRUE(runs_become("0.2.0;0.2.0;0.1.0 --one;"));
    EXPECT_TRUE(version_is("capture_viewer.exe", "0.1.0") && !exists("capture_viewer.previous.exe"));
    EXPECT_TRUE(install_is_bad_version(&version) && !install_is_bad_version(&newer_version));
    EXPECT_TRUE(run_program("capture_viewer.exe", "") == 0 && !exists("capture_viewer.failed.exe") && install_is_bad_version(&version));
    // A newer version can still be installed, and works.
    SDL_free(release.exe);
    install_set_exe_for_tests(install_file("capture_viewer.exe"));
    make_release(&release, "0.2.1", "ok", &main_key);
    EXPECT_TRUE(update_to(&release, newer_version, error, sizeof(error)) && !install_is_bad_version(&version));
    EXPECT_TRUE(run_program("capture_viewer.exe", "") == 0 && version_is("capture_viewer.exe", "0.2.1") && !exists("capture_viewer.update"));
    SDL_free(release.exe);
    delete_install();

    // Closed within the trial, many times. That is no failure.
    new_install();
    make_release(&release, "0.2.0", "close", &main_key);
    EXPECT_TRUE(update_to(&release, version, error, sizeof(error)));
    for (int run_index = 0; run_index < 4; ++run_index)
    {
        EXPECT_TRUE(run_program("capture_viewer.exe", "") == 0);
    }
    EXPECT_TRUE(version_is("capture_viewer.exe", "0.2.0") && text_is("capture_viewer.update", "trial 0.2.0 0 0\n"));
    SDL_free(release.exe);
    delete_install();

    // Several windows opened at once. The ones that wait are not taken for crashed.
    new_install();
    make_release(&release, "0.2.0", "wait", &main_key);
    EXPECT_TRUE(update_to(&release, version, error, sizeof(error)));
    HANDLE processes[4];
    DWORD process_ids[4];
    static const char* const runs[] = {"0.2.0;", "0.2.0;0.2.0;", "0.2.0;0.2.0;0.2.0;", "0.2.0;0.2.0;0.2.0;0.2.0;"};
    for (int window_index = 0; window_index < 4; ++window_index)
    {
        processes[window_index] = start_program("capture_viewer.exe", "", &process_ids[window_index]);
        EXPECT_TRUE(runs_become(runs[window_index]));
    }
    for (int window_index = 0; window_index < 4; ++window_index)
    {
        char name[64];
        (void)SDL_snprintf(name, sizeof(name), "Local\\InstallTest-%lu", process_ids[window_index]);
        const HANDLE event = CreateEventA(NULL, TRUE, FALSE, name);
        (void)SetEvent(event);
        EXPECT_TRUE(finish_program(processes[window_index]) == 0);
        CloseHandle(event);
    }
    EXPECT_TRUE(version_is("capture_viewer.exe", "0.2.0") && text_is("capture_viewer.update", "trial 0.2.0 0 0\n"));
    SDL_free(release.exe);
    delete_install();

    // Fails, but someone deleted the old version. It is started anyway, every time.
    new_install();
    save_app("capture_viewer.exe", "0.2.0", "fail");
    save_text("capture_viewer.update", "trial 0.2.0 0 0\n");
    for (int run_index = 0; run_index < 4; ++run_index)
    {
        EXPECT_TRUE(run_program("capture_viewer.exe", "") == 1);
    }
    EXPECT_TRUE(runs_become("0.2.0;0.2.0;0.2.0;0.2.0;") && version_is("capture_viewer.exe", "0.2.0"));
    delete_install();

    // Files cut short or edited are no state.
    static const char* const damaged[] = {"", "trial", "trial 0.2.0", "trial 0.2.0 9", "other 0.1.0 9 9", "trial x 9 9", "\xff\xff\xff\xff"};
    for (int text_index = 0; text_index < (int)SDL_arraysize(damaged); ++text_index)
    {
        new_install();
        save_app("capture_viewer.previous.exe", "0.0.9", "ok");
        save_text("capture_viewer.update", damaged[text_index]);
        EXPECT_TRUE(run_program("capture_viewer.exe", "") == 0 && text_is("runs", "0.1.0;") && !install_is_bad_version(&version));
        delete_install();
    }
}

static void expect_refused(TestRelease* release, const char* part_of_error)
{
    char error[INSTALL_ERROR_CAPACITY];
    const ReleaseVersion version = {0, 2, 0};
    new_install();
    EXPECT_TRUE(!update_to(release, version, error, sizeof(error)));
    if (SDL_strstr(error, part_of_error) == NULL)
    {
        fprintf(stderr, "The error is '%s', expected '%s' in it\n", error, part_of_error);
        ++failure_count;
    }
    EXPECT_TRUE(is_unchanged());
    SDL_free(release->exe);
    delete_install();
}

static void test_refusals(void)
{
    static TestRelease release;
    make_release(&release, "0.2.0", "ok", NULL);
    expect_refused(&release, "signature");
    make_release(&release, "0.2.0", "ok", &unknown_key);
    expect_refused(&release, "signature");
    make_release(&release, "0.2.0", "ok", &main_key);
    release.is_missing = true;
    expect_refused(&release, "not available");
    // Changed after signing: in the signature, the record, the middle and the first byte.
    const size_t whole_length = app_length + TEST_RECORD_SIZE + INSTALL_SIGNATURE_SIZE;
    const size_t corrupted[] = {1, INSTALL_SIGNATURE_SIZE, INSTALL_SIGNATURE_SIZE + 1, whole_length / 2, whole_length};
    for (int corrupted_index = 0; corrupted_index < (int)SDL_arraysize(corrupted); ++corrupted_index)
    {
        make_release(&release, "0.2.0", "ok", &main_key);
        release.corrupted_from_the_end = corrupted[corrupted_index];
        expect_refused(&release, "signature");
    }
    // Other versions, properly signed.
    static const char* const versions[] = {"0.1.0", "0.0.9", "0.3.0"};
    for (int version_index = 0; version_index < (int)SDL_arraysize(versions); ++version_index)
    {
        make_release(&release, versions[version_index], "ok", &main_key);
        expect_refused(&release, "signature");
    }

    // The same or an older version is not even downloaded.
    char error[INSTALL_ERROR_CAPACITY];
    const ReleaseVersion same_version = {0, 1, 0};
    new_install();
    make_release(&release, "0.1.0", "ok", &main_key);
    EXPECT_TRUE(!update_to(&release, same_version, error, sizeof(error)) && release.fetch_count == 0 && is_unchanged());
    SDL_free(release.exe);
    delete_install();
}

// Ends the updater at every step. The next start runs a complete version, and the update can be repeated.
static void test_interruptions(const char* own_path)
{
    static const struct
    {
        const char* step;
        const char* start; // What a person can start afterwards.
        const char* version;
    } stops[] = {{"verified", "capture_viewer.exe", "0.1.0"}, {"written", "capture_viewer.exe", "0.1.0"},
                 {"recorded", "capture_viewer.exe", "0.1.0"}, {"swapping", "capture_viewer.previous.exe", "0.1.0"},
                 {"swapped", "capture_viewer.exe", "0.2.0"}};
    static TestRelease release;
    for (int stop_index = 0; stop_index < (int)SDL_arraysize(stops); ++stop_index)
    {
        char command_line[PATH_CAPACITY * 3];
        char expected_runs[32];
        char error[INSTALL_ERROR_CAPACITY];
        const ReleaseVersion version = {0, 2, 0};
        STARTUPINFOA startup;
        PROCESS_INFORMATION process;
        SDL_zero(startup);
        startup.cb = sizeof(startup);
        new_install();
        (void)SDL_snprintf(command_line, sizeof(command_line), "\"%s\" \"%s\" stop %s \"%s\"", own_path, install_file("capture_viewer.exe"),
                           stops[stop_index].step, folder);
        EXPECT_TRUE(CreateProcessA(NULL, command_line, NULL, NULL, FALSE, 0, NULL, NULL, &startup, &process));
        CloseHandle(process.hThread);
        EXPECT_TRUE(finish_program(process.hProcess) == STOPPED_EXIT_CODE);
        EXPECT_TRUE(run_program(stops[stop_index].start, "") == 0 && version_is("capture_viewer.exe", stops[stop_index].version));
        (void)SDL_snprintf(expected_runs, sizeof(expected_runs), "%s;", stops[stop_index].version);
        EXPECT_TRUE(text_is("runs", expected_runs) && !exists("capture_viewer.new"));
        install_set_exe_for_tests(install_file("capture_viewer.exe"));
        make_release(&release, "0.2.0", "ok", &main_key);
        EXPECT_TRUE(update_to(&release, version, error, sizeof(error)) && version_is("capture_viewer.exe", "0.2.0"));
        SDL_free(release.exe);
        delete_install();
    }
}

int main(int argc, char* argv[])
{
    if (argc != 2 && argc != 5)
    {
        fprintf(stderr, "Usage: install_tests <install_test_app.exe>\n");
        return 2;
    }
    app_exe = (char*)SDL_LoadFile(argv[1], &app_length);
    make_key(&main_key);
    make_key(&spare_key);
    make_key(&unknown_key);
    if (argc == 5)
    {
        static TestRelease release;
        char error[INSTALL_ERROR_CAPACITY];
        const ReleaseVersion version = {0, 2, 0};
        app_length -= TEST_RECORD_SIZE; // The app of the install has one.
        SDL_strlcpy(folder, argv[4], sizeof(folder));
        install_set_exe_for_tests(install_file("capture_viewer.exe"));
        make_release(&release, "0.2.0", "ok", &main_key);
        release.stop_step = argv[3];
        return update_to(&release, version, error, sizeof(error)) ? 0 : 1;
    }
    test_signature();
    test_update();
    test_trial();
    test_refusals();
    test_interruptions(argv[0]);
    SDL_free(app_exe);
    if (failure_count > 0)
    {
        fprintf(stderr, "%d expectation(s) failed\n", failure_count);
        return 1;
    }
    printf("All install tests passed\n");
    return 0;
}
