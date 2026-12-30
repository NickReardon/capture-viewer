#include "ui.h"

#include "embedded_files.h"
#include "log.h"

#include <SDL3/SDL.h>

static const ImVec2_c ui_zero_size = {0.0f, 0.0f};

// ImGui sizes a font by the height from its ascender to its descender. Everything else, CSS and Windows included, sizes it
// by its em square, and so do we. These turn one into the other, from the fonts' own metrics.
#define UI_TEXT_FONT_SIZE(size) ((size) * 2478.0f / 2048.0f)      // Inter
#define UI_MONOSPACE_FONT_SIZE(size) ((size) * 1320.0f / 1000.0f) // JetBrains Mono

#define UI_FONT_SIZE UI_TEXT_FONT_SIZE(14.0f)
#define UI_SMALL_FONT_SIZE 13.0f
#define UI_LOG_FONT_SIZE 12.5f
#define UI_ROW_HEIGHT 44.0f
#define UI_SLIDER_WIDTH 220.0f
#define UI_SLIDER_VALUE_WIDTH 62.0f
#define UI_SLIDER_KNOB_SIZE 16.0f

// Theme

#define UI_RGB(hex)                                                                                                     \
    {(float)(((hex) >> 16) & 0xFF) / 255.0f, (float)(((hex) >> 8) & 0xFF) / 255.0f, (float)((hex) & 0xFF) / 255.0f, 1.0f}

static const ImVec4_c ui_colors[UI_COLOR_COUNT] = {
    [UI_COLOR_ACCENT] = UI_RGB(0x4FA3A5),  [UI_COLOR_NOTICE] = UI_RGB(0x7CC4C5), [UI_COLOR_GOOD] = UI_RGB(0x7FCF97),
    [UI_COLOR_WARNING] = UI_RGB(0xE8B75A), [UI_COLOR_ERROR] = UI_RGB(0xF0776C),
};

static const ImVec4_c ui_background = UI_RGB(0x1C2329);
static const ImVec4_c ui_field = UI_RGB(0x263038);
static const ImVec4_c ui_field_hovered = UI_RGB(0x2E3A43);
static const ImVec4_c ui_selection = UI_RGB(0x2C474E);
static const ImVec4_c ui_selection_hovered = UI_RGB(0x34535B);
static const ImVec4_c ui_track = UI_RGB(0x3D4A54);
static const ImVec4_c ui_text = UI_RGB(0xE6ECEF);
static const ImVec4_c ui_text_dim = UI_RGB(0x92A0A9);
static const ImVec4_c ui_white = {1.0f, 1.0f, 1.0f, 1.0f};
static const ImVec4_c ui_clear = {0.0f, 0.0f, 0.0f, 0.0f};

static ImVec4_c ui_with_alpha(ImVec4_c color, float alpha)
{
    color.w = alpha;
    return color;
}

// Through ImGui, so a faded panel fades what is drawn here too.
static ImU32 ui_pack(ImVec4_c color)
{
    return igGetColorU32_Vec4(color);
}

// Set between ui_begin_see_through and ui_end_see_through. UI thread only.
static bool ui_is_see_through;

// Text colors, lighter where the video shows through the panel. The hue still tells them apart.
static ImVec4_c ui_text_shade(ImVec4_c color)
{
    if (ui_is_see_through)
    {
        const float share = 0.6f;
        color.x += (1.0f - color.x) * share;
        color.y += (1.0f - color.y) * share;
        color.z += (1.0f - color.z) * share;
    }
    return color;
}

ImVec4_c ui_color(UiColor color)
{
    return ui_text_shade(ui_colors[color]);
}

void ui_begin_see_through(float opacity)
{
    ui_is_see_through = opacity < 1.0f;
    igPushStyleColor_Vec4(ImGuiCol_FrameBg, ui_with_alpha(ui_field, opacity));
    igPushStyleColor_Vec4(ImGuiCol_Button, ui_with_alpha(ui_field, opacity));
    igPushStyleColor_Vec4(ImGuiCol_TextDisabled, ui_text_shade(ui_text_dim));
}

void ui_end_see_through(void)
{
    igPopStyleColor(3);
    ui_is_see_through = false;
}

float ui_scale(void)
{
    return igGetStyle()->FontScaleDpi;
}

