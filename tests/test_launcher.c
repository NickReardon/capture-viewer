// Runs the real launcher on installs that are broken on purpose, with launcher_test_app.exe as the app
// (issue #89). Usage: launcher_tests <launcher.exe> <launcher_test_app.exe>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#define PATH_CAPACITY 1024
#define RUN_TIMEOUT_MS 60000

static const char* launcher_source;
static const char* app_source;
static char root[PATH_CAPACITY];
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

static void make_path(char* out_path, const char* name)
{
    (void)snprintf(out_path, PATH_CAPACITY, "%s\\%s", root, name);
}

static bool exists(const char* name)
{
    char path[PATH_CAPACITY];
    make_path(path, name);
    return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
}

static void write_text(const char* name, const char* text)
{
    char path[PATH_CAPACITY];
    make_path(path, name);
    FILE* file = fopen(path, "wb");
    EXPECT_TRUE(file != NULL);
    if (file != NULL)
    {
        (void)fwrite(text, 1, strlen(text), file);
        (void)fclose(file);
    }
}

static bool text_is(const char* name, const char* expected)
{
    char path[PATH_CAPACITY];
    char text[256] = "";
    make_path(path, name);
    FILE* file = fopen(path, "rb");
    if (file != NULL)
    {
        text[fread(text, 1, sizeof(text) - 1, file)] = '\0';
        (void)fclose(file);
    }
    if (strcmp(text, expected) != 0)
    {
        fprintf(stderr, "%s is '%s', expected '%s'\n", name, text, expected);
        return false;
    }
    return true;
}

