#include "notes.h"

#include "log.h"
#include "settings.h"

#include <SDL3/SDL.h>

#if defined(__clang_analyzer__) && !defined(_WIN32)
#include <strings.h> // SDL maps SDL_strcasecmp to strcasecmp for static analyzers.
#endif

#define NOTES_PAGE_EXTENSION ".md"
#define NOTES_OLD_PAGE_EXTENSION ".txt"
#define NOTES_DELETED_FOLDER "Deleted"
#define NOTES_SAVE_RETRY_NS (5 * (Uint64)SDL_NS_PER_SECOND)

bool notes_default_folder(char* out_folder, size_t out_folder_size)
{
    const char* documents = SDL_GetUserFolder(SDL_FOLDER_DOCUMENTS);
    char* preferences = documents == NULL ? SDL_GetPrefPath(NULL, CAPTURE_VIEWER_PREFERENCES_FOLDER) : NULL;
    // SDL ends both folders with a separator.
    const int length = documents != NULL     ? SDL_snprintf(out_folder, out_folder_size, "%sCapture Viewer/Notes", documents)
                       : preferences != NULL ? SDL_snprintf(out_folder, out_folder_size, "%snotes", preferences)
                                             : -1;
    SDL_free(preferences);
    if (length <= 0 || (size_t)length >= out_folder_size)
    {
        out_folder[0] = '\0';
        return false;
    }
    return true;
}

void notes_init(Notes* notes, const char* folder, NotesMarks* marks)
{
    SDL_zerop(notes);
    SDL_strlcpy(notes->folder, folder, sizeof(notes->folder));
    notes->marks = marks;
}

static void notes_free_sections(Notes* notes)
{
    for (int section_index = 0; section_index < notes->section_count; ++section_index)
    {
        SDL_free(notes->sections[section_index].pages);
    }
    notes->section_count = 0;
}

static void notes_close_page(Notes* notes)
{
    SDL_free(notes->text);
    SDL_free(notes->saved_text);
    notes->text = NULL;
    notes->saved_text = NULL;
    notes->text_capacity = 0;
    notes->is_dirty = false;
    notes->save_error[0] = '\0';
    notes->open.page[0] = '\0';
    ++notes->text_revision;
}

void notes_free(Notes* notes)
{
    notes_close_page(notes);
    notes_free_sections(notes);
    SDL_free(notes->sections);
    SDL_zerop(notes);
}

// Keys and paths

static bool notes_keys_equal(const NotesKey* first, const NotesKey* second)
{
    return SDL_strcmp(first->section, second->section) == 0 && SDL_strcmp(first->page, second->page) == 0;
}

static NotesKey notes_key(const char* section, const char* page)
{
    NotesKey key;
    SDL_zero(key);
    SDL_strlcpy(key.section, section, sizeof(key.section));
    SDL_strlcpy(key.page, page, sizeof(key.page));
    return key;
}

static bool notes_path(const Notes* notes, const NotesKey* key, char* out_path, size_t out_path_size)
{
    const int length = key->page[0] == '\0'
                           ? SDL_snprintf(out_path, out_path_size, "%s/%s", notes->folder, key->section)
                           : SDL_snprintf(out_path, out_path_size, "%s/%s/%s" NOTES_PAGE_EXTENSION, notes->folder, key->section, key->page);
    return notes->folder[0] != '\0' && length > 0 && (size_t)length < out_path_size;
}

static bool notes_path_exists(const char* path)
{
    return SDL_GetPathInfo(path, NULL);
}

// Copies name without spaces around it into out_name. Returns what is wrong with it as a file name on Windows or
// Linux, or NULL when it is fine.
static const char* notes_clean_name(const char* name, bool is_section, char* out_name, size_t out_name_size)
{
    while (*name == ' ')
    {
        ++name;
    }
    size_t length = SDL_strlen(name);
    while (length > 0 && name[length - 1] == ' ')
    {
        --length;
    }
    if (length == 0)
    {
        return "Enter a name.";
    }
    if (length >= out_name_size)
    {
        return "The name is too long.";
    }
    SDL_memcpy(out_name, name, length);
    out_name[length] = '\0';
    for (size_t index = 0; index < length; ++index)
    {
        if ((unsigned char)out_name[index] < 0x20 || SDL_strchr("<>:\"/\\|?*", out_name[index]) != NULL)
        {
            return "A name can't contain any of < > : \" / \\ | ? *";
        }
    }
    if (out_name[0] == '.' || out_name[length - 1] == '.')
    {
        return "A name can't start or end with a dot.";
    }
    if (is_section && SDL_strcasecmp(out_name, NOTES_DELETED_FOLDER) == 0)
    {
        return "\"Deleted\" is where deleted notes go. Pick another name.";
    }
    // Windows device names, also with anything after a dot.
    static const char* const devices[] = {"CON", "PRN", "AUX", "NUL"};
    const char* dot = SDL_strchr(out_name, '.');
    size_t stem_length = dot != NULL ? (size_t)(dot - out_name) : length;
    while (stem_length > 0 && out_name[stem_length - 1] == ' ')
    {
        --stem_length;
    }
    bool is_device = stem_length == 4 && out_name[3] >= '1' && out_name[3] <= '9' &&
                     (SDL_strncasecmp(out_name, "COM", 3) == 0 || SDL_strncasecmp(out_name, "LPT", 3) == 0);
    for (size_t index = 0; index < SDL_arraysize(devices); ++index)
    {
        is_device = is_device || (stem_length == 3 && SDL_strncasecmp(out_name, devices[index], 3) == 0);
    }
    return is_device ? "Windows reserves that name. Pick another one." : NULL;
}

