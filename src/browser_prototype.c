#include "browser_prototype.h"

#include "../browser/browser_shared.h"
#include "log.h"

#include <SDL3/SDL.h>

#include <stdio.h>

#define CIMGUI_DEFINE_ENUMS_AND_STRUCTS
#include "cimgui.h"

typedef enum BrowserVisibility
{
    BROWSER_HIDDEN,
    BROWSER_INTERACTIVE,
    BROWSER_PINNED,
} BrowserVisibility;

typedef struct Browser
{
    SDL_Window* window;
    SDL_GPUDevice* device;
    BrowserVisibility visibility;
    bool discards_frames; // For the case that measures the helper alone.
    int page_width;       // Asked for. The newest frame can still have the previous size.
    int page_height;
    // Helper process
    HANDLE process;
    HANDLE job; // Ends the helper and its children with the viewer, however the viewer ends.
    HANDLE mapping;
    HANDLE wake;
    BrowserShared* shared;
    // Frames
    LONG viewer_slot;
    BrowserFrameHeader frame; // The one in the transfer buffer or texture. Width 0 = none.
    bool is_upload_pending;
    SDL_GPUTransferBuffer* transfer_buffer;
    SDL_GPUTexture* texture; // Always the maximum size, a frame uses its top left part.
    // Statistics, reset for each measured case.
    Uint64 frame_count;
    double copy_sum_ms;
    double copy_max_ms;
    // Input
    Uint32 held_buttons; // BROWSER_MODIFIER_*_BUTTON
    bool mouse_is_inside;
    Uint32 dropped_event_count;
    float bar_width; // Kept free at the right edge, so the page does not jump when the bar shows.
} Browser;

static Browser browser;

typedef enum TestMode
{
    TEST_NONE,
    TEST_SMOKE,
    TEST_LATENCY,
    TEST_REHEARSAL,
} TestMode;

static TestMode test_mode(void)
{
    const char* value = SDL_getenv("CAPTURE_VIEWER_BROWSER_TEST");
    if (value == NULL)
    {
        return TEST_NONE;
    }
    return SDL_strcmp(value, "latency") == 0 ? TEST_LATENCY : SDL_strcmp(value, "rehearsal") == 0 ? TEST_REHEARSAL : TEST_SMOKE;
}

// Helper process

static void send_event(const BrowserEvent* event)
{
    if (browser.shared == NULL)
    {
        return;
    }
    if (!browser_push_event(browser.shared, event))
    {
        ++browser.dropped_event_count;
    }
    SetEvent(browser.wake);
}

static void send_text(BrowserEventType type, const char* text)
{
    BrowserEvent event = {.type = type};
    SDL_strlcpy(event.text, text, sizeof(event.text));
    send_event(&event);
}

static void send_values(BrowserEventType type, int x, int y)
{
    send_event(&(BrowserEvent){.type = type, .x = x, .y = y});
}

static void release_helper(void)
{
    if (browser.job != NULL)
    {
        CloseHandle(browser.job); // Ends whatever is still running in it.
    }
    if (browser.process != NULL)
    {
        CloseHandle(browser.process);
    }
    if (browser.shared != NULL)
    {
        UnmapViewOfFile(browser.shared);
    }
    if (browser.mapping != NULL)
    {
        CloseHandle(browser.mapping);
    }
    if (browser.wake != NULL)
    {
        CloseHandle(browser.wake);
    }
    browser.job = NULL;
    browser.process = NULL;
    browser.shared = NULL;
    browser.mapping = NULL;
    browser.wake = NULL;
    browser.frame = (BrowserFrameHeader){0};
    browser.is_upload_pending = false;
    browser.held_buttons = 0;
    browser.mouse_is_inside = false;
}

static bool start_helper(void)
{
    wchar_t folder[MAX_PATH];
    wchar_t temporary[MAX_PATH];
    wchar_t name[64];
    wchar_t wake_name[80];
    wchar_t log_switch[MAX_PATH + 64] = L"";
    static wchar_t command_line[4 * MAX_PATH];
    PROCESS_INFORMATION process = {0};
    STARTUPINFOW startup = {.cb = sizeof(startup)};
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {0};

    const DWORD length = GetModuleFileNameW(NULL, folder, MAX_PATH);
    wchar_t* name_start = length > 0 && length < MAX_PATH ? wcsrchr(folder, L'\\') : NULL;
    if (name_start == NULL || GetTempPathW(MAX_PATH, temporary) == 0)
    {
        goto failed;
    }
    *name_start = L'\0';

    // New names for every start, so a helper that is still closing keeps its own memory and folder.
    swprintf_s(name, SDL_arraysize(name), L"capture-viewer-browser-%lu-%llu", GetCurrentProcessId(), SDL_GetTicksNS());
    swprintf_s(wake_name, SDL_arraysize(wake_name), L"%ls-wake", name);
    browser.mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(BrowserShared), name);
    if (browser.mapping == NULL || GetLastError() == ERROR_ALREADY_EXISTS)
    {
        goto failed;
    }
    browser.shared = MapViewOfFile(browser.mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(BrowserShared));
    browser.wake = CreateEventW(NULL, FALSE, FALSE, wake_name);
    browser.job = CreateJobObjectW(NULL, NULL);
    if (browser.shared == NULL || browser.wake == NULL || browser.job == NULL)
    {
        goto failed;
    }
    browser.shared->middle_slot = BROWSER_FIRST_MIDDLE_SLOT;
    browser.viewer_slot = BROWSER_FIRST_VIEWER_SLOT;
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(browser.job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
    {
        goto failed;
    }

    wchar_t output[MAX_PATH];
    const DWORD output_length = GetEnvironmentVariableW(L"CAPTURE_VIEWER_BROWSER_OUTPUT", output, MAX_PATH);
    if (output_length > 0 && output_length < MAX_PATH)
    {
        swprintf_s(log_switch, SDL_arraysize(log_switch), L" \"--" BROWSER_SWITCH_LOG L"=%ls\"", output);
    }
    // Tests are silent: --mute-audio still decodes the sound.
    swprintf_s(command_line, SDL_arraysize(command_line),
               L"\"%ls\\browser_helper\\capture_viewer_browser.exe\" --" BROWSER_SWITCH_MEMORY L"=%ls "
               L"\"--" BROWSER_SWITCH_PROFILE L"=%ls%ls\"%ls --disable-component-update "
               L"--autoplay-policy=no-user-gesture-required%ls",
               folder, name, temporary, name, log_switch, browser_test_is_enabled() ? L" --mute-audio" : L"");
    // Suspended until it is in the job, so none of its children can start outside it.
    if (!CreateProcessW(NULL, command_line, NULL, NULL, FALSE, CREATE_SUSPENDED, NULL, NULL, &startup, &process))
    {
        goto failed;
    }
    browser.process = process.hProcess;
    if (!AssignProcessToJobObject(browser.job, process.hProcess))
    {
        TerminateProcess(process.hProcess, 1);
        CloseHandle(process.hThread);
        goto failed;
    }
    ResumeThread(process.hThread);
    CloseHandle(process.hThread);
    LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Browser prototype: helper started, process %lu", process.dwProcessId);
    send_values(BROWSER_EVENT_RESIZE, browser.page_width, browser.page_height);
    return true;

failed:
    LOG_ERROR(LOG_CHANNEL_DIAGNOSTICS, "Browser prototype: helper did not start (error %lu)", GetLastError());
    release_helper();
    return false;
}

