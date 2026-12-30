// THROWAWAY PROTOTYPE, not for merging. The browser helper: one CEF page without a window, drawn into shared memory.
// CEF's bootstrap executable, renamed to capture_viewer_browser.exe, sets up the sandbox and loads this DLL.

#include "browser_shared.h"

#include "include/base/cef_callback.h"
#include "include/cef_app.h"
#include "include/cef_browser.h"
#include "include/cef_client.h"
#include "include/cef_command_line.h"
#include "include/cef_sandbox_win.h"
#include "include/wrapper/cef_closure_task.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

static_assert((int)BROWSER_MODIFIER_SHIFT == (int)EVENTFLAG_SHIFT_DOWN);
static_assert((int)BROWSER_MODIFIER_CONTROL == (int)EVENTFLAG_CONTROL_DOWN);
static_assert((int)BROWSER_MODIFIER_ALT == (int)EVENTFLAG_ALT_DOWN);
static_assert((int)BROWSER_MODIFIER_LEFT_BUTTON == (int)EVENTFLAG_LEFT_MOUSE_BUTTON);
static_assert((int)BROWSER_MODIFIER_MIDDLE_BUTTON == (int)EVENTFLAG_MIDDLE_MOUSE_BUTTON);
static_assert((int)BROWSER_MODIFIER_RIGHT_BUTTON == (int)EVENTFLAG_RIGHT_MOUSE_BUTTON);

