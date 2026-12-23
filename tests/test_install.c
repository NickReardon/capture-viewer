// Installs updates into throwaway installs, with a release made up in memory and keys made for the run (issue #82).
// Usage: install_tests <launcher.exe> <launcher_test_app.exe>
// With a further "stop <step> <count>" and a root folder it installs there and ends itself at that step.
#include "install.h"
#include "install_layout.h"

#include <SDL3/SDL.h>

#include <bcrypt.h>

#include <stdio.h>
#include <stdlib.h>

#define PACKAGE_NAME "capture-viewer-0.2.0-windows-x64.zip"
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

// Helpers

static DWORD run_program(char* command_line, const char* folder)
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
    EXPECT_TRUE(CreateProcessA(NULL, command_line, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, folder, &startup, &process));
    EXPECT_TRUE(WaitForSingleObject(process.hProcess, RUN_TIMEOUT_MS) == WAIT_OBJECT_0);
    (void)GetExitCodeProcess(process.hProcess, &exit_code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return exit_code;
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

// A new folder under the temporary folder. The space tests quoting.
static void make_temporary_folder(const char* purpose, char* out_path, size_t capacity)
{
    static int folder_index = 0;
    char temporary[MAX_PATH];
    (void)GetTempPathA(sizeof(temporary), temporary);
    (void)SDL_snprintf(out_path, capacity, "%scapture viewer %s %lu-%llu-%d", temporary, purpose, GetCurrentProcessId(), GetTickCount64(),
                       folder_index++);
    EXPECT_TRUE(CreateDirectoryA(out_path, NULL));
}

// The made-up release

typedef struct TestKey
{
    BCRYPT_KEY_HANDLE handle;
    InstallPublicKey public_key;
} TestKey;

typedef struct TestRelease
{
    char* package;
    size_t package_length;
    bool is_missing;                // The download fails, as with a lost connection.
    size_t corrupted_from_the_end; // This byte arrives with one bit changed, 1 = the last. 0 = none.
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
    EXPECT_TRUE(BCryptHash(algorithm, NULL, 0, (PUCHAR)data, (ULONG)length, out_hash, INSTALL_SHA256_SIZE) >= 0);
    BCryptCloseAlgorithmProvider(algorithm, 0);
}

// Appends the signature like tools/update_signing.py. The zip must be unsigned.
static void sign_release(TestRelease* release, const char* version, const TestKey* key)
{
    Uint8 hash[INSTALL_SHA256_SIZE];
    char line[256];
    ULONG length = 0;
    hash_data(release->package, release->package_length, hash);
    for (int byte_index = 0; byte_index < INSTALL_SHA256_SIZE; ++byte_index)
    {
        (void)SDL_snprintf(line + (size_t)byte_index * 2, 3, "%02x", hash[byte_index]);
    }
    SDL_strlcat(line, "  capture-viewer-", sizeof(line));
    SDL_strlcat(line, version, sizeof(line));
    SDL_strlcat(line, "-windows-x64.zip\n", sizeof(line));
    hash_data(line, SDL_strlen(line), hash);
    release->package = (char*)SDL_realloc(release->package, release->package_length + INSTALL_SIGNATURE_SIZE);
    char* end = release->package + release->package_length;
    EXPECT_TRUE(end[-1] == 0 && end[-2] == 0); // No comment yet.
    end[-2] = INSTALL_SIGNATURE_SIZE;
    EXPECT_TRUE(BCryptSignHash(key->handle, NULL, hash, sizeof(hash), (PUCHAR)end, INSTALL_SIGNATURE_SIZE, &length, 0) >= 0);
    release->package_length += length;
}

static void remove_signature(TestRelease* release)
{
    release->package_length -= INSTALL_SIGNATURE_SIZE;
    release->package[release->package_length - 2] = 0;
}

// Version 0.2.0 in a zip like the real one, made by the same tar.exe. With escapes, one path in it leads out of
// the folder it is unpacked into.
static void make_release_with(TestRelease* release, const char* app_name, const char* behavior, bool escapes)
{
    char folder[INSTALL_PATH_CAPACITY];
    char path[INSTALL_PATH_CAPACITY + 64];
    const char* const texts[][2] = {{"id", "2"}, {"behavior", behavior}, {"same.dll", "same"}, {"quirks.json", "{\"new\": 1}"}};
    SDL_zerop(release);
    make_temporary_folder("package", folder, sizeof(folder));
    (void)SDL_snprintf(path, sizeof(path), "%s\\release\\current", folder);
    EXPECT_TRUE(SDL_CreateDirectory(path));
    (void)SDL_snprintf(path, sizeof(path), "%s\\release\\current\\%s", folder, app_name);
    EXPECT_TRUE(CopyFileA(app_source, path, TRUE));
    // The launcher is in the zip too, and an update leaves it out.
    (void)SDL_snprintf(path, sizeof(path), "%s\\release\\capture_viewer.exe", folder);
    EXPECT_TRUE(CopyFileA(launcher_source, path, TRUE));
    for (int file_index = 0; file_index < (int)SDL_arraysize(texts); ++file_index)
    {
        (void)SDL_snprintf(path, sizeof(path), "%s\\release\\current\\%s", folder, texts[file_index][0]);
        EXPECT_TRUE(SDL_SaveFile(path, texts[file_index][1], SDL_strlen(texts[file_index][1])));
    }
    if (escapes)
    {
        (void)SDL_snprintf(path, sizeof(path), "%s\\release\\current\\aa\\bb", folder);
        EXPECT_TRUE(SDL_CreateDirectory(path));
        SDL_strlcat(path, "\\escaped", sizeof(path));
        EXPECT_TRUE(SDL_SaveFile(path, "x", 1));
    }
    char command_line[] = "tar.exe -a -cf release.zip release";
    EXPECT_TRUE(run_program(command_line, folder) == 0);
    (void)SDL_snprintf(path, sizeof(path), "%s\\release.zip", folder);
    release->package = (char*)SDL_LoadFile(path, &release->package_length);
    EXPECT_TRUE(release->package != NULL);
    // The zip has each name twice, uncompressed, with a checksum of the content only. "aa/bb" stands in for "../..".
    for (size_t offset = 0; escapes && offset + 5 <= release->package_length; ++offset)
    {
        if (SDL_memcmp(release->package + offset, "aa/bb", 5) == 0)
        {
            SDL_memcpy(release->package + offset, "../..", 5);
        }
    }
    delete_folder(folder);
    sign_release(release, "0.2.0", &main_key);
}

static void make_release(TestRelease* release, const char* behavior)
{
    make_release_with(release, "capture_viewer.exe", behavior, false);
}

static void free_release(TestRelease* release)
{
    SDL_free(release->package);
}

static bool fetch_test_file(void* user_data, const ReleaseVersion* version, const char* name, size_t capacity, char** out_body,
                            size_t* out_length, char* error, size_t error_size)
{
    TestRelease* release = (TestRelease*)user_data;
    (void)version;
    ++release->fetch_count;
    if (SDL_strcmp(name, PACKAGE_NAME) != 0 || release->package_length >= capacity || release->is_missing)
    {
        SDL_strlcpy(error, "not available", error_size);
        return false;
    }
    *out_body = (char*)SDL_malloc(release->package_length);
    SDL_memcpy(*out_body, release->package, release->package_length);
    if (release->corrupted_from_the_end > 0)
    {
        (*out_body)[release->package_length - release->corrupted_from_the_end] ^= 1;
    }
    *out_length = release->package_length;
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
    char path[INSTALL_PATH_CAPACITY];
    char target[INSTALL_PATH_CAPACITY + 32];
    make_temporary_folder("update", path, sizeof(path));
    set_root(path);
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

static bool is_unchanged(void)
{
    return text_is(L"current", L"id", "1") && text_is(L"current", L"quirks.json", "{\"edited\": 1}") && !install_exists(L"staged", NULL) &&
           install_highest_number(L"previous-", false) == 0;
}

static DWORD run_launcher(void)
{
    char command_line[INSTALL_PATH_CAPACITY + 32];
    (void)SDL_snprintf(command_line, sizeof(command_line), "\"%s\\capture_viewer.exe\"", root);
    return run_program(command_line, NULL);
}

// Tests

static void test_signature(void)
{
    const InstallPublicKey keys[] = {main_key.public_key, spare_key.public_key};
    const ReleaseVersion version = {0, 2, 0};
    static TestRelease release;
    make_release(&release, "exit 0");
    const size_t signed_length = release.package_length;
    char* copy = (char*)SDL_malloc(signed_length);

    // Taking the signature off leaves the zip as it was built.
    size_t length = signed_length;
    SDL_memcpy(copy, release.package, signed_length);
    EXPECT_TRUE(install_verify_package(copy, &length, &version, keys, 2) && length == signed_length - INSTALL_SIGNATURE_SIZE);
    EXPECT_TRUE(copy[length - 2] == 0 && SDL_memcmp(copy, release.package, length - 2) == 0);
    // Without its signature it is refused, and so is every short length.
    EXPECT_TRUE(!install_verify_package(copy, &length, &version, keys, 2));
    for (length = 0; length < 200;)
    {
        const size_t short_length = length;
        SDL_memcpy(copy, release.package, signed_length);
        EXPECT_TRUE(!install_verify_package(copy, &length, &version, keys, 2) && length == short_length);
        ++length;
    }
    // No keys, or only one that did not sign.
    length = signed_length;
    SDL_memcpy(copy, release.package, signed_length);
    EXPECT_TRUE(!install_verify_package(copy, &length, &version, keys, 0));
    SDL_memcpy(copy, release.package, signed_length);
    EXPECT_TRUE(!install_verify_package(copy, &length, &version, &keys[1], 1));
    SDL_memcpy(copy, release.package, signed_length);
    SDL_memset(copy + signed_length - INSTALL_SIGNATURE_SIZE, 0, INSTALL_SIGNATURE_SIZE);
    EXPECT_TRUE(!install_verify_package(copy, &length, &version, keys, 2));
    SDL_free(copy);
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
        remove_signature(&release);
        sign_release(&release, "0.2.0", key_index == 0 ? &main_key : &spare_key);
        EXPECT_TRUE(install_release(&release, error, sizeof(error)));
        EXPECT_TRUE(release.fetch_count == 1 && !install_exists(L"current", L"package.zip"));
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
    EXPECT_TRUE(is_unchanged() && !install_exists(L"..", L"escaped"));
    free_release(release);
    delete_folder(root);
}

static void test_refusals(void)
{
    static TestRelease release;
    make_release(&release, "exit 0");
    remove_signature(&release);
    expect_refused(&release, "signature");

    make_release(&release, "exit 0");
    remove_signature(&release);
    sign_release(&release, "0.2.0", &unknown_key);
    expect_refused(&release, "signature");

    make_release(&release, "exit 0");
    release.is_missing = true;
    expect_refused(&release, "not available");

    // Signed, but changed afterwards: in the signature, the comment's length, the zip's directory and its first file.
    make_release(&release, "exit 0");
    const size_t corrupted[] = {1, INSTALL_SIGNATURE_SIZE + 1, INSTALL_SIGNATURE_SIZE + 2, INSTALL_SIGNATURE_SIZE + 100, release.package_length - 100};
    free_release(&release);
    for (int corrupted_index = 0; corrupted_index < (int)SDL_arraysize(corrupted); ++corrupted_index)
    {
        make_release(&release, "exit 0");
        release.corrupted_from_the_end = corrupted[corrupted_index];
        expect_refused(&release, "signature");
    }

    // Other versions' zips, properly signed.
    static const char* const versions[] = {"0.1.0", "0.0.9", "0.3.0"};
    for (int version_index = 0; version_index < 3; ++version_index)
    {
        make_release(&release, "exit 0");
        remove_signature(&release);
        sign_release(&release, versions[version_index], &main_key);
        expect_refused(&release, "signature");
    }

    // Properly signed, but the zip is not usable: no app in it, a path that leads out of the folder, not a zip.
    make_release_with(&release, "other.exe", "exit 0", false);
    expect_refused(&release, "unpacked");

    make_release_with(&release, "capture_viewer.exe", "exit 0", true);
    expect_refused(&release, "unpacked");

    make_release(&release, "exit 0");
    remove_signature(&release);
    SDL_memset(release.package, 'x', release.package_length - 2);
    sign_release(&release, "0.2.0", &main_key);
    expect_refused(&release, "unpacked");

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
    } stops[] = {{"created", 1, "1"}, {"verified", 1, "1"}, {"downloaded", 1, "1"}, {"unpacked", 1, "1"},
                 {"complete", 1, "1"}, {"swapping", 1, "2"}, {"swapped", 1, "2"}};
    static TestRelease release;
    for (int stop_index = 0; stop_index < (int)SDL_arraysize(stops); ++stop_index)
    {
        char command_line[INSTALL_PATH_CAPACITY * 4];
        char error[INSTALL_ERROR_CAPACITY];
        new_install();
        (void)SDL_snprintf(command_line, sizeof(command_line), "\"%s\" \"%s\" \"%s\" stop %s %d \"%s\"", own_path, launcher_source, app_source,
                           stops[stop_index].step, stops[stop_index].count, root);
        EXPECT_TRUE(run_program(command_line, NULL) == STOPPED_EXIT_CODE);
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