// Listing

typedef struct NotesListing
{
    Notes* notes;
    NotesSection* section; // NULL while listing sections.
    bool has_old_pages;    // Saw a .txt file.
} NotesListing;

static bool notes_grow(void** items, int* capacity, int count, size_t item_size)
{
    if (count < *capacity)
    {
        return true;
    }
    const int new_capacity = *capacity == 0 ? 16 : *capacity * 2;
    void* grown = SDL_realloc(*items, (size_t)new_capacity * item_size);
    if (grown == NULL)
    {
        return false;
    }
    *items = grown;
    *capacity = new_capacity;
    return true;
}

static SDL_EnumerationResult SDLCALL notes_list_entry(void* user_data, const char* directory, const char* file_name)
{
    NotesListing* listing = (NotesListing*)user_data;
    Notes* notes = listing->notes;
    char path[NOTES_PATH_CAPACITY];
    SDL_PathInfo info;
    const int path_length = SDL_snprintf(path, sizeof(path), "%s%s", directory, file_name);
    if (file_name[0] == '.' || path_length <= 0 || (size_t)path_length >= sizeof(path) || !SDL_GetPathInfo(path, &info))
    {
        return SDL_ENUM_CONTINUE;
    }
    size_t name_length = SDL_strlen(file_name);
    if (listing->section == NULL)
    {
        if (info.type != SDL_PATHTYPE_DIRECTORY || name_length >= NOTES_NAME_CAPACITY ||
            SDL_strcasecmp(file_name, NOTES_DELETED_FOLDER) == 0)
        {
            return SDL_ENUM_CONTINUE;
        }
        if (!notes_grow((void**)&notes->sections, &notes->section_capacity, notes->section_count, sizeof(NotesSection)))
        {
            return SDL_ENUM_FAILURE;
        }
        NotesSection* section = &notes->sections[notes->section_count++];
        SDL_zerop(section);
        SDL_strlcpy(section->name, file_name, sizeof(section->name));
        return SDL_ENUM_CONTINUE;
    }

    const size_t old_extension_length = SDL_strlen(NOTES_OLD_PAGE_EXTENSION);
    if (info.type == SDL_PATHTYPE_FILE && name_length > old_extension_length &&
        SDL_strcasecmp(file_name + name_length - old_extension_length, NOTES_OLD_PAGE_EXTENSION) == 0)
    {
        listing->has_old_pages = true;
        return SDL_ENUM_CONTINUE;
    }
    const size_t extension_length = SDL_strlen(NOTES_PAGE_EXTENSION);
    if (info.type != SDL_PATHTYPE_FILE || name_length <= extension_length ||
        SDL_strcasecmp(file_name + name_length - extension_length, NOTES_PAGE_EXTENSION) != 0)
    {
        return SDL_ENUM_CONTINUE;
    }
    name_length -= extension_length;
    if (name_length >= NOTES_NAME_CAPACITY)
    {
        return SDL_ENUM_CONTINUE;
    }
    NotesSection* section = listing->section;
    if (!notes_grow((void**)&section->pages, &section->page_capacity, section->page_count, sizeof(*section->pages)))
    {
        return SDL_ENUM_FAILURE;
    }
    SDL_strlcpy(section->pages[section->page_count++], file_name, name_length + 1);
    return SDL_ENUM_CONTINUE;
}

bool notes_is_pinned(const Notes* notes, const NotesKey* key)
{
    for (int pin_index = 0; pin_index < notes->marks->pin_count; ++pin_index)
    {
        if (notes_keys_equal(&notes->marks->pins[pin_index], key))
        {
            return true;
        }
    }
    return false;
}

static int notes_compare_names(const NotesListing* listing, const char* first, const char* second)
{
    const bool is_page = listing->section != NULL;
    const NotesKey first_key = notes_key(is_page ? listing->section->name : first, is_page ? first : "");
    const NotesKey second_key = notes_key(is_page ? listing->section->name : second, is_page ? second : "");
    const bool is_first_pinned = notes_is_pinned(listing->notes, &first_key);
    const bool is_second_pinned = notes_is_pinned(listing->notes, &second_key);
    if (is_first_pinned != is_second_pinned)
    {
        return is_first_pinned ? -1 : 1;
    }
    const int order = SDL_strcasecmp(first, second);
    return order != 0 ? order : SDL_strcmp(first, second);
}

