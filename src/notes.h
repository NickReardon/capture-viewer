// Notes (issue #115): named sections of Markdown pages, stored as folders of .md files.
//
// The first test builds stored pages as .txt. Listing a section renames those to .md.
//
// Main thread only. Nothing here draws, settings_draw_notes_panel does. Several viewer instances and other editors
// may use the same folder, so a save never overwrites text this instance has not seen: when the file changed since it
// was read, the text goes to a new page instead.
#pragma once

#include <SDL3/SDL_stdinc.h>

#include <stdbool.h>

#define NOTES_NAME_CAPACITY 128 // UTF-8 bytes with the terminator. Files with longer names are not listed.
#define NOTES_PATH_CAPACITY 1024
#define NOTES_MESSAGE_CAPACITY 512
#define NOTES_RECENT_CAPACITY 5
#define NOTES_PIN_CAPACITY 64
#define NOTES_SAVE_DELAY_NS ((Uint64)SDL_NS_PER_SECOND)
#define NOTES_POLL_INTERVAL_NS (2 * (Uint64)SDL_NS_PER_SECOND)

// Names a page, or a section when page is empty. Both empty = none.
typedef struct NotesKey
{
    char section[NOTES_NAME_CAPACITY];
    char page[NOTES_NAME_CAPACITY];
} NotesKey;

// What is remembered about the notes outside their files. Saved in settings.json.
typedef struct NotesMarks
{
    NotesKey pins[NOTES_PIN_CAPACITY]; // Sections and pages kept at the top of their list.
    int pin_count;
    NotesKey recents[NOTES_RECENT_CAPACITY]; // Pages, the last opened first. May name pages that are gone.
    int recent_count;
} NotesMarks;

typedef struct NotesSection
{
    char name[NOTES_NAME_CAPACITY];
    char (*pages)[NOTES_NAME_CAPACITY]; // Pinned first, then by name.
    int page_count;
    int page_capacity;
} NotesSection;

typedef struct Notes
{
    char folder[NOTES_PATH_CAPACITY];
    NotesMarks* marks; // Not owned.
    bool marks_changed; // The caller saves the marks and clears it.
    NotesSection* sections; // Pinned first, then by name.
    int section_count;
    int section_capacity;
    NotesKey open; // The page being shown. page empty = none.
    char* text;    // Its text, edited in place. NUL-terminated, never NULL while a page is open.
    size_t text_capacity;
    char* saved_text; // The file's text as last read or written, to notice changes made elsewhere.
    Sint64 file_modify_time;
    Uint64 file_size;
    int text_revision; // Goes up when text is replaced by anything but typing.
    bool is_checklist; // Show the open page as a checklist. Set on opening when it has tasks, then up to the user.
    bool has_conversion_failed; // Logged already.
    bool is_dirty;
    Uint64 next_save_ns;
    Uint64 next_poll_ns; // 0 = never polled.
    char message[NOTES_MESSAGE_CAPACITY];    // About the last action. Empty = none.
    char save_error[NOTES_MESSAGE_CAPACITY]; // Set while the open page cannot be saved.
} Notes;

// <Documents>/Capture Viewer/Notes, or a folder in the app's preferences where the OS has no Documents folder.
bool notes_default_folder(char* out_folder, size_t out_folder_size);

// Reads nothing yet. marks must outlive notes.
void notes_init(Notes* notes, const char* folder, NotesMarks* marks);
// Does not save. Call notes_save first.
void notes_free(Notes* notes);

// Every NOTES_POLL_INTERVAL_NS: lists the folder and picks up changes made to the open page elsewhere. The first call
// opens the most recent page.
void notes_poll(Notes* notes, Uint64 now_ns);

// Each returns false with the reason in notes->message. All of them save the open page first and stop if that fails,
// so its text is not lost.
bool notes_open_page(Notes* notes, const NotesKey* key);
bool notes_add_section(Notes* notes, const char* name);
bool notes_add_page(Notes* notes, const char* section, const char* name); // Opens it too.
bool notes_rename(Notes* notes, const NotesKey* key, const char* new_name);
// Moves the section or page into the "Deleted" folder.
bool notes_delete(Notes* notes, const NotesKey* key);

bool notes_is_pinned(const Notes* notes, const NotesKey* key);
void notes_set_pinned(Notes* notes, const NotesKey* key, bool is_pinned);
bool notes_has_page(const Notes* notes, const NotesKey* key);

// A Markdown task line, "- [ ] text" or "- [x] text". Offsets are from the start of the line.
typedef struct NotesTask
{
    size_t mark_offset; // The character between the brackets.
    size_t text_offset; // length when there is no text.
    int indentation;    // Spaces before the list marker. A tab counts as 4.
    bool is_done;
} NotesTask;

// length excludes the line end. Returns false for any other line.
// Ceiling: a task inside a fenced code block counts too. Upgrade: a Markdown parser, if pages ever show formatted.
bool notes_parse_task(const char* line, size_t length, NotesTask* out_task);
// Ticks or unticks the task whose mark is at this offset in notes->text.
void notes_toggle_task(Notes* notes, size_t mark_position, Uint64 now_ns);
// Adds an open task after the last one, or at the end of a page without any. Returns false for blank text, or with the
// reason in notes->message.
bool notes_add_task(Notes* notes, const char* text, Uint64 now_ns);

// Call after typing changed notes->text.
void notes_mark_edited(Notes* notes, Uint64 now_ns);
// Saves the open page when it was edited. On failure it stays marked as edited, with the reason in save_error.
bool notes_save(Notes* notes);
// Saves NOTES_SAVE_DELAY_NS after the last edit, or at once with is_forced. Retries a failed save.
void notes_save_if_due(Notes* notes, Uint64 now_ns, bool is_forced);