static void set_visibility(BrowserVisibility visibility)
{
    if (visibility != BROWSER_HIDDEN && browser.process == NULL)
    {
        if (!start_helper())
        {
            visibility = BROWSER_HIDDEN;
        }
        else if (!browser_test_is_enabled())
        {
            send_text(BROWSER_EVENT_NAVIGATE, "https://www.google.com");
        }
    }
    const bool was_interactive = browser.visibility == BROWSER_INTERACTIVE;
    const bool is_interactive = visibility == BROWSER_INTERACTIVE;
    if ((visibility != BROWSER_HIDDEN) != (browser.visibility != BROWSER_HIDDEN))
    {
        send_values(BROWSER_EVENT_SHOW, visibility != BROWSER_HIDDEN, 0);
    }
    browser.visibility = visibility;
    if (was_interactive != is_interactive)
    {
        send_values(BROWSER_EVENT_FOCUS, is_interactive, 0);
        browser.held_buttons = 0;
        // Ceiling: no input method windows, and the settings overlay's text fields switch this off again.
        // Upgrade: forward SDL's text editing events and share one owner for text input.
        if (is_interactive)
        {
            SDL_StartTextInput(browser.window);
        }
        else
        {
            SDL_StopTextInput(browser.window);
        }
    }
}

static void stop_helper(void)
{
    if (browser.process != NULL)
    {
        send_values(BROWSER_EVENT_QUIT, 0, 0);
        const bool has_closed = WaitForSingleObject(browser.process, 3000) == WAIT_OBJECT_0;
        LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Browser prototype: helper %s, %u input events dropped",
                 has_closed ? "closed" : "did not close in time and was ended", browser.dropped_event_count);
    }
    release_helper();
    set_visibility(BROWSER_HIDDEN);
}

static void set_page_size(int width, int height)
{
    browser.page_width = width;
    browser.page_height = height;
    send_values(BROWSER_EVENT_RESIZE, width, height);
}

// Frames

void browser_prototype_init(SDL_Window* window, SDL_GPUDevice* device)
{
    browser.window = window;
    browser.device = device;
    browser.page_width = 1280;
    browser.page_height = 720;
    browser.bar_width = 64.0f;

    SDL_GPUTransferBufferCreateInfo buffer_info;
    SDL_zero(buffer_info);
    buffer_info.usage = SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD;
    buffer_info.size = BROWSER_SLOT_BYTES;
    SDL_GPUTextureCreateInfo texture_info;
    SDL_zero(texture_info);
    texture_info.type = SDL_GPU_TEXTURETYPE_2D;
    texture_info.format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
    texture_info.usage = SDL_GPU_TEXTUREUSAGE_SAMPLER;
    texture_info.width = BROWSER_MAX_WIDTH;
    texture_info.height = BROWSER_MAX_HEIGHT;
    texture_info.layer_count_or_depth = 1;
    texture_info.num_levels = 1;
    browser.transfer_buffer = SDL_CreateGPUTransferBuffer(device, &buffer_info);
    browser.texture = SDL_CreateGPUTexture(device, &texture_info);
    if (browser.transfer_buffer == NULL || browser.texture == NULL)
    {
        LOG_ERROR(LOG_CHANNEL_RENDER, "Browser prototype: no texture (%s)", SDL_GetError());
    }
    LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Browser prototype: F2 browser, F3 pin");
}

void browser_prototype_shutdown(void)
{
    stop_helper();
    if (browser.device != NULL)
    {
        SDL_ReleaseGPUTransferBuffer(browser.device, browser.transfer_buffer);
        SDL_ReleaseGPUTexture(browser.device, browser.texture);
    }
    SDL_zero(browser);
}

bool browser_prototype_is_visible(void)
{
    return browser.visibility != BROWSER_HIDDEN;
}

bool browser_prototype_is_interactive(void)
{
    return browser.visibility == BROWSER_INTERACTIVE;
}

bool browser_prototype_take_frame(void)
{
    if (browser.process == NULL)
    {
        return false;
    }
    if (WaitForSingleObject(browser.process, 0) == WAIT_OBJECT_0)
    {
        DWORD exit_code = 0;
        GetExitCodeProcess(browser.process, &exit_code);
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Browser prototype: the helper ended (exit code %lu)", exit_code);
        release_helper();
        set_visibility(BROWSER_HIDDEN);
        return true;
    }
    BrowserFrameHeader header;
    if (browser.transfer_buffer == NULL || browser.texture == NULL ||
        !browser_take_slot(browser.shared, &browser.viewer_slot, browser.frame.sequence, &header))
    {
        return false;
    }
    ++browser.frame_count;
    if (browser.discards_frames)
    {
        browser.frame.sequence = header.sequence;
        return false;
    }
    const Uint64 started_ns = SDL_GetTicksNS();
    void* mapped = SDL_MapGPUTransferBuffer(browser.device, browser.transfer_buffer, true);
    if (mapped == NULL)
    {
        return false;
    }
    // Ceiling: one CPU copy, on the main thread. Upgrade: the helper shares a GPU texture, which SDL cannot import yet.
    SDL_memcpy(mapped, browser.shared->pixels[browser.viewer_slot], (size_t)header.stride * header.height);
    SDL_UnmapGPUTransferBuffer(browser.device, browser.transfer_buffer);
    const double copy_ms = (double)(SDL_GetTicksNS() - started_ns) / 1.0e6;
    browser.copy_sum_ms += copy_ms;
    browser.copy_max_ms = SDL_max(browser.copy_max_ms, copy_ms);
    browser.frame = header;
    browser.is_upload_pending = true;
    return true;
}