static int SDLCALL notes_compare_sections(void* user_data, const void* first, const void* second)
{
    return notes_compare_names((const NotesListing*)user_data, ((const NotesSection*)first)->name,
                               ((const NotesSection*)second)->name);
}

static int SDLCALL notes_compare_pages(void* user_data, const void* first, const void* second)
{
    return notes_compare_names((const NotesListing*)user_data, (const char*)first, (const char*)second);
}

static void notes_sort(Notes* notes)
{
    NotesListing listing = {notes, NULL, false};
    if (notes->section_count > 1)
    {
        SDL_qsort_r(notes->sections, (size_t)notes->section_count, sizeof(NotesSection), notes_compare_sections, &listing);
    }
    for (int section_index = 0; section_index < notes->section_count; ++section_index)
    {
        listing.section = &notes->sections[section_index];
        if (listing.section->page_count > 1)
        {
            SDL_qsort_r(listing.section->pages, (size_t)listing.section->page_count, sizeof(*listing.section->pages),
                        notes_compare_pages, &listing);
        }
    }
}

static bool notes_find_copy_key(const Notes* notes, const NotesKey* key, NotesKey* out_key);

// Renames the section's .txt files to .md, beside a page that has the name already.
static void notes_convert_old_pages(Notes* notes, const char* section_name, const char* section_path)
{
    int count = 0;
    char** file_names = SDL_GlobDirectory(section_path, "*" NOTES_OLD_PAGE_EXTENSION, SDL_GLOB_CASEINSENSITIVE, &count);
    for (int index = 0; file_names != NULL && index < count; ++index)
    {
        const size_t name_length = SDL_strlen(file_names[index]) - SDL_strlen(NOTES_OLD_PAGE_EXTENSION);
        char old_path[NOTES_PATH_CAPACITY];
        char new_path[NOTES_PATH_CAPACITY];
        const int old_length = SDL_snprintf(old_path, sizeof(old_path), "%s/%s", section_path, file_names[index]);
        if (file_names[index][0] == '.' || name_length >= NOTES_NAME_CAPACITY || old_length <= 0 || (size_t)old_length >= sizeof(old_path))
        {
            continue;
        }
        NotesKey key = notes_key(section_name, "");
        SDL_strlcpy(key.page, file_names[index], name_length + 1);
        bool is_converted = notes_path(notes, &key, new_path, sizeof(new_path));
        if (is_converted && notes_path_exists(new_path))
        {
            const NotesKey taken_key = key;
            is_converted = notes_find_copy_key(notes, &taken_key, &key) && notes_path(notes, &key, new_path, sizeof(new_path));
        }
        is_converted = is_converted && SDL_RenamePath(old_path, new_path);
        if (is_converted)
        {
            LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Renamed the note %s to %s", old_path, new_path);
        }
        else if (!notes->has_conversion_failed)
        {
            notes->has_conversion_failed = true;
            LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Renaming the note %s to .md failed: %s", old_path, SDL_GetError());
            SDL_snprintf(notes->message, sizeof(notes->message), "\"%s\" can't be shown, renaming it to .md failed: %s",
                         file_names[index], SDL_GetError());
        }
    }
    SDL_free((void*)file_names);
}

// Ceiling: reads the whole folder on the main thread, well under a millisecond for dozens of pages on a local disk.
// Upgrade: list on a worker thread if someone keeps thousands of pages or a network folder.
static void notes_list(Notes* notes)
{
    notes_free_sections(notes);
    if (!notes_path_exists(notes->folder))
    {
        return; // Created with the first section.
    }
    NotesListing listing = {notes, NULL, false};
    if (!SDL_EnumerateDirectory(notes->folder, notes_list_entry, &listing))
    {
        LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Listing notes in %s failed: %s", notes->folder, SDL_GetError());
    }
    for (int section_index = 0; section_index < notes->section_count; ++section_index)
    {
        listing.section = &notes->sections[section_index];
        char path[NOTES_PATH_CAPACITY];
        const NotesKey key = notes_key(listing.section->name, "");
        if (!notes_path(notes, &key, path, sizeof(path)))
        {
            continue;
        }
        listing.has_old_pages = false;
        bool is_listed = SDL_EnumerateDirectory(path, notes_list_entry, &listing);
        if (is_listed && listing.has_old_pages)
        {
            notes_convert_old_pages(notes, listing.section->name, path);
            listing.section->page_count = 0;
            is_listed = SDL_EnumerateDirectory(path, notes_list_entry, &listing);
        }
        if (!is_listed)
        {
            LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Listing notes in %s failed: %s", path, SDL_GetError());
        }
    }
    notes_sort(notes);
}

static const NotesSection* notes_find_section(const Notes* notes, const char* name)
{
    for (int section_index = 0; section_index < notes->section_count; ++section_index)
    {
        if (SDL_strcmp(notes->sections[section_index].name, name) == 0)
        {
            return &notes->sections[section_index];
        }
    }
    return NULL;
}

