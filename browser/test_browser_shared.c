// THROWAWAY PROTOTYPE, not for merging. Checks the shared memory: a writer at full speed never touches the slot being
// read, broken frames are refused, and a full event queue drops instead of overwriting.

#include "browser_shared.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition)                                                   \
    do                                                                     \
    {                                                                      \
        if (!(condition))                                                  \
        {                                                                  \
            fprintf(stderr, "line %d failed: %s\n", __LINE__, #condition); \
            exit(1);                                                       \
        }                                                                  \
    } while (0)

#define FRAME_COUNT 20000u
#define ROW_BYTES (BROWSER_MAX_WIDTH * 4)

static BrowserShared shared; // Zeroed, like a new mapping.

static DWORD WINAPI write_frames(void* unused)
{
    (void)unused;
    LONG slot = BROWSER_FIRST_HELPER_SLOT;
    for (uint32_t sequence = 1; sequence <= FRAME_COUNT; ++sequence)
    {
        memset(shared.pixels[slot], (int)(sequence & 0xFF), ROW_BYTES);
        shared.headers[slot] = (BrowserFrameHeader){sequence, BROWSER_MAX_WIDTH, 1, ROW_BYTES, 0};
        slot = browser_publish_slot(&shared, slot);
    }
    return 0;
}

int main(void)
{
    shared.middle_slot = BROWSER_FIRST_MIDDLE_SLOT;
    LONG viewer_slot = BROWSER_FIRST_VIEWER_SLOT;
    BrowserFrameHeader header;
    CHECK(!browser_take_slot(&shared, &viewer_slot, 0, &header));

    const HANDLE writer = CreateThread(NULL, 0, write_frames, NULL, 0, NULL);
    CHECK(writer != NULL);
    uint64_t last_sequence = 0;
    uint32_t taken_count = 0;
    while (last_sequence < FRAME_COUNT)
    {
        if (!browser_take_slot(&shared, &viewer_slot, last_sequence, &header))
        {
            continue;
        }
        last_sequence = header.sequence;
        ++taken_count;
        for (int offset = 0; offset < ROW_BYTES; ++offset)
        {
            CHECK(shared.pixels[viewer_slot][offset] == (uint8_t)(header.sequence & 0xFF));
        }
    }
    WaitForSingleObject(writer, INFINITE);
    CloseHandle(writer);

    // Frames the viewer must refuse.
    const BrowserFrameHeader broken[] = {
        {FRAME_COUNT, 16, 16, 64, 0},                               // Not newer.
        {FRAME_COUNT + 1, 0, 16, 0, 0},                             // Empty.
        {FRAME_COUNT + 1, BROWSER_MAX_WIDTH + 1, 1, ROW_BYTES + 4, 0}, // Too wide.
        {FRAME_COUNT + 1, 16, BROWSER_MAX_HEIGHT + 1, 64, 0},       // Too high.
        {FRAME_COUNT + 1, 16, 16, 128, 0},                          // Reads past the end.
    };
    for (size_t index = 0; index < sizeof(broken) / sizeof(broken[0]); ++index)
    {
        const LONG middle = shared.middle_slot & ~BROWSER_SLOT_FRESH;
        shared.headers[middle] = broken[index];
        shared.middle_slot = middle | BROWSER_SLOT_FRESH;
        CHECK(!browser_take_slot(&shared, &viewer_slot, last_sequence, &header));
    }
    const LONG slot_before = viewer_slot;
    shared.middle_slot = 1000 | BROWSER_SLOT_FRESH;
    CHECK(!browser_take_slot(&shared, &viewer_slot, last_sequence, &header) && viewer_slot == slot_before);

    // The queue, across the point where its totals wrap around.
    shared.event_write = shared.event_read = 0x7FFFFFF0;
    BrowserEvent event = {.type = BROWSER_EVENT_WHEEL};
    for (int index = 0; index < BROWSER_EVENT_COUNT; ++index)
    {
        event.x = index;
        CHECK(browser_push_event(&shared, &event));
    }
    CHECK(!browser_push_event(&shared, &event));
    for (int index = 0; index < BROWSER_EVENT_COUNT; ++index)
    {
        CHECK(browser_pop_event(&shared, &event) && event.x == index);
    }
    CHECK(!browser_pop_event(&shared, &event));

    printf("ok, %u of %u frames taken\n", taken_count, FRAME_COUNT);
    return 0;
}
