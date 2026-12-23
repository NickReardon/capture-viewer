// Installs updates into throwaway installs, with a release made up in memory and keys made for the run (issue #82).
// Usage: install_tests <launcher.exe> <launcher_test_app.exe>
// With a further "stop <step> <count>" and a root folder it installs there and ends itself at that step.
#include "install.h"
#include "install_layout.h"

#include <SDL3/SDL.h>

#include <bcrypt.h>

#include <stdio.h>
#include <stdlib.h>

#define FILE_COUNT 5
#define STOPPED_EXIT_CODE 99
#define RUN_TIMEOUT_MS 60000

static const char* launcher_source;
static const char* app_source;
static char root[INSTALL_PATH_CAPACITY];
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

typedef struct TestFile
{
    const char* name;
    char* data;
    size_t length;
} TestFile;

typedef struct TestKey
{
    BCRYPT_KEY_HANDLE handle;
    InstallPublicKey public_key;
} TestKey;

typedef struct TestRelease
{
    TestFile files[FILE_COUNT];
    char manifest[4096];
    Uint8 signature[INSTALL_SIGNATURE_SIZE + 1];
    size_t signature_length;
    const char* missing;   // Answers for this file fail, as with a lost connection.
    const char* corrupted; // This file arrives with one bit changed.
    int fetch_count;
    const char* stop_step; // NULL = run to the end.
    int stop_count;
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
    EXPECT_TRUE(BCryptHash(algorithm, NULL, 0, (PUCHAR)data, (ULONG)length, out_hash, UPDATE_SHA256_SIZE) >= 0);
    BCryptCloseAlgorithmProvider(algorithm, 0);
}

static void sign_release(TestRelease* release, const TestKey* key)
{
    Uint8 hash[UPDATE_SHA256_SIZE];
    ULONG length = 0;
    hash_data(release->manifest, SDL_strlen(release->manifest), hash);
    EXPECT_TRUE(BCryptSignHash(key->handle, NULL, hash, sizeof(hash), release->signature, INSTALL_SIGNATURE_SIZE, &length, 0) >= 0);
    release->signature_length = length;
}

static void write_manifest(TestRelease* release, const char* version)
{
    int used = SDL_snprintf(release->manifest, sizeof(release->manifest), "{\"format\": 1, \"version\": \"%s\", \"files\": [", version);
    for (int file_index = 0; file_index < FILE_COUNT; ++file_index)
    {
        const TestFile* file = &release->files[file_index];
        Uint8 hash[UPDATE_SHA256_SIZE];
        char text[UPDATE_SHA256_SIZE * 2 + 1];
        hash_data(file->data, file->length, hash);
        for (int byte_index = 0; byte_index < UPDATE_SHA256_SIZE; ++byte_index)
        {
            (void)SDL_snprintf(text + (size_t)byte_index * 2, 3, "%02x", hash[byte_index]);
        }
        used += SDL_snprintf(release->manifest + used, sizeof(release->manifest) - (size_t)used,
                             "%s{\"name\": \"%s\", \"size\": %d, \"sha256\": \"%s\"}", file_index > 0 ? ", " : "", file->name,
                             (int)file->length, text);
    }
    (void)SDL_snprintf(release->manifest + used, sizeof(release->manifest) - (size_t)used, "]}");
}

// Version 0.2.0: "same.dll" is unchanged from the installed version, the rest is new.
static void make_release(TestRelease* release, const char* behavior)
{
    SDL_zerop(release);
    release->files[0].name = "capture_viewer.exe";
    release->files[0].data = (char*)SDL_LoadFile(app_source, &release->files[0].length);
    const char* const texts[FILE_COUNT - 1][2] = {{"id", "2"}, {"behavior", behavior}, {"same.dll", "same"}, {"quirks.json", "{\"new\": 1}"}};
    for (int file_index = 1; file_index < FILE_COUNT; ++file_index)
    {
        release->files[file_index].name = texts[file_index - 1][0];
        release->files[file_index].data = SDL_strdup(texts[file_index - 1][1]);
        release->files[file_index].length = SDL_strlen(texts[file_index - 1][1]);
    }
    EXPECT_TRUE(release->files[0].data != NULL);
    // Differs from the installed one. Windows ignores bytes after the end of the program. SDL_LoadFile leaves room
    // for the first of them, its terminator.
    ++release->files[0].length;
    write_manifest(release, "0.2.0");
    sign_release(release, &main_key);
}

static void free_release(TestRelease* release)
{
    for (int file_index = 0; file_index < FILE_COUNT; ++file_index)
    {
        SDL_free(release->files[file_index].data);
    }
}