bool notes_has_page(const Notes* notes, const NotesKey* key)
{
    const NotesSection* section = notes_find_section(notes, key->section);
    for (int page_index = 0; section != NULL && page_index < section->page_count; ++page_index)
    {
        if (SDL_strcmp(section->pages[page_index], key->page) == 0)
        {
            return true;
        }
    }
    return false;
}

// Whether another section, or another page of the section, has this name. Ignores case on every platform, because
// Windows does. except is the current name of the item being renamed, or NULL.
static bool notes_is_name_taken(const Notes* notes, const char* section_name, const char* name, bool is_section, const char* except)
{
    const NotesSection* section = is_section ? NULL : notes_find_section(notes, section_name);
    const int count = is_section ? notes->section_count : section != NULL ? section->page_count : 0;
    for (int index = 0; index < count; ++index)
    {
        const char* other = is_section ? notes->sections[index].name : section->pages[index];
        if ((except == NULL || SDL_strcmp(other, except) != 0) && SDL_strcasecmp(other, name) == 0)
        {
            return true;
        }
    }
    return false;
}

// Marks

static void notes_remove_key(NotesKey* keys, int* count, int index)
{
    SDL_memmove(&keys[index], &keys[index + 1], (size_t)(*count - index - 1) * sizeof(*keys));
    --*count;
}

void notes_set_pinned(Notes* notes, const NotesKey* key, bool is_pinned)
{
    NotesMarks* marks = notes->marks;
    if (is_pinned == notes_is_pinned(notes, key))
    {
        return;
    }
    notes->message[0] = '\0';
    if (is_pinned)
    {
        if (marks->pin_count == NOTES_PIN_CAPACITY)
        {
            SDL_snprintf(notes->message, sizeof(notes->message), "Only %d sections and pages can be pinned.", NOTES_PIN_CAPACITY);
            return;
        }
        marks->pins[marks->pin_count++] = *key;
    }
    else
    {
        for (int pin_index = marks->pin_count - 1; pin_index >= 0; --pin_index)
        {
            if (notes_keys_equal(&marks->pins[pin_index], key))
            {
                notes_remove_key(marks->pins, &marks->pin_count, pin_index);
            }
        }
    }
    notes->marks_changed = true;
    notes_sort(notes);
}

static void notes_add_recent(Notes* notes, const NotesKey* key)
{
    NotesMarks* marks = notes->marks;
    int index = 0;
    while (index < marks->recent_count && !notes_keys_equal(&marks->recents[index], key))
    {
        ++index;
    }
    if (index == 0 && marks->recent_count > 0)
    {
        return; // Already the first.
    }
    if (index == marks->recent_count)
    {
        // New: takes a free place, or the oldest one's.
        marks->recent_count = SDL_min(marks->recent_count + 1, NOTES_RECENT_CAPACITY);
        index = marks->recent_count - 1;
    }
    SDL_memmove(&marks->recents[1], &marks->recents[0], (size_t)index * sizeof(marks->recents[0]));
    marks->recents[0] = *key;
    notes->marks_changed = true;
}

// Follows a rename in a list of keys, or drops the key when new_name is NULL. A section's key also covers its pages.
static bool notes_update_keys(NotesKey* keys, int* count, const NotesKey* key, const char* new_name)
{
    bool has_changed = false;
    for (int index = *count - 1; index >= 0; --index)
    {
        const bool is_section = key->page[0] == '\0';
        if (is_section ? SDL_strcmp(keys[index].section, key->section) != 0 : !notes_keys_equal(&keys[index], key))
        {
            continue;
        }
        has_changed = true;
        if (new_name == NULL)
        {
            notes_remove_key(keys, count, index);
        }
        else
        {
            SDL_strlcpy(is_section ? keys[index].section : keys[index].page, new_name, NOTES_NAME_CAPACITY);
        }
    }
    return has_changed;
}

static void notes_update_marks(Notes* notes, const NotesKey* key, const char* new_name)
{
    NotesMarks* marks = notes->marks;
    const bool have_pins_changed = notes_update_keys(marks->pins, &marks->pin_count, key, new_name);
    const bool have_recents_changed = notes_update_keys(marks->recents, &marks->recent_count, key, new_name);
    notes->marks_changed = notes->marks_changed || have_pins_changed || have_recents_changed;
}

// Page files

// Reads a page as UTF-8 text with LF line ends and no byte order mark. NULL with an SDL error when it cannot be read
// or is not text, for example UTF-16, which an edit here would damage.
static char* notes_read_text(const char* path)
{
    size_t length = 0;
    char* text = (char*)SDL_LoadFile(path, &length); // Adds a terminator.
    if (text == NULL)
    {
        return NULL;
    }
    const char* read = text;
    size_t remaining = length;
    if (length >= 3 && SDL_memcmp(text, "\xEF\xBB\xBF", 3) == 0)
    {
        read += 3;
        remaining -= 3;
    }
    const char* check = read;
    size_t check_remaining = remaining;
    while (check_remaining > 0)
    {
        const char* start = check;
        const Uint32 codepoint = SDL_StepUTF8(&check, &check_remaining);
        // SDL also returns the replacement character for bad bytes. A real one in the file is these three.
        const bool is_real_replacement = check - start == 3 && SDL_memcmp(start, "\xEF\xBF\xBD", 3) == 0;
        if (codepoint == 0 || (codepoint == SDL_INVALID_UNICODE_CODEPOINT && !is_real_replacement))
        {
            SDL_free(text);
            SDL_SetError("The file is not UTF-8 text");
            return NULL;
        }
    }
    char* write = text;
    for (const char* end = read + remaining; read < end; ++read)
    {
        if (*read == '\r')
        {
            if (read + 1 < end && read[1] == '\n')
            {
                continue;
            }
            *write++ = '\n';
            continue;
        }
        *write++ = *read;
    }
    *write = '\0';
    return text;
}