namespace
{

BrowserShared* shared;
FILE* log_file;

void write_log(const char* what, const std::string& detail)
{
    if (log_file != nullptr)
    {
        fprintf(log_file, "%s %s\n", what, detail.c_str());
        fflush(log_file);
    }
}

// Everything here runs on CEF's UI thread, which is the helper's main thread.
class Page final : public CefClient,
                   public CefRenderHandler,
                   public CefLifeSpanHandler,
                   public CefDisplayHandler,
                   public CefLoadHandler,
                   public CefContextMenuHandler,
                   public CefDialogHandler,
                   public CefDownloadHandler,
                   public CefJSDialogHandler,
                   public CefRequestHandler
{
public:
    CefRefPtr<CefRenderHandler> GetRenderHandler() override { return this; }
    CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
    CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }
    CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }
    CefRefPtr<CefContextMenuHandler> GetContextMenuHandler() override { return this; }
    CefRefPtr<CefDialogHandler> GetDialogHandler() override { return this; }
    CefRefPtr<CefDownloadHandler> GetDownloadHandler() override { return this; }
    CefRefPtr<CefJSDialogHandler> GetJSDialogHandler() override { return this; }
    CefRefPtr<CefRequestHandler> GetRequestHandler() override { return this; }

    // Picture

    void GetViewRect(CefRefPtr<CefBrowser>, CefRect& rect) override { rect.Set(0, 0, width_, height_); }

    void OnPopupShow(CefRefPtr<CefBrowser> browser, bool show) override
    {
        // A dropdown list is painted on its own, so the page under it is kept while one is open. The repaint fetches
        // the page when the list opens and takes the list off when it closes.
        popup_is_open_ = show;
        page_.clear();
        popup_.clear();
        browser->GetHost()->Invalidate(PET_VIEW);
    }

    void OnPopupSize(CefRefPtr<CefBrowser>, const CefRect& rect) override { popup_rect_ = rect; }

    void OnPaint(CefRefPtr<CefBrowser>, PaintElementType type, const RectList&, const void* buffer, int width,
                 int height) override
    {
        const uint8_t* pixels = static_cast<const uint8_t*>(buffer);
        const size_t size = (size_t)width * (size_t)height * 4;
        if (!popup_is_open_)
        {
            if (type == PET_VIEW)
            {
                publish(pixels, width, height);
            }
            return;
        }
        if (type == PET_VIEW)
        {
            page_.assign(pixels, pixels + size);
            page_width_ = width;
            page_height_ = height;
        }
        else
        {
            popup_.assign(pixels, pixels + size);
            popup_width_ = width;
            popup_height_ = height;
        }
        if (!page_.empty())
        {
            publish(page_.data(), page_width_, page_height_);
        }
    }

    // Window behavior: this page has no window, so nothing may open one.

    void OnAfterCreated(CefRefPtr<CefBrowser> browser) override { browser_ = browser; }

    void OnBeforeClose(CefRefPtr<CefBrowser>) override
    {
        browser_ = nullptr;
        CefQuitMessageLoop();
    }

    bool OnBeforePopup(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame>, int, const CefString& target_url,
                       const CefString&, cef_window_open_disposition_t, bool user_gesture, const CefPopupFeatures&,
                       CefWindowInfo&, CefRefPtr<CefClient>&, CefBrowserSettings&, CefRefPtr<CefDictionaryValue>&,
                       bool*) override
    {
        if (user_gesture)
        {
            browser->GetMainFrame()->LoadURL(target_url);
        }
        return true;
    }

    void OnBeforeContextMenu(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, CefRefPtr<CefContextMenuParams>,
                             CefRefPtr<CefMenuModel> model) override
    {
        model->Clear();
    }

    bool OnFileDialog(CefRefPtr<CefBrowser>, FileDialogMode, const CefString&, const CefString&,
                      const std::vector<CefString>&, const std::vector<CefString>&, const std::vector<CefString>&,
                      CefRefPtr<CefFileDialogCallback> callback) override
    {
        callback->Cancel();
        return true;
    }

    bool CanDownload(CefRefPtr<CefBrowser>, const CefString&, const CefString&) override { return false; }

    bool OnJSDialog(CefRefPtr<CefBrowser>, const CefString&, JSDialogType, const CefString&, const CefString&,
                    CefRefPtr<CefJSDialogCallback>, bool& suppress_message) override
    {
        suppress_message = true;
        return false;
    }

    bool OnBeforeUnloadDialog(CefRefPtr<CefBrowser>, const CefString&, bool,
                              CefRefPtr<CefJSDialogCallback> callback) override
    {
        callback->Continue(true, CefString());
        return true;
    }

    // Reports

    void OnAddressChange(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, const CefString& url) override
    {
        if (frame->IsMain())
        {
            write_log("address", url.ToString().substr(0, 300));
        }
    }

    void OnLoadError(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, ErrorCode code, const CefString& text,
                     const CefString&) override
    {
        if (frame->IsMain())
        {
            write_log("load error", std::to_string((int)code) + " " + text.ToString());
        }
    }

    void OnRenderProcessTerminated(CefRefPtr<CefBrowser>, TerminationStatus status, int code,
                                   const CefString& text) override
    {
        write_log("page process ended", std::to_string((int)status) + " " + std::to_string(code) + " " + text.ToString());
    }

    bool OnConsoleMessage(CefRefPtr<CefBrowser>, cef_log_severity_t, const CefString& message, const CefString&,
                          int) override
    {
        // The answers of the scripted checks. A page could fake one, which would only spoil a check.
        const std::string text = message.ToString();
        if (text.rfind("CV", 0) == 0 && InterlockedCompareExchange(&shared->message_is_full, 0, 0) == 0)
        {
            strncpy_s(shared->message, text.c_str(), _TRUNCATE);
            InterlockedExchange(&shared->message_is_full, 1);
        }
        return true;
    }

    // Input

    void handle(const BrowserEvent& event)
    {
        if (browser_ == nullptr)
        {
            return;
        }
        const CefRefPtr<CefBrowserHost> host = browser_->GetHost();
        CefMouseEvent mouse;
        mouse.x = event.x;
        mouse.y = event.y;
        mouse.modifiers = event.modifiers;
        const auto button = (CefBrowserHost::MouseButtonType)std::clamp(event.button, 0, 2);
        switch (event.type)
        {
        case BROWSER_EVENT_NAVIGATE:
            browser_->GetMainFrame()->LoadURL(event.text);
            break;
        case BROWSER_EVENT_SCRIPT:
            browser_->GetMainFrame()->ExecuteJavaScript(event.text, "", 0);
            break;
        case BROWSER_EVENT_RESIZE:
            width_ = std::clamp(event.x, 1, BROWSER_MAX_WIDTH);
            height_ = std::clamp(event.y, 1, BROWSER_MAX_HEIGHT);
            host->WasResized();
            break;
        case BROWSER_EVENT_SHOW:
            host->WasHidden(event.x == 0);
            if (event.x != 0)
            {
                host->Invalidate(PET_VIEW);
            }
            break;
        case BROWSER_EVENT_FOCUS:
            host->SetFocus(event.x != 0);
            break;
        case BROWSER_EVENT_MOUSE_MOVE:
        case BROWSER_EVENT_MOUSE_LEAVE:
            host->SendMouseMoveEvent(mouse, event.type == BROWSER_EVENT_MOUSE_LEAVE);
            break;
        case BROWSER_EVENT_MOUSE_DOWN:
        case BROWSER_EVENT_MOUSE_UP:
            host->SendMouseClickEvent(mouse, button, event.type == BROWSER_EVENT_MOUSE_UP, event.click_count);
            break;
        case BROWSER_EVENT_WHEEL:
            host->SendMouseWheelEvent(mouse, event.wheel_x, event.wheel_y);
            break;
        case BROWSER_EVENT_KEY_DOWN:
        case BROWSER_EVENT_KEY_UP:
        {
            CefKeyEvent key;
            key.type = event.type == BROWSER_EVENT_KEY_DOWN ? KEYEVENT_RAWKEYDOWN : KEYEVENT_KEYUP;
            key.modifiers = event.modifiers;
            key.windows_key_code = event.virtual_key;
            key.native_key_code = event.native_key;
            key.is_system_key = (event.modifiers & BROWSER_MODIFIER_ALT) != 0;
            host->SendKeyEvent(key);
            if (event.type == BROWSER_EVENT_KEY_DOWN && event.virtual_key == VK_RETURN)
            {
                send_characters(host, u"\r");
            }
            break;
        }
        case BROWSER_EVENT_TEXT:
            send_characters(host, CefString(event.text).ToString16());
            break;
        case BROWSER_EVENT_QUIT:
            host->CloseBrowser(true);
            break;
        }
    }