void browser_prototype_upload(SDL_GPUCommandBuffer* command_buffer)
{
    if (!browser.is_upload_pending)
    {
        return;
    }
    browser.is_upload_pending = false;
    SDL_GPUCopyPass* copy_pass = SDL_BeginGPUCopyPass(command_buffer);
    SDL_GPUTextureTransferInfo source;
    SDL_zero(source);
    source.transfer_buffer = browser.transfer_buffer;
    source.pixels_per_row = browser.frame.width;
    source.rows_per_layer = browser.frame.height;
    SDL_GPUTextureRegion destination;
    SDL_zero(destination);
    destination.texture = browser.texture;
    destination.w = browser.frame.width;
    destination.h = browser.frame.height;
    destination.d = 1;
    SDL_UploadToGPUTexture(copy_pass, &source, &destination, true);
    SDL_EndGPUCopyPass(copy_pass);
}

// At the right edge, in the page's own pixels, or smaller when the window is.
static SDL_FRect page_rect(void)
{
    int window_width = 0;
    int window_height = 0;
    SDL_GetWindowSize(browser.window, &window_width, &window_height);
    const float width = (float)browser.page_width;
    const float height = (float)browser.page_height;
    const float free_width = SDL_max((float)window_width - browser.bar_width, 1.0f);
    const float scale = SDL_min(1.0f, SDL_min(free_width / width, (float)window_height / height));
    const SDL_FRect rect = {SDL_floorf(free_width - width * scale),
                            SDL_floorf(((float)window_height - height * scale) / 2.0f), width * scale, height * scale};
    return rect;
}

void browser_prototype_draw(void)
{
    if (browser.visibility == BROWSER_HIDDEN || browser.discards_frames || browser.frame.width == 0)
    {
        return;
    }
    const SDL_FRect rect = page_rect();
    const ImTextureRef_c texture = {NULL, (ImTextureID)(uintptr_t)browser.texture};
    const ImVec2_c first = {rect.x, rect.y};
    const ImVec2_c last = {rect.x + rect.w, rect.y + rect.h};
    const ImVec2_c uv_first = {0.0f, 0.0f};
    // Half a pixel short, because the texture past the frame is undefined.
    const ImVec2_c uv_last = {((float)browser.frame.width - 0.5f) / BROWSER_MAX_WIDTH,
                              ((float)browser.frame.height - 0.5f) / BROWSER_MAX_HEIGHT};
    ImDrawList_AddImage(igGetBackgroundDrawList_Nil(), texture, first, last, uv_first, uv_last, 0xFFFFFFFFu);
}

// Apps bar

typedef enum BarIcon
{
    BAR_ICON_SETTINGS,
    BAR_ICON_BROWSER,
    BAR_ICON_PIN,
    BAR_ICON_LOG,
    BAR_ICON_SCREENSHOT,
    BAR_ICON_COUNT,
} BarIcon;

static SDL_FPoint bar_icon_centers[BAR_ICON_COUNT]; // Of the last draw, for the scripted checks.

static ImVec2_c offset_point(ImVec2_c center, float x, float y)
{
    const ImVec2_c point = {center.x + x, center.y + y};
    return point;
}

// Drawn from lines, because the fonts have no icons. unit is about half the icon's size.
static void draw_bar_icon(ImDrawList* list, BarIcon icon, ImVec2_c center, float unit, ImU32 color)
{
    const float line = SDL_max(unit * 0.18f, 1.0f);
    switch (icon)
    {
    case BAR_ICON_SETTINGS:
        for (int tooth = 0; tooth < 8; ++tooth)
        {
            const float angle = (float)tooth * SDL_PI_F / 4.0f;
            const float x = SDL_cosf(angle) * unit;
            const float y = SDL_sinf(angle) * unit;
            ImDrawList_AddLine(list, offset_point(center, x * 0.7f, y * 0.7f), offset_point(center, x, y), color, unit * 0.36f, 0);
        }
        ImDrawList_AddCircle(list, center, unit * 0.62f, color, 0, unit * 0.32f, 0);
        break;
    case BAR_ICON_BROWSER:
    {
        const ImVec2_c meridian = {unit * 0.42f, unit * 0.95f};
        ImDrawList_AddCircle(list, center, unit * 0.95f, color, 0, line, 0);
        ImDrawList_AddEllipse(list, center, meridian, color, 0.0f, 0, line, 0);
        ImDrawList_AddLine(list, offset_point(center, -unit * 0.95f, 0.0f), offset_point(center, unit * 0.95f, 0.0f), color, line, 0);
        break;
    }
    case BAR_ICON_PIN:
        ImDrawList_AddCircleFilled(list, offset_point(center, 0.0f, -unit * 0.4f), unit * 0.5f, color, 0);
        ImDrawList_AddLine(list, center, offset_point(center, 0.0f, unit * 0.95f), color, line, 0);
        break;
    case BAR_ICON_LOG:
        for (int row = 0; row < 4; ++row)
        {
            const float y = ((float)row - 1.5f) * unit * 0.5f;
            ImDrawList_AddLine(list, offset_point(center, -unit * 0.85f, y),
                               offset_point(center, unit * (row % 2 == 0 ? 0.85f : 0.4f), y), color, line, 0);
        }
        break;
    case BAR_ICON_SCREENSHOT:
        ImDrawList_AddRect(list, offset_point(center, -unit * 0.95f, -unit * 0.55f), offset_point(center, unit * 0.95f, unit * 0.75f),
                           color, unit * 0.2f, line, 0);
        ImDrawList_AddCircle(list, offset_point(center, 0.0f, unit * 0.1f), unit * 0.38f, color, 0, line, 0);
        ImDrawList_AddLine(list, offset_point(center, -unit * 0.35f, -unit * 0.75f), offset_point(center, unit * 0.35f, -unit * 0.75f),
                           color, unit * 0.3f, 0);
        break;
    case BAR_ICON_COUNT:
        break;
    }
}

