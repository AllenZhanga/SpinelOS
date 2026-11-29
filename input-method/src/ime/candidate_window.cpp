#include "candidate_window.hpp"
#include "input-method-unstable-v2-client-protocol.h"

#include <wayland-client.h>
#include <glib.h>
#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <sys/mman.h>
#include <unordered_set>
#include <unistd.h>

namespace spinel::ime {

struct CandidateWindow::Impl {
    struct Buffer {
        Impl *owner = nullptr;
        wl_buffer *buffer = nullptr;
        void *pixels = MAP_FAILED;
        std::size_t size = 0;
        ~Buffer() {
            if (buffer) wl_buffer_destroy(buffer);
            if (pixels != MAP_FAILED) munmap(pixels, size);
        }
    };
    wl_surface *surface = nullptr;
    wl_compositor *compositor = nullptr;
    wl_shm *shm = nullptr;
    zwp_input_popup_surface_v2 *popup = nullptr;
    std::function<void()> flush;
    std::function<std::pair<int, int>(void *)> output_info;
    std::function<void(const char *)> error;
    std::unordered_set<wl_output *> outputs;
    std::vector<std::unique_ptr<Buffer>> buffers;
    CandidateStyle style;
    CandidateView view, rendered_view;
    CandidateLayout rendered_layout;
    bool dirty = false, visible = false;
    guint draw_source = 0;
    int scale = 1, preferred_scale = 0;

    ~Impl() {
        if (draw_source) g_source_remove(draw_source);
        buffers.clear();
        if (popup) zwp_input_popup_surface_v2_destroy(popup);
        if (surface) wl_surface_destroy(surface);
    }

    void update_scale() {
        int next = preferred_scale ? preferred_scale : 1;
        int width = 1100;
        for (auto *output : outputs) {
            const auto info = output_info(output);
            if (!preferred_scale) next = std::max(next, info.first);
            width = std::min(width, std::max(240, info.second - style.shadow * 2));
        }
        next = std::clamp(next, 1, 4);
        if (next == scale && width == style.max_width) return;
        scale = next;
        style.max_width = width;
        dirty = true;
        request_draw();
    }

    void request_draw() {
        if (draw_source || !dirty || !visible) return;
        // Input processing and protocol commits use the normal idle priority.
        // Draw only the latest candidate state once those queued updates have
        // run, rather than allocating and painting a surface for every key.
        draw_source = g_idle_add_full(G_PRIORITY_DEFAULT_IDLE + 10, +[](void *data) -> gboolean {
            auto &self = *static_cast<Impl *>(data);
            self.draw_source = 0;
            self.safe_draw();
            return G_SOURCE_REMOVE;
        }, this, nullptr);
    }

    void safe_draw() {
        try { draw(); } catch (const std::exception &exception) { error(exception.what()); }
    }