void ui_apply_theme(ImGuiStyle* style)
{
    igStyleColorsDark(style); // For the few colors not set below.
    style->FontSizeBase = UI_FONT_SIZE;
    style->WindowPadding.x = 16.0f;
    style->WindowPadding.y = 14.0f;
    style->FramePadding.x = 10.0f;
    style->FramePadding.y = 5.0f;
    style->ItemSpacing.x = 10.0f;
    style->ItemSpacing.y = 8.0f;
    style->WindowRounding = 3.0f;
    style->ChildRounding = 0.0f;
    style->PopupRounding = 3.0f;
    style->FrameRounding = 3.0f;
    style->GrabRounding = 3.0f;
    style->ScrollbarRounding = 3.0f;
    style->TabRounding = 3.0f;
    style->ScrollbarSize = 12.0f;
    style->WindowBorderSize = 1.0f;
    style->PopupBorderSize = 1.0f;
    style->FrameBorderSize = 0.0f;
    style->GrabMinSize = UI_SLIDER_KNOB_SIZE;

    ImVec4_c* colors = style->Colors;
    const ImVec4_c accent = ui_colors[UI_COLOR_ACCENT];
    colors[ImGuiCol_Text] = ui_text;
    colors[ImGuiCol_TextDisabled] = ui_text_dim;
    colors[ImGuiCol_TextLink] = ui_colors[UI_COLOR_NOTICE];
    colors[ImGuiCol_TextSelectedBg] = ui_with_alpha(accent, 0.45f);
    colors[ImGuiCol_InputTextCursor] = ui_text;
    colors[ImGuiCol_WindowBg] = ui_background;
    colors[ImGuiCol_ChildBg] = ui_clear;
    colors[ImGuiCol_PopupBg] = ui_field;
    colors[ImGuiCol_Border] = ui_with_alpha(ui_white, 0.11f);
    colors[ImGuiCol_Separator] = ui_with_alpha(ui_white, 0.08f);
    colors[ImGuiCol_SeparatorHovered] = ui_with_alpha(accent, 0.6f);
    colors[ImGuiCol_SeparatorActive] = accent;
    colors[ImGuiCol_TitleBg] = ui_background;
    colors[ImGuiCol_TitleBgActive] = ui_background;
    colors[ImGuiCol_TitleBgCollapsed] = ui_background;
    colors[ImGuiCol_FrameBg] = ui_field;
    colors[ImGuiCol_FrameBgHovered] = ui_field_hovered;
    colors[ImGuiCol_FrameBgActive] = ui_field_hovered;
    colors[ImGuiCol_CheckMark] = ui_white;
    colors[ImGuiCol_CheckboxSelectedBg] = accent;
    colors[ImGuiCol_SliderGrab] = ui_white;
    colors[ImGuiCol_SliderGrabActive] = ui_white;
    colors[ImGuiCol_Button] = ui_field;
    colors[ImGuiCol_ButtonHovered] = ui_selection;
    colors[ImGuiCol_ButtonActive] = ui_selection_hovered;
    colors[ImGuiCol_Header] = ui_selection;
    colors[ImGuiCol_HeaderHovered] = ui_selection_hovered;
    colors[ImGuiCol_HeaderActive] = ui_selection_hovered;
    colors[ImGuiCol_ScrollbarBg] = ui_clear;
    colors[ImGuiCol_ScrollbarGrab] = ui_track;
    colors[ImGuiCol_ScrollbarGrabHovered] = ui_text_dim;
    colors[ImGuiCol_ScrollbarGrabActive] = ui_text_dim;
    colors[ImGuiCol_ResizeGrip] = ui_clear;
    colors[ImGuiCol_ResizeGripHovered] = ui_with_alpha(accent, 0.6f);
    colors[ImGuiCol_ResizeGripActive] = accent;
    colors[ImGuiCol_NavCursor] = accent;
}

// Fonts. ImGui keeps them until its context goes. NULL means the current font.

static ImFont* ui_title_font;
static ImFont* ui_monospace_font;

static ImFont* ui_load_font(const EmbeddedFont* font)
{
    ImFontConfig* config = ImFontConfig_ImFontConfig();
    if (config == NULL)
    {
        return NULL;
    }
    config->FontDataOwnedByAtlas = false; // Part of the executable. ImGui only reads it.
    SDL_strlcpy(config->Name, font->name, sizeof(config->Name));
    ImFont* loaded =
        ImFontAtlas_AddFontFromMemoryTTF(igGetIO_Nil()->Fonts, (void*)font->data, font->size, 0.0f, config, NULL);
    ImFontConfig_destroy(config);
    if (loaded == NULL)
    {
        LOG_WARNING(LOG_CHANNEL_RENDER, "Font %s failed to load, using a built-in one", font->name);
    }
    return loaded;
}

void ui_load_fonts(void)
{
    ImGuiIO* io = igGetIO_Nil();
    io->FontDefault = ui_load_font(&embedded_font_text);
    if (io->FontDefault == NULL)
    {
        io->FontDefault = ImFontAtlas_AddFontDefaultVector(io->Fonts, NULL);
    }
    ui_title_font = ui_load_font(&embedded_font_title);
    ui_monospace_font = ui_load_font(&embedded_font_monospace);
}

void ui_push_title_font(float size)
{
    igPushFont(ui_title_font, UI_TEXT_FONT_SIZE(size));
}

void ui_push_monospace_font(void)
{
    igPushFont(ui_monospace_font, UI_MONOSPACE_FONT_SIZE(UI_LOG_FONT_SIZE));
}

// Text

void ui_page_title(const char* text)
{
    ui_push_title_font(24.0f);
    igTextUnformatted(text, NULL);
    igPopFont();
}

void ui_section_title(const char* text)
{
    ui_space(6.0f);
    ui_push_title_font(UI_SMALL_FONT_SIZE);
    igPushStyleColor_Vec4(ImGuiCol_Text, ui_color(UI_COLOR_ACCENT));
    igTextUnformatted(text, NULL);
    igPopStyleColor(1);
    igPopFont();
}

void ui_hint(const char* text)
{
    igSetCursorPosY(igGetCursorPosY() + 3.0f * ui_scale()); // Off the line of a row above.
    igPushFont(NULL, UI_TEXT_FONT_SIZE(UI_SMALL_FONT_SIZE));
    igPushStyleColor_Vec4(ImGuiCol_Text, ui_text_shade(ui_text_dim));
    igPushTextWrapPos(0.0f);
    igTextUnformatted(text, NULL);
    igPopTextWrapPos();
    igPopStyleColor(1);
    igPopFont();
}