AppsBarResult browser_prototype_draw_apps_bar(Settings* settings, float scale)
{
    static const char* const names[BAR_ICON_COUNT] = {"Settings (F1)", "Browser (F2)", "Pin the browser (F3)", "Log (key left of 1)",
                                                      "Screenshot (F12)"};
    AppsBarResult result = {false, false};
    const ImGuiIO* io = igGetIO_Nil();
    const float button = 40.0f * scale;
    browser.bar_width = 64.0f * scale;
    const ImVec2_c position = {io->DisplaySize.x - 4.0f * scale, io->DisplaySize.y * 0.5f};
    const ImVec2_c pivot = {1.0f, 0.5f};
    const ImVec2_c button_size = {button, button};
    igSetNextWindowPos(position, ImGuiCond_Always, pivot);
    igSetNextWindowBgAlpha(0.75f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                   ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_NoNav;
    if (igBegin("Apps", NULL, flags))
    {
        for (int index = 0; index < BAR_ICON_COUNT; ++index)
        {
            const BarIcon icon = (BarIcon)index;
            if (icon == BAR_ICON_PIN && browser.visibility == BROWSER_HIDDEN)
            {
                continue;
            }
            const bool is_open = (icon == BAR_ICON_SETTINGS && settings->overlay_visible) ||
                                 (icon == BAR_ICON_BROWSER && browser.visibility != BROWSER_HIDDEN) ||
                                 (icon == BAR_ICON_PIN && browser.visibility == BROWSER_PINNED) ||
                                 (icon == BAR_ICON_LOG && settings->log_panel_visible);
            const bool is_clicked = igInvisibleButton(names[index], button_size, 0);
            const bool is_hovered = igIsItemHovered(0);
            const ImVec2_c first = igGetItemRectMin();
            const ImVec2_c last = igGetItemRectMax();
            const ImVec2_c center = {(first.x + last.x) * 0.5f, (first.y + last.y) * 0.5f};
            bar_icon_centers[index] = (SDL_FPoint){center.x, center.y};
            ImDrawList* list = igGetWindowDrawList();
            if (is_open || is_hovered)
            {
                ImDrawList_AddRectFilled(list, first, last, igGetColorU32_Col(is_hovered ? ImGuiCol_ButtonHovered : ImGuiCol_Button, 1.0f),
                                         6.0f * scale, 0);
            }
            draw_bar_icon(list, icon, center, button * 0.28f, igGetColorU32_Col(ImGuiCol_Text, 1.0f));
            if (is_hovered)
            {
                igSetTooltip("%s", names[index]);
            }
            if (!is_clicked)
            {
                continue;
            }
            switch (icon)
            {
            case BAR_ICON_SETTINGS:
                settings->overlay_visible = !settings->overlay_visible;
                break;
            case BAR_ICON_BROWSER:
                set_visibility(browser.visibility == BROWSER_HIDDEN ? BROWSER_INTERACTIVE : BROWSER_HIDDEN);
                break;
            case BAR_ICON_PIN:
                set_visibility(browser.visibility == BROWSER_PINNED ? BROWSER_INTERACTIVE : BROWSER_PINNED);
                break;
            case BAR_ICON_LOG:
                settings->log_panel_visible = !settings->log_panel_visible;
                break;
            case BAR_ICON_SCREENSHOT:
                result.wants_screenshot = true;
                break;
            case BAR_ICON_COUNT:
                break;
            }
        }
        result.is_hovered = igIsWindowHovered(ImGuiHoveredFlags_RootAndChildWindows);
    }
    igEnd();
    return result;
}

// Input

static Uint32 current_modifiers(void)
{
    const SDL_Keymod state = SDL_GetModState();
    return browser.held_buttons | ((state & SDL_KMOD_SHIFT) != 0 ? BROWSER_MODIFIER_SHIFT : 0u) |
           ((state & SDL_KMOD_CTRL) != 0 ? BROWSER_MODIFIER_CONTROL : 0u) |
           ((state & SDL_KMOD_ALT) != 0 ? BROWSER_MODIFIER_ALT : 0u);
}

// Returns true when the point is on the page, or a button that went down on it is still held.
static bool send_mouse(BrowserEvent event, float window_x, float window_y)
{
    const SDL_FRect rect = page_rect();
    const SDL_FPoint point = {window_x, window_y};
    if (!SDL_PointInRectFloat(&point, &rect) && browser.held_buttons == 0)
    {
        if (browser.mouse_is_inside)
        {
            browser.mouse_is_inside = false;
            send_values(BROWSER_EVENT_MOUSE_LEAVE, 0, 0);
        }
        return false;
    }
    browser.mouse_is_inside = true;
    event.x = (int)((window_x - rect.x) * (float)browser.page_width / rect.w);
    event.y = (int)((window_y - rect.y) * (float)browser.page_height / rect.h);
    if (event.type == BROWSER_EVENT_MOUSE_DOWN || event.type == BROWSER_EVENT_MOUSE_UP)
    {
        const Uint32 flag = (Uint32)BROWSER_MODIFIER_LEFT_BUTTON << event.button;
        browser.held_buttons = event.type == BROWSER_EVENT_MOUSE_DOWN ? browser.held_buttons | flag : browser.held_buttons & ~flag;
    }
    event.modifiers = current_modifiers();
    send_event(&event);
    return true;
}

static void send_key(const SDL_KeyboardEvent* key)
{
    const UINT scancode = key->raw;
    UINT virtual_key = MapVirtualKeyW(scancode, MAPVK_VSC_TO_VK_EX);
    if (virtual_key >= VK_LSHIFT && virtual_key <= VK_RMENU)
    {
        virtual_key = VK_SHIFT + (virtual_key - VK_LSHIFT) / 2; // Pages expect the key without its side.
    }
    BrowserEvent event = {.type = key->down ? BROWSER_EVENT_KEY_DOWN : BROWSER_EVENT_KEY_UP};
    event.modifiers = current_modifiers();
    event.virtual_key = (int32_t)virtual_key;
    event.native_key = (int32_t)(1u | (scancode & 0xFFu) << 16 | (scancode > 0xFFu ? 1u << 24 : 0u) |
                                 (key->repeat ? 1u << 30 : 0u) | (key->down ? 0u : 3u << 30));
    send_event(&event);
}

bool browser_prototype_handle_event(const SDL_Event* event, bool overlay_has_input)
{
    if (event->type == SDL_EVENT_KEY_DOWN && !event->key.repeat)
    {
        if (event->key.key == SDLK_F2)
        {
            set_visibility(browser.visibility == BROWSER_HIDDEN ? BROWSER_INTERACTIVE : BROWSER_HIDDEN);
            return true;
        }
        if (event->key.key == SDLK_F3)
        {
            if (browser.visibility != BROWSER_HIDDEN)
            {
                set_visibility(browser.visibility == BROWSER_PINNED ? BROWSER_INTERACTIVE : BROWSER_PINNED);
            }
            return true;
        }
    }
    if (browser.visibility != BROWSER_INTERACTIVE || overlay_has_input)
    {
        return false;
    }
    switch (event->type)
    {
    case SDL_EVENT_MOUSE_MOTION:
        return send_mouse((BrowserEvent){.type = BROWSER_EVENT_MOUSE_MOVE}, event->motion.x, event->motion.y);
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        if (event->button.button < SDL_BUTTON_LEFT || event->button.button > SDL_BUTTON_RIGHT)
        {
            return false;
        }
        return send_mouse((BrowserEvent){.type = event->button.down ? BROWSER_EVENT_MOUSE_DOWN : BROWSER_EVENT_MOUSE_UP,
                                         .button = event->button.button - SDL_BUTTON_LEFT,
                                         .click_count = SDL_clamp(event->button.clicks, 1, 3)},
                          event->button.x, event->button.y);
    case SDL_EVENT_MOUSE_WHEEL:
        return send_mouse((BrowserEvent){.type = BROWSER_EVENT_WHEEL,
                                         .wheel_x = (int)(-event->wheel.x * WHEEL_DELTA),
                                         .wheel_y = (int)(event->wheel.y * WHEEL_DELTA)},
                          event->wheel.mouse_x, event->wheel.mouse_y);
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
        // These stay the viewer's: overlay, fullscreen and screenshot.
        if (event->key.key == SDLK_F1 || event->key.key == SDLK_F11 || event->key.key == SDLK_F12 ||
            (event->key.key == SDLK_RETURN && (event->key.mod & SDL_KMOD_ALT) != 0))
        {
            return false;
        }
        send_key(&event->key);
        return true;
    case SDL_EVENT_TEXT_INPUT:
        send_text(BROWSER_EVENT_TEXT, event->text.text);
        return true;
    default:
        return false;
    }
}

// Scripted runs
//
// Input is pushed into SDL's queue inside this process, never into the system, so no other app can receive it.

// No '#' or '%', which have a meaning in an address.
#define PAGE_STATIC "data:text/html,<body style='margin:40px;font:24px sans-serif;background:white'><h1>Static page</h1>" \
                    "<p>Nothing on this page moves."
#define PAGE_SCROLLING                                                                                               \
    "data:text/html,<body style='margin:40px;font:24px sans-serif;background:white'><script>"                       \
    "for(let i=0;i<400;i++)document.write('<p style=\"background:hsl('+i*7+',60\\u0025,85\\u0025)\">Line '+i+"        \
    "' of a page that scrolls all the time, so every picture is new.</p>');"                                        \
    "let y=0;(function step(){y=(y+6)*(y<8000);scrollTo(0,y);requestAnimationFrame(step)})()</script>"
#define PAGE_CONTROLS                                                                                             \
    "data:text/html,<body style='height:3000px;font:24px sans-serif;background:white' onclick='clicks++'>"        \
    "<script>var clicks=0,before=0</script><p id=n>0</p><select id=s style='font-size:24px'><option>first"        \
    "<option>second<option>third</select><script>setInterval(()=>n.textContent=performance.now()|0,50)</script>"
#define PAGE_VIDEO "https://www.youtube.com/watch?v=aqz-KE-bpKQ" // Big Buck Bunny, 60 fps, from its makers.

// Stands for the page CAPTURE_VIEWER_BROWSER_CLIP_PAGE names. It keeps its own decoded frame rate in "report".
#define PAGE_CLIP "clip"
#define READY_CLIP "report?'ok '+report:'wait'"

#define READY_PAGE "document.readyState=='complete'?'ok':'loading'"
#define READY_VIDEO                                                                                                    \
    "(v=>(v.currentTime>2&&v.webkitVideoDecodedByteCount>0&&v.webkitAudioDecodedByteCount>0?'ok':'wait')+"             \
    "' time='+v.currentTime.toFixed(1)+' size='+v.videoWidth+'x'+v.videoHeight+' video_bytes='+"                       \
    "v.webkitVideoDecodedByteCount+' audio_bytes='+v.webkitAudioDecodedByteCount+' decoded='+"                         \
    "v.getVideoPlaybackQuality().totalVideoFrames+' dropped='+v.getVideoPlaybackQuality().droppedVideoFrames+"         \
    "' ad='+!!document.querySelector('.ad-showing'))(document.querySelector('video'))"
#define POINT_OF(element) "(r=>'point '+(r.x+r.width/2|0)+' '+(r.y+r.height/2|0))(" element ".getBoundingClientRect())"

static int question_id; // In front of every answer, so a late answer to an earlier question is not taken for this one.
static Uint64 asked_ns;
static char answer[BROWSER_TEXT_CAPACITY];

static void start_question(void)
{
    ++question_id;
    asked_ns = 0;
    answer[0] = '\0';
}

// Asks the page again every half second. Returns true once the answer starts with expected.
static bool poll_question(const char* expression, const char* expected, Uint64 now_ns)
{
    if (browser.shared == NULL)
    {
        return false;
    }
    if (InterlockedCompareExchange(&browser.shared->message_is_full, 0, 0) != 0)
    {
        char message[BROWSER_TEXT_CAPACITY];
        char prefix[32];
        SDL_strlcpy(message, browser.shared->message, sizeof(message));
        InterlockedExchange(&browser.shared->message_is_full, 0);
        const int prefix_length = SDL_snprintf(prefix, sizeof(prefix), "CV%d:", question_id);
        if (SDL_strncmp(message, prefix, (size_t)prefix_length) == 0)
        {
            SDL_strlcpy(answer, message + prefix_length, sizeof(answer));
            if (SDL_strncmp(answer, expected, SDL_strlen(expected)) == 0)
            {
                return true;
            }
        }
    }
    if (asked_ns == 0 || now_ns - asked_ns >= SDL_NS_PER_SECOND / 2)
    {
        char script[BROWSER_TEXT_CAPACITY];
        SDL_snprintf(script, sizeof(script), "try{console.log('CV%d:'+(%s))}catch(e){}", question_id, expression);
        send_text(BROWSER_EVENT_SCRIPT, script);
        asked_ns = now_ns;
    }
    return false;
}

static void push_window_mouse(Uint32 type, float x, float y, float wheel_y)
{
    SDL_Event event;
    SDL_zero(event);
    event.type = type;
    event.common.timestamp = SDL_GetTicksNS();
    if (type == SDL_EVENT_MOUSE_MOTION)
    {
        event.motion.windowID = SDL_GetWindowID(browser.window);
        event.motion.x = x;
        event.motion.y = y;
    }
    else if (type == SDL_EVENT_MOUSE_WHEEL)
    {
        event.wheel.windowID = SDL_GetWindowID(browser.window);
        event.wheel.y = wheel_y;
        event.wheel.mouse_x = x;
        event.wheel.mouse_y = y;
    }
    else
    {
        event.button.windowID = SDL_GetWindowID(browser.window);
        event.button.button = SDL_BUTTON_LEFT;
        event.button.down = type == SDL_EVENT_MOUSE_BUTTON_DOWN;
        event.button.clicks = 1;
        event.button.x = x;
        event.button.y = y;
    }
    SDL_PushEvent(&event);
}

static void push_mouse(Uint32 type, int page_x, int page_y, float wheel_y)
{
    const SDL_FRect rect = page_rect();
    push_window_mouse(type, rect.x + ((float)page_x + 0.5f) * rect.w / (float)browser.page_width,
                      rect.y + ((float)page_y + 0.5f) * rect.h / (float)browser.page_height, wheel_y);
}

static void push_key(SDL_Keycode key, Uint16 raw)
{
    SDL_Event event;
    SDL_zero(event);
    event.key.windowID = SDL_GetWindowID(browser.window);
    event.key.key = key;
    event.key.raw = raw;
    event.key.timestamp = SDL_GetTicksNS();
    event.type = SDL_EVENT_KEY_DOWN;
    event.key.down = true;
    SDL_PushEvent(&event);
    event.type = SDL_EVENT_KEY_UP;
    event.key.down = false;
    SDL_PushEvent(&event);
}

typedef enum SmokeAction
{
    SMOKE_NAVIGATE,
    SMOKE_ASK,        // Waits for an answer that starts with expected.
    SMOKE_CLICK,      // Where the last "point x y" answer said.
    SMOKE_MOVE, // Mouse to the asked point, without a click.
    SMOKE_BAR_MOVE,   // Mouse over icon number value of the apps bar.
    SMOKE_BAR_PRESS,
    SMOKE_BAR_RELEASE,
    SMOKE_WHEEL,
    SMOKE_TYPE,
    SMOKE_KEY,
    SMOKE_WAIT,       // value milliseconds
    SMOKE_SCREENSHOT,
    SMOKE_KILL,
    SMOKE_VIDEO_RUNS, // Watches the capture video for value milliseconds.
} SmokeAction;

typedef struct SmokeStep
{
    SmokeAction action;
    const char* text;
    const char* expected; // For a check, else NULL.
    const char* name;
    SDL_Keycode key;
    int value; // Raw scancode for a key.
} SmokeStep;

#define ASK(what, expression, start) {.action = SMOKE_ASK, .name = what, .text = expression, .expected = start}
#define KEY(code, scancode) {.action = SMOKE_KEY, .key = code, .value = scancode}
#define PAUSE(milliseconds) {.action = SMOKE_WAIT, .value = milliseconds}

// The parts of a click in different frames, as from a person.
#define CLICK_BAR(icon)                                                                                                \
    {.action = SMOKE_BAR_MOVE, .value = icon}, PAUSE(150), {.action = SMOKE_BAR_MOVE, .value = icon}, PAUSE(150),       \
        {.action = SMOKE_BAR_PRESS, .value = icon}, PAUSE(100), {.action = SMOKE_BAR_RELEASE, .value = icon}, PAUSE(300)

static const SmokeStep smoke_steps[] = {
    {.action = SMOKE_BAR_MOVE, .value = BAR_ICON_SETTINGS},
    PAUSE(300),
    CLICK_BAR(BAR_ICON_BROWSER), // Opens the browser, so every later check fails if the icon does not work.
    {.action = SMOKE_NAVIGATE, .text = PAGE_CONTROLS},
    ASK("page draws and updates", "n.textContent>500?" POINT_OF("s") ":'wait'", "point"),
    {.action = SMOKE_MOVE}, // ImGui releases the mouse one frame after it leaves the bar.
    PAUSE(200),
    {.action = SMOKE_CLICK},
    PAUSE(1000),
    {.action = SMOKE_SCREENSHOT, .text = "dropdown.png"},
    PAUSE(1000),
    KEY(SDLK_DOWN, 0xE050),
    KEY(SDLK_RETURN, 0x1C),
    ASK("dropdown picked with the keyboard", "s.value", "second"),
    {.action = SMOKE_WHEEL, .value = -3},
    ASK("wheel scrolls", "scrollY>0?'ok':'wait'", "ok"),
    ASK("clicks counted", "(before=clicks,'ok '+before)", "ok"),
    KEY(SDLK_F3, 0x3D),
    PAUSE(200),
    {.action = SMOKE_CLICK},
    PAUSE(700),
    ASK("pinned page gets no click", "clicks==before?'ok':'clicked'", "ok"),
    KEY(SDLK_F3, 0x3D),
    PAUSE(200),
    {.action = SMOKE_CLICK},
    ASK("unpinned page gets the click", "clicks>before?'ok':'wait'", "ok"),
    {.action = SMOKE_NAVIGATE, .text = "https://www.google.com/"},
    ASK("Google loads", "location.host.includes('google')&&document.readyState=='complete'?" POINT_OF("document.querySelector('textarea[name=q],input[name=q]')") ":'wait'", "point"),
    PAUSE(3000), // Google's "Choose Chrome" box takes the focus when it appears, so the click comes after it.
    {.action = SMOKE_CLICK},
    PAUSE(1000),
    {.action = SMOKE_CLICK},
    PAUSE(500),
    {.action = SMOKE_TYPE, .text = "Chromium Embedded Framework"},
    ASK("search text typed", "document.querySelector('textarea[name=q],input[name=q]').value", "Chromium Embedded Framework"),
    {.action = SMOKE_SCREENSHOT, .text = "google-typed.png"},
    PAUSE(1000),
    KEY(SDLK_RETURN, 0x1C),
    ASK("search results", "(e=>(e.scrollIntoView({block:'center'}),location.pathname=='/search'?" POINT_OF("e") ":location.pathname))(document.querySelector('[id=rso] a h3'))", "point"),
    PAUSE(1000),
    {.action = SMOKE_SCREENSHOT, .text = "google-results.png"},
    PAUSE(1000),
    ASK("result found again", POINT_OF("document.querySelector('[id=rso] a h3')"), "point"),
    {.action = SMOKE_CLICK},
    ASK("result opened by click", "location.host.includes('google')?'still '+location.pathname:'ok '+location.host", "ok"),
    {.action = SMOKE_NAVIGATE, .text = PAGE_VIDEO},
    ASK("YouTube plays video and sound", READY_VIDEO, "ok"),
    PAUSE(5000),
    ASK("YouTube still plays", READY_VIDEO, "ok"),
    {.action = SMOKE_SCREENSHOT, .text = "youtube.png"},
    PAUSE(1000),
    CLICK_BAR(BAR_ICON_PIN),
    CLICK_BAR(BAR_ICON_SETTINGS),
    {.action = SMOKE_SCREENSHOT, .text = "apps-bar.png"},
    PAUSE(1000),
    CLICK_BAR(BAR_ICON_SETTINGS),
    {.action = SMOKE_KILL},
    {.action = SMOKE_VIDEO_RUNS, .name = "capture video runs after the helper was killed", .value = 4000},
};

#define SMOKE_ANSWER_TIMEOUT_NS (25 * SDL_NS_PER_SECOND)

static size_t smoke_index;
static Uint64 smoke_step_started_ns; // 0 = the step has not begun.
static bool smoke_has_failed;
static int smoke_point_x;
static int smoke_point_y;
static BrowserTestStep totals_before;

static void report_smoke(const char* name, bool has_passed, const char* detail)
{
    smoke_has_failed |= !has_passed;
    LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "TEST smoke | %s | %s | %s", has_passed ? "ok" : "FAILED", name, detail);
}