static void notes_remember_file(Notes* notes, const char* path)
{
    SDL_PathInfo info;
    SDL_zero(info);
    SDL_GetPathInfo(path, &info);
    notes->file_modify_time = info.modify_time;
    notes->file_size = info.size;
}

// Replaces the shown text. Takes ownership of text. Returns false when out of memory.
static bool notes_show_text(Notes* notes, const char* path, char* text)
{
    char* saved_text = SDL_strdup(text);
    if (saved_text == NULL)
    {
        SDL_free(text);
        return false;
    }
    SDL_free(notes->text);
    SDL_free(notes->saved_text);
    notes->text = text;
    notes->text_capacity = SDL_strlen(text) + 1;
    notes->saved_text = saved_text;
    notes->is_dirty = false;
    ++notes->text_revision;
    notes_remember_file(notes, path);
    return true;
}

// A page name in the section that nothing uses yet: "<page> (copy)", "<page> (copy 2)" and so on.
static bool notes_find_copy_key(const Notes* notes, const NotesKey* key, NotesKey* out_key)
{
    char stem[NOTES_NAME_CAPACITY - 16];
    SDL_utf8strlcpy(stem, key->page, sizeof(stem));
    for (int number = 1; number < 1000; ++number)
    {
        *out_key = *key;
        if (number == 1)
        {
            SDL_snprintf(out_key->page, sizeof(out_key->page), "%s (copy)", stem);
        }
        else
        {
            SDL_snprintf(out_key->page, sizeof(out_key->page), "%s (copy %d)", stem, number);
        }
        char path[NOTES_PATH_CAPACITY];
        if (!notes_path(notes, out_key, path, sizeof(path)))
        {
            return false;
        }
        if (!notes_path_exists(path))
        {
            return true;
        }
    }
    return false;
}

void notes_mark_edited(Notes* notes, Uint64 now_ns)
{
    notes->is_dirty = true;
    notes->next_save_ns = now_ns + NOTES_SAVE_DELAY_NS;
}

// Checklists

// Moves *position past the line that starts there. Returns its length without the line end.
static size_t notes_next_line(const char* text, size_t* position)
{
    const char* start = text + *position;
    const char* end = SDL_strchr(start, '\n');
    const size_t length = end != NULL ? (size_t)(end - start) : SDL_strlen(start);
    *position += length + (end != NULL ? 1 : 0);
    return length;
}

bool notes_parse_task(const char* line, size_t length, NotesTask* out_task)
{
    SDL_zerop(out_task);
    size_t index = 0;
    while (index < length && (line[index] == ' ' || line[index] == '\t'))
    {
        out_task->indentation += line[index] == '\t' ? 4 : 1;
        ++index;
    }
    // A bullet, or a number of up to nine digits with a dot or parenthesis.
    const size_t marker_start = index;
    while (index < length && index - marker_start < 9 && line[index] >= '0' && line[index] <= '9')
    {
        ++index;
    }
    const char* marker_ends = index > marker_start ? ".)" : "-*+";
    if (index >= length || SDL_strchr(marker_ends, line[index]) == NULL)
    {
        return false;
    }
    ++index;
    const size_t space_start = index;
    while (index < length && line[index] == ' ')
    {
        ++index;
    }
    if (index == space_start || length - index < 3 || line[index] != '[' || line[index + 2] != ']' ||
        (line[index + 1] != ' ' && line[index + 1] != 'x' && line[index + 1] != 'X') || (length - index > 3 && line[index + 3] != ' '))
    {
        return false;
    }
    out_task->mark_offset = index + 1;
    out_task->is_done = line[index + 1] != ' ';
    out_task->text_offset = SDL_min(index + 4, length);
    return true;
}

static bool notes_text_has_tasks(const char* text)
{
    size_t position = 0;
    while (text[position] != '\0')
    {
        const char* line = text + position;
        NotesTask task;
        if (notes_parse_task(line, notes_next_line(text, &position), &task))
        {
            return true;
        }
    }
    return false;
}

void notes_toggle_task(Notes* notes, size_t mark_position, Uint64 now_ns)
{
    char* mark = &notes->text[mark_position];
    *mark = *mark == ' ' ? 'x' : ' ';
    ++notes->text_revision;
    notes_mark_edited(notes, now_ns);
}

