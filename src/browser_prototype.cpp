#include "browser_prototype.h"

// Before log.h, so nothing they include ends up inside its extern "C".
#include <SDL3/SDL.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>

extern "C" {
#include "log.h"
}

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <objbase.h> // Before WebView2.h, which needs its interface macro.

#include <WebView2.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl.h>

#include <atomic>
#include <cstdlib>
#include <string>
#include <thread>

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

// Present statistics
//
// The viewer's own latency number ends when Present returns, so it cannot see what the compositor adds. SDL does not
// expose its swapchain, so this patches Present in the vtable every DXGI swapchain in the process shares, and asks
// DXGI when each frame reached the display and whether it was composed. Main thread only, like SDL's presents.

namespace
{

using PresentFunction = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
PresentFunction original_present;

struct PresentStatistics
{
    Uint64 present_count;
    Uint64 displayed_count;
    double display_latency_sum_ms; // From the Present call to the vblank that showed the frame.
    double display_latency_max_ms;
    Uint64 mode_counts[4]; // DXGI_FRAME_PRESENTATION_MODE: composed, overlay, none (not composed), failure.
    Uint64 statistics_failures;
    HRESULT last_failure;
};

PresentStatistics present_statistics;
constexpr UINT PRESENT_HISTORY = 256;
LONGLONG present_ticks[PRESENT_HISTORY];
UINT present_ids[PRESENT_HISTORY];
UINT last_displayed_id;
double ticks_per_ms;

LONGLONG ticks_now()
{
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    return counter.QuadPart;
}

HRESULT STDMETHODCALLTYPE measured_present(IDXGISwapChain* swapchain, UINT sync_interval, UINT flags)
{
    const LONGLONG started = ticks_now();
    const HRESULT result = original_present(swapchain, sync_interval, flags);
    UINT id = 0;
    if (FAILED(result) || FAILED(swapchain->GetLastPresentCount(&id)))
    {
        return result;
    }
    present_ticks[id % PRESENT_HISTORY] = started;
    present_ids[id % PRESENT_HISTORY] = id;
    ++present_statistics.present_count;

    DXGI_FRAME_STATISTICS statistics = {};
    const HRESULT statistics_result = swapchain->GetFrameStatistics(&statistics);
    if (FAILED(statistics_result))
    {
        ++present_statistics.statistics_failures;
        present_statistics.last_failure = statistics_result;
    }
    else if (statistics.PresentCount != last_displayed_id)
    {
        last_displayed_id = statistics.PresentCount;
        const UINT slot = statistics.PresentCount % PRESENT_HISTORY;
        const double latency_ms = (double)(statistics.SyncQPCTime.QuadPart - present_ticks[slot]) / ticks_per_ms;
        if (present_ids[slot] == statistics.PresentCount && latency_ms > 0.0 && latency_ms < 1000.0)
        {
            ++present_statistics.displayed_count;
            present_statistics.display_latency_sum_ms += latency_ms;
            present_statistics.display_latency_max_ms = SDL_max(present_statistics.display_latency_max_ms, latency_ms);
        }
    }

    ComPtr<IDXGISwapChainMedia> media;
    DXGI_FRAME_STATISTICS_MEDIA media_statistics = {};
    if (SUCCEEDED(swapchain->QueryInterface(IID_PPV_ARGS(&media))) &&
        SUCCEEDED(media->GetFrameStatisticsMedia(&media_statistics)) && media_statistics.CompositionMode < 4)
    {
        ++present_statistics.mode_counts[media_statistics.CompositionMode];
    }
    return result;
}

bool hook_present()
{
    // A throwaway D3D12 swapchain, only to find the vtable. D3D12 like SDL's, in case the classes differ.
    ComPtr<IDXGIFactory4> factory;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<IDXGISwapChain1> swapchain;
    D3D12_COMMAND_QUEUE_DESC queue_description = {};
    DXGI_SWAP_CHAIN_DESC1 description = {};
    description.Width = 8;
    description.Height = 8;
    description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    description.SampleDesc.Count = 1;
    description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    description.BufferCount = 2;
    description.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    const HWND window = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 8, 8, nullptr, nullptr, nullptr, nullptr);
    HRESULT result = window != nullptr ? S_OK : E_FAIL;
    if (SUCCEEDED(result)) { result = CreateDXGIFactory1(IID_PPV_ARGS(&factory)); }
    if (SUCCEEDED(result)) { result = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)); }
    if (SUCCEEDED(result)) { result = device->CreateCommandQueue(&queue_description, IID_PPV_ARGS(&queue)); }
    if (SUCCEEDED(result))
    {
        result = factory->CreateSwapChainForHwnd(queue.Get(), window, &description, nullptr, nullptr, &swapchain);
    }
    if (SUCCEEDED(result))
    {
        void** vtable = *reinterpret_cast<void***>(swapchain.Get());
        constexpr int PRESENT_SLOT = 8; // IUnknown 3, IDXGIObject 4, IDXGIDeviceSubObject 1.
        DWORD protection = 0;
        if (VirtualProtect(&vtable[PRESENT_SLOT], sizeof(void*), PAGE_READWRITE, &protection))
        {
            original_present = reinterpret_cast<PresentFunction>(vtable[PRESENT_SLOT]);
            vtable[PRESENT_SLOT] = reinterpret_cast<void*>(&measured_present);
            VirtualProtect(&vtable[PRESENT_SLOT], sizeof(void*), protection, &protection);
        }
    }
    swapchain.Reset();
    if (window != nullptr)
    {
        DestroyWindow(window);
    }
    if (original_present == nullptr)
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Browser prototype: Present not hooked (0x%08lx)", (unsigned long)result);
    }
    return original_present != nullptr;
}