void ui_space(float height)
{
    const ImVec2_c size = {0.0f, height * ui_scale()};
    igDummy(size);
}

// Glyphs. Shapes rather than an icon font, so they stay sharp at any UI scale and need no extra file. Points are on a
// 24 x 24 grid.
// Ceiling: tedious past about a dozen. Upgrade: a subset icon font embedded like the text fonts.

typedef struct UiPen
{
    ImDrawList* draw_list;
    ImVec2_c origin;
    float unit;
    float thickness;
    ImU32 color;
} UiPen;

static ImVec2_c pen_point(const UiPen* pen, float x, float y)
{
    const ImVec2_c point = {pen->origin.x + x * pen->unit, pen->origin.y + y * pen->unit};
    return point;
}

static void pen_line(const UiPen* pen, float x1, float y1, float x2, float y2)
{
    ImDrawList_AddLine(pen->draw_list, pen_point(pen, x1, y1), pen_point(pen, x2, y2), pen->color, pen->thickness, 0);
}

static void pen_rectangle(const UiPen* pen, float x1, float y1, float x2, float y2, float rounding)
{
    ImDrawList_AddRect(pen->draw_list, pen_point(pen, x1, y1), pen_point(pen, x2, y2), pen->color, rounding * pen->unit,
                       pen->thickness, 0);
}

static void pen_circle(const UiPen* pen, float x, float y, float radius)
{
    ImDrawList_AddCircle(pen->draw_list, pen_point(pen, x, y), radius * pen->unit, pen->color, 0, pen->thickness, 0);
}

static void pen_polyline(const UiPen* pen, const float (*points)[2], int point_count, bool is_closed)
{
    for (int point_index = 0; point_index < point_count; ++point_index)
    {
        ImDrawList_PathLineTo(pen->draw_list, pen_point(pen, points[point_index][0], points[point_index][1]));
    }
    ImDrawList_PathStroke(pen->draw_list, pen->color, pen->thickness, is_closed ? ImDrawFlags_Closed : 0);
}

static void ui_draw_glyph(ImDrawList* draw_list, UiGlyph glyph, ImVec2_c origin, float size, ImU32 color)
{
    const UiPen pen = {draw_list, origin, size / 24.0f, size / 24.0f * 1.7f, color};
    switch (glyph)
    {
    case UI_GLYPH_VIDEO:
        pen_rectangle(&pen, 3.0f, 4.0f, 21.0f, 17.0f, 2.0f);
        pen_line(&pen, 8.0f, 21.0f, 16.0f, 21.0f);
        break;
    case UI_GLYPH_AUDIO:
    {
        static const float speaker[][2] = {{3.0f, 9.5f},   {7.0f, 9.5f},  {12.0f, 5.5f},
                                           {12.0f, 18.5f}, {7.0f, 14.5f}, {3.0f, 14.5f}};
        pen_polyline(&pen, speaker, (int)SDL_arraysize(speaker), true);
        for (int wave_index = 0; wave_index < 2; ++wave_index)
        {
            const float radius = (wave_index == 0 ? 4.0f : 8.0f) * pen.unit;
            ImDrawList_PathArcTo(draw_list, pen_point(&pen, 12.5f, 12.0f), radius, -0.75f, 0.75f, 0);
            ImDrawList_PathStroke(draw_list, color, pen.thickness, 0);
        }
        break;
    }
    case UI_GLYPH_COLOR: // A drop.
        ImDrawList_PathLineTo(draw_list, pen_point(&pen, 12.0f, 3.0f));
        ImDrawList_PathBezierCubicCurveTo(draw_list, pen_point(&pen, 15.0f, 7.0f), pen_point(&pen, 18.0f, 11.0f),
                                          pen_point(&pen, 18.0f, 15.0f), 0);
        ImDrawList_PathArcTo(draw_list, pen_point(&pen, 12.0f, 15.0f), 6.0f * pen.unit, 0.0f, SDL_PI_F, 0);
        ImDrawList_PathBezierCubicCurveTo(draw_list, pen_point(&pen, 6.0f, 11.0f), pen_point(&pen, 9.0f, 7.0f),
                                          pen_point(&pen, 12.0f, 3.0f), 0);
        ImDrawList_PathStroke(draw_list, color, pen.thickness, 0);
        break;
    case UI_GLYPH_PICTURE: // Two sliders.
        pen_line(&pen, 3.0f, 8.0f, 12.5f, 8.0f);
        pen_circle(&pen, 15.0f, 8.0f, 2.5f);
        pen_line(&pen, 17.5f, 8.0f, 21.0f, 8.0f);
        pen_line(&pen, 3.0f, 16.0f, 6.5f, 16.0f);
        pen_circle(&pen, 9.0f, 16.0f, 2.5f);
        pen_line(&pen, 11.5f, 16.0f, 21.0f, 16.0f);
        break;
    case UI_GLYPH_WINDOW:
        pen_rectangle(&pen, 3.0f, 4.0f, 21.0f, 20.0f, 2.0f);
        pen_line(&pen, 3.0f, 9.0f, 21.0f, 9.0f);
        break;
    case UI_GLYPH_SCREENSHOTS: // A camera.
    {
        static const float body[][2] = {{3.0f, 7.0f},   {7.5f, 7.0f},  {9.0f, 4.5f},  {15.0f, 4.5f},
                                        {16.5f, 7.0f}, {21.0f, 7.0f}, {21.0f, 19.5f}, {3.0f, 19.5f}};
        pen_polyline(&pen, body, (int)SDL_arraysize(body), true);
        pen_circle(&pen, 12.0f, 13.0f, 3.5f);
        break;
    }
    case UI_GLYPH_UPDATES: // An arrow up to a line.
    {
        static const float head[][2] = {{7.0f, 13.0f}, {12.0f, 8.0f}, {17.0f, 13.0f}};
        pen_line(&pen, 5.0f, 4.0f, 19.0f, 4.0f);
        pen_line(&pen, 12.0f, 8.0f, 12.0f, 20.0f);
        pen_polyline(&pen, head, (int)SDL_arraysize(head), false);
        break;
    }
    case UI_GLYPH_STATUS: // A pulse.
    {
        static const float pulse[][2] = {{3.0f, 12.0f},  {7.5f, 12.0f},  {10.0f, 5.0f},
                                         {14.0f, 19.0f}, {16.5f, 12.0f}, {21.0f, 12.0f}};
        pen_polyline(&pen, pulse, (int)SDL_arraysize(pulse), false);
        break;
    }
    case UI_GLYPH_PIN: // A pushpin.
    {
        static const float head[][2] = {{9.0f, 3.5f},   {15.0f, 3.5f}, {14.5f, 10.0f},
                                        {18.0f, 14.5f}, {6.0f, 14.5f}, {9.5f, 10.0f}};
        pen_polyline(&pen, head, (int)SDL_arraysize(head), true);
        pen_line(&pen, 12.0f, 14.5f, 12.0f, 21.5f);
        break;
    }
    case UI_GLYPH_CLOSE:
        pen_line(&pen, 6.0f, 6.0f, 18.0f, 18.0f);
        pen_line(&pen, 18.0f, 6.0f, 6.0f, 18.0f);
        break;
    default:
        break;
    }
}

