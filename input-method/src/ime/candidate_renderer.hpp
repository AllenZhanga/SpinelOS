#pragma once

#include <cairo.h>
#include <cstdint>
#include <string>
#include <vector>

namespace spinel::ime {

struct CandidateView {
    std::string preedit;
    std::size_t cursor = 0, selected = 0;
    std::vector<std::string> words;
    bool previous = false, next = false;
    std::uint64_t revision = 0;
    bool plain_rows = false;
};

struct CandidateStyle {
    // Native equivalents of UI_SPEC's --r-lg and --r-sm.
    double panel_radius = 14, selection_radius = 8;
    int shadow = 16, padding = 12, item_height = 32, header_height = 32;
    int max_width = 1100;
    bool light = true;
    std::string font = "Noto Sans CJK SC";
    double font_size = 16;
};

struct CandidateRect {
    double x = 0, y = 0, width = 0, height = 0;
    bool contains(double px, double py) const {
        return px >= x && py >= y && px < x + width && py < y + height;
    }
};

struct CandidateLayout {
    int width = 0, height = 0;
    bool vertical = false;
    CandidateRect panel, previous, next;
    std::vector<CandidateRect> words;
    // Candidate index, -2 for previous page, -3 for next page, -1 for no hit.
    int hit(double x, double y, const CandidateView &view) const;
};

CandidateLayout layout_candidates(const CandidateView &view, const CandidateStyle &style);
void render_candidates(cairo_t *cr, const CandidateView &view, const CandidateStyle &style, const CandidateLayout &layout);

}  // namespace spinel::ime