// Browser window
//
// On its own thread. Dragging or resizing a window runs a modal message loop, which on the main thread would stop the
// video until the mouse button is released.

constexpr UINT MESSAGE_APPLY = WM_APP + 1;
constexpr UINT MESSAGE_CENTER = WM_APP + 2;
constexpr UINT MESSAGE_QUIT = WM_APP + 3;

// The center stays one flat color with no red, so the script can check the opacity from screen pixels.
constexpr wchar_t test_page_format[] = LR"(<!doctype html><title>Prototype page</title>
<style>body{margin:0;background:rgb(0,200,0);overflow:hidden;font:20px sans-serif}
#bar{position:absolute;bottom:0;width:120px;height:80px;background:#fff}</style>
<p>Capture Viewer browser prototype</p><div id=bar></div><script>
const post = text => chrome.webview.postMessage(text);
addEventListener('keydown', () => post('key'));
addEventListener('mousedown', () => post('click'));
const animated = ANIMATED;
let frames = 0;
function step(time) {
  bar.style.transform = `translateX(${(time / 4) % innerWidth}px)`;
  frames++;
  requestAnimationFrame(step);
}
if (animated) { requestAnimationFrame(step); setInterval(() => { post('fps ' + frames); frames = 0; }, 1000); }
</script>)";

HWND viewer_window;
std::thread browser_thread;
std::atomic<HWND> browser_window;
std::atomic<bool> wants_visible;
std::atomic<bool> wants_pinned;
std::atomic<bool> wants_animation;
std::atomic<int> opacity_percent{100};
std::atomic<int> page_key_count;
std::atomic<int> page_click_count;
std::atomic<int> page_frame_rate;
std::atomic<bool> page_is_ready;
bool keeps_minimize_hint; // Only for the script's last step.

// Browser thread only.
ComPtr<ICoreWebView2Environment> environment;
ComPtr<ICoreWebView2Controller> controller;
ComPtr<ICoreWebView2> web_view;
bool creation_started;
bool shown_animation;
Uint64 creation_started_ns;

void request_state(bool visible, bool pinned)
{
    wants_visible = visible;
    wants_pinned = visible && pinned;
    // Exclusive fullscreen minimizes on focus loss by default, which would drop to the desktop as the browser opens.
    // Ceiling: while the browser is pinned, Alt+Tab does not minimize either.
    if (visible && !keeps_minimize_hint)
    {
        SDL_SetHint(SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS, "0");
    }
    else
    {
        SDL_ResetHint(SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS);
    }
    PostMessageW(browser_window, MESSAGE_APPLY, 0, 0);
}

bool handle_virtual_key(UINT key)
{
    switch (key)
    {
    case VK_F2:
        request_state(!wants_visible, false);
        return true;
    case VK_F3:
        if (wants_visible)
        {
            request_state(true, !wants_pinned);
        }
        return true;
    case VK_F4:
        opacity_percent = opacity_percent <= 40 ? 100 : opacity_percent - 20;
        PostMessageW(browser_window, MESSAGE_APPLY, 0, 0);
        return true;
    default:
        return false;
    }
}