static void advance_smoke_test(BrowserTestStep* totals)
{
    static char screenshot_path[1024];
    if (smoke_index >= SDL_arraysize(smoke_steps))
    {
        totals->is_finished = true;
        totals->has_failed = smoke_has_failed;
        return;
    }
    const SmokeStep* step = &smoke_steps[smoke_index];
    const Uint64 now_ns = SDL_GetTicksNS();
    const bool is_starting = smoke_step_started_ns == 0;
    if (is_starting)
    {
        smoke_step_started_ns = now_ns;
        totals_before = *totals;
    }
    const Uint64 elapsed_ns = now_ns - smoke_step_started_ns;
    bool is_done = true;
    switch (step->action)
    {
    case SMOKE_NAVIGATE:
        send_text(BROWSER_EVENT_NAVIGATE, step->text);
        break;
    case SMOKE_ASK:
        if (is_starting)
        {
            start_question();
        }
        if (poll_question(step->text, step->expected, now_ns))
        {
            report_smoke(step->name, true, answer);
            SDL_sscanf(answer, "point %d %d", &smoke_point_x, &smoke_point_y);
        }
        else if (elapsed_ns >= SMOKE_ANSWER_TIMEOUT_NS)
        {
            report_smoke(step->name, false, answer[0] != '\0' ? answer : "no answer");
        }
        else
        {
            is_done = false;
        }
        break;
    case SMOKE_MOVE:
        push_mouse(SDL_EVENT_MOUSE_MOTION, smoke_point_x, smoke_point_y, 0.0f);
        break;
    case SMOKE_CLICK:
        push_mouse(SDL_EVENT_MOUSE_MOTION, smoke_point_x, smoke_point_y, 0.0f);
        push_mouse(SDL_EVENT_MOUSE_BUTTON_DOWN, smoke_point_x, smoke_point_y, 0.0f);
        push_mouse(SDL_EVENT_MOUSE_BUTTON_UP, smoke_point_x, smoke_point_y, 0.0f);
        break;
    case SMOKE_BAR_MOVE:
    case SMOKE_BAR_PRESS:
    case SMOKE_BAR_RELEASE:
        push_window_mouse(step->action == SMOKE_BAR_MOVE    ? SDL_EVENT_MOUSE_MOTION
                          : step->action == SMOKE_BAR_PRESS ? SDL_EVENT_MOUSE_BUTTON_DOWN
                                                            : SDL_EVENT_MOUSE_BUTTON_UP,
                          bar_icon_centers[step->value].x, bar_icon_centers[step->value].y, 0.0f);
        break;
    case SMOKE_WHEEL:
        push_mouse(SDL_EVENT_MOUSE_WHEEL, smoke_point_x, smoke_point_y, (float)step->value);
        break;
    case SMOKE_TYPE:
    {
        SDL_Event event;
        SDL_zero(event);
        event.type = SDL_EVENT_TEXT_INPUT;
        event.text.windowID = SDL_GetWindowID(browser.window);
        event.text.text = step->text;
        SDL_PushEvent(&event);
        break;
    }
    case SMOKE_KEY:
        push_key(step->key, (Uint16)step->value);
        break;
    case SMOKE_WAIT:
        is_done = elapsed_ns >= SDL_MS_TO_NS((Uint64)step->value);
        break;
    case SMOKE_SCREENSHOT:
    {
        const char* folder = SDL_getenv("CAPTURE_VIEWER_BROWSER_OUTPUT");
        if (folder != NULL)
        {
            SDL_snprintf(screenshot_path, sizeof(screenshot_path), "%s\\%s", folder, step->text);
            totals->screenshot_path = screenshot_path;
        }
        break;
    }
    case SMOKE_KILL:
        if (browser.process != NULL)
        {
            TerminateProcess(browser.process, 99);
        }
        break;
    case SMOKE_VIDEO_RUNS:
        is_done = elapsed_ns >= SDL_MS_TO_NS((Uint64)step->value);
        if (is_done)
        {
            const Uint64 presented = totals->presented_count - totals_before.presented_count;
            const double frame_rate = (double)presented * 1.0e9 / (double)elapsed_ns;
            char detail[128];
            SDL_snprintf(detail, sizeof(detail), "%.1f fps presented, %llu skipped, browser %s", frame_rate,
                         (unsigned long long)(totals->skipped_count - totals_before.skipped_count),
                         browser.visibility == BROWSER_HIDDEN ? "gone" : "still shown");
            report_smoke(step->name, frame_rate > 55.0 && browser.visibility == BROWSER_HIDDEN, detail);
        }
        break;
    }
    if (is_done)
    {
        ++smoke_index;
        smoke_step_started_ns = 0;
    }
}

