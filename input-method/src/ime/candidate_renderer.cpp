#include "candidate_renderer.hpp"

#include <pango/pangocairo.h>
#include <fontconfig/fontconfig.h>
#include <algorithm>
#include <cmath>
#include <numeric>

namespace spinel::ime {
namespace {

struct Color { double r, g, b, a = 1; };
struct Palette { Color background, border, text, muted, selection, selected_text; };

Palette palette(bool light) {
    // Match the default light/dark ThemeSpec text, border and accent tokens.
    if (light) return {{1, 1, 1, .97}, {15./255, 23./255, 42./255, .13},
        {15./255, 23./255, 42./255}, {71./255, 85./255, 105./255},
        {2./255, 111./255, 168./255}, {1, 1, 1}};
    return {{16./255, 23./255, 40./255, .97}, {1, 1, 1, .18},
        {241./255, 245./255, 249./255}, {148./255, 163./255, 184./255},
        {56./255, 189./255, 248./255}, {8./255, 47./255, 73./255}};
}

void color(cairo_t *cr, Color value) { cairo_set_source_rgba(cr, value.r, value.g, value.b, value.a); }

void rounded(cairo_t *cr, CandidateRect rect, double radius) {
    radius = std::min({radius, rect.width / 2, rect.height / 2});
    const double pi = std::acos(-1.0);
    cairo_new_sub_path(cr);
    cairo_arc(cr, rect.x + rect.width - radius, rect.y + radius, radius, -pi / 2, 0);
    cairo_arc(cr, rect.x + rect.width - radius, rect.y + rect.height - radius, radius, 0, pi / 2);
    cairo_arc(cr, rect.x + radius, rect.y + rect.height - radius, radius, pi / 2, pi);
    cairo_arc(cr, rect.x + radius, rect.y + radius, radius, pi, 3 * pi / 2);
    cairo_close_path(cr);
}

PangoLayout *text_layout(const CandidateStyle &style, double size) {
    struct FontMap {
        PangoFontMap *map = pango_cairo_font_map_new();
        ~FontMap() { g_object_unref(map); FcFini(); }
    };
    static FontMap fonts;
    auto *context = pango_font_map_create_context(fonts.map);
    auto *layout = pango_layout_new(context);
    g_object_unref(context);
    auto *font = pango_font_description_new();
    pango_font_description_set_family(font, style.font.c_str());
    pango_font_description_set_absolute_size(font, size * PANGO_SCALE);
    pango_layout_set_font_description(layout, font);
    pango_font_description_free(font);
    pango_layout_set_single_paragraph_mode(layout, TRUE);
    pango_layout_set_auto_dir(layout, FALSE);
    return layout;
}

void text(cairo_t *cr, const CandidateStyle &style, std::string_view value, CandidateRect rect, Color foreground, double size) {
    auto *layout = text_layout(style, size);
    pango_layout_set_text(layout, value.data(), static_cast<int>(value.size()));
    pango_layout_set_width(layout, static_cast<int>(std::max(1.0, rect.width) * PANGO_SCALE));
    pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
    pango_cairo_update_layout(cr, layout);
    int height = 0;
    pango_layout_get_pixel_size(layout, nullptr, &height);
    cairo_move_to(cr, rect.x, rect.y + (rect.height - height) / 2);
    color(cr, foreground);
    pango_cairo_show_layout(cr, layout);
    g_object_unref(layout);
}

void arrow(cairo_t *cr, CandidateRect rect, bool right, bool enabled, Color foreground) {
    foreground.a *= enabled ? 1 : .28;
    color(cr, foreground);
    cairo_set_line_width(cr, 1.7);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    const double center = rect.x + rect.width / 2, y = rect.y + rect.height / 2;
    const double direction = right ? 1 : -1;
    cairo_move_to(cr, center - 2 * direction, y - 4);
    cairo_line_to(cr, center + 2 * direction, y);
    cairo_line_to(cr, center - 2 * direction, y + 4);
    cairo_stroke(cr);
}

}  // namespace

int CandidateLayout::hit(double x, double y, const CandidateView &view) const {
    for (std::size_t i = 0; i < words.size(); ++i) if (words[i].contains(x, y)) return static_cast<int>(i);
    if (view.previous && previous.contains(x, y)) return -2;
    if (view.next && next.contains(x, y)) return -3;
    return -1;
}

CandidateLayout layout_candidates(const CandidateView &view, const CandidateStyle &style) {
    CandidateLayout layout;
    const double shadow = style.shadow, padding = style.padding;
    const double arrows = view.plain_rows ? 0 : 48, gap = 4, minimum_item = 44;
    std::vector<double> wanted;
    auto *measure = text_layout(style, style.font_size);
    double longest = 0;
    const double max_item_w = view.plain_rows ? 520.0 : 360.0;
    for (const auto &word : view.words) {
        pango_layout_set_text(measure, word.c_str(), static_cast<int>(word.size()));
        int width = 0;
        pango_layout_get_pixel_size(measure, &width, nullptr);
        longest = std::max(longest, static_cast<double>(width));
        wanted.push_back(std::clamp(width + (view.plain_rows ? 16.0 : 32.0), minimum_item, max_item_w));
    }
    g_object_unref(measure);
    const double total = std::accumulate(wanted.begin(), wanted.end(), 0.0) + gap * std::max(0, static_cast<int>(wanted.size()) - 1);
    const double maximum = std::max(240, style.max_width);
    layout.vertical = (view.plain_rows && wanted.size() > 1) ||
                      (longest > 240 && total > maximum * .8) ||
                      minimum_item * wanted.size() + padding * 2 + arrows + gap * std::max(0, static_cast<int>(wanted.size()) - 1) > maximum;
    double width = layout.vertical ? std::clamp(longest + (view.plain_rows ? 20 : 32) + padding * 2, std::min(360.0, maximum), std::min(720.0, maximum))
                                   : std::clamp(total + padding * 2 + arrows, std::min(288.0, maximum), maximum);
    if (view.words.empty()) width = std::min(360.0, maximum);
    const double body = layout.vertical ? style.item_height * wanted.size() + (view.plain_rows ? 0 : 24) : style.item_height;
    const double height = padding * 2 + style.header_height + body;
    layout.panel = {shadow, shadow, width, height};
    layout.width = static_cast<int>(std::ceil(width + shadow * 2));
    layout.height = static_cast<int>(std::ceil(height + shadow * 2));
    const double y = shadow + padding + style.header_height;
    if (layout.vertical) {
        for (std::size_t i = 0; i < wanted.size(); ++i) layout.words.push_back({shadow + padding, y + style.item_height * i, width - padding * 2, static_cast<double>(style.item_height)});
        layout.previous = {shadow + width - padding - arrows, y + style.item_height * wanted.size(), 24, 24};
        layout.next = {layout.previous.x + 24, layout.previous.y, 24, 24};
    } else {
        double available = width - padding * 2 - arrows - gap * std::max(0, static_cast<int>(wanted.size()) - 1);
        const double sum = std::accumulate(wanted.begin(), wanted.end(), 0.0);
        double x = shadow + padding;
        for (std::size_t i = 0; i < wanted.size(); ++i) {
            const double item = sum > available ? minimum_item +
                (wanted[i] - minimum_item) * (available - minimum_item * wanted.size()) / (sum - minimum_item * wanted.size()) : wanted[i];
            layout.words.push_back({x, y, item, static_cast<double>(style.item_height)});
            x += item + gap;
        }
        layout.previous = {shadow + width - padding - arrows, y, 24, static_cast<double>(style.item_height)};
        layout.next = {layout.previous.x + 24, y, 24, static_cast<double>(style.item_height)};
    }
    return layout;
}

void render_candidates(cairo_t *cr, const CandidateView &view, const CandidateStyle &style, const CandidateLayout &layout) {
    const auto colors = palette(style.light);
    cairo_save(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    for (int spread = 8; spread >= 1; --spread) {
        const double s = spread;
        rounded(cr, {layout.panel.x - s, layout.panel.y - s + 2, layout.panel.width + 2 * s, layout.panel.height + 2 * s}, style.panel_radius + s);
        color(cr, {0, 0, 0, style.light ? .012 : .022});
        cairo_fill(cr);
    }
    rounded(cr, layout.panel, style.panel_radius);
    color(cr, colors.background); cairo_fill_preserve(cr);
    color(cr, colors.border); cairo_set_line_width(cr, 1); cairo_stroke(cr);
    const double x = layout.panel.x + style.padding;
    const CandidateRect header{x + 2, layout.panel.y + style.padding, layout.panel.width - style.padding * 2 - 4, static_cast<double>(style.header_height)};
    text(cr, style, view.preedit, header, colors.text, style.font_size);
    auto *preedit = text_layout(style, style.font_size);
    pango_layout_set_text(preedit, view.preedit.c_str(), static_cast<int>(view.preedit.size()));
    pango_cairo_update_layout(cr, preedit);
    PangoRectangle cursor{};
    pango_layout_index_to_pos(preedit, static_cast<int>(std::min(view.cursor, view.preedit.size())), &cursor);
    const double cursor_x = header.x + static_cast<double>(cursor.x) / PANGO_SCALE;
    if (cursor_x < header.x + header.width) {
        color(cr, colors.selection); cairo_set_line_width(cr, 1.2);
        cairo_move_to(cr, cursor_x, header.y + 6); cairo_line_to(cr, cursor_x, header.y + header.height - 6); cairo_stroke(cr);
    }
    g_object_unref(preedit);
    for (std::size_t i = 0; i < layout.words.size(); ++i) {
        const auto rect = layout.words[i];
        if (view.plain_rows) {
            const bool muted_hint = (view.words.size() == 1 && view.selected == static_cast<std::size_t>(-1));
            text(cr, style, view.words[i], {rect.x + 4, rect.y, rect.width - 8, rect.height},
                 muted_hint ? colors.muted : colors.text, muted_hint ? style.font_size - 2 : style.font_size);
            continue;
        }
        const bool selected = i == view.selected;
        if (selected) { rounded(cr, rect, style.selection_radius); color(cr, colors.selection); cairo_fill(cr); }
        text(cr, style, std::to_string(i + 1), {rect.x + 8, rect.y, 16, rect.height}, selected ? colors.selected_text : colors.muted, style.font_size - 2);
        text(cr, style, view.words[i], {rect.x + 25, rect.y, rect.width - 31, rect.height}, selected ? colors.selected_text : colors.text, style.font_size);
    }
    if (view.words.empty()) text(cr, style, "无候选词，回车输入原文", {x + 2, header.y + header.height, layout.panel.width - style.padding * 2, static_cast<double>(style.item_height)}, colors.muted, style.font_size - 2);
    if (!view.words.empty() && !view.plain_rows) {
        arrow(cr, layout.previous, false, view.previous, colors.muted);
        arrow(cr, layout.next, true, view.next, colors.muted);
    }
    cairo_restore(cr);
}

}  // namespace spinel::ime