void load_page()
{
    shown_animation = wants_animation;
    page_is_ready = false;
    if (!browser_test_is_enabled())
    {
        web_view->Navigate(L"https://www.google.com");
        return;
    }
    std::wstring page = test_page_format;
    const std::wstring marker = L"ANIMATED";
    page.replace(page.find(marker), marker.size(), shown_animation ? L"true" : L"false");
    web_view->NavigateToString(page.c_str());
}

void fit_page(HWND window)
{
    if (controller != nullptr)
    {
        RECT bounds;
        GetClientRect(window, &bounds);
        controller->put_Bounds(bounds);
    }
}

HRESULT finish_creation(HWND window, HRESULT result, ICoreWebView2Controller* created)
{
    if (FAILED(result) || created == nullptr)
    {
        LOG_ERROR(LOG_CHANNEL_DIAGNOSTICS, "Browser prototype: no WebView2 controller (0x%08lx)", (unsigned long)result);
        return S_OK;
    }
    controller = created;
    controller->get_CoreWebView2(&web_view);
    EventRegistrationToken token;
    controller->add_AcceleratorKeyPressed(
        Callback<ICoreWebView2AcceleratorKeyPressedEventHandler>(
            [](ICoreWebView2Controller*, ICoreWebView2AcceleratorKeyPressedEventArgs* arguments) -> HRESULT
            {
                COREWEBVIEW2_KEY_EVENT_KIND kind;
                UINT key = 0;
                COREWEBVIEW2_PHYSICAL_KEY_STATUS status = {};
                arguments->get_KeyEventKind(&kind);
                arguments->get_VirtualKey(&key);
                arguments->get_PhysicalKeyStatus(&status);
                if (kind == COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN && !status.WasKeyDown && handle_virtual_key(key))
                {
                    arguments->put_Handled(TRUE);
                }
                return S_OK;
            }).Get(),
        &token);
    web_view->add_WebMessageReceived(
        Callback<ICoreWebView2WebMessageReceivedEventHandler>(
            [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* arguments) -> HRESULT
            {
                LPWSTR text = nullptr;
                if (SUCCEEDED(arguments->TryGetWebMessageAsString(&text)) && text != nullptr)
                {
                    if (wcscmp(text, L"key") == 0) { ++page_key_count; }
                    else if (wcscmp(text, L"click") == 0) { ++page_click_count; }
                    else if (wcsncmp(text, L"fps ", 4) == 0) { page_frame_rate = _wtoi(text + 4); }
                    CoTaskMemFree(text);
                }
                return S_OK;
            }).Get(),
        &token);
    web_view->add_NavigationCompleted(
        Callback<ICoreWebView2NavigationCompletedEventHandler>(
            [](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs*) -> HRESULT
            {
                page_is_ready = true;
                return S_OK;
            }).Get(),
        &token);
    LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Browser prototype: WebView2 ready in %.0f ms",
             (double)(SDL_GetTicksNS() - creation_started_ns) / 1.0e6);
    fit_page(window);
    load_page();
    PostMessageW(window, MESSAGE_APPLY, 0, 0);
    return S_OK;
}

void start_creation(HWND window)
{
    creation_started = true;
    creation_started_ns = SDL_GetTicksNS();
    wchar_t folder[MAX_PATH];
    GetTempPathW(MAX_PATH, folder);
    const std::wstring data_folder = std::wstring(folder) + L"capture-viewer-browser-prototype";
    const HRESULT result = CreateCoreWebView2EnvironmentWithOptions(
        nullptr, data_folder.c_str(), nullptr,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [window](HRESULT environment_result, ICoreWebView2Environment* created) -> HRESULT
            {
                if (FAILED(environment_result) || created == nullptr)
                {
                    LOG_ERROR(LOG_CHANNEL_DIAGNOSTICS, "Browser prototype: no WebView2 environment (0x%08lx)",
                              (unsigned long)environment_result);
                    return S_OK;
                }
                environment = created;
                return environment->CreateCoreWebView2Controller(
                    window, Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                                [window](HRESULT controller_result, ICoreWebView2Controller* created_controller) -> HRESULT
                                { return finish_creation(window, controller_result, created_controller); })
                                .Get());
            }).Get());
    if (FAILED(result))
    {
        LOG_ERROR(LOG_CHANNEL_DIAGNOSTICS, "Browser prototype: WebView2 did not start (0x%08lx)", (unsigned long)result);
    }
}