// Controls

// ImGui handles the mouse, the keyboard and Ctrl+click to type. Only the drawing is ours: a thin track and a round
// knob at the place where ImGui puts its own.
static bool ui_slider(const char* id, ImGuiDataType type, void* value, const void* minimum, const void* maximum,
                      const char* format, float fraction, float integer_steps, float width)
{
    const float scale = ui_scale();
    const bool is_typing = igTempInputIsActive(igGetID_Str(id));
    ImDrawList* draw_list = igGetWindowDrawList();
    igSetNextItemWidth(width);
    if (!is_typing)
    {
        igPushStyleColor_Vec4(ImGuiCol_Text, ui_clear);
        igPushStyleColor_Vec4(ImGuiCol_FrameBg, ui_clear);
        igPushStyleColor_Vec4(ImGuiCol_FrameBgHovered, ui_clear);
        igPushStyleColor_Vec4(ImGuiCol_FrameBgActive, ui_clear);
        igPushStyleColor_Vec4(ImGuiCol_SliderGrab, ui_clear);
        igPushStyleColor_Vec4(ImGuiCol_SliderGrabActive, ui_clear);
    }
    const bool has_changed = igSliderScalar(id, type, value, minimum, maximum, format, ImGuiSliderFlags_AlwaysClamp);
    if (is_typing)
    {
        return has_changed;
    }
    igPopStyleColor(6);

    const ImVec2_c corner_min = igGetItemRectMin();
    const ImVec2_c corner_max = igGetItemRectMax();
    const float edge = 2.0f; // ImGui's grab_padding, which it does not scale.
    const float usable = corner_max.x - corner_min.x - 2.0f * edge;
    // As in ImGui: an integer slider with few steps has a grab as wide as one step.
    const float step_width = integer_steps > 0.0f ? usable / integer_steps : 0.0f;
    const float grab = SDL_min(SDL_max(igGetStyle()->GrabMinSize, step_width), usable);
    const float y = (corner_min.y + corner_max.y) * 0.5f;
    const float knob_x = corner_min.x + edge + grab * 0.5f + SDL_clamp(fraction, 0.0f, 1.0f) * (usable - grab);
    const float half_track = SDL_max(1.0f, 1.0f * scale);
    const ImVec2_c track_start = {corner_min.x + edge, y - half_track};
    const ImVec2_c track_end = {corner_max.x - edge, y + half_track};
    const ImVec2_c filled_end = {knob_x, y + half_track};
    const ImVec2_c knob = {knob_x, y};
    const bool is_active = igIsItemActive();
    const float radius = UI_SLIDER_KNOB_SIZE * 0.5f * scale;
    ImDrawList_AddRectFilled(draw_list, track_start, track_end, ui_pack(ui_track), 0.0f, 0);
    ImDrawList_AddRectFilled(draw_list, track_start, filled_end, ui_pack(ui_colors[UI_COLOR_ACCENT]), 0.0f, 0);
    if (is_active || igIsItemHovered(0))
    {
        ImDrawList_AddCircleFilled(draw_list, knob, radius * 1.45f,
                                   ui_pack(ui_with_alpha(ui_colors[UI_COLOR_ACCENT], is_active ? 0.5f : 0.3f)), 0);
    }
    ImDrawList_AddCircleFilled(draw_list, knob, radius, ui_pack(ui_white), 0);
    return has_changed;
}

