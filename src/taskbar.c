#include "taskbar.h"

#include "log.h"

#include <SDL3/SDL.h>

#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <objbase.h>
#include <shobjidl.h>
#include <wchar.h>

// Tells Windows that a window is not fullscreen, whatever its size. Documented with MarkFullscreenWindow.
#define NON_FULLSCREEN_PROPERTY L"NonRudeHWND"

static ITaskbarList2* taskbar_list;
static bool taskbar_com_initialized;
static bool taskbar_init_failed; // Not tried again, so the log gets one warning.

static HWND taskbar_window_handle(SDL_Window* window)
{
    return (HWND)SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);
}

static bool taskbar_init(void)
{
    if (taskbar_list != NULL)
    {
        return true;
    }
    if (taskbar_init_failed)
    {
        return false;
    }

    ITaskbarList2* list = NULL;
    HRESULT result = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    // RPC_E_CHANGED_MODE: COM already runs on this thread in the other mode, which works too.
    if (FAILED(result) && result != RPC_E_CHANGED_MODE)
    {
        goto failed;
    }
    taskbar_com_initialized = SUCCEEDED(result);
    result = CoCreateInstance(&CLSID_TaskbarList, NULL, CLSCTX_INPROC_SERVER, &IID_ITaskbarList2, (void**)&list);
    if (FAILED(result))
    {
        goto failed;
    }
    result = ITaskbarList2_HrInit(list);
    if (FAILED(result))
    {
        goto failed;
    }
    taskbar_list = list;
    return true;

failed:
    LOG_WARNING(LOG_CHANNEL_RENDER, "No taskbar over fullscreen: ITaskbarList2 failed (0x%08lx)", (unsigned long)result);
    if (list != NULL)
    {
        ITaskbarList2_Release(list);
    }
    if (taskbar_com_initialized)
    {
        CoUninitialize();
        taskbar_com_initialized = false;
    }
    taskbar_init_failed = true;
    return false;
}

bool taskbar_set_mode(SDL_Window* window, TaskbarMode mode)
{
    static const char* const mode_names[] = {"automatic", "shown", "covered"};
    const HWND handle = taskbar_window_handle(window);
    if (handle == NULL || !taskbar_init())
    {
        return false;
    }
    // Windows reads the property only when it next decides, and MarkFullscreenWindow makes it decide now. The mark
    // alone leaves the decision to Windows' own fullscreen detection.
    if (mode == TASKBAR_MODE_SHOWN)
    {
        if (!SetPropW(handle, NON_FULLSCREEN_PROPERTY, (HANDLE)(INT_PTR)1))
        {
            LOG_WARNING(LOG_CHANNEL_RENDER, "SetProp failed: error %lu", GetLastError());
        }
    }
    else
    {
        RemovePropW(handle, NON_FULLSCREEN_PROPERTY);
    }
    const HRESULT result = ITaskbarList2_MarkFullscreenWindow(taskbar_list, handle, mode == TASKBAR_MODE_COVERED);
    if (FAILED(result))
    {
        LOG_WARNING(LOG_CHANNEL_RENDER, "MarkFullscreenWindow failed (0x%08lx)", (unsigned long)result);
        return false;
    }
    LOG_VERBOSE(LOG_CHANNEL_RENDER, "Taskbar over fullscreen: %s", mode_names[mode]);
    return true;
}

// Whether a point is on the part of its monitor that the taskbar takes.
static bool taskbar_is_in_strip(POINT point)
{
    MONITORINFO monitor = {.cbSize = sizeof(monitor)};
    return GetMonitorInfoW(MonitorFromPoint(point, MONITOR_DEFAULTTONEAREST), &monitor) && !PtInRect(&monitor.rcWork, point);
}

bool taskbar_is_mouse_over(SDL_Window* window)
{
    const HWND handle = taskbar_window_handle(window);
    POINT mouse;
    if (handle == NULL || !GetCursorPos(&mouse) ||
        MonitorFromPoint(mouse, MONITOR_DEFAULTTONEAREST) != MonitorFromWindow(handle, MONITOR_DEFAULTTONEAREST))
    {
        return false;
    }
    const HWND target = GetAncestor(WindowFromPoint(mouse), GA_ROOT);
    if (target == NULL)
    {
        return false;
    }
    // Another app's overlay can lie over the taskbar and be the window at the mouse. Where the viewer's own window is
    // there, no taskbar shows.
    if (target != handle && taskbar_is_in_strip(mouse))
    {
        return true;
    }
    wchar_t class_name[64] = L"";
    GetClassNameW(target, class_name, (int)SDL_arraysize(class_name));
    if (wcscmp(class_name, L"Shell_TrayWnd") == 0 || wcscmp(class_name, L"Shell_SecondaryTrayWnd") == 0)
    {
        return true;
    }
    // Window previews open above the taskbar without taking focus. They belong to its process, as do File Explorer
    // windows, which cannot be over a fullscreen window that has focus.
    DWORD target_process = 0;
    DWORD taskbar_process = 0;
    GetWindowThreadProcessId(target, &target_process);
    GetWindowThreadProcessId(FindWindowW(L"Shell_TrayWnd", NULL), &taskbar_process);
    return GetForegroundWindow() == handle && taskbar_process != 0 && target_process == taskbar_process;
}

void taskbar_log_mouse(SDL_Window* window, TaskbarMode mode)
{
    POINT mouse;
    if (!GetCursorPos(&mouse) || !taskbar_is_in_strip(mouse))
    {
        return;
    }
    const HWND handle = taskbar_window_handle(window);
    const HWND target = GetAncestor(WindowFromPoint(mouse), GA_ROOT);
    const HWND foreground = GetForegroundWindow();
    wchar_t target_class[64] = L"none";
    wchar_t foreground_class[64] = L"none";
    GetClassNameW(target, target_class, (int)SDL_arraysize(target_class));
    GetClassNameW(foreground, foreground_class, (int)SDL_arraysize(foreground_class));
    LOG_INFO(LOG_CHANNEL_RENDER,
             "Controls hidden with the mouse on the taskbar's place: at the mouse '%ls'%s, in front '%ls'%s, same display %d, "
             "taskbar mode %d",
             target_class, target == handle ? " (viewer)" : "", foreground_class, foreground == handle ? " (viewer)" : "",
             MonitorFromPoint(mouse, MONITOR_DEFAULTTONEAREST) == MonitorFromWindow(handle, MONITOR_DEFAULTTONEAREST), (int)mode);
}

void taskbar_shutdown(void)
{
    if (taskbar_list != NULL)
    {
        ITaskbarList2_Release(taskbar_list);
        taskbar_list = NULL;
    }
    if (taskbar_com_initialized)
    {
        CoUninitialize();
        taskbar_com_initialized = false;
    }
}