void center_over_viewer(HWND window)
{
    RECT viewer;
    GetWindowRect(viewer_window, &viewer);
    const int width = (viewer.right - viewer.left) / 2;
    const int height = (viewer.bottom - viewer.top) / 2;
    SetWindowPos(window, nullptr, viewer.left + width / 2, viewer.top + height / 2, width, height,
                 SWP_NOZORDER | SWP_NOACTIVATE);
}

void apply_state(HWND window)
{
    const bool visible = wants_visible;
    const bool pinned = wants_pinned;
    const int percent = opacity_percent;
    if (visible && !creation_started)
    {
        start_creation(window);
    }
    if (web_view != nullptr && shown_animation != wants_animation)
    {
        load_page();
    }

    // Layered only when needed, so an opaque browser shows what a plain window costs.
    LONG_PTR style = GetWindowLongPtrW(window, GWL_EXSTYLE) & ~(LONG_PTR)(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE);
    if (pinned)
    {
        style |= WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE;
    }
    else if (percent < 100)
    {
        style |= WS_EX_LAYERED;
    }
    SetWindowLongPtrW(window, GWL_EXSTYLE, style);
    if ((style & WS_EX_LAYERED) != 0)
    {
        SetLayeredWindowAttributes(window, 0, (BYTE)(255 * percent / 100), LWA_ALPHA);
    }
    SetWindowPos(window, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);

    // Focus goes back before the window hides. Hiding the foreground window lets Windows pick the next one.
    const HWND foreground = GetForegroundWindow();
    if ((!visible || pinned) && foreground == window)
    {
        SetForegroundWindow(viewer_window);
    }
    ShowWindow(window, visible ? SW_SHOWNOACTIVATE : SW_HIDE);
    if (controller != nullptr)
    {
        controller->put_IsVisible(visible);
    }
    if (visible && !pinned)
    {
        SetForegroundWindow(window);
        if (controller != nullptr)
        {
            controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
        }
    }
}

LRESULT CALLBACK browser_window_procedure(HWND window, UINT message, WPARAM first, LPARAM second)
{
    switch (message)
    {
    case MESSAGE_APPLY:
        apply_state(window);
        return 0;
    case MESSAGE_CENTER:
        center_over_viewer(window);
        return 0;
    case MESSAGE_QUIT:
        DestroyWindow(window);
        return 0;
    case WM_SIZE:
        fit_page(window);
        return 0;
    case WM_MOVE:
        if (controller != nullptr)
        {
            controller->NotifyParentWindowPositionChanged();
        }
        return 0;
    case WM_SETFOCUS:
        if (controller != nullptr)
        {
            controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
        }
        return 0;
    case WM_KEYDOWN:
        // Before the page exists the window itself has focus.
        handle_virtual_key((UINT)first);
        return 0;
    case WM_CLOSE:
        request_state(false, false);
        return 0;
    case WM_DESTROY:
        if (controller != nullptr)
        {
            controller->Close();
        }
        web_view.Reset();
        controller.Reset();
        environment.Reset();
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(window, message, first, second);
    }
}