static bool fetch_test_file(void* user_data, const ReleaseVersion* version, const char* name, size_t capacity, char** out_body,
                            size_t* out_length, char* error, size_t error_size)
{
    TestRelease* release = (TestRelease*)user_data;
    const void* data = NULL;
    size_t length = 0;
    (void)version;
    ++release->fetch_count;
    if (SDL_strcmp(name, "update_manifest.json") == 0)
    {
        data = release->manifest;
        length = SDL_strlen(release->manifest);
    }
    else if (SDL_strcmp(name, "update_manifest.sig") == 0)
    {
        data = release->signature;
        length = release->signature_length;
    }
    for (int file_index = 0; file_index < FILE_COUNT; ++file_index)
    {
        if (SDL_strcmp(name, release->files[file_index].name) == 0)
        {
            data = release->files[file_index].data;
            length = release->files[file_index].length;
        }
    }
    if (data == NULL || length >= capacity || (release->missing != NULL && SDL_strcmp(name, release->missing) == 0))
    {
        SDL_strlcpy(error, "not available", error_size);
        return false;
    }
    *out_body = (char*)SDL_malloc(length + 1);
    SDL_memcpy(*out_body, data, length);
    if (release->corrupted != NULL && SDL_strcmp(name, release->corrupted) == 0)
    {
        (*out_body)[length / 2] ^= 1;
    }
    *out_length = length;
    return true;
}

static void stop_at_step(void* user_data, const char* step)
{
    TestRelease* release = (TestRelease*)user_data;
    if (release->stop_step != NULL && SDL_strcmp(step, release->stop_step) == 0 && --release->stop_count == 0)
    {
        (void)TerminateProcess(GetCurrentProcess(), STOPPED_EXIT_CODE);
    }
}

static bool install_release(TestRelease* release, char* error, size_t error_size)
{
    const InstallPublicKey keys[] = {main_key.public_key, spare_key.public_key};
    const InstallSource source = {fetch_test_file, keys, 2, stop_at_step, release};
    const ReleaseVersion own_version = {0, 1, 0};
    const ReleaseVersion wanted = {0, 2, 0};
    return install_update(&source, &own_version, &wanted, error, error_size);
}

// The install

static void write_text(const wchar_t* folder, const wchar_t* name, const char* text)
{
    EXPECT_TRUE(install_write_text(folder, name, text, false));
}

static bool text_is(const wchar_t* folder, const wchar_t* name, const char* expected)
{
    char text[64];
    install_read_text(folder, name, text, sizeof(text));
    if (SDL_strcmp(text, expected) != 0)
    {
        fprintf(stderr, "%ls is '%s', expected '%s'\n", name, text, expected);
        return false;
    }
    return true;
}

static void set_root(const char* path)
{
    SDL_strlcpy(root, path, sizeof(root));
    (void)MultiByteToWideChar(CP_ACP, 0, root, -1, install_root, INSTALL_PATH_CAPACITY);
}

// Version 0.1.0 as the zip leaves it, with an edited quirks file.
static void new_install(void)
{
    static int install_index = 0;
    char temporary[MAX_PATH];
    char path[INSTALL_PATH_CAPACITY];
    char target[INSTALL_PATH_CAPACITY + 32];
    (void)GetTempPathA(sizeof(temporary), temporary);
    (void)SDL_snprintf(path, sizeof(path), "%scapture viewer update %lu-%llu-%d", temporary, GetCurrentProcessId(), GetTickCount64(),
                       install_index++);
    set_root(path);
    EXPECT_TRUE(CreateDirectoryA(root, NULL));
    (void)SDL_snprintf(target, sizeof(target), "%s\\capture_viewer.exe", root);
    EXPECT_TRUE(CopyFileA(launcher_source, target, TRUE));
    (void)SDL_snprintf(target, sizeof(target), "%s\\current", root);
    EXPECT_TRUE(CreateDirectoryA(target, NULL));
    (void)SDL_snprintf(target, sizeof(target), "%s\\current\\capture_viewer.exe", root);
    EXPECT_TRUE(CopyFileA(app_source, target, TRUE));
    write_text(L"current", L"id", "1");
    write_text(L"current", L"behavior", "exit 0");
    write_text(L"current", L"same.dll", "same");
    write_text(L"current", L"quirks.json", "{\"edited\": 1}");
}

static void delete_folder(const char* path)
{
    int count = 0;
    char** names = SDL_GlobDirectory(path, NULL, 0, &count);
    // Longest first, so a folder comes after what is in it.
    for (int length = INSTALL_PATH_CAPACITY; length > 0; --length)
    {
        for (int name_index = 0; name_index < count; ++name_index)
        {
            if ((int)SDL_strlen(names[name_index]) == length)
            {
                char child[INSTALL_PATH_CAPACITY * 2];
                (void)SDL_snprintf(child, sizeof(child), "%s\\%s", path, names[name_index]);
                (void)SDL_RemovePath(child);
            }
        }
    }
    SDL_free(names);
    (void)SDL_RemovePath(path);
}

