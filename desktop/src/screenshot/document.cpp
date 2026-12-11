#include "document.hpp"
#include <pango/pangocairo.h>
#include <glib/gstdio.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace spinel::shot {
Viewport Viewport::fit(int cw, int ch, int iw, int ih, double horizontal_margin, double vertical_margin) {
    const double scale = std::max(.001, std::min({1., (cw - 2 * horizontal_margin) / iw, (ch - 2 * vertical_margin) / ih}));
    return {scale, (cw - iw * scale) / 2., (ch - ih * scale) / 2.};
}
Point Viewport::image(Point canvas) const { return {(canvas.x - x) / scale, (canvas.y - y) / scale}; }
void draw_vector(cairo_t *cr, const Mark &m) {
    cairo_save(cr);
    cairo_set_source_rgb(cr, m.red, m.green, m.blue);
    cairo_set_line_width(cr, m.width);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    if (m.tool == Tool::Arrow) {
        const double dx = m.to.x - m.from.x, dy = m.to.y - m.from.y;
        const double length = std::hypot(dx, dy);
        if (length > 0) {
            const double ux = dx / length, uy = dy / length;
            const double head = std::min(length * .5, std::max(12., m.width * 4));
            cairo_move_to(cr, m.from.x, m.from.y);
            cairo_line_to(cr, m.to.x - ux * head * .7, m.to.y - uy * head * .7);
            cairo_stroke(cr);
            cairo_move_to(cr, m.to.x, m.to.y);
            cairo_line_to(cr, m.to.x - ux * head - uy * head * .45, m.to.y - uy * head + ux * head * .45);
            cairo_line_to(cr, m.to.x - ux * head + uy * head * .45, m.to.y - uy * head - ux * head * .45);
            cairo_close_path(cr);
            cairo_fill(cr);
        }
    } else if (m.tool == Tool::Rectangle) {
        cairo_rectangle(cr, std::min(m.from.x, m.to.x), std::min(m.from.y, m.to.y),
                        std::abs(m.to.x - m.from.x), std::abs(m.to.y - m.from.y));
        cairo_stroke(cr);
    } else if (m.tool == Tool::Text) {
        auto *layout = pango_cairo_create_layout(cr);
        auto *font = pango_font_description_from_string("Sans Bold");
        pango_font_description_set_absolute_size(font, m.font_size * PANGO_SCALE);
        pango_layout_set_font_description(layout, font);
        pango_layout_set_text(layout, m.text.c_str(), -1);
        cairo_move_to(cr, m.from.x, m.from.y);
        pango_cairo_show_layout(cr, layout);
        pango_font_description_free(font);
        g_object_unref(layout);
    }
    cairo_restore(cr);
}
namespace {
void pixelate(cairo_surface_t *surface, const Mark &m) {
    cairo_surface_flush(surface);
    auto *data = cairo_image_surface_get_data(surface);
    const int stride = cairo_image_surface_get_stride(surface);
    const int width = cairo_image_surface_get_width(surface), height = cairo_image_surface_get_height(surface);
    const int left = std::clamp(static_cast<int>(std::floor(std::min(m.from.x, m.to.x))), 0, width);
    const int top = std::clamp(static_cast<int>(std::floor(std::min(m.from.y, m.to.y))), 0, height);
    const int right = std::clamp(static_cast<int>(std::ceil(std::max(m.from.x, m.to.x))), 0, width);
    const int bottom = std::clamp(static_cast<int>(std::ceil(std::max(m.from.y, m.to.y))), 0, height);
    for (int y = top; y < bottom; y += m.block_size) for (int x = left; x < right; x += m.block_size) {
        const int end_x = std::min(x + m.block_size, right), end_y = std::min(y + m.block_size, bottom);
        std::uint64_t sums[4] = {};
        for (int py = y; py < end_y; ++py) for (int px = x; px < end_x; ++px) {
            auto value = reinterpret_cast<std::uint32_t *>(data + py * stride)[px];
            for (int channel = 0; channel < 4; ++channel) sums[channel] += (value >> (channel * 8)) & 255;
        }
        const int count = (end_x - x) * (end_y - y);
        std::uint32_t value = 0;
        for (int channel = 0; channel < 4; ++channel) value |= (sums[channel] / count) << (channel * 8);
        for (int py = y; py < end_y; ++py) for (int px = x; px < end_x; ++px)
            reinterpret_cast<std::uint32_t *>(data + py * stride)[px] = value;
    }
    cairo_surface_mark_dirty(surface);
}
}
bool Document::load(const std::string &path, std::string &error) {
    Surface image(cairo_image_surface_create_from_png(path.c_str()));
    if (cairo_surface_status(image.get()) != CAIRO_STATUS_SUCCESS) {
        error = "无法读取 PNG 截图：" + std::string(cairo_status_to_string(cairo_surface_status(image.get()))); return false;
    }
    const auto pixels = static_cast<std::uint64_t>(cairo_image_surface_get_width(image.get())) * cairo_image_surface_get_height(image.get());
    if (!pixels || pixels > 64000000) { error = "截图尺寸过大，无法编辑。"; return false; }
    original_ = std::move(image); marks_.clear(); position_ = 0;
    error.clear(); return true;
}
int Document::width() const { return original_ ? cairo_image_surface_get_width(original_.get()) : 0; }
int Document::height() const { return original_ ? cairo_image_surface_get_height(original_.get()) : 0; }
bool Document::add(Mark m) {
    if (!original_ || !std::isfinite(m.from.x) || !std::isfinite(m.from.y) || !std::isfinite(m.to.x) || !std::isfinite(m.to.y)) return false;
    if (!std::isfinite(m.width) || !std::isfinite(m.font_size)) return false;
    for (auto *point : {&m.from, &m.to}) {
        point->x = std::clamp(point->x, 0., static_cast<double>(width()));
        point->y = std::clamp(point->y, 0., static_cast<double>(height()));
    }
    if (m.tool == Tool::Text) {
        if (m.text.empty() || m.text.size() > 16384 || !g_utf8_validate(m.text.data(), m.text.size(), nullptr)) return false;
    } else if (m.tool == Tool::Arrow) {
        if (std::hypot(m.to.x - m.from.x, m.to.y - m.from.y) < 2) return false;
    } else if (std::abs(m.to.x - m.from.x) < 2 || std::abs(m.to.y - m.from.y) < 2) return false;
    m.width = std::clamp(m.width, 1., 16.);
    m.font_size = std::clamp(m.font_size, 12., 96.);
    m.block_size = std::clamp(m.block_size, 8, 64);
    marks_.resize(position_); marks_.push_back(std::move(m)); ++position_;
    return true;
}
bool Document::undo() { if (!can_undo()) return false; --position_; return true; }
bool Document::redo() { if (!can_redo()) return false; ++position_; return true; }
bool Document::crop(Point from, Point to) {
    if (!original_ || !std::isfinite(from.x) || !std::isfinite(from.y) ||
        !std::isfinite(to.x) || !std::isfinite(to.y)) return false;
    const int left = std::floor(std::clamp(std::min(from.x, to.x), 0., double(width())));
    const int top = std::floor(std::clamp(std::min(from.y, to.y), 0., double(height())));
    const int right = std::ceil(std::clamp(std::max(from.x, to.x), 0., double(width())));
    const int bottom = std::ceil(std::clamp(std::max(from.y, to.y), 0., double(height())));
    if (right <= left || bottom <= top) return false;
    auto source = render();
    if (!source || cairo_surface_status(source.get()) != CAIRO_STATUS_SUCCESS) return false;
    Surface cropped(cairo_image_surface_create(CAIRO_FORMAT_ARGB32, right - left, bottom - top));
    if (cairo_surface_status(cropped.get()) != CAIRO_STATUS_SUCCESS) return false;
    auto *cr = cairo_create(cropped.get());
    cairo_set_source_surface(cr, source.get(), -left, -top); cairo_paint(cr); cairo_destroy(cr);
    original_ = std::move(cropped); marks_.clear(); position_ = 0;
    return true;
}
Surface Document::render() const {
    if (!original_) return {};
    Surface result(cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width(), height()));
    auto *cr = cairo_create(result.get());
    cairo_set_source_surface(cr, original_.get(), 0, 0); cairo_paint(cr);
    for (size_t i = 0; i < position_; ++i) {
        if (marks_[i].tool == Tool::Mosaic) pixelate(result.get(), marks_[i]);
        else draw_vector(cr, marks_[i]);
    }
    cairo_destroy(cr);
    return result;
}
bool Document::save(const std::string &path, std::string &error) const {
    if (!original_) { error = "没有可保存的截图。"; return false; }
    auto result = render();
    std::string name = path + ".XXXXXX";
    const int fd = g_mkstemp_full(name.data(), O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) { error = "无法创建截图文件：" + std::string(std::strerror(errno)); return false; }
    struct Output { int fd, error = 0; } output{fd};
    const auto status = cairo_surface_write_to_png_stream(result.get(), +[](void *data, const unsigned char *buffer, unsigned length) {
        auto &output = *static_cast<Output *>(data);
        while (length) {
            const auto count = write(output.fd, buffer, length);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) { output.error = count < 0 ? errno : EIO; return CAIRO_STATUS_WRITE_ERROR; }
            buffer += count; length -= static_cast<unsigned>(count);
        }
        return CAIRO_STATUS_SUCCESS;
    }, &output);
    if (status == CAIRO_STATUS_SUCCESS) {
        int synced;
        do { synced = fsync(fd); } while (synced != 0 && errno == EINTR);
        if (synced != 0) output.error = errno;
    }
    if (close(fd) != 0 && !output.error) output.error = errno;
    if (status != CAIRO_STATUS_SUCCESS || output.error) {
        error = "保存截图失败：" + std::string(output.error ? std::strerror(output.error) : cairo_status_to_string(status));
        g_unlink(name.c_str()); return false;
    }
    if (g_rename(name.c_str(), path.c_str()) != 0) {
        error = "无法保存截图：" + std::string(std::strerror(errno)); g_unlink(name.c_str()); return false;
    }
    error.clear(); return true;
}
}