void run_browser_thread(HANDLE ready)
{
    const HRESULT com_result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    WNDCLASSEXW window_class = {};
    window_class.cbSize = sizeof(window_class);
    window_class.lpfnWndProc = browser_window_procedure;
    window_class.hInstance = GetModuleHandleW(nullptr);
    window_class.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)); // IDC_ARROW
    window_class.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    window_class.lpszClassName = L"CaptureViewerBrowserPrototype";
    RegisterClassExW(&window_class);
    // Owned by the viewer: always above it, minimized with it, no taskbar button.
    const HWND window = CreateWindowExW(0, window_class.lpszClassName, L"Browser prototype - F2 hide, F3 pin, F4 opacity",
                                        WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME, 0, 0, 640, 480, viewer_window,
                                        nullptr, window_class.hInstance, nullptr);
    browser_window = window;
    if (window != nullptr)
    {
        center_over_viewer(window);
    }
    SetEvent(ready);
    MSG message;
    while (window != nullptr && GetMessageW(&message, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    browser_window = nullptr;
    if (SUCCEEDED(com_result))
    {
        CoUninitialize();
    }
}

// Scripted checks

enum class WindowMode
{
    Windowed,
    Borderless,
    Exclusive,
    ExclusiveDefaultHint,
};

struct Phase
{
    const char* name;
    bool visible;
    bool pinned;
    bool animated;
    int opacity;
};

// Closed runs in between, so drift over time does not look like the browser's cost.
constexpr Phase phases[] = {
    {"closed", false, false, false, 100},
    {"open, still page", true, false, false, 100},
    {"closed", false, false, false, 100},
    {"open, moving page", true, false, true, 100},
    {"closed", false, false, false, 100},
    {"open 60%, moving page", true, false, true, 60},
    {"closed", false, false, false, 100},
    {"pinned 60%, moving page", true, true, true, 60},
    {"closed", false, false, false, 100},
};
constexpr const char* mode_names[] = {"windowed", "borderless", "exclusive", "exclusive, SDL's own focus rule"};

constexpr Uint64 INPUT_AT_NS = SDL_MS_TO_NS(1500);
constexpr Uint64 CHECK_AT_NS = SDL_MS_TO_NS(2500);
constexpr Uint64 MEASURE_AT_NS = SDL_MS_TO_NS(5500); // After the hover controls the test click brought up are gone.
constexpr Uint64 PHASE_END_NS = SDL_MS_TO_NS(13500);
constexpr Uint64 PAGE_TIMEOUT_NS = 20 * SDL_NS_PER_SECOND;

int mode_index;
size_t phase_index;
int phase_stage = -1; // -1 = not started, then 0 settling, 1 input sent, 2 checked, 3 measuring.
Uint64 phase_started_ns;
Uint64 mode_settled_ns; // 0 until the mode was asked for.
Uint64 page_wait_ns;
int viewer_key_count;
int viewer_click_count;
int key_count_before[2];
int click_count_before[2];
COLORREF closed_color;
BrowserTestStep totals_before;

const char* describe_window(HWND window)
{
    return window == viewer_window ? "viewer" : window == browser_window ? "browser" : "other";
}

POINT test_point()
{
    RECT rect;
    GetWindowRect(browser_window, &rect);
    return {(rect.left + rect.right) / 2, (rect.top + rect.bottom) / 2};
}

COLORREF screen_color(POINT point)
{
    const HDC screen = GetDC(nullptr);
    const COLORREF color = GetPixel(screen, point.x, point.y);
    ReleaseDC(nullptr, screen);
    return color;
}

// Never into another app: only while the viewer or the browser has focus, and clicks only on one of them.
void send_test_input()
{
    key_count_before[0] = viewer_key_count;
    key_count_before[1] = page_key_count;
    click_count_before[0] = viewer_click_count;
    click_count_before[1] = page_click_count;
    if (SDL_strcmp(describe_window(GetForegroundWindow()), "other") == 0)
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "TEST input not sent, another app has focus");
        return;
    }
    // The click first, because in a normal browser window it also has to keep the focus there.
    const POINT point = test_point();
    INPUT inputs[4] = {};
    inputs[0].type = INPUT_MOUSE;
    inputs[0].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
    inputs[1].type = INPUT_MOUSE;
    inputs[1].mi.dwFlags = MOUSEEVENTF_LEFTUP;
    inputs[2].type = INPUT_KEYBOARD;
    inputs[2].ki.wVk = 'A';
    inputs[3].type = INPUT_KEYBOARD;
    inputs[3].ki.wVk = 'A';
    inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;
    const HWND target = GetAncestor(WindowFromPoint(point), GA_ROOT);
    const bool can_click = SDL_strcmp(describe_window(target), "other") != 0;
    if (can_click)
    {
        SetCursorPos(point.x, point.y);
        SendInput(2, inputs, sizeof(INPUT));
    }
    else
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "TEST click not sent, another window is at the test point");
    }
    SendInput(2, inputs + 2, sizeof(INPUT));
}