static bool is_unchanged(void)
{
    return text_is(L"current", L"id", "1") && text_is(L"current", L"quirks.json", "{\"edited\": 1}") && !install_exists(L"staged", NULL) &&
           install_highest_number(L"previous-", false) == 0;
}

static DWORD run_program(char* command_line)
{
    STARTUPINFOA startup;
    PROCESS_INFORMATION process;
    DWORD exit_code = 0;
    SDL_zero(startup);
    SDL_zero(process);
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES; // With an error stream, a launcher that fails shows no message box.
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    EXPECT_TRUE(CreateProcessA(NULL, command_line, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &startup, &process));
    EXPECT_TRUE(WaitForSingleObject(process.hProcess, RUN_TIMEOUT_MS) == WAIT_OBJECT_0);
    (void)GetExitCodeProcess(process.hProcess, &exit_code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return exit_code;
}

static DWORD run_launcher(void)
{
    char command_line[INSTALL_PATH_CAPACITY + 32];
    (void)SDL_snprintf(command_line, sizeof(command_line), "\"%s\\capture_viewer.exe\"", root);
    return run_program(command_line);
}

// Tests

static void test_signature(void)
{
    const InstallPublicKey keys[] = {main_key.public_key, spare_key.public_key};
    static TestRelease release;
    make_release(&release, "exit 0");
    const size_t length = SDL_strlen(release.manifest);
    EXPECT_TRUE(install_verify_signature(release.manifest, length, release.signature, INSTALL_SIGNATURE_SIZE, keys, 2));
    EXPECT_TRUE(!install_verify_signature(release.manifest, length - 1, release.signature, INSTALL_SIGNATURE_SIZE, keys, 2));
    EXPECT_TRUE(!install_verify_signature(release.manifest, length, release.signature, INSTALL_SIGNATURE_SIZE - 1, keys, 2));
    EXPECT_TRUE(!install_verify_signature(release.manifest, length, release.signature, 0, keys, 2));
    EXPECT_TRUE(!install_verify_signature(release.manifest, length, release.signature, INSTALL_SIGNATURE_SIZE, keys, 0));
    EXPECT_TRUE(!install_verify_signature(release.manifest, length, release.signature, INSTALL_SIGNATURE_SIZE, &keys[1], 1));
    SDL_zeroa(release.signature);
    EXPECT_TRUE(!install_verify_signature(release.manifest, length, release.signature, INSTALL_SIGNATURE_SIZE, keys, 2));
    free_release(&release);
}

static void test_install(void)
{
    static TestRelease release;
    char error[INSTALL_ERROR_CAPACITY];
    for (int key_index = 0; key_index < 2; ++key_index)
    {
        new_install();
        make_release(&release, "exit 0");
        sign_release(&release, key_index == 0 ? &main_key : &spare_key);
        EXPECT_TRUE(install_release(&release, error, sizeof(error)));
        EXPECT_TRUE(release.fetch_count == 2 + FILE_COUNT - 2); // Two files are unchanged and copied.
        EXPECT_TRUE(text_is(L"current", L"id", "2") && text_is(L"current", L"same.dll", "same"));
        EXPECT_TRUE(text_is(L"current", L"quirks.json", "{\"new\": 1}") && text_is(L"current", L"quirks_previous.json", "{\"edited\": 1}"));
        EXPECT_TRUE(text_is(L"current", L"trial", "0.2.0") && text_is(L"previous-1", L"id", "1") && !install_exists(L"staged", NULL));
        EXPECT_TRUE(run_launcher() == 0 && text_is(NULL, L"runs", "2"));
        // Another window of the old version asks for the same update.
        EXPECT_TRUE(install_release(&release, error, sizeof(error)) && install_highest_number(L"previous-", false) == 1);
        free_release(&release);
        delete_folder(root);
    }

    // Broken on purpose: the new version crashes at start, so the launcher goes back.
    new_install();
    make_release(&release, "exit 1");
    EXPECT_TRUE(install_release(&release, error, sizeof(error)));
    EXPECT_TRUE(run_launcher() == 1 && run_launcher() == 0);
    EXPECT_TRUE(text_is(NULL, L"runs", "221") && text_is(NULL, L"bad_version", "0.2.0"));
    free_release(&release);
    delete_folder(root);
}

static void expect_refused(TestRelease* release, const char* part_of_error)
{
    char error[INSTALL_ERROR_CAPACITY];
    new_install();
    EXPECT_TRUE(!install_release(release, error, sizeof(error)));
    if (SDL_strstr(error, part_of_error) == NULL)
    {
        fprintf(stderr, "The error is '%s', expected '%s' in it\n", error, part_of_error);
        ++failure_count;
    }
    EXPECT_TRUE(is_unchanged());
    free_release(release);
    delete_folder(root);
}

static void test_refusals(void)
{
    static TestRelease release;
    make_release(&release, "exit 0");
    sign_release(&release, &unknown_key);
    expect_refused(&release, "signature");

    make_release(&release, "exit 0");
    release.missing = "update_manifest.sig";
    expect_refused(&release, "not available");

    // Signed, but changed afterwards.
    make_release(&release, "exit 0");
    release.corrupted = "update_manifest.json";
    expect_refused(&release, "signature");

    make_release(&release, "exit 0");
    release.corrupted = "capture_viewer.exe";
    expect_refused(&release, "damaged or changed");

    make_release(&release, "exit 0");
    release.missing = "quirks.json";
    expect_refused(&release, "not available");

    // Older or other versions, properly signed.
    static const char* const versions[] = {"0.1.0", "0.0.9", "0.3.0"};
    for (int version_index = 0; version_index < 3; ++version_index)
    {
        make_release(&release, "exit 0");
        write_manifest(&release, versions[version_index]);
        sign_release(&release, &main_key);
        expect_refused(&release, "another version");
    }

    make_release(&release, "exit 0");
    release.files[1].name = "..\\id";
    write_manifest(&release, "0.2.0");
    sign_release(&release, &main_key);
    expect_refused(&release, "file list");

    make_release(&release, "exit 0");
    release.files[0].name = "other.exe";
    write_manifest(&release, "0.2.0");
    sign_release(&release, &main_key);
    expect_refused(&release, "no app");

    // Another program holds an app file open without sharing it. Closing it lets the same update through.
    char error[INSTALL_ERROR_CAPACITY];
    wchar_t path[INSTALL_PATH_CAPACITY];
    new_install();
    make_release(&release, "exit 0");
    install_path(path, L"current", L"id");
    const HANDLE held = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    EXPECT_TRUE(!install_release(&release, error, sizeof(error)));
    EXPECT_TRUE(is_unchanged());
    CloseHandle(held);
    EXPECT_TRUE(install_release(&release, error, sizeof(error)) && text_is(L"current", L"id", "2"));
    free_release(&release);
    delete_folder(root);
}

// Ends the updater at every step. The next start runs a complete old or new version, and the update can be repeated.
static void test_interruptions(const char* own_path)
{
    static const struct
    {
        const char* step;
        int count;
        const char* expected_id;
    } stops[] = {{"created", 1, "1"}, {"verified", 1, "1"}, {"file", 1, "1"},     {"file", FILE_COUNT, "1"},
                 {"complete", 1, "1"}, {"swapping", 1, "2"}, {"swapped", 1, "2"}};
    static TestRelease release;
    for (int stop_index = 0; stop_index < (int)SDL_arraysize(stops); ++stop_index)
    {
        char command_line[INSTALL_PATH_CAPACITY * 4];
        char error[INSTALL_ERROR_CAPACITY];
        new_install();
        (void)SDL_snprintf(command_line, sizeof(command_line), "\"%s\" \"%s\" \"%s\" stop %s %d \"%s\"", own_path, launcher_source, app_source,
                           stops[stop_index].step, stops[stop_index].count, root);
        EXPECT_TRUE(run_program(command_line) == STOPPED_EXIT_CODE);
        EXPECT_TRUE(run_launcher() == 0 && text_is(NULL, L"runs", stops[stop_index].expected_id));
        make_release(&release, "exit 0");
        EXPECT_TRUE(install_release(&release, error, sizeof(error)) && text_is(L"current", L"id", "2"));
        free_release(&release);
        delete_folder(root);
    }
}

int main(int argc, char* argv[])
{
    if (argc != 3 && argc != 7)
    {
        fprintf(stderr, "Usage: install_tests <launcher.exe> <launcher_test_app.exe>\n");
        return 2;
    }
    launcher_source = argv[1];
    app_source = argv[2];
    make_key(&main_key);
    make_key(&spare_key);
    make_key(&unknown_key);
    if (argc == 7)
    {
        static TestRelease release;
        char error[INSTALL_ERROR_CAPACITY];
        make_release(&release, "exit 0");
        release.stop_step = argv[4];
        release.stop_count = SDL_atoi(argv[5]);
        set_root(argv[6]);
        return install_release(&release, error, sizeof(error)) ? 0 : 1;
    }
    test_signature();
    test_install();
    test_refusals();
    test_interruptions(argv[0]);
    if (failure_count > 0)
    {
        fprintf(stderr, "%d expectation(s) failed\n", failure_count);
        return 1;
    }
    printf("All install tests passed\n");
    return 0;
}
