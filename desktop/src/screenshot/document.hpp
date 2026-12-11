#pragma once
#include <cairo.h>
#include <memory>
#include <string>
#include <vector>

namespace spinel::shot {
struct SurfaceDeleter { void operator()(cairo_surface_t *p) const { if (p) cairo_surface_destroy(p); } };
using Surface = std::unique_ptr<cairo_surface_t, SurfaceDeleter>;
struct Point { double x = 0, y = 0; };
struct Viewport {
    double scale = 1, x = 0, y = 0;
    static Viewport fit(int canvas_width, int canvas_height, int image_width, int image_height,
                        double horizontal_margin = 16, double vertical_margin = 16);
    Point image(Point canvas) const;
};
enum class Tool { Arrow, Rectangle, Text, Mosaic };
struct Mark {
    Tool tool = Tool::Arrow;
    Point from, to;
    double red = 1, green = .23, blue = .19, width = 3, font_size = 24;
    int block_size = 16;
    std::string text;
};
void draw_vector(cairo_t *cr, const Mark &mark);
class Document {
public:
    bool load(const std::string &path, std::string &error);
    int width() const;
    int height() const;
    bool add(Mark mark);
    // Crop the rendered image in pixel coordinates, then flatten its history.
    bool crop(Point from, Point to);
    bool undo();
    bool redo();
    bool can_undo() const { return position_ > 0; }
    bool can_redo() const { return position_ < marks_.size(); }
    Surface render() const;
    bool save(const std::string &path, std::string &error) const;
private:
    Surface original_;
    std::vector<Mark> marks_;
    size_t position_ = 0;
};
}