    void draw() {
        if (!dirty || !visible || buffers.size() >= 3) return;
        const auto layout = layout_candidates(view, style);
        const int width = layout.width * scale, height = layout.height * scale, stride = width * 4;
        if (width <= 0 || height <= 0 || width > 8192 || height > 8192) throw std::runtime_error("candidate surface size is invalid");
        auto buffer = std::make_unique<Buffer>();
        buffer->owner = this;
        buffer->size = static_cast<std::size_t>(stride) * height;
        const int fd = memfd_create("spinel-ime-candidates", MFD_CLOEXEC);
        if (fd < 0 || ftruncate(fd, static_cast<off_t>(buffer->size)) != 0) {
            if (fd >= 0) close(fd);
            throw std::runtime_error("cannot allocate candidate surface");
        }
        buffer->pixels = mmap(nullptr, buffer->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (buffer->pixels == MAP_FAILED) { close(fd); throw std::runtime_error("cannot map candidate surface"); }
        auto *pool = wl_shm_create_pool(shm, fd, static_cast<std::int32_t>(buffer->size));
        buffer->buffer = wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_ARGB8888);
        wl_shm_pool_destroy(pool); close(fd);
        static const wl_buffer_listener listener = {.release = +[](void *data, wl_buffer *) {
            auto *buffer = static_cast<Buffer *>(data);
            auto &self = *buffer->owner;
            const auto found = std::find_if(self.buffers.begin(), self.buffers.end(), [&](const auto &entry) { return entry.get() == buffer; });
            if (found != self.buffers.end()) self.buffers.erase(found);
            self.request_draw();
        }};
        wl_buffer_add_listener(buffer->buffer, &listener, buffer.get());
        auto *image = cairo_image_surface_create_for_data(static_cast<unsigned char *>(buffer->pixels), CAIRO_FORMAT_ARGB32, width, height, stride);
        auto *cr = cairo_create(image);
        cairo_scale(cr, scale, scale);
        render_candidates(cr, view, style, layout);
        cairo_surface_flush(image);
        const bool ok = cairo_status(cr) == CAIRO_STATUS_SUCCESS && cairo_surface_status(image) == CAIRO_STATUS_SUCCESS;
        cairo_destroy(cr); cairo_surface_destroy(image);
        if (!ok) throw std::runtime_error("cannot render candidate surface");
        wl_surface_set_buffer_scale(surface, scale);
        auto *region = wl_compositor_create_region(compositor);
        wl_region_add(region, style.shadow, style.shadow, static_cast<int>(layout.panel.width), static_cast<int>(layout.panel.height));
        wl_surface_set_input_region(surface, region);
        wl_region_destroy(region);
        wl_surface_attach(surface, buffer->buffer, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, width, height);
        wl_surface_commit(surface);
        buffers.push_back(std::move(buffer));
        rendered_view = view;
        rendered_layout = layout;
        dirty = false;
        flush();
    }
};

CandidateWindow::CandidateWindow(wl_compositor *compositor, wl_shm *shm, zwp_input_method_v2 *method,
                                 std::function<void()> flush, std::function<std::pair<int, int>(void *)> output_info,
                                 std::function<void(const char *)> error)
    : impl_(std::make_unique<Impl>()) {
    impl_->shm = shm;
    impl_->compositor = compositor;
    impl_->flush = std::move(flush);
    impl_->output_info = std::move(output_info);
    impl_->error = std::move(error);
    impl_->surface = wl_compositor_create_surface(compositor);
    impl_->popup = zwp_input_method_v2_get_input_popup_surface(method, impl_->surface);
    static const zwp_input_popup_surface_v2_listener popup_listener = {
        .text_input_rectangle = +[](void *, zwp_input_popup_surface_v2 *, std::int32_t, std::int32_t, std::int32_t, std::int32_t) {}
    };
    zwp_input_popup_surface_v2_add_listener(impl_->popup, &popup_listener, impl_.get());
    static const wl_surface_listener surface_listener = {
        .enter = +[](void *data, wl_surface *, wl_output *output) { auto &self=*static_cast<Impl *>(data);self.outputs.insert(output);self.update_scale(); },
        .leave = +[](void *data, wl_surface *, wl_output *output) { auto &self=*static_cast<Impl *>(data);self.outputs.erase(output);self.update_scale(); },
#ifdef WL_SURFACE_PREFERRED_BUFFER_SCALE_SINCE_VERSION
        .preferred_buffer_scale = +[](void *data, wl_surface *, std::int32_t scale) { auto &self=*static_cast<Impl *>(data);self.preferred_scale=scale;self.update_scale(); },
#endif
#ifdef WL_SURFACE_PREFERRED_BUFFER_TRANSFORM_SINCE_VERSION
        .preferred_buffer_transform = +[](void *, wl_surface *, std::uint32_t) {},
#endif
    };
    wl_surface_add_listener(impl_->surface, &surface_listener, impl_.get());
}

CandidateWindow::~CandidateWindow() = default;
wl_surface *CandidateWindow::surface() const { return impl_->surface; }

void CandidateWindow::update(CandidateView view) {
    impl_->view = std::move(view);
    impl_->dirty = true;
    if (impl_->view.preedit.empty()) {
        if (impl_->draw_source) { g_source_remove(impl_->draw_source); impl_->draw_source = 0; }
        if (impl_->visible) { wl_surface_attach(impl_->surface, nullptr, 0, 0); wl_surface_commit(impl_->surface); impl_->flush(); }
        impl_->visible = false;
        return;
    }
    impl_->visible = true;
    impl_->request_draw();
}

void CandidateWindow::set_light(bool light) { impl_->style.light=light;impl_->dirty=true;impl_->request_draw(); }
void CandidateWindow::refresh_outputs() { impl_->update_scale(); }
void CandidateWindow::remove_output(void *output) {
    impl_->outputs.erase(static_cast<wl_output *>(output));
    impl_->update_scale();
}

int CandidateWindow::hit(double x, double y, std::uint64_t revision) const {
    if (!impl_->visible || impl_->rendered_view.revision != revision) return -1;
    return impl_->rendered_layout.hit(x, y, impl_->rendered_view);
}

}  // namespace spinel::ime