bool ui_slider_int(const char* id, int* value, int minimum, int maximum, const char* format, float width)
{
    const float range = (float)(maximum - minimum);
    return ui_slider(id, ImGuiDataType_S32, value, &minimum, &maximum, format, (float)(*value - minimum) / range, range + 1.0f,
                     width);
}

static float ui_checkbox_padding(void)
{
    return 2.0f * ui_scale();
}

float ui_checkbox_size(void)
{
    return igGetFontSize() + 2.0f * ui_checkbox_padding();
}

// Smaller than the other controls, and with an outline while it is off.
bool ui_checkbox(const char* label, bool* value)
{
    const ImVec2_c padding = {ui_checkbox_padding(), ui_checkbox_padding()};
    const bool was_set = *value;
    igPushStyleVar_Vec2(ImGuiStyleVar_FramePadding, padding);
    igPushStyleVar_Float(ImGuiStyleVar_FrameBorderSize, was_set ? 0.0f : SDL_max(1.0f, ui_scale()));
    igPushStyleColor_Vec4(ImGuiCol_Border, ui_with_alpha(ui_text_shade(ui_text_dim), 0.75f));
    igPushStyleColor_Vec4(ImGuiCol_FrameBg, ui_clear);
    // ImGui drops the selected color under the mouse.
    igPushStyleColor_Vec4(ImGuiCol_FrameBgHovered, was_set ? ui_colors[UI_COLOR_ACCENT] : ui_field_hovered);
    igPushStyleColor_Vec4(ImGuiCol_FrameBgActive, was_set ? ui_colors[UI_COLOR_ACCENT] : ui_field_hovered);
    const bool has_changed = igCheckbox(label, value);
    igPopStyleColor(4);
    igPopStyleVar(2);
    return has_changed;
}

bool ui_glyph_button(const char* id, UiGlyph glyph, bool is_on)
{
    const float size = igGetFrameHeight();
    const ImVec2_c button_size = {size, size};
    igPushStyleColor_Vec4(ImGuiCol_Button, is_on ? ui_selection : ui_clear);
    const bool is_clicked = igButton(id, button_size);
    igPopStyleColor(1);
    const ImVec2_c corner = igGetItemRectMin();
    const float glyph_size = 18.0f * ui_scale();
    const ImVec2_c origin = {corner.x + (size - glyph_size) * 0.5f, corner.y + (size - glyph_size) * 0.5f};
    ui_draw_glyph(igGetWindowDrawList(), glyph, origin, glyph_size, ui_pack(is_on ? ui_color(UI_COLOR_NOTICE) : ui_text_shade(ui_text_dim)));
    return is_clicked;
}

bool ui_navigation_item(const char* label, UiGlyph glyph, bool is_selected, bool has_mark)
{
    const float scale = ui_scale();
    const float left = 22.0f * scale;
    const float glyph_size = 18.0f * scale;
    const ImVec2_c size = {igGetContentRegionAvail().x, 38.0f * scale};
    const ImVec2_c corner = igGetCursorScreenPos();
    igPushID_Str(label);
    igPushStyleColor_Vec4(ImGuiCol_HeaderHovered, ui_field);
    igPushStyleColor_Vec4(ImGuiCol_HeaderActive, ui_field);
    const bool is_clicked = igSelectable_Bool("##Item", false, 0, size);
    igPopStyleColor(2);
    igPopID();

    ImDrawList* draw_list = igGetWindowDrawList();
    const ImU32 accent = ui_pack(ui_colors[UI_COLOR_ACCENT]);
    const ImU32 text_color = ui_pack(is_selected ? ui_white : ui_text_shade(ui_text_dim));
    if (is_selected)
    {
        const ImVec2_c bar_start = {corner.x, corner.y + 8.0f * scale};
        const ImVec2_c bar_end = {corner.x + 3.0f * scale, corner.y + size.y - 8.0f * scale};
        ImDrawList_AddRectFilled(draw_list, bar_start, bar_end, accent, 0.0f, 0);
    }
    const ImVec2_c glyph_origin = {corner.x + left, corner.y + (size.y - glyph_size) * 0.5f};
    ui_draw_glyph(draw_list, glyph, glyph_origin, glyph_size, is_selected ? accent : text_color);
    const ImVec2_c text_position = {glyph_origin.x + glyph_size + 11.0f * scale,
                                    corner.y + (size.y - igGetTextLineHeight()) * 0.5f};
    ImDrawList_AddText_Vec2(draw_list, text_position, text_color, label, NULL);
    if (has_mark)
    {
        const ImVec2_c mark = {corner.x + size.x - 18.0f * scale, corner.y + size.y * 0.5f};
        ImDrawList_AddCircleFilled(draw_list, mark, 3.5f * scale, accent, 0);
    }
    return is_clicked;
}

// Rows. They do not nest, so one place for the current row is enough. UI thread only.

typedef struct UiRow
{
    ImVec2_c start;
    float width;
    float label_width;
    bool is_dragged; // Its slider was held in the last draw.
} UiRow;

static UiRow ui_row;
static ImGuiID ui_dragged_row;       // The row whose slider is held. 0 = none.
static bool ui_has_dragged_slider; // Since the last ui_take_slider_drag.