typedef struct LatencyCase
{
    const char* name;
    const char* page; // NULL = no helper.
    const char* ready;
    int width;
    int height;
    bool discards_frames;
} LatencyCase;

// The viewer alone once more at the end, so drift over time does not look like a difference.
static const LatencyCase latency_cases[] = {
    {"A viewer alone", NULL, NULL, 0, 0, false},
    {"B helper, frames discarded", PAGE_SCROLLING, READY_PAGE, 1280, 720, true},
    {"C static page 1280x720", PAGE_STATIC, READY_PAGE, 1280, 720, false},
    {"D scrolling page 1280x720", PAGE_SCROLLING, READY_PAGE, 1280, 720, false},
    {"E YouTube 1280x720", PAGE_VIDEO, READY_VIDEO, 1280, 720, false},
    {"F YouTube 1280x1440", PAGE_VIDEO, READY_VIDEO, 1280, 1440, false},
    {"G local 1080p60 clip 1280x1440", PAGE_CLIP, READY_CLIP, 1280, 1440, false},
    {"A2 viewer alone again", NULL, NULL, 0, 0, false},
};
#define LATENCY_SETTLE_NS (5 * SDL_NS_PER_SECOND) // Longer than the hover controls stay up.
#define LATENCY_READY_TIMEOUT_NS (30 * SDL_NS_PER_SECOND)