void report_checks(const Phase& phase)
{
    const COLORREF color = screen_color(test_point());
    if (!phase.visible)
    {
        closed_color = color;
    }
    // Along the red channel: the page has none and the replay's flat area has plenty.
    const int closed_red = GetRValue(closed_color);
    const int measured_opacity = closed_red > 0 ? 100 - 100 * GetRValue(color) / closed_red : -1;
    MONITORINFOEXW monitor = {};
    monitor.cbSize = sizeof(monitor);
    GetMonitorInfoW(MonitorFromWindow(viewer_window, MONITOR_DEFAULTTONEAREST), &monitor);
    DEVMODEW display_mode = {};
    display_mode.dmSize = sizeof(display_mode);
    EnumDisplaySettingsW(monitor.szDevice, ENUM_CURRENT_SETTINGS, &display_mode);
    LOG_INFO(LOG_CHANNEL_DIAGNOSTICS,
             "TEST check | %s | %s | foreground=%s keys viewer=%d page=%d clicks viewer=%d page=%d | "
             "browser visible=%d page_ready=%d color=%d,%d,%d opacity=%d%% (want %d%%) | viewer minimized=%d display=%lux%lu@%lu",
             mode_names[mode_index], phase.name, describe_window(GetForegroundWindow()),
             viewer_key_count - key_count_before[0], page_key_count - key_count_before[1],
             viewer_click_count - click_count_before[0], page_click_count - click_count_before[1],
             IsWindowVisible(browser_window) != 0, page_is_ready.load(), GetRValue(color), GetGValue(color), GetBValue(color),
             measured_opacity, phase.visible ? phase.opacity : 0, IsIconic(viewer_window) != 0, display_mode.dmPelsWidth,
             display_mode.dmPelsHeight, display_mode.dmDisplayFrequency);
}

void report_measurement(const Phase& phase, const BrowserTestStep& totals)
{
    const PresentStatistics& present = present_statistics;
    const Uint64 presented = totals.presented_count - totals_before.presented_count;
    const double seconds = (double)(PHASE_END_NS - MEASURE_AT_NS) / 1.0e9;
    LOG_INFO(LOG_CHANNEL_DIAGNOSTICS,
             "TEST measure | %s | %s | %.1f fps presented, %llu skipped | capture to present %.2f ms | "
             "present to display %.2f ms avg %.2f ms max (%llu frames, %llu failures 0x%08lx) | "
             "composed=%llu overlay=%llu direct=%llu failed=%llu | page %d fps",
             mode_names[mode_index], phase.name, (double)presented / seconds,
             (unsigned long long)(totals.skipped_count - totals_before.skipped_count),
             presented > 0 ? (totals.latency_sum_ms - totals_before.latency_sum_ms) / (double)presented : 0.0,
             present.displayed_count > 0 ? present.display_latency_sum_ms / (double)present.displayed_count : 0.0,
             present.display_latency_max_ms, (unsigned long long)present.displayed_count,
             (unsigned long long)present.statistics_failures, (unsigned long)present.last_failure,
             (unsigned long long)present.mode_counts[0], (unsigned long long)present.mode_counts[1],
             (unsigned long long)present.mode_counts[2], (unsigned long long)present.mode_counts[3],
             phase.animated && phase.visible ? page_frame_rate.load() : 0);
}

// Short run for an outside frame-timing tool (PresentMon). No clicks, no key presses and no Present hook, so the
// viewer presents as it always does. Logs the performance counter around each step, to match the tool's rows to it.

struct LatencyStep
{
    WindowMode mode;
    bool visible;
    bool pinned;
};

// Borderless and exclusive come back once more at the end, so drift over time does not look like a difference.
constexpr LatencyStep latency_steps[] = {
    {WindowMode::Borderless, false, false}, {WindowMode::Borderless, true, false}, {WindowMode::Borderless, true, true},
    {WindowMode::Exclusive, false, false},  {WindowMode::Exclusive, true, false},  {WindowMode::Exclusive, true, true},
    {WindowMode::Borderless, false, false}, {WindowMode::Exclusive, false, false}, {WindowMode::Windowed, false, false},
};
constexpr Uint64 LATENCY_SETTLE_NS = 4 * SDL_NS_PER_SECOND; // Longer than the hover controls stay up.
constexpr Uint64 LATENCY_MEASURE_NS = 8 * SDL_NS_PER_SECOND;

size_t latency_index;
int latency_stage = -1; // -1 = not started, 0 settling, 1 measuring.
Uint64 latency_stage_started_ns;
LONGLONG latency_start_ticks;

bool is_latency_test()
{
    const char* value = SDL_getenv("CAPTURE_VIEWER_BROWSER_TEST");
    return value != nullptr && SDL_strcmp(value, "latency") == 0;
}