private:
    static void send_characters(const CefRefPtr<CefBrowserHost>& host, const std::u16string& text)
    {
        for (const char16_t character : text)
        {
            CefKeyEvent key;
            key.type = KEYEVENT_CHAR;
            key.windows_key_code = character;
            key.character = character;
            key.unmodified_character = character;
            host->SendKeyEvent(key);
        }
    }

    void publish(const uint8_t* pixels, int width, int height)
    {
        if (width <= 0 || height <= 0 || width > BROWSER_MAX_WIDTH || height > BROWSER_MAX_HEIGHT)
        {
            return;
        }
        uint8_t* target = shared->pixels[slot_];
        const int stride = width * 4;
        memcpy(target, pixels, (size_t)stride * (size_t)height);
        if (popup_is_open_ && !popup_.empty())
        {
            // The list, cut where it sticks out of the page.
            const int left = std::max(popup_rect_.x, 0);
            const int top = std::max(popup_rect_.y, 0);
            const int right = std::min(popup_rect_.x + popup_width_, width);
            const int bottom = std::min(popup_rect_.y + popup_height_, height);
            for (int row = top; row < bottom && left < right; ++row)
            {
                const size_t source = ((size_t)(row - popup_rect_.y) * (size_t)popup_width_ + (size_t)(left - popup_rect_.x)) * 4;
                memcpy(target + (size_t)row * (size_t)stride + (size_t)left * 4, popup_.data() + source, (size_t)(right - left) * 4);
            }
        }
        shared->headers[slot_] = {++sequence_, (uint32_t)width, (uint32_t)height, (uint32_t)stride, 0};
        slot_ = browser_publish_slot(shared, slot_);
    }

    CefRefPtr<CefBrowser> browser_;
    int width_ = 1280;
    int height_ = 720;
    LONG slot_ = BROWSER_FIRST_HELPER_SLOT;
    uint64_t sequence_ = 0;
    bool popup_is_open_ = false;
    CefRect popup_rect_;
    std::vector<uint8_t> page_;
    int page_width_ = 0;
    int page_height_ = 0;
    std::vector<uint8_t> popup_;
    int popup_width_ = 0;
    int popup_height_ = 0;

    IMPLEMENT_REFCOUNTING(Page);
};

