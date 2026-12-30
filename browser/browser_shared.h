// THROWAWAY PROTOTYPE, not for merging. The memory the viewer and the browser helper share: finished page pictures one
// way, input the other way. Neither side ever waits for the other. Windows only.
#pragma once

#include <windows.h>

#include <stdbool.h>
#include <stdint.h>

#define BROWSER_MAX_WIDTH 1280
#define BROWSER_MAX_HEIGHT 1440
#define BROWSER_SLOT_BYTES (BROWSER_MAX_WIDTH * BROWSER_MAX_HEIGHT * 4)
#define BROWSER_SLOT_COUNT 3
#define BROWSER_SLOT_FRESH 4 // Added to middle_slot while it holds a frame the viewer has not taken.
#define BROWSER_EVENT_COUNT 256
#define BROWSER_TEXT_CAPACITY 1024

// Command line of the helper.
#define BROWSER_SWITCH_MEMORY "capture-viewer-memory"   // Name of the mapping. The wake event adds "-wake".
#define BROWSER_SWITCH_PROFILE "capture-viewer-profile" // Folder the helper creates and deletes again.
#define BROWSER_SWITCH_LOG "capture-viewer-log"         // Folder for the helper's logs. Optional.

typedef enum BrowserEventType
{
    BROWSER_EVENT_NAVIGATE, // text is the address.
    BROWSER_EVENT_SCRIPT,   // text is JavaScript, for the scripted checks.
    BROWSER_EVENT_RESIZE,   // x, y
    BROWSER_EVENT_SHOW,     // x is 1 to paint, 0 to stop painting.
    BROWSER_EVENT_FOCUS,    // x is 1 or 0.
    BROWSER_EVENT_MOUSE_MOVE,
    BROWSER_EVENT_MOUSE_LEAVE,
    BROWSER_EVENT_MOUSE_DOWN,
    BROWSER_EVENT_MOUSE_UP,
    BROWSER_EVENT_WHEEL,
    BROWSER_EVENT_KEY_DOWN,
    BROWSER_EVENT_KEY_UP,
    BROWSER_EVENT_TEXT, // text, UTF-8.
    BROWSER_EVENT_QUIT,
} BrowserEventType;

// Same values as CEF's cef_event_flags_t. The helper checks that at compile time.
enum
{
    BROWSER_MODIFIER_SHIFT = 1 << 1,
    BROWSER_MODIFIER_CONTROL = 1 << 2,
    BROWSER_MODIFIER_ALT = 1 << 3,
    BROWSER_MODIFIER_LEFT_BUTTON = 1 << 4,
    BROWSER_MODIFIER_MIDDLE_BUTTON = 1 << 5,
    BROWSER_MODIFIER_RIGHT_BUTTON = 1 << 6,
};

typedef struct BrowserEvent
{
    BrowserEventType type;
    int32_t x;
    int32_t y;
    uint32_t modifiers;
    int32_t button; // 0 left, 1 middle, 2 right.
    int32_t click_count;
    int32_t wheel_x;
    int32_t wheel_y;
    int32_t virtual_key;
    int32_t native_key; // As in a WM_KEYDOWN message's lParam.
    char text[BROWSER_TEXT_CAPACITY];
} BrowserEvent;

typedef struct BrowserFrameHeader
{
    uint64_t sequence;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t reserved;
} BrowserFrameHeader;

typedef struct BrowserShared
{
    // The helper owns one slot, the viewer another, and the third waits here. Each side swaps its own slot for the
    // waiting one, so the helper always has somewhere to draw and never touches the slot the viewer reads. A frame
    // that is replaced before the viewer took it is dropped.
    volatile LONG middle_slot;
    // Running totals. The viewer writes events, the helper reads them.
    volatile LONG event_write;
    volatile LONG event_read;
    // One answer of a scripted check. The helper fills it while it is empty, the viewer empties it.
    volatile LONG message_is_full;
    char message[BROWSER_TEXT_CAPACITY];
    BrowserEvent events[BROWSER_EVENT_COUNT];
    BrowserFrameHeader headers[BROWSER_SLOT_COUNT];
    uint8_t pixels[BROWSER_SLOT_COUNT][BROWSER_SLOT_BYTES]; // BGRA
} BrowserShared;

#define BROWSER_FIRST_VIEWER_SLOT 0
#define BROWSER_FIRST_MIDDLE_SLOT 1
#define BROWSER_FIRST_HELPER_SLOT 2

// Helper: hands over the finished slot and returns the one to draw into next.
static inline LONG browser_publish_slot(BrowserShared* shared, LONG finished_slot)
{
    return InterlockedExchange(&shared->middle_slot, finished_slot | BROWSER_SLOT_FRESH) & ~BROWSER_SLOT_FRESH;
}

// Viewer: true when a new frame was there. The viewer does not trust the helper, so slot and header are checked.
static inline bool browser_take_slot(BrowserShared* shared, LONG* viewer_slot, uint64_t last_sequence,
                                     BrowserFrameHeader* header)
{
    if ((shared->middle_slot & BROWSER_SLOT_FRESH) == 0)
    {
        return false;
    }
    const LONG taken = InterlockedExchange(&shared->middle_slot, *viewer_slot) & ~BROWSER_SLOT_FRESH;
    if (taken < 0 || taken >= BROWSER_SLOT_COUNT)
    {
        return false;
    }
    *viewer_slot = taken;
    // Read once, so the values that were checked are the values that are used.
    const volatile BrowserFrameHeader* source = &shared->headers[taken];
    header->sequence = source->sequence;
    header->width = source->width;
    header->height = source->height;
    header->stride = source->stride;
    header->reserved = 0;
    return header->sequence > last_sequence && header->width > 0 && header->width <= BROWSER_MAX_WIDTH &&
           header->height > 0 && header->height <= BROWSER_MAX_HEIGHT && header->stride == header->width * 4;
}

// Viewer: false when the helper has fallen a whole queue behind. The event is dropped then.
static inline bool browser_push_event(BrowserShared* shared, const BrowserEvent* event)
{
    const LONG write = shared->event_write;
    const uint32_t waiting = (uint32_t)write - (uint32_t)shared->event_read;
    if (waiting >= BROWSER_EVENT_COUNT)
    {
        return false;
    }
    shared->events[(uint32_t)write % BROWSER_EVENT_COUNT] = *event;
    InterlockedExchange(&shared->event_write, (LONG)((uint32_t)write + 1));
    return true;
}

// Helper: false when no event is waiting.
static inline bool browser_pop_event(BrowserShared* shared, BrowserEvent* event)
{
    const LONG read = shared->event_read;
    if (read == InterlockedCompareExchange(&shared->event_write, 0, 0))
    {
        return false;
    }
    *event = shared->events[(uint32_t)read % BROWSER_EVENT_COUNT];
    event->text[BROWSER_TEXT_CAPACITY - 1] = '\0';
    InterlockedExchange(&shared->event_read, (LONG)((uint32_t)read + 1));
    return true;
}