void advance_latency_test(BrowserTestStep* step)
{
    const Uint64 now_ns = SDL_GetTicksNS();
    if (latency_index >= SDL_arraysize(latency_steps))
    {
        step->is_finished = true;
        return;
    }
    const LatencyStep& current = latency_steps[latency_index];
    step->wants_fullscreen = current.mode != WindowMode::Windowed;
    step->wants_exclusive = current.mode == WindowMode::Exclusive;
    if (latency_stage < 0)
    {
        PostMessageW(browser_window, MESSAGE_CENTER, 0, 0);
        opacity_percent = current.pinned ? 60 : 100;
        wants_animation = true;
        request_state(current.visible, current.pinned);
        latency_stage_started_ns = now_ns;
        latency_stage = 0;
    }
    else if (latency_stage == 0 && now_ns - latency_stage_started_ns >= LATENCY_SETTLE_NS &&
             (!current.visible || page_is_ready || now_ns - latency_stage_started_ns >= PAGE_TIMEOUT_NS))
    {
        // Again, because the window mode has settled by now.
        PostMessageW(browser_window, MESSAGE_CENTER, 0, 0);
        totals_before = *step;
        latency_start_ticks = ticks_now();
        latency_stage_started_ns = now_ns;
        latency_stage = 1;
    }
    else if (latency_stage == 1 && now_ns - latency_stage_started_ns >= LATENCY_MEASURE_NS)
    {
        LOG_INFO(LOG_CHANNEL_DIAGNOSTICS,
                 "TEST latency | %d | %s | %s | qpc %lld %lld | %llu presented, %llu skipped | foreground=%s "
                 "browser visible=%d page_ready=%d viewer minimized=%d",
                 (int)latency_index, mode_names[(int)current.mode],
                 !current.visible ? "closed" : current.pinned ? "pinned 60%" : "open", latency_start_ticks, ticks_now(),
                 (unsigned long long)(step->presented_count - totals_before.presented_count),
                 (unsigned long long)(step->skipped_count - totals_before.skipped_count),
                 describe_window(GetForegroundWindow()), IsWindowVisible(browser_window) != 0, page_is_ready.load(),
                 IsIconic(viewer_window) != 0);
        latency_stage = -1;
        ++latency_index;
    }
}

} // namespace

extern "C" bool browser_prototype_init(SDL_Window* viewer)
{
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    ticks_per_ms = (double)frequency.QuadPart / 1000.0;
    viewer_window = (HWND)SDL_GetPointerProperty(SDL_GetWindowProperties(viewer), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
    // CAPTURE_VIEWER_BROWSER_DISPLAY=<n> starts the viewer on that display, counted from 0.
    if (const char* wanted = SDL_getenv("CAPTURE_VIEWER_BROWSER_DISPLAY"))
    {
        int display_count = 0;
        SDL_DisplayID* displays = SDL_GetDisplays(&display_count);
        const int index = SDL_atoi(wanted);
        if (displays != nullptr && index >= 0 && index < display_count)
        {
            const int position = (int)SDL_WINDOWPOS_CENTERED_DISPLAY(displays[index]);
            SDL_SetWindowPosition(viewer, position, position);
            SDL_SyncWindow(viewer);
            LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "TEST display %d: %s", index, SDL_GetDisplayName(displays[index]));
        }
        SDL_free(displays);
    }
    const HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (viewer_window == nullptr || ready == nullptr)
    {
        if (ready != nullptr)
        {
            CloseHandle(ready);
        }
        return false;
    }
    if (is_latency_test())
    {
        LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "TEST latency run, %lld ticks per second", frequency.QuadPart);
    }
    else
    {
        hook_present();
    }
    browser_thread = std::thread(run_browser_thread, ready);
    // Creating an owned window sends messages to its owner's thread, so keep answering them while waiting.
    while (MsgWaitForMultipleObjects(1, &ready, FALSE, INFINITE, QS_SENDMESSAGE) != WAIT_OBJECT_0)
    {
        MSG message;
        PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE);
    }
    CloseHandle(ready);
    LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Browser prototype: F2 browser, F3 pin, F4 opacity");
    return browser_window != nullptr;
}

extern "C" bool browser_prototype_handle_key(SDL_Keycode key)
{
    switch (key)
    {
    case SDLK_F2: return handle_virtual_key(VK_F2);
    case SDLK_F3: return handle_virtual_key(VK_F3);
    case SDLK_F4: return handle_virtual_key(VK_F4);
    default: return false;
    }
}