static void delete_folder(const char* path)
{
    char pattern[PATH_CAPACITY];
    (void)snprintf(pattern, sizeof(pattern), "%s\\*", path);
    WIN32_FIND_DATAA found;
    const HANDLE search = FindFirstFileA(pattern, &found);
    if (search == INVALID_HANDLE_VALUE)
    {
        return;
    }
    do
    {
        char child[PATH_CAPACITY + MAX_PATH];
        (void)snprintf(child, sizeof(child), "%s\\%s", path, found.cFileName);
        if (strcmp(found.cFileName, ".") == 0 || strcmp(found.cFileName, "..") == 0)
        {
            continue;
        }
        if ((found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
        {
            delete_folder(child);
        }
        else
        {
            (void)DeleteFileA(child);
        }
    } while (FindNextFileA(search, &found));
    FindClose(search);
    (void)RemoveDirectoryA(path);
}

// A version of the app: its id shows in "runs", trial is its version while it is on trial or NULL.
static void add_version(const char* folder, const char* id, const char* behavior, const char* trial)
{
    char path[PATH_CAPACITY];
    char name[128];
    make_path(path, folder);
    EXPECT_TRUE(CreateDirectoryA(path, NULL));
    (void)snprintf(name, sizeof(name), "%s\\capture_viewer.exe", folder);
    make_path(path, name);
    EXPECT_TRUE(CopyFileA(app_source, path, TRUE));
    (void)snprintf(name, sizeof(name), "%s\\id", folder);
    write_text(name, id);
    (void)snprintf(name, sizeof(name), "%s\\behavior", folder);
    write_text(name, behavior);
    if (trial != NULL)
    {
        (void)snprintf(name, sizeof(name), "%s\\trial", folder);
        write_text(name, trial);
    }
}

// An empty install with only the launcher. The space and the accent stand in for a user's folder name.
static void new_install(void)
{
    char temporary[MAX_PATH];
    static int install_index = 0;
    (void)GetTempPathA(sizeof(temporary), temporary);
    (void)snprintf(root, sizeof(root), "%scapture viewer t\xe9st %lu-%d", temporary, GetCurrentProcessId(), install_index++);
    EXPECT_TRUE(CreateDirectoryA(root, NULL));
    char path[PATH_CAPACITY];
    make_path(path, "capture_viewer.exe");
    EXPECT_TRUE(CopyFileA(launcher_source, path, TRUE));
}

static void delete_file(const char* name)
{
    char path[PATH_CAPACITY];
    make_path(path, name);
    EXPECT_TRUE(DeleteFileA(path));
}

// Streams go to files, so a failing launcher writes its message there instead of showing a message box.
static HANDLE start_launcher(const char* arguments, bool redirect)
{
    char command_line[PATH_CAPACITY + 256];
    char path[PATH_CAPACITY];
    SECURITY_ATTRIBUTES inheritable = {sizeof(inheritable), NULL, TRUE};
    STARTUPINFOA startup;
    PROCESS_INFORMATION process;
    memset(&startup, 0, sizeof(startup));
    memset(&process, 0, sizeof(process));
    startup.cb = sizeof(startup);
    (void)snprintf(command_line, sizeof(command_line), "\"%s\\capture_viewer.exe\"%s", root, arguments);
    if (redirect)
    {
        const DWORD sharing = FILE_SHARE_READ | FILE_SHARE_WRITE;
        startup.dwFlags = STARTF_USESTDHANDLES;
        make_path(path, "stdin");
        startup.hStdInput = CreateFileA(path, GENERIC_READ, sharing, &inheritable, OPEN_ALWAYS, 0, NULL);
        make_path(path, "stdout");
        startup.hStdOutput = CreateFileA(path, GENERIC_WRITE, sharing, &inheritable, CREATE_ALWAYS, 0, NULL);
        make_path(path, "stderr");
        startup.hStdError = CreateFileA(path, GENERIC_WRITE, sharing, &inheritable, CREATE_ALWAYS, 0, NULL);
    }
    EXPECT_TRUE(CreateProcessA(NULL, command_line, NULL, NULL, redirect, 0, NULL, NULL, &startup, &process));
    if (redirect)
    {
        CloseHandle(startup.hStdInput);
        CloseHandle(startup.hStdOutput);
        CloseHandle(startup.hStdError);
    }
    if (process.hThread != NULL)
    {
        CloseHandle(process.hThread);
    }
    return process.hProcess;
}

static DWORD wait_for_launcher(HANDLE process)
{
    DWORD exit_code = 0xDEADu;
    if (WaitForSingleObject(process, RUN_TIMEOUT_MS) != WAIT_OBJECT_0)
    {
        fprintf(stderr, "The launcher did not end\n");
        (void)TerminateProcess(process, 0xDEADu);
    }
    (void)GetExitCodeProcess(process, &exit_code);
    CloseHandle(process);
    return exit_code;
}

static DWORD run_launcher(const char* arguments)
{
    return wait_for_launcher(start_launcher(arguments, true));
}

static void test_passthrough(void)
{
    new_install();
    add_version("current", "1", "exit 7", NULL);
    EXPECT_TRUE(run_launcher("") == 7);
    write_text("current\\behavior", "echo");
    write_text("stdin", "typed");
    EXPECT_TRUE(run_launcher("  --mode \"a b\\\\\" --x \"\"") == 0);
    EXPECT_TRUE(text_is("stdout", "--mode \"a b\\\\\" --x \"\"|typed") && text_is("stderr", "error"));
    EXPECT_TRUE(text_is("runs", "11"));
    delete_folder(root);
}

static BOOL WINAPI ignore_control(DWORD control_type)
{
    return control_type == CTRL_C_EVENT;
}

// The app raises Ctrl+C for the whole console. It must see it itself, and the launcher must live on to pass the
// exit code back.
static void test_ctrl_c(void)
{
    (void)SetConsoleCtrlHandler(NULL, FALSE);
    (void)SetConsoleCtrlHandler(ignore_control, TRUE);
    new_install();
    add_version("current", "1", "ctrl-c", NULL);
    const DWORD exit_code = run_launcher("");
    if (exit_code != 42)
    {
        fprintf(stderr, "Ctrl+C run ended with %lu, 40: no console, 41: no event, 43: not seen by the app\n", exit_code);
        ++failure_count;
    }
    delete_folder(root);
}

// Runs test_ctrl_c in a copy of this program with a hidden console of its own. In a shared one the Ctrl+C would
// also end whatever started the tests, such as ctest.
static void run_ctrl_c_test(const char* own_path)
{
    char command_line[PATH_CAPACITY * 3];
    STARTUPINFOA startup;
    PROCESS_INFORMATION process;
    memset(&startup, 0, sizeof(startup));
    memset(&process, 0, sizeof(process));
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    (void)snprintf(command_line, sizeof(command_line), "\"%s\" \"%s\" \"%s\" ctrl-c", own_path, launcher_source, app_source);
    EXPECT_TRUE(CreateProcessA(NULL, command_line, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &startup, &process));
    if (process.hProcess != NULL)
    {
        CloseHandle(process.hThread);
        EXPECT_TRUE(wait_for_launcher(process.hProcess) == 0);
    }
}

static void test_repair(void)
{
    // Stopped between the two renames: the complete new version goes in.
    new_install();
    add_version("previous-1", "1", "exit 0", NULL);
    add_version("staged", "2", "exit 0", "0.2.0");
    write_text("staged\\complete", "");
    EXPECT_TRUE(run_launcher("") == 0 && text_is("runs", "2"));
    EXPECT_TRUE(!exists("staged") && exists("previous-1") && exists("current\\trial"));
    delete_folder(root);

    // Only half of the new version was written: the old one goes back.
    new_install();
    add_version("previous-1", "1", "exit 0", NULL);
    add_version("staged", "2", "exit 0", "0.2.0");
    EXPECT_TRUE(run_launcher("") == 0 && text_is("runs", "1"));
    EXPECT_TRUE(exists("staged") && !exists("previous-1"));
    delete_folder(root);

    // Broken on purpose: the exe is gone but its folder is not. The newest version that still has one is used,
    // compared as numbers.
    new_install();
    add_version("current", "9", "exit 0", NULL);
    add_version("previous-2", "2", "exit 0", NULL);
    add_version("previous-10", "3", "exit 0", NULL);
    add_version("previous-11", "4", "exit 0", NULL);
    delete_file("current\\capture_viewer.exe");
    delete_file("previous-11\\capture_viewer.exe");
    EXPECT_TRUE(run_launcher("") == 0 && text_is("runs", "3"));
    EXPECT_TRUE(exists("broken-1\\id") && exists("previous-2") && !exists("previous-10"));
    delete_folder(root);

    // Nothing left to run.
    new_install();
    EXPECT_TRUE(run_launcher("") == 1 && !exists("runs"));
    delete_folder(root);
}

static void test_rollback(void)
{
    static const char* const failing[] = {"crash", "exit 1", "exit 3"};
    for (int behavior_index = 0; behavior_index < 3; ++behavior_index)
    {
        new_install();
        add_version("previous-1", "1", "exit 0", NULL);
        add_version("current", "2", failing[behavior_index], "0.2.0");
        EXPECT_TRUE(run_launcher("") != 0);
        EXPECT_TRUE(text_is("runs", "2") && !exists("bad_version"));
        // The second failure puts the earlier version back and starts it at once.
        EXPECT_TRUE(run_launcher("") == 0);
        EXPECT_TRUE(text_is("runs", "221") && text_is("bad_version", "0.2.0") && text_is("current\\id", "1"));
        EXPECT_TRUE(run_launcher("") == 0 && text_is("runs", "2211"));
        delete_folder(root);
    }

    // An exe Windows cannot start counts as a failed start.
    new_install();
    add_version("previous-1", "1", "exit 0", NULL);
    add_version("current", "2", "exit 0", "0.2.0");
    write_text("current\\capture_viewer.exe", "not a program");
    EXPECT_TRUE(run_launcher("") == 1 && !exists("runs"));
    EXPECT_TRUE(run_launcher("") == 0 && text_is("runs", "1") && text_is("bad_version", "0.2.0"));
    delete_folder(root);

    // Closed early, bad arguments, and a slow test run are not failed starts.
    static const char* const harmless[][2] = {{"exit 0", ""}, {"exit 2", " --nonsense"}, {"exit 3", " --run-seconds 1"}};
    for (int behavior_index = 0; behavior_index < 3; ++behavior_index)
    {
        new_install();
        add_version("previous-1", "1", "exit 0", NULL);
        add_version("current", "2", harmless[behavior_index][0], "0.2.0");
        for (int run_index = 0; run_index < 4; ++run_index)
        {
            (void)run_launcher(harmless[behavior_index][1]);
        }
        EXPECT_TRUE(text_is("runs", "2222") && !exists("bad_version") && !exists("current\\trial_failures"));
        delete_folder(root);
    }

    // A version that has started OK before is not rolled back, whatever happens later.
    new_install();
    add_version("previous-1", "1", "exit 0", NULL);
    add_version("current", "2", "crash", NULL);
    for (int run_index = 0; run_index < 3; ++run_index)
    {
        EXPECT_TRUE(run_launcher("") != 0);
    }
    EXPECT_TRUE(text_is("runs", "222") && !exists("bad_version"));
    delete_folder(root);

    // Nothing to go back to: it keeps trying the version it has.
    new_install();
    add_version("current", "2", "exit 1", "0.2.0");
    for (int run_index = 0; run_index < 3; ++run_index)
    {
        EXPECT_TRUE(run_launcher("") == 1);
    }
    EXPECT_TRUE(text_is("runs", "222") && !exists("bad_version"));
    delete_folder(root);
}

#define SIMULTANEOUS_COUNT 6

static void run_simultaneously(DWORD* out_exit_codes)
{
    HANDLE processes[SIMULTANEOUS_COUNT];
    for (int process_index = 0; process_index < SIMULTANEOUS_COUNT; ++process_index)
    {
        processes[process_index] = start_launcher("", true);
    }
    for (int process_index = 0; process_index < SIMULTANEOUS_COUNT; ++process_index)
    {
        out_exit_codes[process_index] = wait_for_launcher(processes[process_index]);
    }
}

static void test_simultaneous_starts(void)
{
    DWORD exit_codes[SIMULTANEOUS_COUNT];
    for (int round = 0; round < 5; ++round)
    {
        // A repair: every window gets the new version.
        new_install();
        add_version("previous-1", "1", "exit 0", NULL);
        add_version("staged", "2", "exit 0", "0.2.0");
        write_text("staged\\complete", "");
        run_simultaneously(exit_codes);
        for (int process_index = 0; process_index < SIMULTANEOUS_COUNT; ++process_index)
        {
            EXPECT_TRUE(exit_codes[process_index] == 0);
        }
        EXPECT_TRUE(text_is("runs", "222222"));
        delete_folder(root);

        // A rollback: one version is left in place, and it is the working one.
        new_install();
        add_version("previous-1", "1", "exit 0", NULL);
        add_version("current", "2", "exit 1", "0.2.0");
        run_simultaneously(exit_codes);
        EXPECT_TRUE(text_is("current\\id", "1") && text_is("bad_version", "0.2.0"));
        EXPECT_TRUE(exists("broken-1") && !exists("broken-2") && !exists("previous-1"));
        EXPECT_TRUE(run_launcher("") == 0);
        delete_folder(root);
    }
}

int main(int argc, char* argv[])
{
    const bool is_ctrl_c_copy = argc == 4 && strcmp(argv[3], "ctrl-c") == 0;
    if (argc != 3 && !is_ctrl_c_copy)
    {
        fprintf(stderr, "Usage: launcher_tests <launcher.exe> <launcher_test_app.exe>\n");
        return 2;
    }
    launcher_source = argv[1];
    app_source = argv[2];
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    if (is_ctrl_c_copy)
    {
        test_ctrl_c();
        return failure_count > 0 ? 1 : 0;
    }
    test_passthrough();
    run_ctrl_c_test(argv[0]);
    test_repair();
    test_rollback();
    test_simultaneous_starts();
    if (failure_count > 0)
    {
        fprintf(stderr, "%d expectation(s) failed\n", failure_count);
        return 1;
    }
    printf("All launcher tests passed\n");
    return 0;
}
