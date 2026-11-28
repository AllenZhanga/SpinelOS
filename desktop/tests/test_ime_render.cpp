#include "ime/candidate_renderer.hpp"

#include <cmath>
#include <iostream>
#include <stdexcept>

namespace {
using namespace spinel::ime;
void require(bool condition, const char *message) { if (!condition) throw std::runtime_error(message); }

void verify(CandidateView view, CandidateStyle style, const char *file, int scale = 1) {
    const auto layout = layout_candidates(view, style);
    require(layout.width > 0 && layout.height > 0 && layout.width <= style.max_width + style.shadow * 2, "candidate popup dimensions are invalid");
    require(layout.words.size() == view.words.size(), "candidate count changed during layout");
    for (std::size_t i = 0; i < layout.words.size(); ++i) {
        const auto &rect = layout.words[i];
        require(std::isfinite(rect.x) && std::isfinite(rect.width) && rect.width >= 32, "candidate target is too small or non-finite");
        require(rect.x >= layout.panel.x && rect.x + rect.width <= layout.panel.x + layout.panel.width + .01, "candidate escaped panel horizontally");
        require(rect.y >= layout.panel.y && rect.y + rect.height <= layout.panel.y + layout.panel.height, "candidate escaped panel vertically");
        require(layout.hit(rect.x + rect.width / 2, rect.y + rect.height / 2, view) == static_cast<int>(i), "pointer selects the wrong candidate");
    }
    require(layout.hit(0, 0, view) == -1, "transparent shadow is clickable");
    require(layout.hit(layout.previous.x + 12, layout.previous.y + 12, view) == (view.previous ? -2 : -1), "previous-page hit target mismatch");
    require(layout.hit(layout.next.x + 12, layout.next.y + 12, view) == (view.next ? -3 : -1), "next-page hit target mismatch");
    auto *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, layout.width * scale, layout.height * scale);
    auto *cr = cairo_create(surface);
    cairo_scale(cr, scale, scale);
    render_candidates(cr, view, style, layout);
    require(cairo_status(cr) == CAIRO_STATUS_SUCCESS, "Cairo drawing failed");
    cairo_surface_flush(surface);
    const auto *pixels = reinterpret_cast<const std::uint32_t *>(cairo_image_surface_get_data(surface));
    require(pixels[0] == 0, "candidate popup lost transparent corners");
    if (!view.words.empty()) {
        const auto &selected = layout.words[view.selected];
        const auto x = static_cast<int>((selected.x + 2) * scale), y = static_cast<int>((selected.y + selected.height / 2) * scale);
        const auto pixel = pixels[y * layout.width * scale + x];
        require((pixel >> 24) > 240 && (pixel & 0xff) > ((pixel >> 16) & 0xff), "selected candidate has no blue highlight");
    }
    require(cairo_surface_write_to_png(surface, file) == CAIRO_STATUS_SUCCESS, "cannot export candidate preview");
    cairo_destroy(cr); cairo_surface_destroy(surface);
}
}

int main() {
    try {
        CandidateView short_words{"shurufa", 7, 0, {"输入法", "输入", "数", "属", "书", "舒", "树"}, false, true, 1};
        CandidateStyle style;
        verify(short_words, style, "ime-candidates-light.png");
        style.light = false;
        verify(short_words, style, "ime-candidates-dark.png");
        verify(short_words, style, "ime-candidates-2x.png", 2);
        CandidateView sentence{"qingdakaixitongshezhi", 20, 1,
            {"请打开系统设置并检查输入法是否工作正常", "请打开系统设置并检查候选词是否显示完整", "请打开系统设置并测试光标移动与翻页"}, true, true, 2};
        verify(sentence, style, "ime-candidates-long.png");
        require(layout_candidates(sentence, style).vertical, "long sentence candidates did not switch to vertical layout");
        style.light = true; style.max_width = 240;
        short_words.words = {"一", "二", "三", "四", "五", "六", "七", "八", "九"};
        verify(short_words, style, "ime-candidates-narrow.png");
        CandidateView empty{"zzzz", 4, 0, {}, false, false, 3};
        verify(empty, style, "ime-candidates-empty.png");
        std::cout << "Candidate layout, hit targets, transparency, themes and scale tests passed\n";
        return 0;
    } catch (const std::exception &error) { std::cerr << "[FAIL] " << error.what() << '\n'; return 1; }
}