bool notes_add_task(Notes* notes, const char* text, Uint64 now_ns)
{
    while (*text == ' ')
    {
        ++text;
    }
    if (*text == '\0' || notes->text == NULL)
    {
        return false;
    }
    notes->message[0] = '\0';
    // After the last task, so text below the list stays below it.
    const size_t length = SDL_strlen(notes->text);
    size_t insert_position = length;
    size_t position = 0;
    while (position < length)
    {
        const char* line = notes->text + position;
        NotesTask task;
        if (notes_parse_task(line, notes_next_line(notes->text, &position), &task))
        {
            insert_position = position;
        }
    }
    const bool needs_line_end_before = insert_position > 0 && notes->text[insert_position - 1] != '\n';
    const bool needs_line_end_after = insert_position < length;
    const char* before = needs_line_end_before ? "\n- [ ] " : "- [ ] ";
    const size_t capacity = length + SDL_strlen(before) + SDL_strlen(text) + (needs_line_end_after ? 1 : 0) + 1;
    char* new_text = (char*)SDL_malloc(capacity);
    if (new_text == NULL)
    {
        SDL_strlcpy(notes->message, "Out of memory, the item was not added.", sizeof(notes->message));
        return false;
    }
    SDL_memcpy(new_text, notes->text, insert_position);
    SDL_snprintf(new_text + insert_position, capacity - insert_position, "%s%s%s%s", before, text, needs_line_end_after ? "\n" : "",
                 notes->text + insert_position);
    SDL_free(notes->text);
    notes->text = new_text;
    notes->text_capacity = capacity;
    ++notes->text_revision;
    notes_mark_edited(notes, now_ns);
    return true;
}

// Ceiling: flushes to disk on the main thread, which can delay a video frame just after typing stops. Upgrade: write
// on a worker thread, which then has to finish before a rename, a delete or quitting.
bool notes_save(Notes* notes)
{
    if (!notes->is_dirty)
    {
        return true;
    }
    char* saved_text = NULL;
    char* disk_text = NULL;
    bool is_saved = false;
    char path[NOTES_PATH_CAPACITY];
    char folder[NOTES_PATH_CAPACITY];
    NotesKey target = notes->open;
    const NotesKey section_key = notes_key(notes->open.section, "");
    if (!notes_path(notes, &target, path, sizeof(path)) || !notes_path(notes, &section_key, folder, sizeof(folder)))
    {
        SDL_SetError("The path is too long");
        goto cleanup;
    }
    saved_text = SDL_strdup(notes->text);
    if (saved_text == NULL)
    {
        goto cleanup;
    }

    // Ceiling: another instance that saves between this check and the rename is overwritten, a window of
    // milliseconds. Upgrade: hold a lock file around both.
    bool is_copy = false;
    if (notes_path_exists(path))
    {
        disk_text = notes_read_text(path);
        if (disk_text == NULL)
        {
            goto cleanup; // Overwriting it unseen could lose someone's text. Tried again later.
        }
        if (SDL_strcmp(disk_text, notes->saved_text) != 0 && SDL_strcmp(disk_text, notes->text) != 0)
        {
            is_copy = true;
            if (!notes_find_copy_key(notes, &notes->open, &target) || !notes_path(notes, &target, path, sizeof(path)))
            {
                SDL_SetError("No free name for a copy");
                goto cleanup;
            }
        }
    }
    // Another instance may have deleted or renamed the section. The text matters more, so it comes back.
    if (!SDL_CreateDirectory(folder) || !settings_write_file(path, notes->text, SDL_strlen(notes->text)))
    {
        goto cleanup;
    }
    is_saved = true;
    SDL_free(notes->saved_text);
    notes->saved_text = saved_text;
    saved_text = NULL;
    notes->is_dirty = false;
    notes->save_error[0] = '\0';
    notes_remember_file(notes, path);
    LOG_VERBOSE(LOG_CHANNEL_DIAGNOSTICS, "Note saved to %s", path);
    if (is_copy)
    {
        LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "The page changed outside this window, saved this text as %s", path);
        SDL_snprintf(notes->message, sizeof(notes->message), "\"%s\" was changed outside this window. Your text is in \"%s\".",
                     notes->open.page, target.page);
        notes->open = target;
        notes_add_recent(notes, &target);
        notes_list(notes);
    }

cleanup:
    if (!is_saved)
    {
        if (notes->save_error[0] == '\0') // Once, not on every retry.
        {
            LOG_ERROR(LOG_CHANNEL_DIAGNOSTICS, "Saving note %s failed: %s", path, SDL_GetError());
        }
        SDL_snprintf(notes->save_error, sizeof(notes->save_error), "Not saved, trying again: %s", SDL_GetError());
    }
    SDL_free(saved_text);
    SDL_free(disk_text);
    return is_saved;
}

void notes_save_if_due(Notes* notes, Uint64 now_ns, bool is_forced)
{
    if (!notes->is_dirty || (now_ns < notes->next_save_ns && !(is_forced && notes->save_error[0] == '\0')))
    {
        return;
    }
    if (!notes_save(notes))
    {
        notes->next_save_ns = now_ns + NOTES_SAVE_RETRY_NS;
    }
}