static size_t latency_index;
static int latency_stage; // 0 start, 1 page loads, 2 settles, 3 measures, 4 last question.
static Uint64 latency_stage_started_ns;
static LARGE_INTEGER latency_start_ticks;
static bool latency_page_is_ready;

static void enter_latency_stage(int stage, Uint64 now_ns)
{
    latency_stage = stage;
    latency_stage_started_ns = now_ns;
}

static void advance_latency_test(BrowserTestStep* totals)
{
    const bool is_rehearsal = test_mode() == TEST_REHEARSAL;
    totals->wants_fullscreen = !is_rehearsal;
    if (latency_index >= SDL_arraysize(latency_cases))
    {
        totals->is_finished = true;
        return;
    }
    const LatencyCase* current = &latency_cases[latency_index];
    const Uint64 now_ns = SDL_GetTicksNS();
    const Uint64 elapsed_ns = now_ns - latency_stage_started_ns;
    const Uint64 measure_ns = (is_rehearsal ? 4 : 20) * SDL_NS_PER_SECOND;
    if (latency_stage == 0)
    {
        const char* page = current->page;
        if (page != NULL && SDL_strcmp(page, PAGE_CLIP) == 0)
        {
            page = SDL_getenv("CAPTURE_VIEWER_BROWSER_CLIP_PAGE");
            if (page == NULL)
            {
                LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "TEST case %d skipped, no clip page given", (int)latency_index);
                ++latency_index;
                return;
            }
        }
        if (page == NULL)
        {
            stop_helper();
        }
        else
        {
            set_visibility(BROWSER_PINNED); // Stray input stays out of the page.
            browser.discards_frames = current->discards_frames;
            set_page_size(current->width, current->height);
            send_text(BROWSER_EVENT_NAVIGATE, page);
            start_question();
        }
        latency_page_is_ready = current->page == NULL;
        enter_latency_stage(1, now_ns);
    }
    else if (latency_stage == 1)
    {
        // Not at once: the previous page still answers for a moment.
        if (!latency_page_is_ready && elapsed_ns >= SDL_NS_PER_SECOND)
        {
            latency_page_is_ready = poll_question(current->ready, "ok", now_ns);
        }
        if (latency_page_is_ready || elapsed_ns >= LATENCY_READY_TIMEOUT_NS)
        {
            enter_latency_stage(2, now_ns);
        }
    }
    else if (latency_stage == 2 && elapsed_ns >= LATENCY_SETTLE_NS)
    {
        totals_before = *totals;
        browser.frame_count = 0;
        browser.copy_sum_ms = 0.0;
        browser.copy_max_ms = 0.0;
        QueryPerformanceCounter(&latency_start_ticks);
        enter_latency_stage(3, now_ns);
    }
    else if (latency_stage == 3 && elapsed_ns >= measure_ns)
    {
        LARGE_INTEGER end_ticks;
        QueryPerformanceCounter(&end_ticks);
        const Uint64 presented = totals->presented_count - totals_before.presented_count;
        const Uint64 copy_count = current->discards_frames ? 0 : browser.frame_count;
        LOG_INFO(LOG_CHANNEL_DIAGNOSTICS,
                 "TEST latency | %d | %s | %s | qpc %lld %lld | %llu presented, %llu skipped | capture to present %.2f ms | "
                 "page ready=%d, %.1f page frames per second, copy %.2f ms avg %.2f ms max",
                 (int)latency_index, is_rehearsal ? "windowed rehearsal" : "borderless", current->name,
                 latency_start_ticks.QuadPart, end_ticks.QuadPart, (unsigned long long)presented,
                 (unsigned long long)(totals->skipped_count - totals_before.skipped_count),
                 presented > 0 ? (totals->latency_sum_ms - totals_before.latency_sum_ms) / (double)presented : 0.0,
                 latency_page_is_ready, (double)browser.frame_count * 1.0e9 / (double)elapsed_ns,
                 copy_count > 0 ? browser.copy_sum_ms / (double)copy_count : 0.0, browser.copy_max_ms);
        start_question();
        enter_latency_stage(4, now_ns);
    }
    else if (latency_stage == 4 &&
             (current->page == NULL || poll_question(current->ready, "ok", now_ns) || elapsed_ns >= 2 * SDL_NS_PER_SECOND))
    {
        if (current->page != NULL)
        {
            LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "TEST page after case %d: %s", (int)latency_index, answer);
        }
        ++latency_index;
        enter_latency_stage(0, now_ns);
    }
}