bool ui_take_slider_drag(void)
{
    const bool has_dragged_slider = ui_has_dragged_slider;
    ui_has_dragged_slider = false;
    return has_dragged_slider;
}

// For the slider just drawn. Typing a value into it does not count.
static void ui_row_note_drag(void)
{
    if (igIsItemActive() && !igTempInputIsActive(igGetItemID()))
    {
        ui_dragged_row = igGetID_Str("Row");
        ui_has_dragged_slider = true;
    }
}

void ui_row_begin(const char* label)
{
    igPushID_Str(label);
    ui_row.start = igGetCursorScreenPos();
    ui_row.width = igGetContentRegionAvail().x;
    ui_row.label_width = igCalcTextSize(label, NULL, false, -1.0f).x;
    ui_row.is_dragged = ui_dragged_row == igGetID_Str("Row");
    if (ui_row.is_dragged)
    {
        ui_dragged_row = 0;
        const bool is_window_faded = igGetStyle()->Alpha < 1.0f;
        igPushStyleVar_Float(ImGuiStyleVar_Alpha, 1.0f); // This row stays, on a background of its own.
        if (is_window_faded)
        {
            const float margin = 12.0f * ui_scale();
            const ImVec2_c corner = {ui_row.start.x - margin, ui_row.start.y};
            const ImVec2_c end = {ui_row.start.x + ui_row.width + margin, ui_row.start.y + UI_ROW_HEIGHT * ui_scale()};
            ImDrawList_AddRectFilled(igGetWindowDrawList(), corner, end, ui_pack(ui_background), igGetStyle()->FrameRounding, 0);
        }
    }
    const ImVec2_c position = {ui_row.start.x, ui_row.start.y + (UI_ROW_HEIGHT * ui_scale() - igGetTextLineHeight()) * 0.5f};
    igSetCursorScreenPos(position);
    igTextUnformatted(label, NULL);
}

float ui_row_control_width(float wanted_width)
{
    const float scale = ui_scale();
    const float available = ui_row.width - ui_row.label_width - 16.0f * scale;
    return SDL_max(SDL_min(wanted_width * scale, available), 40.0f * scale);
}

void ui_row_place(float width, float height)
{
    const ImVec2_c position = {ui_row.start.x + ui_row.width - width,
                               ui_row.start.y + (UI_ROW_HEIGHT * ui_scale() - height) * 0.5f};
    igSetCursorScreenPos(position);
}

void ui_row_end(void)
{
    const float height = UI_ROW_HEIGHT * ui_scale();
    const ImVec2_c size = {ui_row.width, height - igGetStyle()->ItemSpacing.y};
    igSetCursorScreenPos(ui_row.start);
    igDummy(size);
    const ImVec2_c line_start = {ui_row.start.x, ui_row.start.y + height - 1.0f};
    const ImVec2_c line_end = {ui_row.start.x + ui_row.width, ui_row.start.y + height};
    ImDrawList_AddRectFilled(igGetWindowDrawList(), line_start, line_end, igGetColorU32_Col(ImGuiCol_Separator, 1.0f), 0.0f, 0);
    if (ui_row.is_dragged)
    {
        igPopStyleVar(1);
    }
    igPopID();
}

bool ui_row_checkbox(const char* label, bool* value)
{
    ui_row_begin(label);
    bool has_changed = false;
    if (igIsItemClicked(ImGuiMouseButton_Left)) // The label toggles too, like an ordinary checkbox.
    {
        *value = !*value;
        has_changed = true;
    }
    const float size = ui_checkbox_size();
    ui_row_place(size, size);
    has_changed = ui_checkbox("##Value", value) || has_changed;
    ui_row_end();
    return has_changed;
}

// The value at the right edge, and the cursor where the slider goes. Returns the slider's width.
static float ui_row_slider_place(const char* value_text)
{
    const float scale = ui_scale();
    const float value_width = UI_SLIDER_VALUE_WIDTH * scale;
    const float width = ui_row_control_width(UI_SLIDER_WIDTH + UI_SLIDER_VALUE_WIDTH);
    ui_row_place(igCalcTextSize(value_text, NULL, false, -1.0f).x, igGetTextLineHeight());
    igTextUnformatted(value_text, NULL);
    ui_row_place(width, igGetFrameHeight());
    return SDL_max(width - value_width, 24.0f * scale);
}

bool ui_row_slider_int(const char* label, int* value, int minimum, int maximum, const char* format)
{
    char value_text[32];
    ui_row_begin(label);
    SDL_snprintf(value_text, sizeof(value_text), format, *value);
    const float width = ui_row_slider_place(value_text);
    const bool has_changed = ui_slider_int("##Value", value, minimum, maximum, format, width);
    ui_row_note_drag();
    ui_row_end();
    return has_changed;
}