// Actions

// Clears the message, saves the open page and lists the folder, so checks see what is on disk now.
static bool notes_begin_action(Notes* notes)
{
    notes->message[0] = '\0';
    if (!notes_save(notes))
    {
        SDL_strlcpy(notes->message, "The open page can't be saved, so it stays open.", sizeof(notes->message));
        return false;
    }
    notes_list(notes);
    return true;
}

static bool notes_fail(Notes* notes, const char* action)
{
    LOG_WARNING(LOG_CHANNEL_DIAGNOSTICS, "Notes: %s failed: %s", action, SDL_GetError());
    SDL_snprintf(notes->message, sizeof(notes->message), "%s failed: %s", action, SDL_GetError());
    return false;
}

bool notes_open_page(Notes* notes, const NotesKey* requested_key)
{
    const NotesKey key = *requested_key; // The caller's may point into a list that changes below.
    if (notes->text != NULL && notes_keys_equal(&notes->open, &key))
    {
        return true;
    }
    notes->message[0] = '\0';
    if (!notes_save(notes))
    {
        SDL_strlcpy(notes->message, "The open page can't be saved, so it stays open.", sizeof(notes->message));
        return false;
    }
    char path[NOTES_PATH_CAPACITY];
    if (!notes_path(notes, &key, path, sizeof(path)))
    {
        SDL_SetError("The path is too long");
        return notes_fail(notes, "Opening the page");
    }
    char* text = notes_read_text(path);
    if (text == NULL || !notes_show_text(notes, path, text))
    {
        return notes_fail(notes, "Opening the page");
    }
    notes->open = key;
    notes->is_checklist = notes_text_has_tasks(notes->text);
    notes_add_recent(notes, &key);
    return true;
}

bool notes_add_section(Notes* notes, const char* name)
{
    char clean_name[NOTES_NAME_CAPACITY];
    const char* problem = notes_clean_name(name, true, clean_name, sizeof(clean_name));
    if (!notes_begin_action(notes))
    {
        return false;
    }
    if (problem == NULL && notes_is_name_taken(notes, "", clean_name, true, NULL))
    {
        problem = "There already is a section with that name.";
    }
    if (problem != NULL)
    {
        SDL_strlcpy(notes->message, problem, sizeof(notes->message));
        return false;
    }
    const NotesKey key = notes_key(clean_name, "");
    char path[NOTES_PATH_CAPACITY];
    if (!notes_path(notes, &key, path, sizeof(path)))
    {
        SDL_SetError("The path is too long");
        return notes_fail(notes, "Adding the section");
    }
    if (!SDL_CreateDirectory(path)) // Creates the folders above it too.
    {
        return notes_fail(notes, "Adding the section");
    }
    notes_list(notes);
    return true;
}

bool notes_add_page(Notes* notes, const char* section, const char* name)
{
    char clean_name[NOTES_NAME_CAPACITY];
    const char* problem = notes_clean_name(name, false, clean_name, sizeof(clean_name));
    const NotesKey section_key = notes_key(section, ""); // section may point into the list, which changes below.
    if (!notes_begin_action(notes))
    {
        return false;
    }
    if (problem == NULL && notes_find_section(notes, section_key.section) == NULL)
    {
        problem = "The section is gone.";
    }
    if (problem == NULL && notes_is_name_taken(notes, section_key.section, clean_name, false, NULL))
    {
        problem = "This section already has a page with that name.";
    }
    if (problem != NULL)
    {
        SDL_strlcpy(notes->message, problem, sizeof(notes->message));
        return false;
    }
    const NotesKey key = notes_key(section_key.section, clean_name);
    char path[NOTES_PATH_CAPACITY];
    if (!notes_path(notes, &key, path, sizeof(path)))
    {
        SDL_SetError("The path is too long");
        return notes_fail(notes, "Adding the page");
    }
    if (!settings_write_file(path, "", 0))
    {
        return notes_fail(notes, "Adding the page");
    }
    notes_list(notes);
    return notes_open_page(notes, &key);
}