bool browser_test_is_enabled(void)
{
    return test_mode() != TEST_NONE;
}

void browser_test_show_window(SDL_Window* window)
{
    const char* wanted = SDL_getenv("CAPTURE_VIEWER_BROWSER_DISPLAY");
    const int index = wanted != NULL ? SDL_atoi(wanted) : 0;
    int display_count = 0;
    SDL_DisplayID* displays = SDL_GetDisplays(&display_count);
    SDL_Rect bounds;
    if (displays != NULL && index >= 0 && index < display_count && SDL_GetDisplayUsableBounds(displays[index], &bounds))
    {
        if (test_mode() != TEST_LATENCY)
        {
            SDL_SetWindowSize(window, 960, 540);
        }
        SDL_SetWindowPosition(window, bounds.x + 40, bounds.y + bounds.h - 760);
        LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "TEST display %d: %s", index, SDL_GetDisplayName(displays[index]));
    }
    SDL_free(displays);
    if (test_mode() != TEST_LATENCY)
    {
        SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, "0");
    }
    SDL_ShowWindow(window);
}

void browser_test_advance(BrowserTestStep* step)
{
    step->is_finished = false;
    step->has_failed = false;
    step->wants_fullscreen = false;
    step->screenshot_path = NULL;
    if (step->presented_count == 0)
    {
        return; // The replay has not started.
    }
    if (test_mode() == TEST_SMOKE)
    {
        advance_smoke_test(step);
    }
    else
    {
        advance_latency_test(step);
    }
}