bool ui_row_slider_float(const char* label, float* value, float minimum, float maximum, const char* format,
                         const float* default_value)
{
    char value_text[32];
    ui_row_begin(label);
    SDL_snprintf(value_text, sizeof(value_text), format, (double)*value);
    const float width = ui_row_slider_place(value_text);
    const float slider_x = igGetCursorScreenPos().x;
    const float fraction = (*value - minimum) / (maximum - minimum);
    bool has_changed = ui_slider("##Value", ImGuiDataType_Float, value, &minimum, &maximum, format, fraction, 0.0f, width);
    ui_row_note_drag();
    if (default_value != NULL && *value != *default_value)
    {
        const char* reset = "Reset";
        const float button_width = igCalcTextSize(reset, NULL, false, -1.0f).x + 2.0f * igGetStyle()->FramePadding.x;
        const float right = slider_x - 8.0f * ui_scale();
        if (right - button_width > ui_row.start.x + ui_row.label_width) // Else there is no room. Ctrl+click still works.
        {
            ui_row_place(ui_row.start.x + ui_row.width - right + button_width, igGetFrameHeight());
            igPushStyleColor_Vec4(ImGuiCol_Button, ui_clear);
            igPushStyleColor_Vec4(ImGuiCol_Text, ui_text_shade(ui_text_dim));
            if (igButton(reset, ui_zero_size))
            {
                *value = *default_value;
                has_changed = true;
            }
            igPopStyleColor(2);
        }
    }
    ui_row_end();
    return has_changed;
}

bool ui_row_input_text(const char* label, const char* hint, char* text, size_t text_size)
{
    ui_row_begin(label);
    const float width = ui_row_control_width(320.0f);
    ui_row_place(width, igGetFrameHeight());
    igSetNextItemWidth(width);
    const bool has_changed = igInputTextWithHint("##Value", hint, text, text_size, 0, NULL, NULL);
    ui_row_end();
    return has_changed;
}

void ui_row_text(const char* label, const char* text)
{
    ui_row_begin(label);
    const float width = igCalcTextSize(text, NULL, false, -1.0f).x;
    const bool fits = width <= ui_row.width - ui_row.label_width - 16.0f * ui_scale();
    if (fits)
    {
        ui_row_place(width, igGetTextLineHeight());
        igTextDisabled("%s", text);
    }
    ui_row_end();
    if (!fits)
    {
        ui_hint(text);
    }
}

bool ui_row_combo_begin(const char* label, const char* preview)
{
    const float scale = ui_scale();
    const float arrow_width = 18.0f * scale;
    const float padding = igGetStyle()->FramePadding.x;
    ui_row_begin(label);

    // Cut to fit, because ImGui would draw a long name over the arrow.
    char shown[192];
    SDL_strlcpy(shown, preview, sizeof(shown));
    const float available = ui_row.width - ui_row.label_width - 16.0f * scale - 2.0f * padding - arrow_width;
    float text_width = igCalcTextSize(shown, NULL, false, -1.0f).x;
    char* end = shown + SDL_strlen(shown);
    while (text_width > available && end - shown > 4)
    {
        end -= 3; // The dots of the last round, or as many characters.
        SDL_StepBackUTF8(shown, (const char**)&end);
        SDL_strlcpy(end, "...", sizeof(shown) - (size_t)(end - shown));
        end += 3;
        text_width = igCalcTextSize(shown, NULL, false, -1.0f).x;
    }

    const float width = text_width + 2.0f * padding + arrow_width;
    const float height = igGetFrameHeight();
    // The arrow ends at the row's edge, under the values and checkboxes of the other rows.
    ui_row_place(width - padding, height);
    const ImVec2_c corner = igGetCursorScreenPos();
    ImDrawList* draw_list = igGetWindowDrawList();
    igSetNextItemWidth(width);
    igPushStyleColor_Vec4(ImGuiCol_FrameBg, ui_clear);
    igPushStyleColor_Vec4(ImGuiCol_Text, ui_text_shade(ui_text_dim));
    const bool is_open = igBeginCombo("##Value", shown, ImGuiComboFlags_NoArrowButton | ImGuiComboFlags_PopupAlignLeft);
    igPopStyleColor(2);
    const float arrow_x = corner.x + width - padding - 5.0f * scale;
    const float arrow_y = corner.y + height * 0.5f + 2.0f * scale;
    const ImVec2_c arrow[] = {{arrow_x - 5.0f * scale, arrow_y - 5.0f * scale},
                              {arrow_x, arrow_y},
                              {arrow_x + 5.0f * scale, arrow_y - 5.0f * scale}};
    ImDrawList_AddPolyline(draw_list, arrow, (int)SDL_arraysize(arrow), ui_pack(ui_text_shade(ui_text_dim)), 1.8f * scale, 0);
    return is_open;
}

// App icons. Each has a tile of its own color, so they are told apart at a glance.

static void ui_draw_tile(ImDrawList* draw_list, ImVec2_c corner, float size, ImVec4_c top, ImVec4_c bottom)
{
    const ImVec2_c end = {corner.x + size, corner.y + size};
    const ImVec2_c gradient_end = {corner.x, corner.y + size};
    const float rounding = size * 0.23f;
    // Ceiling: three rings stand in for a blurred shadow. Upgrade: a shadow texture.
    for (int ring_index = 3; ring_index > 0; --ring_index)
    {
        const float spread = (float)ring_index * size * 0.02f;
        const float drop = size * 0.03f;
        const ImVec2_c shadow_start = {corner.x - spread, corner.y - spread + drop};
        const ImVec2_c shadow_end = {end.x + spread, end.y + spread + drop};
        const ImVec4_c shadow = {0.0f, 0.0f, 0.0f, 0.12f};
        ImDrawList_AddRectFilled(draw_list, shadow_start, shadow_end, ui_pack(shadow), rounding + spread, 0);
    }
    const int first_vertex = draw_list->VtxBuffer.Size;
    ImDrawList_AddRectFilled(draw_list, corner, end, ui_pack(ui_white), rounding, 0);
    igShadeVertsLinearColorGradientKeepAlpha(draw_list, first_vertex, draw_list->VtxBuffer.Size, corner, gradient_end, ui_pack(top),
                                             ui_pack(bottom));
}