extern "C" void browser_prototype_shutdown(void)
{
    if (!browser_thread.joinable())
    {
        return;
    }
    PostMessageW(browser_window, MESSAGE_QUIT, 0, 0);
    // Destroying an owned window also sends messages to this thread.
    const HANDLE thread = browser_thread.native_handle();
    while (MsgWaitForMultipleObjects(1, &thread, FALSE, 5000, QS_SENDMESSAGE) == WAIT_OBJECT_0 + 1)
    {
        MSG message;
        PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE);
    }
    browser_thread.join();
}

extern "C" bool browser_test_is_enabled(void)
{
    static const bool is_enabled = GetEnvironmentVariableW(L"CAPTURE_VIEWER_BROWSER_TEST", nullptr, 0) > 0;
    return is_enabled;
}

extern "C" void browser_test_count_viewer_event(const SDL_Event* event)
{
    if (event->type == SDL_EVENT_KEY_DOWN && event->key.key == SDLK_A)
    {
        ++viewer_key_count;
    }
    else if (event->type == SDL_EVENT_MOUSE_BUTTON_DOWN)
    {
        ++viewer_click_count;
    }
}

extern "C" void browser_test_advance(BrowserTestStep* step)
{
    if (is_latency_test())
    {
        advance_latency_test(step);
        return;
    }
    const Uint64 now_ns = SDL_GetTicksNS();
    const WindowMode mode = (WindowMode)mode_index;
    step->wants_fullscreen = mode != WindowMode::Windowed;
    step->wants_exclusive = mode == WindowMode::Exclusive || mode == WindowMode::ExclusiveDefaultHint;
    step->is_finished = false;
    if (mode_index > (int)WindowMode::ExclusiveDefaultHint)
    {
        step->is_finished = true;
        return;
    }
    const Phase& phase = phases[phase_index];

    if (phase_stage < 0)
    {
        if (phase_index == 0 && mode_settled_ns == 0)
        {
            // Time for the window mode to change, and once for frames to start.
            mode_settled_ns = now_ns + 3 * SDL_NS_PER_SECOND;
        }
        if (now_ns < mode_settled_ns)
        {
            return;
        }
        keeps_minimize_hint = mode == WindowMode::ExclusiveDefaultHint;
        PostMessageW(browser_window, MESSAGE_CENTER, 0, 0);
        opacity_percent = phase.opacity;
        wants_animation = phase.animated;
        request_state(phase.visible, phase.pinned);
        phase_started_ns = now_ns;
        phase_stage = 0;
        return;
    }
    const Uint64 elapsed_ns = now_ns - phase_started_ns;
    if (phase_stage == 0 && elapsed_ns >= INPUT_AT_NS)
    {
        if (phase.visible && !page_is_ready && page_wait_ns < PAGE_TIMEOUT_NS)
        {
            // The first start of WebView2 is slow. Half a second more, so the page is also drawn.
            page_wait_ns += SDL_NS_PER_SECOND / 2;
            phase_started_ns = now_ns - INPUT_AT_NS + SDL_NS_PER_SECOND / 2;
            return;
        }
        page_wait_ns = 0;
        send_test_input();
        phase_stage = 1;
    }
    else if (phase_stage == 1 && elapsed_ns >= CHECK_AT_NS)
    {
        report_checks(phase);
        phase_stage = 2;
        if (mode == WindowMode::ExclusiveDefaultHint)
        {
            // Only asks whether the viewer minimizes, on one open phase. No measurement.
            if (phase.visible)
            {
                request_state(false, false);
                ++mode_index;
                return;
            }
            phase_started_ns = now_ns - PHASE_END_NS;
        }
    }
    else if (phase_stage == 2 && elapsed_ns >= MEASURE_AT_NS)
    {
        present_statistics = {};
        totals_before = *step;
        phase_stage = 3;
    }
    else if (phase_stage == 3 && elapsed_ns >= PHASE_END_NS)
    {
        if (mode != WindowMode::ExclusiveDefaultHint)
        {
            report_measurement(phase, *step);
        }
        phase_stage = -1;
        ++phase_index;
        if (phase_index >= SDL_arraysize(phases))
        {
            phase_index = 0;
            mode_settled_ns = 0;
            ++mode_index;
        }
    }
}
