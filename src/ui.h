// The look of every panel: colors, sizes and fonts in one place, and the widgets ImGui does not have.
//
// Nothing else sets a color or picks a font, so a new panel looks like the others without doing anything.
#pragma once

#define CIMGUI_DEFINE_ENUMS_AND_STRUCTS
#include "cimgui.h"

#include <stdbool.h>
#include <stddef.h>

// Colors with a meaning. Everything else comes from the ImGui style that ui_apply_theme fills.
typedef enum UiColor
{
    UI_COLOR_ACCENT = 0,
    UI_COLOR_NOTICE,
    UI_COLOR_GOOD,
    UI_COLOR_WARNING,
    UI_COLOR_ERROR,
    UI_COLOR_COUNT
} UiColor;

// Line drawings beside the sections of the settings and in window headers.
typedef enum UiGlyph
{
    UI_GLYPH_VIDEO = 0,
    UI_GLYPH_AUDIO,
    UI_GLYPH_COLOR,
    UI_GLYPH_PICTURE,
    UI_GLYPH_WINDOW,
    UI_GLYPH_SCREENSHOTS,
    UI_GLYPH_UPDATES,
    UI_GLYPH_STATUS,
    UI_GLYPH_PIN,
    UI_GLYPH_CLOSE
} UiGlyph;

// App icons of the icon column.
typedef enum UiAppIcon
{
    UI_APP_ICON_SETTINGS = 0,
    UI_APP_ICON_LOG,
    UI_APP_ICON_NOTES
} UiAppIcon;

// Fills an unscaled style. main.c scales a copy of it.
void ui_apply_theme(ImGuiStyle* style);
// Call once, after the ImGui context exists. A font that does not load falls back to ImGui's own.
void ui_load_fonts(void);

// The UI scale main.c applied, for sizes the style does not cover.
float ui_scale(void);
ImVec4_c ui_color(UiColor color); // For text. Lighter in a see-through panel.

// Around the contents of a panel that shows the video behind it. Fades the background of controls and lightens the text.
// The caller fades the window's own background.
void ui_begin_see_through(float opacity);
void ui_end_see_through(void);

// Fonts. Sizes are unscaled, in the pixels of an em square as in CSS. End each with igPopFont.
void ui_push_title_font(float size);
void ui_push_monospace_font(void);

// Text
void ui_page_title(const char* text);
void ui_section_title(const char* text);
void ui_hint(const char* text); // Small gray text that wraps.
void ui_space(float height);    // Unscaled.

// Rows: a label on the left, the control at the right edge and a line below. ui_row_begin and ui_row_end wrap a
// control of your own, placed with ui_row_place. The other functions are whole rows.
void ui_row_begin(const char* label);
void ui_row_place(float width, float height); // Moves the cursor to where the control starts. Scaled.
float ui_row_control_width(float wanted_width); // Unscaled in, scaled out, and never over the label.
void ui_row_end(void);
bool ui_row_checkbox(const char* label, bool* value);
bool ui_row_slider_int(const char* label, int* value, int minimum, int maximum, const char* format);
// default_value adds a Reset button while the value differs from it. NULL leaves it out.
bool ui_row_slider_float(const char* label, float* value, float minimum, float maximum, const char* format,
                         const float* default_value);
// Whether the slider of a row was held since the last call. While it is, its row stays solid in a window faded with
// ImGuiStyleVar_Alpha.
bool ui_take_slider_drag(void);
bool ui_row_input_text(const char* label, const char* hint, char* text, size_t text_size);
void ui_row_text(const char* label, const char* text); // Text that does not fit goes below its row.
// Like igBeginCombo: fill the list and call igEndCombo only when it returns true. Always call ui_row_end after it.
bool ui_row_combo_begin(const char* label, const char* preview);

// Controls without a row. Widths are scaled.
bool ui_slider_int(const char* id, int* value, int minimum, int maximum, const char* format, float width);
bool ui_checkbox(const char* label, bool* value);
float ui_checkbox_size(void); // Scaled.
bool ui_glyph_button(const char* id, UiGlyph glyph, bool is_on); // Accent color while it is on.
bool ui_navigation_item(const char* label, UiGlyph glyph, bool is_selected, bool has_mark);
// A clickable app icon with a dot beside it while is_open. size is scaled.
bool ui_app_icon_button(const char* id, UiAppIcon icon, float size, bool is_open);