static void ui_draw_app_icon(ImDrawList* draw_list, UiAppIcon icon, ImVec2_c corner, float size)
{
    const float unit = size / 100.0f;
    const ImVec2_c center = {corner.x + size * 0.5f, corner.y + size * 0.5f};
    const ImU32 white = ui_pack(ui_white);
    switch (icon)
    {
    case UI_APP_ICON_SETTINGS: // A gear: a thick ring with eight teeth.
    {
        const ImVec4_c top = UI_RGB(0x9AA1AB);
        const ImVec4_c bottom = UI_RGB(0x666D78);
        ui_draw_tile(draw_list, corner, size, top, bottom);
        for (int tooth_index = 0; tooth_index < 8; ++tooth_index)
        {
            const float angle = (float)tooth_index * SDL_PI_F / 4.0f;
            const ImVec2_c direction = {SDL_cosf(angle), SDL_sinf(angle)};
            const ImVec2_c inner = {center.x + direction.x * 20.0f * unit, center.y + direction.y * 20.0f * unit};
            const ImVec2_c outer = {center.x + direction.x * 34.0f * unit, center.y + direction.y * 34.0f * unit};
            ImDrawList_AddLine(draw_list, inner, outer, white, 14.0f * unit, 0);
        }
        ImDrawList_AddCircle(draw_list, center, 26.0f * unit, white, 48, 14.5f * unit, 0); // Drawn inward from the radius.
        break;
    }
    case UI_APP_ICON_LOG: // Four lines, each after a dot.
    {
        const ImVec4_c top = UI_RGB(0x3A4049);
        const ImVec4_c bottom = UI_RGB(0x20242A);
        const ImVec4_c gray = UI_RGB(0xE8EAEE);
        static const float lengths[] = {44.0f, 34.0f, 48.0f, 28.0f};
        const ImVec4_c line_colors[] = {ui_colors[UI_COLOR_GOOD], gray, ui_colors[UI_COLOR_WARNING], gray};
        ui_draw_tile(draw_list, corner, size, top, bottom);
        for (int line_index = 0; line_index < 4; ++line_index)
        {
            const float y = corner.y + (30.0f + (float)line_index * 13.3f) * unit;
            const ImVec2_c dot = {corner.x + 24.0f * unit, y};
            const ImVec2_c start = {corner.x + 34.0f * unit, y - 3.0f * unit};
            const ImVec2_c end = {start.x + lengths[line_index] * unit, y + 3.0f * unit};
            ImDrawList_AddCircleFilled(draw_list, dot, 4.0f * unit, ui_pack(line_colors[line_index]), 0);
            ImDrawList_AddRectFilled(draw_list, start, end, ui_pack(line_colors[line_index]), 3.0f * unit, 0);
        }
        break;
    }
    case UI_APP_ICON_NOTES: // A pad with a yellow top and three lines of text.
    {
        const ImVec4_c top = UI_RGB(0xFFFDF6);
        const ImVec4_c bottom = UI_RGB(0xF3EEDF);
        const ImVec4_c yellow = UI_RGB(0xF0C24B);
        const ImVec4_c text = UI_RGB(0xB9B29F);
        const ImVec2_c band_end = {corner.x + size, corner.y + 27.0f * unit};
        ui_draw_tile(draw_list, corner, size, top, bottom);
        ImDrawList_AddRectFilled(draw_list, corner, band_end, ui_pack(yellow), size * 0.23f, ImDrawFlags_RoundTop);
        for (int line_index = 0; line_index < 3; ++line_index)
        {
            const ImVec2_c start = {corner.x + 20.0f * unit, corner.y + (42.0f + (float)line_index * 15.0f) * unit};
            const ImVec2_c end = {start.x + (line_index == 2 ? 36.0f : 60.0f) * unit, start.y + 5.0f * unit};
            ImDrawList_AddRectFilled(draw_list, start, end, ui_pack(text), 2.5f * unit, 0);
        }
        break;
    }
    default:
        break;
    }
}

bool ui_app_icon_button(const char* id, UiAppIcon icon, float size, bool is_open)
{
    const ImVec2_c button_size = {size, size};
    const ImVec2_c corner = igGetCursorScreenPos();
    const bool is_clicked = igInvisibleButton(id, button_size, 0);
    ImDrawList* draw_list = igGetWindowDrawList();
    ui_draw_app_icon(draw_list, icon, corner, size);
    if (igIsItemHovered(0))
    {
        const ImVec2_c end = {corner.x + size, corner.y + size};
        ImDrawList_AddRectFilled(draw_list, corner, end, ui_pack(ui_with_alpha(ui_white, igIsItemActive() ? 0.25f : 0.12f)),
                                 size * 0.23f, 0);
    }
    if (is_open)
    {
        const ImVec2_c dot = {corner.x + size + size * 0.16f, corner.y + size * 0.5f};
        ImDrawList_AddCircleFilled(draw_list, dot, size * 0.055f, ui_pack(ui_white), 0);
    }
    return is_clicked;
}