bool notes_rename(Notes* notes, const NotesKey* requested_key, const char* new_name)
{
    const NotesKey key = *requested_key;
    const bool is_section = key.page[0] == '\0';
    const char* old_name = is_section ? key.section : key.page;
    char clean_name[NOTES_NAME_CAPACITY];
    const char* problem = notes_clean_name(new_name, is_section, clean_name, sizeof(clean_name));
    if (!notes_begin_action(notes))
    {
        return false;
    }
    if (problem == NULL && SDL_strcmp(old_name, clean_name) == 0)
    {
        return true;
    }
    if (problem == NULL && notes_is_name_taken(notes, key.section, clean_name, is_section, old_name))
    {
        problem = is_section ? "There already is a section with that name." : "This section already has a page with that name.";
    }
    if (problem != NULL)
    {
        SDL_strlcpy(notes->message, problem, sizeof(notes->message));
        return false;
    }
    NotesKey new_key = key;
    SDL_strlcpy(is_section ? new_key.section : new_key.page, clean_name, NOTES_NAME_CAPACITY);
    char old_path[NOTES_PATH_CAPACITY];
    char new_path[NOTES_PATH_CAPACITY];
    if (!notes_path(notes, &key, old_path, sizeof(old_path)) || !notes_path(notes, &new_key, new_path, sizeof(new_path)))
    {
        SDL_SetError("The path is too long");
        return notes_fail(notes, "Renaming");
    }
    // The rename would replace a file that the list leaves out, such as a folder named like a page. A name that only
    // changes case finds itself on Windows, and the list was checked for others.
    if (SDL_strcasecmp(old_name, clean_name) != 0 && notes_path_exists(new_path))
    {
        SDL_SetError("Something with that name is in the folder");
        return notes_fail(notes, "Renaming");
    }
    if (!SDL_RenamePath(old_path, new_path))
    {
        return notes_fail(notes, "Renaming");
    }
    int open_count = 1;
    notes_update_keys(&notes->open, &open_count, &key, clean_name);
    notes_update_marks(notes, &key, clean_name);
    notes_list(notes);
    return true;
}

bool notes_delete(Notes* notes, const NotesKey* requested_key)
{
    const NotesKey key = *requested_key;
    const bool is_section = key.page[0] == '\0';
    if (!notes_begin_action(notes))
    {
        return false;
    }
    char old_path[NOTES_PATH_CAPACITY];
    char deleted_folder[NOTES_PATH_CAPACITY];
    char new_path[NOTES_PATH_CAPACITY + 2 * NOTES_NAME_CAPACITY + 32];
    const int folder_length = SDL_snprintf(deleted_folder, sizeof(deleted_folder), "%s/" NOTES_DELETED_FOLDER, notes->folder);
    if (!notes_path(notes, &key, old_path, sizeof(old_path)) || folder_length <= 0 || (size_t)folder_length >= sizeof(deleted_folder))
    {
        SDL_SetError("The path is too long");
        return notes_fail(notes, "Deleting");
    }
    if (!SDL_CreateDirectory(deleted_folder))
    {
        return notes_fail(notes, "Deleting");
    }
    int number = 1;
    do
    {
        char suffix[16] = "";
        if (number > 1)
        {
            SDL_snprintf(suffix, sizeof(suffix), " (%d)", number);
        }
        if (is_section)
        {
            SDL_snprintf(new_path, sizeof(new_path), "%s/%s%s", deleted_folder, key.section, suffix);
        }
        else
        {
            SDL_snprintf(new_path, sizeof(new_path), "%s/%s - %s%s" NOTES_PAGE_EXTENSION, deleted_folder, key.section, key.page, suffix);
        }
        ++number;
    } while (notes_path_exists(new_path));
    if (!SDL_RenamePath(old_path, new_path))
    {
        return notes_fail(notes, "Deleting");
    }
    LOG_INFO(LOG_CHANNEL_DIAGNOSTICS, "Moved %s to %s", old_path, new_path);
    if (SDL_strcmp(notes->open.section, key.section) == 0 && (is_section || SDL_strcmp(notes->open.page, key.page) == 0))
    {
        notes_close_page(notes);
    }
    notes_update_marks(notes, &key, NULL);
    notes_list(notes);
    return true;
}

void notes_poll(Notes* notes, Uint64 now_ns)
{
    if (notes->folder[0] == '\0' || now_ns < notes->next_poll_ns)
    {
        return;
    }
    const bool is_first = notes->next_poll_ns == 0;
    notes->next_poll_ns = now_ns + NOTES_POLL_INTERVAL_NS;
    notes_list(notes);
    if (is_first)
    {
        for (int recent_index = 0; recent_index < notes->marks->recent_count; ++recent_index)
        {
            if (notes_has_page(notes, &notes->marks->recents[recent_index]))
            {
                notes_open_page(notes, &notes->marks->recents[recent_index]);
                break;
            }
        }
        return;
    }
    if (notes->text == NULL || notes->is_dirty)
    {
        return; // notes_save compares an edited page with its file.
    }
    char path[NOTES_PATH_CAPACITY];
    SDL_PathInfo info;
    if (!notes_path(notes, &notes->open, path, sizeof(path)))
    {
        return;
    }
    if (!SDL_GetPathInfo(path, &info))
    {
        SDL_snprintf(notes->message, sizeof(notes->message), "\"%s\" was renamed or deleted outside this window.", notes->open.page);
        notes_close_page(notes);
        return;
    }
    if (info.modify_time == notes->file_modify_time && info.size == notes->file_size)
    {
        return;
    }
    char* text = notes_read_text(path);
    if (text == NULL)
    {
        return; // Possibly half written. Tried again at the next poll.
    }
    if (SDL_strcmp(text, notes->saved_text) == 0)
    {
        SDL_free(text);
        notes_remember_file(notes, path);
        return;
    }
    notes_show_text(notes, path, text);
}