// Moves input from shared memory to CEF's UI thread. Ends with the quit event. If the viewer dies instead, its job
// object ends this whole process.
void read_events(HANDLE wake, CefRefPtr<Page> page)
{
    BrowserEvent event;
    while (WaitForSingleObject(wake, INFINITE) == WAIT_OBJECT_0)
    {
        while (browser_pop_event(shared, &event))
        {
            CefPostTask(TID_UI, base::BindOnce(&Page::handle, page, event));
            if (event.type == BROWSER_EVENT_QUIT)
            {
                return;
            }
        }
    }
}

int run_browser(const CefMainArgs& arguments, void* sandbox_info)
{
    const CefRefPtr<CefCommandLine> command_line = CefCommandLine::CreateCommandLine();
    command_line->InitFromString(GetCommandLineW());
    const std::wstring memory_name = command_line->GetSwitchValue(BROWSER_SWITCH_MEMORY).ToWString();
    const std::wstring profile = command_line->GetSwitchValue(BROWSER_SWITCH_PROFILE).ToWString();
    const std::wstring log_folder = command_line->GetSwitchValue(BROWSER_SWITCH_LOG).ToWString();
    if (memory_name.empty() || profile.empty())
    {
        return 2; // Not started by the viewer.
    }
    const HANDLE mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, memory_name.c_str());
    const HANDLE wake = OpenEventW(SYNCHRONIZE, FALSE, (memory_name + L"-wake").c_str());
    shared = mapping != nullptr
                 ? static_cast<BrowserShared*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(BrowserShared)))
                 : nullptr;
    // Windows frees these with the process.
    if (shared == nullptr || wake == nullptr)
    {
        return 3;
    }
    std::error_code error;
    if (!std::filesystem::create_directory(profile, error))
    {
        return 4; // Only ever a folder of its own, since it is deleted at the end.
    }
    if (!log_folder.empty())
    {
        _wfopen_s(&log_file, (log_folder + L"\\helper.log").c_str(), L"w");
    }

    CefSettings settings;
    settings.windowless_rendering_enabled = true;
    settings.log_severity = LOGSEVERITY_WARNING;
    settings.background_color = CefColorSetARGB(255, 255, 255, 255);
    CefString(&settings.root_cache_path) = profile;
    CefString(&settings.cache_path) = profile;
    CefString(&settings.log_file) = (log_folder.empty() ? profile : log_folder) + L"\\cef.log";
    int exit_code = 0;
    if (!CefInitialize(arguments, settings, nullptr, sandbox_info))
    {
        exit_code = CefGetExitCode();
        write_log("CEF did not start", std::to_string(exit_code));
        return exit_code != 0 ? exit_code : 5;
    }
    write_log("started", sandbox_info != nullptr ? "with the sandbox" : "WITHOUT the sandbox");

    const CefRefPtr<Page> page = new Page;
    CefWindowInfo window_info;
    window_info.SetAsWindowless(nullptr);
    CefBrowserSettings browser_settings;
    browser_settings.windowless_frame_rate = 60;
    browser_settings.background_color = CefColorSetARGB(255, 255, 255, 255);
    CefBrowserHost::CreateBrowserSync(window_info, page, "about:blank", browser_settings, nullptr, nullptr);
    std::thread reader(read_events, wake, page);
    CefRunMessageLoop();
    reader.join();
    CefShutdown();
    // Ceiling: a helper that is killed leaves its folder in the temporary files. Upgrade: clean up on the next start.
    std::filesystem::remove_all(profile, error);
    return 0;
}

} // namespace

CEF_BOOTSTRAP_EXPORT int RunWinMain(HINSTANCE instance, LPWSTR, int, void* sandbox_info, cef_version_info_t*)
{
    const CefMainArgs arguments(instance);
    // Page, GPU and network processes are this same executable and end here.
    const int exit_code = CefExecuteProcess(arguments, nullptr, sandbox_info);
    return exit_code >= 0 ? exit_code : run_browser(arguments, sandbox_info);
}
