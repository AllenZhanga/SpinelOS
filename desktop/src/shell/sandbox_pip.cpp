#include "sandbox_pip.hpp"

#include "../common.hpp"
#include "../desktop_apps.hpp"
#include "../relay_client.hpp"
#include "../sandbox_manager.hpp"
#include "../sandbox_stream_codec.hpp"

extern "C" {
#include <glib-unix.h>
#include <linux/input-event-codes.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include "wlr-screencopy-unstable-v1-client-protocol.h"
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"
#include "virtual-keyboard-unstable-v1-client-protocol.h"
}

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

enum class PipGlyph {
    Shield,
    Plus,
    Refresh,
    Expand,
    Shrink,
    Minimize,
    Stop,
};

struct PipGlyphCtx {
    NativeShellState *ns = nullptr;
    PipGlyph kind = PipGlyph::Shield;
    bool danger = false;
};

void put_u16(std::vector<uint8_t> &b, uint16_t v) {
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    b.push_back(static_cast<uint8_t>(v & 0xFF));
}

void put_u32(std::vector<uint8_t> &b, uint32_t v) {
    b.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    b.push_back(static_cast<uint8_t>(v & 0xFF));
}

struct RemoteDisplayInfo {
    int index = 0;
    std::string name;
    int w = 0;
    int h = 0;
    bool active = false;
};

void send_remote_mode(const std::shared_ptr<E2eeTunnel> &tun, bool takeover, int max_w) {
    if (!tun) return;
    uint16_t mw = static_cast<uint16_t>(std::clamp(max_w, 0, 3840));
    uint8_t payload[3] = {
        static_cast<uint8_t>(takeover ? 1 : 0),
        static_cast<uint8_t>((mw >> 8) & 0xFF),
        static_cast<uint8_t>(mw & 0xFF),
    };
    tun->send_msg(sandbox_stream::MSG_SET_MODE, payload, sizeof(payload));
}

std::vector<RemoteDisplayInfo> parse_remote_displays_json(const std::string &json) {
    std::vector<RemoteDisplayInfo> out;
    size_t pos = 0;
    while (pos < json.size()) {
        size_t ob = json.find('{', pos);
        if (ob == std::string::npos) break;
        size_t cb = json.find('}', ob);
        if (cb == std::string::npos) break;
        std::string obj = json.substr(ob, cb - ob + 1);
        pos = cb + 1;

        RemoteDisplayInfo d;
        auto parse_int = [&](const char *key, int &dst) {
            std::string pat = std::string("\"") + key + "\":";
            size_t k = obj.find(pat);
            if (k == std::string::npos) return;
            k += pat.size();
            while (k < obj.size() && obj[k] == ' ') ++k;
            size_t e = k;
            while (e < obj.size() && (obj[e] == '-' || (obj[e] >= '0' && obj[e] <= '9'))) ++e;
            if (e > k) {
                try { dst = std::stoi(obj.substr(k, e - k)); } catch (...) {}
            }
        };
        parse_int("index", d.index);
        parse_int("w", d.w);
        parse_int("h", d.h);
        if (size_t k = obj.find("\"name\":\""); k != std::string::npos) {
            k += 8;
            std::string nm;
            while (k < obj.size() && obj[k] != '"') {
                if (obj[k] == '\\' && k + 1 < obj.size()) ++k;
                nm.push_back(obj[k++]);
            }
            d.name = nm;
        }
        d.active = (obj.find("\"active\":true") != std::string::npos);
        out.push_back(std::move(d));
    }
    return out;
}

}  // namespace

struct SandboxPipState {
    NativeShellState *ns = nullptr;

    GtkWindow *win = nullptr;
    GtkWidget *outer_box = nullptr;
    GtkWidget *card = nullptr;
    GtkWidget *header_box = nullptr;
    GtkWidget *dot_lbl = nullptr;
    GtkWidget *title_lbl = nullptr;
    GtkWidget *net_lbl = nullptr;
    GtkWidget *btn_launch = nullptr;
    GtkWidget *launch_popover = nullptr;
    GtkWidget *launch_popover_box = nullptr;
    GtkWidget *btn_size = nullptr;
    GtkWidget *size_popover = nullptr;
    GtkWidget *size_popover_box = nullptr;
    GtkWidget *btn_reset = nullptr;
    GtkWidget *btn_diff = nullptr;
    GtkWidget *btn_expand = nullptr;
    GtkWidget *expand_icon_da = nullptr;
    GtkWidget *expand_lbl = nullptr;
    GtkWidget *btn_min = nullptr;
    GtkWidget *btn_stop = nullptr;
    GtkWidget *video_da = nullptr;

    bool visible = false;
    bool minimized = false;
    bool takeover = false;
    bool fullscreen = false;
    bool last_running = false;
    int pip_req_w = 0;  // 0 = adaptive max fit for current display
    int pip_req_h = 0;
    int remote_max_w = 0;  // 0 = auto, or 1280/1920/2560/3840

    double canvas_press_x = 0.0;
    double canvas_press_y = 0.0;
    bool canvas_drag_moved = false;

    guint poll_timer_id = 0;
    guint capture_timer_id = 0;
    guint fd_watch_id = 0;

    // Remote Peer Stream mode
    bool remote_mode = false;
    bool remote_host_mode = false;
    std::string remote_device_id;
    std::string remote_status;
    std::atomic<bool> remote_stop{false};
    std::atomic<bool> remote_frame_pending{false};
    std::mutex remote_mu;
    std::shared_ptr<E2eeTunnel> remote_tun;
    std::thread remote_thread;
    std::vector<uint8_t> remote_bgra;
    std::vector<RemoteDisplayInfo> remote_displays;
    int remote_w = 0;
    int remote_h = 0;
    uint32_t last_remote_move_ms = 0;

    // Local Wayland sandbox client objects
    struct wl_display *wl_dpy = nullptr;
    struct wl_registry *wl_reg = nullptr;
    struct wl_shm *wl_shm = nullptr;
    struct wl_output *wl_output = nullptr;
    struct wl_seat *wl_seat = nullptr;
    struct zwlr_screencopy_manager_v1 *sc_mgr = nullptr;
    struct zwlr_virtual_pointer_manager_v1 *vp_mgr = nullptr;
    struct zwlr_virtual_pointer_v1 *vptr = nullptr;
    struct zwp_virtual_keyboard_manager_v1 *vk_mgr = nullptr;
    struct zwp_virtual_keyboard_v1 *vkbd = nullptr;
    bool keymap_sent = false;

    // Local Screencopy SHM & rendered frame buffer
    bool capturing = false;
    struct zwlr_screencopy_frame_v1 *cur_frame = nullptr;
    uint32_t frame_format = 0;
    uint32_t frame_w = 0;
    uint32_t frame_h = 0;
    uint32_t frame_stride = 0;
    uint32_t frame_flags = 0;

    int shm_fd = -1;
    void *shm_map = nullptr;
    size_t shm_size = 0;
    struct wl_shm_pool *shm_pool = nullptr;
    struct wl_buffer *shm_buf = nullptr;
    uint32_t shm_w = 0;
    uint32_t shm_h = 0;
    uint32_t shm_stride = 0;
    uint32_t shm_format = 0;

    cairo_surface_t *surface = nullptr;
    int surface_w = 0;
    int surface_h = 0;
};

namespace {

uint32_t now_msec() {
    return static_cast<uint32_t>(g_get_monotonic_time() / 1000);
}

void ensure_labwc_pip_window_rule() {
    const char *xdg_cfg = std::getenv("XDG_CONFIG_HOME");
    fs::path cfg_base = (xdg_cfg && *xdg_cfg) ? fs::path(xdg_cfg) : (fs::path(home_dir()) / ".config");
    fs::path user_rc = cfg_base / "labwc/rc.xml";
    std::error_code ec;
    if (!fs::exists(user_rc, ec)) {
        fs::create_directories(user_rc.parent_path(), ec);
        if (fs::exists("/etc/xdg/labwc/rc.xml", ec)) {
            fs::copy_file("/etc/xdg/labwc/rc.xml", user_rc, fs::copy_options::overwrite_existing, ec);
        }
    }
    std::ifstream in(user_rc);
    if (!in) return;
    std::ostringstream ss;
    ss << in.rdbuf();
    std::string xml = ss.str();
    if (xml.find("Spinel 平行沙箱") != std::string::npos) return;

    auto close_pos = xml.rfind("</labwc_config>");
    if (close_pos == std::string::npos) return;
    std::string rule_block =
        "  <windowRules>\n"
        "    <windowRule title=\"Spinel 平行沙箱\" serverDecoration=\"no\" skipTaskbar=\"yes\" skipWindowSwitcher=\"yes\" matchOnce=\"true\">\n"
        "      <action name=\"ToggleAlwaysOnTop\" />\n"
        "      <action name=\"ToggleOmnipresent\" />\n"
        "    </windowRule>\n"
        "    <windowRule title=\"Spinel 平行沙箱\" serverDecoration=\"no\" skipTaskbar=\"yes\" skipWindowSwitcher=\"yes\" />\n"
        "  </windowRules>\n";
    xml.insert(close_pos, rule_block);
    if (write_text_file(user_rc.string(), xml) && has_executable("labwc")) {
        spawn_argv_detached({"labwc", "--reconfigure"});
    }
}

void begin_native_window_move(SandboxPipState *pip, GtkWidget *widget, double wx, double wy, GdkEvent *ev = nullptr) {
    if (!pip || !pip->win || !widget) return;
    GdkSurface *surf = gtk_native_get_surface(GTK_NATIVE(pip->win));
    if (!surf || !GDK_IS_TOPLEVEL(surf)) return;

    graphene_point_t src = GRAPHENE_POINT_INIT(static_cast<float>(wx), static_cast<float>(wy));
    graphene_point_t dst{};
    if (!gtk_widget_compute_point(widget, GTK_WIDGET(pip->win), &src, &dst)) {
        dst = src;
    }
    double sx = 0.0, sy = 0.0;
    gtk_native_get_surface_transform(GTK_NATIVE(pip->win), &sx, &sy);

    GdkDevice *dev = ev ? gdk_event_get_device(ev) : nullptr;
    if (!dev) {
        if (GdkDisplay *disp = gtk_widget_get_display(GTK_WIDGET(pip->win))) {
            if (GdkSeat *seat = gdk_display_get_default_seat(disp)) {
                dev = gdk_seat_get_pointer(seat);
            }
        }
    }
    uint32_t ts = ev ? gdk_event_get_time(ev) : GDK_CURRENT_TIME;
    if (!dev) return;
    gdk_toplevel_begin_move(GDK_TOPLEVEL(surf), dev, 1, dst.x + sx, dst.y + sy, ts);
}

void draw_pip_glyph_cb(GtkDrawingArea *, cairo_t *cr, int w, int h, gpointer data) {
    auto *ctx = static_cast<PipGlyphCtx *>(data);
    if (!ctx || !ctx->ns || w <= 0 || h <= 0) return;

    double r = 0.94, g = 0.96, b = 0.99, a = 0.92;
    if (ctx->ns->theme.is_light) { r = 0.08; g = 0.12; b = 0.20; }
    if (ctx->danger) { r = 0.94; g = 0.32; b = 0.36; }

    cairo_save(cr);
    cairo_set_source_rgba(cr, r, g, b, a);
    cairo_set_line_width(cr, 1.5);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);

    double cx = w * 0.5;
    double cy = h * 0.5;
    double u = std::min(w, h) * 0.34;

    switch (ctx->kind) {
    case PipGlyph::Shield:
        cairo_move_to(cr, cx, cy - u * 1.15);
        cairo_line_to(cr, cx + u, cy - u * 0.65);
        cairo_line_to(cr, cx + u * 0.85, cy + u * 0.35);
        cairo_line_to(cr, cx, cy + u * 1.15);
        cairo_line_to(cr, cx - u * 0.85, cy + u * 0.35);
        cairo_line_to(cr, cx - u, cy - u * 0.65);
        cairo_close_path(cr);
        cairo_stroke(cr);
        break;
    case PipGlyph::Plus:
        cairo_move_to(cr, cx - u, cy); cairo_line_to(cr, cx + u, cy);
        cairo_move_to(cr, cx, cy - u); cairo_line_to(cr, cx, cy + u);
        cairo_stroke(cr);
        break;
    case PipGlyph::Refresh:
        cairo_arc(cr, cx, cy, u * 0.92, -0.35, 1.38 * M_PI);
        cairo_stroke(cr);
        cairo_move_to(cr, cx + u * 0.55, cy - u * 0.95);
        cairo_line_to(cr, cx + u * 0.95, cy - u * 0.35);
        cairo_line_to(cr, cx + u * 0.32, cy - u * 0.25);
        cairo_stroke(cr);
        break;
    case PipGlyph::Expand:
        cairo_move_to(cr, cx + u * 0.15, cy - u);
        cairo_line_to(cr, cx + u, cy - u);
        cairo_line_to(cr, cx + u, cy - u * 0.15);
        cairo_move_to(cr, cx + u, cy - u);
        cairo_line_to(cr, cx + u * 0.2, cy - u * 0.2);
        cairo_move_to(cr, cx - u * 0.15, cy + u);
        cairo_line_to(cr, cx - u, cy + u);
        cairo_line_to(cr, cx - u, cy + u * 0.15);
        cairo_move_to(cr, cx - u, cy + u);
        cairo_line_to(cr, cx - u * 0.2, cy + u * 0.2);
        cairo_stroke(cr);
        break;
    case PipGlyph::Shrink:
        cairo_move_to(cr, cx + u * 0.22, cy - u * 0.22);
        cairo_line_to(cr, cx + u * 0.22, cy - u * 0.92);
        cairo_move_to(cr, cx + u * 0.22, cy - u * 0.22);
        cairo_line_to(cr, cx + u * 0.92, cy - u * 0.22);
        cairo_move_to(cr, cx + u, cy - u);
        cairo_line_to(cr, cx + u * 0.22, cy - u * 0.22);
        cairo_move_to(cr, cx - u * 0.22, cy + u * 0.22);
        cairo_line_to(cr, cx - u * 0.22, cy + u * 0.92);
        cairo_move_to(cr, cx - u * 0.22, cy + u * 0.22);
        cairo_line_to(cr, cx - u * 0.92, cy + u * 0.22);
        cairo_move_to(cr, cx - u, cy + u);
        cairo_line_to(cr, cx - u * 0.22, cy + u * 0.22);
        cairo_stroke(cr);
        break;
    case PipGlyph::Minimize:
        cairo_move_to(cr, cx - u, cy + u * 0.45);
        cairo_line_to(cr, cx + u, cy + u * 0.45);
        cairo_stroke(cr);
        break;
    case PipGlyph::Stop:
        shell_internal::cairo_rounded_rect(cr, cx - u * 0.78, cy - u * 0.78, u * 1.56, u * 1.56, 2.0);
        cairo_fill(cr);
        break;
    }
    cairo_restore(cr);
}

void free_glyph_ctx(gpointer d) { delete static_cast<PipGlyphCtx *>(d); }

GtkWidget *make_pip_glyph_da(NativeShellState *ns, PipGlyph kind, bool danger = false, int sz = 13) {
    GtkWidget *da = gtk_drawing_area_new();
    gtk_widget_set_size_request(da, sz, sz);
    auto *ctx = new PipGlyphCtx{ns, kind, danger};
    g_object_set_data_full(G_OBJECT(da), "pip-glyph-ctx", ctx, free_glyph_ctx);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(da), draw_pip_glyph_cb, ctx, nullptr);
    return da;
}

GtkWidget *make_pip_btn_content(NativeShellState *ns,
                                PipGlyph kind,
                                const char *text,
                                bool danger,
                                GtkWidget **out_da = nullptr,
                                GtkWidget **out_lbl = nullptr) {
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    GtkWidget *da = make_pip_glyph_da(ns, kind, danger, 13);
    GtkWidget *lbl = gtk_label_new(text);
    gtk_box_append(GTK_BOX(row), da);
    gtk_box_append(GTK_BOX(row), lbl);
    if (out_da) *out_da = da;
    if (out_lbl) *out_lbl = lbl;
    return row;
}

void release_shm_buffer(SandboxPipState *pip) {
    if (pip->shm_buf) { wl_buffer_destroy(pip->shm_buf); pip->shm_buf = nullptr; }
    if (pip->shm_pool) { wl_shm_pool_destroy(pip->shm_pool); pip->shm_pool = nullptr; }
    if (pip->shm_map && pip->shm_map != MAP_FAILED) { ::munmap(pip->shm_map, pip->shm_size); pip->shm_map = nullptr; }
    if (pip->shm_fd >= 0) { ::close(pip->shm_fd); pip->shm_fd = -1; }
    pip->shm_size = pip->shm_w = pip->shm_h = pip->shm_stride = pip->shm_format = 0;
}

bool ensure_shm_buffer(SandboxPipState *pip, uint32_t w, uint32_t h, uint32_t stride, uint32_t fmt) {
    if (!pip->wl_shm || w == 0 || h == 0 || stride == 0) return false;
    if (w > 8192 || h > 8192 || stride < w * 4 || stride > 8192u * 4u) return false;
    if (pip->shm_buf && pip->shm_w == w && pip->shm_h == h && pip->shm_stride == stride && pip->shm_format == fmt) {
        return true;
    }
    release_shm_buffer(pip);
    size_t sz = static_cast<size_t>(stride) * static_cast<size_t>(h);
    if (sz == 0 || sz > 256ULL * 1024ULL * 1024ULL) return false;
    int fd = ::memfd_create("spinel-sandbox-frame", MFD_CLOEXEC);
    if (fd < 0) return false;
    if (::ftruncate(fd, static_cast<off_t>(sz)) != 0) { ::close(fd); return false; }
    void *map = ::mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) { ::close(fd); return false; }
    struct wl_shm_pool *pool = wl_shm_create_pool(pip->wl_shm, fd, static_cast<int32_t>(sz));
    if (!pool) { ::munmap(map, sz); ::close(fd); return false; }
    struct wl_buffer *buf = wl_shm_pool_create_buffer(
        pool, 0, static_cast<int32_t>(w), static_cast<int32_t>(h), static_cast<int32_t>(stride), fmt);
    if (!buf) { wl_shm_pool_destroy(pool); ::munmap(map, sz); ::close(fd); return false; }
    pip->shm_fd = fd; pip->shm_map = map; pip->shm_size = sz; pip->shm_pool = pool; pip->shm_buf = buf;
    pip->shm_w = w; pip->shm_h = h; pip->shm_stride = stride; pip->shm_format = fmt;
    return true;
}

void send_virtual_keymap(SandboxPipState *pip) {
    if (!pip || !pip->vkbd || pip->keymap_sent) return;
    struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!ctx) return;
    struct xkb_rule_names names{};
    names.layout = "us";
    struct xkb_keymap *keymap = xkb_keymap_new_from_names(ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!keymap) { xkb_context_unref(ctx); return; }
    char *str = xkb_keymap_get_as_string(keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
    if (str) {
        size_t len = std::strlen(str) + 1;
        int fd = ::memfd_create("spinel-sandbox-keymap", MFD_CLOEXEC);
        if (fd >= 0) {
            if (::ftruncate(fd, static_cast<off_t>(len)) == 0) {
                size_t off = 0;
                while (off < len) {
                    ssize_t w = ::write(fd, str + off, len - off);
                    if (w <= 0) break;
                    off += static_cast<size_t>(w);
                }
                ::lseek(fd, 0, SEEK_SET);
                zwp_virtual_keyboard_v1_keymap(
                    pip->vkbd, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, static_cast<uint32_t>(len));
                pip->keymap_sent = true;
            }
            ::close(fd);
        }
        std::free(str);
    }
    xkb_keymap_unref(keymap);
    xkb_context_unref(ctx);
}

void copy_bgra_to_cairo_surface(SandboxPipState *pip,
                                const uint8_t *src,
                                size_t src_buf_size,
                                uint32_t wl_fmt,
                                int w,
                                int h,
                                int src_stride,
                                bool y_invert) {
    if (!pip || !src || w <= 0 || h <= 0 || src_stride <= 0) return;
    if (!pip->surface || pip->surface_w != w || pip->surface_h != h) {
        if (pip->surface) cairo_surface_destroy(pip->surface);
        pip->surface = cairo_image_surface_create(CAIRO_FORMAT_RGB24, w, h);
        pip->surface_w = w;
        pip->surface_h = h;
    }
    if (!pip->surface || cairo_surface_status(pip->surface) != CAIRO_STATUS_SUCCESS) return;

    cairo_surface_flush(pip->surface);
    unsigned char *dst = cairo_image_surface_get_data(pip->surface);
    int dst_stride = cairo_image_surface_get_stride(pip->surface);
    if (dst && dst_stride > 0) {
        sandbox_stream::convert_wl_shm_to_bgra(
            src,
            src_buf_size,
            wl_fmt,
            static_cast<uint32_t>(w),
            static_cast<uint32_t>(h),
            static_cast<uint32_t>(src_stride),
            y_invert,
            dst,
            static_cast<uint32_t>(dst_stride));
    }
    cairo_surface_mark_dirty(pip->surface);
}

void on_frame_buffer(void *data, struct zwlr_screencopy_frame_v1 *frame,
                     uint32_t format, uint32_t width, uint32_t height, uint32_t stride) {
    auto *pip = static_cast<SandboxPipState *>(data);
    if (!pip || frame != pip->cur_frame) return;
    pip->frame_format = format; pip->frame_w = width; pip->frame_h = height;
    pip->frame_stride = stride; pip->frame_flags = 0;
    if (ensure_shm_buffer(pip, width, height, stride, format)) {
        zwlr_screencopy_frame_v1_copy(frame, pip->shm_buf);
    } else {
        zwlr_screencopy_frame_v1_destroy(frame);
        pip->cur_frame = nullptr;
        pip->capturing = false;
    }
}

void on_frame_flags(void *data, struct zwlr_screencopy_frame_v1 *frame, uint32_t flags) {
    auto *pip = static_cast<SandboxPipState *>(data);
    if (pip && frame == pip->cur_frame) pip->frame_flags = flags;
}

void on_frame_ready(void *data, struct zwlr_screencopy_frame_v1 *frame, uint32_t, uint32_t, uint32_t) {
    auto *pip = static_cast<SandboxPipState *>(data);
    if (!pip || frame != pip->cur_frame) return;
    if (!pip->remote_mode && pip->shm_map) {
        bool y_inv = (pip->frame_flags & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT) != 0;
        copy_bgra_to_cairo_surface(pip, static_cast<const uint8_t *>(pip->shm_map),
                                   pip->shm_size, pip->frame_format,
                                   static_cast<int>(pip->frame_w), static_cast<int>(pip->frame_h),
                                   static_cast<int>(pip->frame_stride), y_inv);
    }
    zwlr_screencopy_frame_v1_destroy(frame);
    pip->cur_frame = nullptr;
    pip->capturing = false;
    if (pip->video_da) gtk_widget_queue_draw(pip->video_da);
}

void on_frame_failed(void *data, struct zwlr_screencopy_frame_v1 *frame) {
    auto *pip = static_cast<SandboxPipState *>(data);
    if (!pip || frame != pip->cur_frame) return;
    zwlr_screencopy_frame_v1_destroy(frame);
    pip->cur_frame = nullptr;
    pip->capturing = false;
}

const struct zwlr_screencopy_frame_v1_listener kFrameListener = {
    on_frame_buffer, on_frame_flags, on_frame_ready, on_frame_failed, nullptr, nullptr, nullptr
};

void on_reg_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t version) {
    auto *pip = static_cast<SandboxPipState *>(data);
    if (!pip || !iface) return;
    if (std::strcmp(iface, wl_shm_interface.name) == 0 && !pip->wl_shm) {
        pip->wl_shm = static_cast<struct wl_shm *>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
    } else if (std::strcmp(iface, wl_output_interface.name) == 0 && !pip->wl_output) {
        pip->wl_output = static_cast<struct wl_output *>(wl_registry_bind(reg, name, &wl_output_interface, std::min(version, 2u)));
    } else if (std::strcmp(iface, wl_seat_interface.name) == 0 && !pip->wl_seat) {
        pip->wl_seat = static_cast<struct wl_seat *>(wl_registry_bind(reg, name, &wl_seat_interface, 1));
    } else if (std::strcmp(iface, zwlr_screencopy_manager_v1_interface.name) == 0 && !pip->sc_mgr) {
        pip->sc_mgr = static_cast<struct zwlr_screencopy_manager_v1 *>(
            wl_registry_bind(reg, name, &zwlr_screencopy_manager_v1_interface, 1));
    } else if (std::strcmp(iface, zwlr_virtual_pointer_manager_v1_interface.name) == 0 && !pip->vp_mgr) {
        pip->vp_mgr = static_cast<struct zwlr_virtual_pointer_manager_v1 *>(
            wl_registry_bind(reg, name, &zwlr_virtual_pointer_manager_v1_interface, 1));
    } else if (std::strcmp(iface, zwp_virtual_keyboard_manager_v1_interface.name) == 0 && !pip->vk_mgr) {
        pip->vk_mgr = static_cast<struct zwp_virtual_keyboard_manager_v1 *>(
            wl_registry_bind(reg, name, &zwp_virtual_keyboard_manager_v1_interface, 1));
    }
}

void on_reg_remove(void *, struct wl_registry *, uint32_t) {}
const struct wl_registry_listener kRegListener = { on_reg_global, on_reg_remove };

void disconnect_sandbox_wl(SandboxPipState *pip) {
    if (!pip) return;
    if (pip->capture_timer_id > 0) { g_source_remove(pip->capture_timer_id); pip->capture_timer_id = 0; }
    if (pip->fd_watch_id > 0) { g_source_remove(pip->fd_watch_id); pip->fd_watch_id = 0; }
    if (pip->cur_frame) { zwlr_screencopy_frame_v1_destroy(pip->cur_frame); pip->cur_frame = nullptr; }
    pip->capturing = false;
    release_shm_buffer(pip);
    if (pip->vptr) { zwlr_virtual_pointer_v1_destroy(pip->vptr); pip->vptr = nullptr; }
    if (pip->vp_mgr) { zwlr_virtual_pointer_manager_v1_destroy(pip->vp_mgr); pip->vp_mgr = nullptr; }
    if (pip->vkbd) { zwp_virtual_keyboard_v1_destroy(pip->vkbd); pip->vkbd = nullptr; }
    if (pip->vk_mgr) { zwp_virtual_keyboard_manager_v1_destroy(pip->vk_mgr); pip->vk_mgr = nullptr; }
    pip->keymap_sent = false;
    if (pip->sc_mgr) { zwlr_screencopy_manager_v1_destroy(pip->sc_mgr); pip->sc_mgr = nullptr; }
    if (pip->wl_output) { wl_output_destroy(pip->wl_output); pip->wl_output = nullptr; }
    if (pip->wl_seat) { wl_seat_destroy(pip->wl_seat); pip->wl_seat = nullptr; }
    if (pip->wl_shm) { wl_shm_destroy(pip->wl_shm); pip->wl_shm = nullptr; }
    if (pip->wl_reg) { wl_registry_destroy(pip->wl_reg); pip->wl_reg = nullptr; }
    if (pip->wl_dpy) { wl_display_disconnect(pip->wl_dpy); pip->wl_dpy = nullptr; }
}

gboolean on_wl_fd_ready(gint, GIOCondition cond, gpointer data) {
    auto *pip = static_cast<SandboxPipState *>(data);
    if (!pip || !pip->wl_dpy) return G_SOURCE_REMOVE;
    if ((cond & (G_IO_ERR | G_IO_HUP)) || wl_display_dispatch(pip->wl_dpy) < 0) {
        pip->fd_watch_id = 0;
        disconnect_sandbox_wl(pip);
        return G_SOURCE_REMOVE;
    }
    wl_display_flush(pip->wl_dpy);
    return G_SOURCE_CONTINUE;
}

bool ensure_sandbox_wl_connected(SandboxPipState *pip) {
    if (!pip || pip->remote_mode) return false;
    if (pip->wl_dpy) return true;

    std::string sock = sandbox_runtime_dir() + "/" + sandbox_socket_name();
    struct wl_display *dpy = wl_display_connect(sock.c_str());
    if (!dpy) return false;

    pip->wl_dpy = dpy;
    pip->wl_reg = wl_display_get_registry(dpy);
    wl_registry_add_listener(pip->wl_reg, &kRegListener, pip);
    wl_display_roundtrip(dpy);
    if (pip->vp_mgr && !pip->vptr) {
        pip->vptr = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(pip->vp_mgr, pip->wl_seat);
    }
    if (pip->vk_mgr && pip->wl_seat && !pip->vkbd) {
        pip->vkbd = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(pip->vk_mgr, pip->wl_seat);
        send_virtual_keymap(pip);
    }
    wl_display_flush(dpy);

    int fd = wl_display_get_fd(dpy);
    if (fd >= 0) {
        pip->fd_watch_id = g_unix_fd_add(fd, static_cast<GIOCondition>(G_IO_IN | G_IO_ERR | G_IO_HUP),
                                         on_wl_fd_ready, pip);
    }
    return pip->sc_mgr != nullptr && pip->wl_output != nullptr;
}

void trigger_screencopy_frame(SandboxPipState *pip) {
    if (!pip || pip->remote_mode || !pip->visible || pip->minimized || pip->capturing) return;
    if (!ensure_sandbox_wl_connected(pip)) return;
    if (!pip->sc_mgr || !pip->wl_output || !pip->wl_dpy) return;

    pip->cur_frame = zwlr_screencopy_manager_v1_capture_output(pip->sc_mgr, 1, pip->wl_output);
    if (!pip->cur_frame) return;
    pip->capturing = true;
    zwlr_screencopy_frame_v1_add_listener(pip->cur_frame, &kFrameListener, pip);
    wl_display_flush(pip->wl_dpy);
}

void refresh_capture_timer(SandboxPipState *pip) {
    if (!pip) return;
    if (pip->capture_timer_id > 0) {
        g_source_remove(pip->capture_timer_id);
        pip->capture_timer_id = 0;
    }
    if (pip->remote_mode || !pip->visible || pip->minimized || !pip->last_running) return;
    guint interval_ms = pip->takeover ? 33u : 66u;
    pip->capture_timer_id = g_timeout_add(interval_ms, +[](gpointer d) -> gboolean {
        trigger_screencopy_frame(static_cast<SandboxPipState *>(d));
        return G_SOURCE_CONTINUE;
    }, pip);
    trigger_screencopy_frame(pip);
}

/* ---------------- Remote Mode Stream Helpers ---------------- */

void apply_pip_window_geometry(SandboxPipState *pip);
void sync_pip_state(SandboxPipState *pip);
void rebuild_launch_popover_items(SandboxPipState *pip);

void disconnect_remote_tunnel(SandboxPipState *pip) {
    if (!pip) return;
    pip->remote_stop.store(true);
    {
        std::lock_guard<std::mutex> lk(pip->remote_mu);
        if (pip->remote_tun) pip->remote_tun->close();
    }
    if (pip->remote_thread.joinable()) pip->remote_thread.join();
    {
        std::lock_guard<std::mutex> lk(pip->remote_mu);
        pip->remote_tun.reset();
        pip->remote_bgra.clear();
        pip->remote_displays.clear();
        pip->remote_w = 0;
        pip->remote_h = 0;
    }
    pip->remote_mode = false;
    pip->remote_host_mode = false;
    pip->remote_max_w = 0;
    pip->remote_device_id.clear();
    pip->remote_status.clear();
}

void connect_remote_tunnel(SandboxPipState *pip, const std::string &device_id, bool host_mode) {
    if (!pip || device_id.empty()) return;
    disconnect_remote_tunnel(pip);
    disconnect_sandbox_wl(pip);

    pip->remote_stop.store(false);
    pip->remote_mode = true;
    pip->remote_host_mode = host_mode;
    pip->takeover = host_mode;
    pip->remote_device_id = device_id;
    pip->remote_status = host_mode ? "正在连接远程主机桌面…" : "正在连接远程沙箱…";
    pip->visible = true;
    pip->minimized = false;
    if (pip->surface) {
        cairo_surface_destroy(pip->surface);
        pip->surface = nullptr;
        pip->surface_w = 0;
        pip->surface_h = 0;
    }
    rebuild_launch_popover_items(pip);
    apply_pip_window_geometry(pip);
    sync_pip_state(pip);

    const bool init_takeover = host_mode;
    pip->remote_thread = std::thread([pip, device_id, host_mode, init_takeover]() {
        std::string err;
        auto tun = E2eeTunnel::dial_remote_host(device_id, err, host_mode);
        if (!tun || pip->remote_stop.load()) {
            {
                std::lock_guard<std::mutex> lk(pip->remote_mu);
                pip->remote_status = err.empty() ? "远程连接失败" : err;
            }
            g_idle_add(+[](gpointer d) -> gboolean {
                auto *p = static_cast<SandboxPipState *>(d);
                if (p && p->remote_mode) {
                    apply_pip_window_geometry(p);
                    if (p->video_da) gtk_widget_queue_draw(p->video_da);
                }
                return G_SOURCE_REMOVE;
            }, pip);
            return;
        }

        auto shared_tun = std::shared_ptr<E2eeTunnel>(std::move(tun));
        {
            std::lock_guard<std::mutex> lk(pip->remote_mu);
            pip->remote_tun = shared_tun;
            pip->remote_status = shared_tun->transport_label();
        }
        uint8_t sess_cfg[2] = {
            static_cast<uint8_t>(host_mode ? 1 : 0),
            sandbox_stream::SESSION_CAP_JPEG_RECT,
        };
        shared_tun->send_msg(sandbox_stream::MSG_SESSION_CONFIG, sess_cfg, sizeof(sess_cfg));
        send_remote_mode(shared_tun, init_takeover, 0);
        shared_tun->send_msg(sandbox_stream::MSG_KEYFRAME_REQ, nullptr, 0);

        g_idle_add(+[](gpointer d) -> gboolean {
            auto *p = static_cast<SandboxPipState *>(d);
            if (p && p->remote_mode) {
                apply_pip_window_geometry(p);
                sync_pip_state(p);
            }
            return G_SOURCE_REMOVE;
        }, pip);

        sandbox_stream::TileDecoderState dec;
        uint8_t mtype = 0;
        std::vector<uint8_t> data;
        bool got_session_error = false;
        bool got_any_frame = false;
        auto last_kf_req = std::chrono::steady_clock::now();
        auto last_rx_time = std::chrono::steady_clock::now();
        auto last_ka_tx = std::chrono::steady_clock::now();
        while (!pip->remote_stop.load() && shared_tun->is_open()) {
            auto now_loop = std::chrono::steady_clock::now();
            if (shared_tun->is_udp() &&
                std::chrono::duration_cast<std::chrono::milliseconds>(now_loop - last_ka_tx).count() >= 3000) {
                last_ka_tx = now_loop;
                shared_tun->send_msg(sandbox_stream::MSG_KEEPALIVE, nullptr, 0);
            }
            if (!shared_tun->recv_msg(mtype, data, 400)) {
                auto now = std::chrono::steady_clock::now();
                if (shared_tun->is_udp() &&
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - last_rx_time).count() >= 12000) {
                    shared_tun->close();
                    break;
                }
                if (!got_any_frame &&
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - last_kf_req).count() >= 1200) {
                    last_kf_req = now;
                    shared_tun->send_msg(sandbox_stream::MSG_KEYFRAME_REQ, nullptr, 0);
                }
                continue;
            }
            last_rx_time = std::chrono::steady_clock::now();
            if (mtype == sandbox_stream::MSG_KEEPALIVE) {
                continue;
            }
            if (mtype == sandbox_stream::MSG_SESSION_ERROR) {
                got_session_error = true;
                std::string emsg(data.begin(), data.end());
                {
                    std::lock_guard<std::mutex> lk(pip->remote_mu);
                    pip->remote_status = emsg.empty() ? "远程主机拒绝了连接请求" : emsg;
                }
                g_idle_add(+[](gpointer d) -> gboolean {
                    auto *p = static_cast<SandboxPipState *>(d);
                    if (p && p->remote_mode) {
                        apply_pip_window_geometry(p);
                        if (p->video_da) gtk_widget_queue_draw(p->video_da);
                    }
                    return G_SOURCE_REMOVE;
                }, pip);
                break;
            }
            if (mtype == sandbox_stream::MSG_CLIP_TEXT && !data.empty()) {
                auto *txt = new std::string(data.begin(), data.end());
                g_idle_add(+[](gpointer d) -> gboolean {
                    std::unique_ptr<std::string> p(static_cast<std::string *>(d));
                    if (GdkDisplay *dpy = gdk_display_get_default()) {
                        if (GdkClipboard *cb = gdk_display_get_clipboard(dpy)) {
                            gdk_clipboard_set_text(cb, p->c_str());
                        }
                    }
                    return G_SOURCE_REMOVE;
                }, txt);
                continue;
            }
            if (mtype == sandbox_stream::MSG_DISPLAY_LIST && !data.empty()) {
                std::string raw(data.begin(), data.end());
                auto parsed = parse_remote_displays_json(raw);
                {
                    std::lock_guard<std::mutex> lk(pip->remote_mu);
                    pip->remote_displays = std::move(parsed);
                }
                continue;
            }
            if (mtype == sandbox_stream::MSG_FRAME_TILE) {
                if (sandbox_stream::decode_tile_frame(dec, data.data(), data.size())) {
                    got_any_frame = true;
                    {
                        std::lock_guard<std::mutex> lk(pip->remote_mu);
                        pip->remote_w = dec.width;
                        pip->remote_h = dec.height;
                        pip->remote_bgra = dec.bgra;
                    }
                    if (!pip->remote_frame_pending.exchange(true)) {
                        g_idle_add(+[](gpointer d) -> gboolean {
                            auto *p = static_cast<SandboxPipState *>(d);
                            if (p) {
                                p->remote_frame_pending.store(false);
                                if (p->remote_mode) {
                                    std::lock_guard<std::mutex> lk(p->remote_mu);
                                    if (!p->remote_bgra.empty() && p->remote_w > 0 && p->remote_h > 0) {
                                        copy_bgra_to_cairo_surface(p, p->remote_bgra.data(),
                                                                   p->remote_bgra.size(), 0,
                                                                   p->remote_w, p->remote_h,
                                                                   p->remote_w * 4, false);
                                    }
                                    if (p->video_da) gtk_widget_queue_draw(p->video_da);
                                }
                            }
                            return G_SOURCE_REMOVE;
                        }, pip);
                    }
                } else {
                    auto now = std::chrono::steady_clock::now();
                    if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_kf_req).count() >= 800) {
                        last_kf_req = now;
                        shared_tun->send_msg(sandbox_stream::MSG_KEYFRAME_REQ, nullptr, 0);
                    }
                }
            }
        }
        if (!pip->remote_stop.load() && !got_session_error) {
            {
                std::lock_guard<std::mutex> lk(pip->remote_mu);
                pip->remote_status = "远程连接已断开";
            }
            g_idle_add(+[](gpointer d) -> gboolean {
                auto *p = static_cast<SandboxPipState *>(d);
                if (p && p->remote_mode) {
                    apply_pip_window_geometry(p);
                    if (p->video_da) gtk_widget_queue_draw(p->video_da);
                }
                return G_SOURCE_REMOVE;
            }, pip);
        }
    });
}

void rebuild_launch_popover_items(SandboxPipState *pip) {
    if (!pip || !pip->launch_popover || !pip->launch_popover_box) return;
    while (GtkWidget *c = gtk_widget_get_first_child(pip->launch_popover_box)) {
        gtk_box_remove(GTK_BOX(pip->launch_popover_box), c);
    }

    auto append_remote_launch_btn = [&](const char *title, const char *target_bin) {
        GtkWidget *b = gtk_button_new_with_label(title);
        gtk_button_set_has_frame(GTK_BUTTON(b), FALSE);
        gtk_widget_add_css_class(b, "spinel-ctx-item");
        g_object_set_data_full(G_OBJECT(b), "sb-cmd", g_strdup(target_bin), g_free);
        g_object_set_data(G_OBJECT(b), "sb-pop", pip->launch_popover);
        g_object_set_data(G_OBJECT(b), "sb-pip", pip);
        g_signal_connect(b, "clicked", G_CALLBACK(+[](GtkButton *btn, gpointer) {
            const char *cmd = static_cast<const char *>(g_object_get_data(G_OBJECT(btn), "sb-cmd"));
            GtkWidget *p = static_cast<GtkWidget *>(g_object_get_data(G_OBJECT(btn), "sb-pop"));
            auto *pip_s = static_cast<SandboxPipState *>(g_object_get_data(G_OBJECT(btn), "sb-pip"));
            if (p) gtk_popover_popdown(GTK_POPOVER(p));
            if (cmd && *cmd && pip_s) {
                std::shared_ptr<E2eeTunnel> tun;
                {
                    std::lock_guard<std::mutex> lk(pip_s->remote_mu);
                    tun = pip_s->remote_tun;
                }
                std::string target(cmd);
                if (tun) tun->send_msg(sandbox_stream::MSG_LAUNCH_APP, target.data(), target.size());
            }
        }), nullptr);
        gtk_box_append(GTK_BOX(pip->launch_popover_box), b);
    };

    if (pip->remote_mode && pip->remote_host_mode) {
        append_remote_launch_btn("远程终端", "spinel-terminal");
        append_remote_launch_btn("远程文件管理器", "spinel-files");
        append_remote_launch_btn("Chromium 浏览器", "chromium");
        gtk_box_append(GTK_BOX(pip->launch_popover_box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
        GtkWidget *cfg_b = gtk_button_new_with_label("云接力与远程控制设置…");
        gtk_button_set_has_frame(GTK_BUTTON(cfg_b), FALSE);
        gtk_widget_add_css_class(cfg_b, "spinel-ctx-item");
        g_object_set_data(G_OBJECT(cfg_b), "sb-pop", pip->launch_popover);
        g_signal_connect(cfg_b, "clicked", G_CALLBACK(+[](GtkButton *btn, gpointer d) {
            auto *p = static_cast<SandboxPipState *>(d);
            GtkWidget *pop_w = static_cast<GtkWidget *>(g_object_get_data(G_OBJECT(btn), "sb-pop"));
            if (pop_w) gtk_popover_popdown(GTK_POPOVER(pop_w));
            if (p && p->ns && p->ns->app_state) {
                p->takeover = false;
                shell_internal::trigger_cmd(p->ns->app_state, "settings:open:relay");
            }
        }), pip);
        gtk_box_append(GTK_BOX(pip->launch_popover_box), cfg_b);
        return;
    }

    SandboxConfig cfg = load_sandbox_config();
    if (cfg.apps.empty()) {
        GtkWidget *empty = gtk_label_new("未配置应用，请点击下方设置");
        gtk_widget_set_margin_top(empty, 4);
        gtk_widget_set_margin_bottom(empty, 4);
        gtk_box_append(GTK_BOX(pip->launch_popover_box), empty);
    } else {
        for (const auto &app : cfg.apps) {
            std::string title = app.name.empty() ? app.cmd : app.name;
            if (app.auto_start) title += " · 自启";
            GtkWidget *b = gtk_button_new_with_label(title.c_str());
            gtk_button_set_has_frame(GTK_BUTTON(b), FALSE);
            gtk_widget_add_css_class(b, "spinel-ctx-item");
            g_object_set_data_full(G_OBJECT(b), "sb-cmd", g_strdup(app.cmd.c_str()), g_free);
            g_object_set_data(G_OBJECT(b), "sb-pop", pip->launch_popover);
            g_object_set_data(G_OBJECT(b), "sb-pip", pip);
            g_signal_connect(b, "clicked", G_CALLBACK(+[](GtkButton *btn, gpointer) {
                const char *cmd = static_cast<const char *>(g_object_get_data(G_OBJECT(btn), "sb-cmd"));
                GtkWidget *p = static_cast<GtkWidget *>(g_object_get_data(G_OBJECT(btn), "sb-pop"));
                auto *pip_s = static_cast<SandboxPipState *>(g_object_get_data(G_OBJECT(btn), "sb-pip"));
                if (p) gtk_popover_popdown(GTK_POPOVER(p));
                if (cmd && *cmd) {
                    if (pip_s && pip_s->remote_mode) {
                        std::string target = cmd;
                        if (target == "launch:terminal") target = "spinel-terminal";
                        else if (target == "launch:files") target = "spinel-files";
                        else if (target == "launch:browser") target = "chromium";
                        std::shared_ptr<E2eeTunnel> tun;
                        {
                            std::lock_guard<std::mutex> lk(pip_s->remote_mu);
                            tun = pip_s->remote_tun;
                        }
                        if (tun) tun->send_msg(sandbox_stream::MSG_LAUNCH_APP, target.data(), target.size());
                    } else {
                        std::string c = cmd;
                        launch_async_task("", [c]() {
                            std::string err;
                            launch_cmd_in_sandbox(c, err);
                        });
                    }
                }
            }), nullptr);
            gtk_box_append(GTK_BOX(pip->launch_popover_box), b);
        }
    }

    gtk_box_append(GTK_BOX(pip->launch_popover_box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
    GtkWidget *cfg_b = gtk_button_new_with_label("应用与自启 / 白名单设置…");
    gtk_button_set_has_frame(GTK_BUTTON(cfg_b), FALSE);
    gtk_widget_add_css_class(cfg_b, "spinel-ctx-item");
    g_object_set_data(G_OBJECT(cfg_b), "sb-pop", pip->launch_popover);
    g_signal_connect(cfg_b, "clicked", G_CALLBACK(+[](GtkButton *btn, gpointer d) {
        auto *p = static_cast<SandboxPipState *>(d);
        GtkWidget *pop_w = static_cast<GtkWidget *>(g_object_get_data(G_OBJECT(btn), "sb-pop"));
        if (pop_w) gtk_popover_popdown(GTK_POPOVER(pop_w));
        if (p && p->ns && p->ns->app_state) {
            p->takeover = false;
            shell_internal::trigger_cmd(p->ns->app_state, "settings:open:perms");
        }
    }), pip);
    gtk_box_append(GTK_BOX(pip->launch_popover_box), cfg_b);
}

void query_host_monitor_geometry(GtkWindow *win, int &out_w, int &out_h) {
    out_w = 1920;
    out_h = 1080;
    GdkDisplay *dpy = win ? gtk_widget_get_display(GTK_WIDGET(win)) : gdk_display_get_default();
    if (!dpy) return;
    GdkSurface *surf = win ? gtk_native_get_surface(GTK_NATIVE(win)) : nullptr;
    GdkMonitor *mon = surf ? gdk_display_get_monitor_at_surface(dpy, surf) : nullptr;
    GdkMonitor *unref_mon = nullptr;
    if (!mon) {
        GListModel *mons = gdk_display_get_monitors(dpy);
        if (mons && g_list_model_get_n_items(mons) > 0) {
            unref_mon = GDK_MONITOR(g_list_model_get_item(mons, 0));
            mon = unref_mon;
        }
    }
    if (mon) {
        GdkRectangle rect{};
        gdk_monitor_get_geometry(mon, &rect);
        if (rect.width >= 640 && rect.height >= 480) {
            out_w = rect.width;
            out_h = rect.height;
        }
    }
    if (unref_mon) g_object_unref(unref_mon);
}

void apply_pip_window_geometry(SandboxPipState *pip) {
    if (!pip || !pip->win) return;
    GtkWindow *win = pip->win;

    std::string rstat;
    if (pip->remote_mode) {
        std::lock_guard<std::mutex> lk(pip->remote_mu);
        rstat = pip->remote_status;
    }

    if (pip->takeover) {
        int mon_w = 1920, mon_h = 1080;
        query_host_monitor_geometry(win, mon_w, mon_h);
        int target_w = 1280, target_h = 720;
        compute_pip_takeover_size(pip->pip_req_w, pip->pip_req_h,
                                  pip->surface_w, pip->surface_h,
                                  mon_w, mon_h, target_w, target_h);
        if (pip->fullscreen) {
            if (pip->outer_box) {
                gtk_widget_set_margin_top(pip->outer_box, 0);
                gtk_widget_set_margin_bottom(pip->outer_box, 0);
                gtk_widget_set_margin_start(pip->outer_box, 0);
                gtk_widget_set_margin_end(pip->outer_box, 0);
            }
            gtk_widget_set_size_request(pip->video_da, -1, -1);
            gtk_widget_set_hexpand(pip->video_da, TRUE);
            gtk_widget_set_vexpand(pip->video_da, TRUE);
            gtk_window_fullscreen(win);
        } else {
            gtk_window_unfullscreen(win);
            if (pip->outer_box) {
                gtk_widget_set_margin_top(pip->outer_box, 24);
                gtk_widget_set_margin_bottom(pip->outer_box, 34);
                gtk_widget_set_margin_start(pip->outer_box, 28);
                gtk_widget_set_margin_end(pip->outer_box, 28);
            }
            gtk_widget_set_hexpand(pip->video_da, FALSE);
            gtk_widget_set_vexpand(pip->video_da, FALSE);
            gtk_widget_set_size_request(pip->video_da, target_w, target_h);
            gtk_window_set_default_size(win, -1, -1);
        }
        gtk_widget_add_css_class(pip->card, "is-takeover");
        if (pip->expand_lbl) gtk_label_set_text(GTK_LABEL(pip->expand_lbl), "画中画");
        if (auto *ctx = pip->expand_icon_da ? static_cast<PipGlyphCtx *>(g_object_get_data(G_OBJECT(pip->expand_icon_da), "pip-glyph-ctx")) : nullptr) {
            ctx->kind = PipGlyph::Shrink;
            gtk_widget_queue_draw(pip->expand_icon_da);
        }
        gtk_widget_set_tooltip_text(pip->btn_expand, "缩小回悬浮画中画");
        gtk_widget_set_visible(pip->btn_size, TRUE);
        if (pip->btn_size) {
            std::string slbl = pip->fullscreen
                ? "全屏显示 ▾"
                : ((pip->pip_req_w <= 0)
                       ? ("适应 (" + std::to_string(target_w) + "×" + std::to_string(target_h) + ") ▾")
                       : (std::to_string(target_w) + "×" + std::to_string(target_h) + " ▾"));
            gtk_menu_button_set_label(GTK_MENU_BUTTON(pip->btn_size), slbl.c_str());
        }
        gtk_widget_set_visible(pip->btn_reset, !pip->remote_mode);
        if (pip->btn_diff) gtk_widget_set_visible(pip->btn_diff, !pip->remote_mode);
        gtk_widget_set_visible(pip->net_lbl, TRUE);
        gtk_label_set_text(GTK_LABEL(pip->title_lbl),
                           pip->remote_mode
                               ? (pip->remote_host_mode
                                      ? "正在远程控制主机桌面 · 按 Ctrl+Shift+Esc 退出"
                                      : "正在远程操控平行桌面 · 按 Ctrl+Shift+Esc 退出")
                               : "正在操控平行桌面 · 按 Ctrl+Shift+Esc 退出");
    } else {
        if (pip->fullscreen) {
            pip->fullscreen = false;
            gtk_window_unfullscreen(win);
            if (pip->outer_box) {
                gtk_widget_set_margin_top(pip->outer_box, 24);
                gtk_widget_set_margin_bottom(pip->outer_box, 34);
                gtk_widget_set_margin_start(pip->outer_box, 28);
                gtk_widget_set_margin_end(pip->outer_box, 28);
            }
            gtk_widget_set_hexpand(pip->video_da, FALSE);
            gtk_widget_set_vexpand(pip->video_da, FALSE);
        }
        gtk_widget_set_size_request(pip->video_da, 384, 216);
        gtk_window_set_default_size(win, -1, -1);
        gtk_widget_remove_css_class(pip->card, "is-takeover");
        if (pip->expand_lbl) gtk_label_set_text(GTK_LABEL(pip->expand_lbl), "接管");
        if (auto *ctx = pip->expand_icon_da ? static_cast<PipGlyphCtx *>(g_object_get_data(G_OBJECT(pip->expand_icon_da), "pip-glyph-ctx")) : nullptr) {
            ctx->kind = PipGlyph::Expand;
            gtk_widget_queue_draw(pip->expand_icon_da);
        }
        gtk_widget_set_tooltip_text(pip->btn_expand, "放大并接管键鼠操作（拖拽标题栏或预览区可移动位置）");
        gtk_widget_set_visible(pip->btn_size, FALSE);
        gtk_widget_set_visible(pip->btn_reset, FALSE);
        if (pip->btn_diff) gtk_widget_set_visible(pip->btn_diff, FALSE);
        gtk_widget_set_visible(pip->net_lbl, pip->remote_mode);
        gtk_label_set_text(GTK_LABEL(pip->title_lbl),
                           pip->remote_mode ? (pip->remote_host_mode ? "远程主机桌面" : "远程沙箱")
                                            : "平行沙箱");
    }

    if (pip->remote_mode) {
        gtk_label_set_text(GTK_LABEL(pip->net_lbl), rstat.c_str());
    } else {
        SandboxConfig cfg = load_sandbox_config();
        gtk_label_set_text(GTK_LABEL(pip->net_lbl), cfg.allow_network ? "共享网络" : "离线隔离");
    }

    bool should_show = pip->visible && !pip->minimized && (pip->last_running || pip->remote_mode);
    gtk_widget_set_visible(GTK_WIDGET(win), should_show ? TRUE : FALSE);
    if (should_show) {
        gtk_window_present(win);
        if (pip->takeover && pip->video_da) {
            gtk_widget_grab_focus(pip->video_da);
        }
    }
    refresh_capture_timer(pip);
}

void draw_pip_video_cb(GtkDrawingArea *, cairo_t *cr, int w, int h, gpointer data) {
    auto *pip = static_cast<SandboxPipState *>(data);
    if (!pip || w <= 0 || h <= 0) return;

    cairo_save(cr);
    shell_internal::cairo_rounded_rect(cr, 0, 0, w, h, 10.0);
    cairo_clip(cr);

    cairo_set_source_rgb(cr, 0.05, 0.08, 0.14);
    cairo_paint(cr);

    if (pip->surface && pip->surface_w > 0 && pip->surface_h > 0) {
        double sx = static_cast<double>(w) / static_cast<double>(pip->surface_w);
        double sy = static_cast<double>(h) / static_cast<double>(pip->surface_h);
        double scale = std::min(sx, sy);
        double dw = pip->surface_w * scale;
        double dh = pip->surface_h * scale;
        double ox = (w - dw) * 0.5;
        double oy = (h - dh) * 0.5;
        cairo_translate(cr, ox, oy);
        cairo_scale(cr, scale, scale);
        cairo_set_source_surface(cr, pip->surface, 0, 0);
        cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
        cairo_paint(cr);
    } else {
        cairo_set_source_rgba(cr, 0.78, 0.85, 0.96, 0.84);
        cairo_select_font_face(cr, "Noto Sans CJK SC", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, pip->takeover ? 15.0 : 12.0);
        std::string hint = pip->takeover
            ? "平行桌面已就绪 · 点击「+ 应用」运行程序（支持拖拽标题栏移动）"
            : "平行桌面就绪 · 点击接管 / 拖拽移动";
        if (pip->remote_mode) {
            std::lock_guard<std::mutex> lk(pip->remote_mu);
            hint = pip->remote_status.empty()
                ? (pip->remote_host_mode ? "正在连接远程主机桌面…" : "正在连接远程沙箱…")
                : pip->remote_status;
        }
        cairo_text_extents_t ext{};
        cairo_text_extents(cr, hint.c_str(), &ext);
        cairo_move_to(cr, (w - ext.width) * 0.5, (h + ext.height) * 0.5);
        cairo_show_text(cr, hint.c_str());
    }
    cairo_restore(cr);
}

bool compute_video_norm_coords(SandboxPipState *pip, double wx, double wy, uint32_t &out_x, uint32_t &out_y) {
    if (!pip || !pip->video_da) return false;
    int w = gtk_widget_get_width(pip->video_da);
    int h = gtk_widget_get_height(pip->video_da);
    if (w <= 0 || h <= 0) return false;

    double fw = pip->surface_w > 0 ? pip->surface_w : 1600.0;
    double fh = pip->surface_h > 0 ? pip->surface_h : 900.0;
    double scale = std::min(static_cast<double>(w) / fw, static_cast<double>(h) / fh);
    double dw = fw * scale;
    double dh = fh * scale;
    double ox = (w - dw) * 0.5;
    double oy = (h - dh) * 0.5;
    double nx = std::clamp((wx - ox) / std::max(1.0, dw), 0.0, 1.0);
    double ny = std::clamp((wy - oy) / std::max(1.0, dh), 0.0, 1.0);
    out_x = static_cast<uint32_t>(std::round(nx * 10000.0));
    out_y = static_cast<uint32_t>(std::round(ny * 10000.0));
    return true;
}

uint32_t gdk_mods_to_xkb(GdkModifierType st) {
    uint32_t m = 0;
    if (st & GDK_SHIFT_MASK) m |= (1u << 0);
    if (st & GDK_LOCK_MASK) m |= (1u << 1);
    if (st & GDK_CONTROL_MASK) m |= (1u << 2);
    if (st & GDK_ALT_MASK) m |= (1u << 3);
    if (st & GDK_SUPER_MASK) m |= (1u << 6);
    return m;
}

uint32_t gdk_button_to_evdev(guint btn) {
    switch (btn) {
    case 1: return BTN_LEFT;
    case 2: return BTN_MIDDLE;
    case 3: return BTN_RIGHT;
    case 8: return BTN_SIDE;
    case 9: return BTN_EXTRA;
    default: return BTN_LEFT;
    }
}

void build_launch_popover(SandboxPipState *pip) {
    GtkWidget *pop = gtk_popover_new();
    gtk_popover_set_position(GTK_POPOVER(pop), GTK_POS_BOTTOM);
    gtk_popover_set_has_arrow(GTK_POPOVER(pop), FALSE);
    gtk_widget_add_css_class(pop, "spinel-ctx-popover");

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
    gtk_widget_set_margin_top(box, 6);
    gtk_widget_set_margin_bottom(box, 6);
    gtk_widget_set_margin_start(box, 6);
    gtk_widget_set_margin_end(box, 6);

    gtk_popover_set_child(GTK_POPOVER(pop), box);
    pip->launch_popover = pop;
    pip->launch_popover_box = box;

    g_signal_connect(pop, "notify::visible", G_CALLBACK(+[](GObject *obj, GParamSpec *, gpointer d) {
        if (gtk_widget_get_visible(GTK_WIDGET(obj))) {
            rebuild_launch_popover_items(static_cast<SandboxPipState *>(d));
        }
    }), pip);
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(pip->btn_launch), pop);
    rebuild_launch_popover_items(pip);
}

void rebuild_size_popover_items(SandboxPipState *pip) {
    if (!pip || !pip->size_popover_box) return;
    while (GtkWidget *c = gtk_widget_get_first_child(pip->size_popover_box)) {
        gtk_box_remove(GTK_BOX(pip->size_popover_box), c);
    }

    auto add_sec = [&](const char *title) {
        GtkWidget *lbl = gtk_label_new(title);
        gtk_widget_add_css_class(lbl, "spinel-clip-meta");
        gtk_widget_set_halign(lbl, GTK_ALIGN_START);
        gtk_widget_set_margin_top(lbl, 4);
        gtk_widget_set_margin_bottom(lbl, 2);
        gtk_widget_set_margin_start(lbl, 8);
        gtk_box_append(GTK_BOX(pip->size_popover_box), lbl);
    };

    add_sec("接管窗口大小");
    {
        std::string fs_txt = pip->fullscreen ? "✓ 退出全屏显示" : "    全屏显示";
        GtkWidget *fs_b = gtk_button_new_with_label(fs_txt.c_str());
        gtk_button_set_has_frame(GTK_BUTTON(fs_b), FALSE);
        gtk_widget_add_css_class(fs_b, "spinel-ctx-item");
        if (GtkWidget *ch = gtk_button_get_child(GTK_BUTTON(fs_b))) {
            gtk_widget_set_halign(ch, GTK_ALIGN_START);
        }
        g_object_set_data(G_OBJECT(fs_b), "pip-self", pip);
        g_signal_connect(fs_b, "clicked", G_CALLBACK(+[](GtkButton *btn, gpointer) {
            auto *p = static_cast<SandboxPipState *>(g_object_get_data(G_OBJECT(btn), "pip-self"));
            if (!p) return;
            p->fullscreen = !p->fullscreen;
            if (p->size_popover) gtk_popover_popdown(GTK_POPOVER(p->size_popover));
            apply_pip_window_geometry(p);
        }), nullptr);
        gtk_box_append(GTK_BOX(pip->size_popover_box), fs_b);
    }
    struct WinPreset {
        const char *label;
        int w;
        int h;
    };
    static const WinPreset kWinPresets[] = {
        {"适应屏幕（最大）", 0, 0},
        {"2560 × 1440 (2K)", 2560, 1440},
        {"1920 × 1080 (1080p)", 1920, 1080},
        {"1600 × 900", 1600, 900},
        {"1280 × 720", 1280, 720},
        {"1024 × 576 (紧凑)", 1024, 576},
    };
    for (const auto &pr : kWinPresets) {
        bool active = (!pip->fullscreen && pip->pip_req_w == pr.w && pip->pip_req_h == pr.h);
        std::string txt = std::string(active ? "✓ " : "    ") + pr.label;
        GtkWidget *b = gtk_button_new_with_label(txt.c_str());
        gtk_button_set_has_frame(GTK_BUTTON(b), FALSE);
        gtk_widget_add_css_class(b, "spinel-ctx-item");
        if (GtkWidget *ch = gtk_button_get_child(GTK_BUTTON(b))) {
            gtk_widget_set_halign(ch, GTK_ALIGN_START);
        }
        g_object_set_data(G_OBJECT(b), "pip-w", GINT_TO_POINTER(pr.w));
        g_object_set_data(G_OBJECT(b), "pip-h", GINT_TO_POINTER(pr.h));
        g_object_set_data(G_OBJECT(b), "pip-self", pip);
        g_signal_connect(b, "clicked", G_CALLBACK(+[](GtkButton *btn, gpointer) {
            auto *p = static_cast<SandboxPipState *>(g_object_get_data(G_OBJECT(btn), "pip-self"));
            if (!p) return;
            p->fullscreen = false;
            p->pip_req_w = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "pip-w"));
            p->pip_req_h = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "pip-h"));
            if (p->size_popover) gtk_popover_popdown(GTK_POPOVER(p->size_popover));
            apply_pip_window_geometry(p);
        }), nullptr);
        gtk_box_append(GTK_BOX(pip->size_popover_box), b);
    }

    if (pip->remote_mode) {
        gtk_box_append(GTK_BOX(pip->size_popover_box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
        add_sec("远程画质上限");
        struct QualPreset {
            const char *label;
            int max_w;
        };
        static const QualPreset kQualPresets[] = {
            {"自动（推荐）", 0},
            {"流畅 720p (1280px)", 1280},
            {"高清 1080p (1920px)", 1920},
            {"超清 2K (2560px)", 2560},
            {"原画 4K (3840px)", 3840},
        };
        for (const auto &qp : kQualPresets) {
            bool active = (pip->remote_max_w == qp.max_w);
            std::string txt = std::string(active ? "✓ " : "    ") + qp.label;
            GtkWidget *b = gtk_button_new_with_label(txt.c_str());
            gtk_button_set_has_frame(GTK_BUTTON(b), FALSE);
            gtk_widget_add_css_class(b, "spinel-ctx-item");
            if (GtkWidget *ch = gtk_button_get_child(GTK_BUTTON(b))) {
                gtk_widget_set_halign(ch, GTK_ALIGN_START);
            }
            g_object_set_data(G_OBJECT(b), "pip-mw", GINT_TO_POINTER(qp.max_w));
            g_object_set_data(G_OBJECT(b), "pip-self", pip);
            g_signal_connect(b, "clicked", G_CALLBACK(+[](GtkButton *btn, gpointer) {
                auto *p = static_cast<SandboxPipState *>(g_object_get_data(G_OBJECT(btn), "pip-self"));
                if (!p) return;
                p->remote_max_w = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "pip-mw"));
                if (p->size_popover) gtk_popover_popdown(GTK_POPOVER(p->size_popover));
                std::shared_ptr<E2eeTunnel> tun;
                {
                    std::lock_guard<std::mutex> lk(p->remote_mu);
                    tun = p->remote_tun;
                }
                send_remote_mode(tun, p->takeover, p->remote_max_w);
            }), nullptr);
            gtk_box_append(GTK_BOX(pip->size_popover_box), b);
        }

        std::vector<RemoteDisplayInfo> disps;
        {
            std::lock_guard<std::mutex> lk(pip->remote_mu);
            disps = pip->remote_displays;
        }
        if (disps.size() > 1) {
            gtk_box_append(GTK_BOX(pip->size_popover_box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
            add_sec("切换远程显示器");
            for (const auto &di : disps) {
                std::string res = (di.w > 0 && di.h > 0)
                    ? (" (" + std::to_string(di.w) + "×" + std::to_string(di.h) + ")")
                    : "";
                std::string txt = std::string(di.active ? "✓ " : "    ") + di.name + res;
                GtkWidget *b = gtk_button_new_with_label(txt.c_str());
                gtk_button_set_has_frame(GTK_BUTTON(b), FALSE);
                gtk_widget_add_css_class(b, "spinel-ctx-item");
                if (GtkWidget *ch = gtk_button_get_child(GTK_BUTTON(b))) {
                    gtk_widget_set_halign(ch, GTK_ALIGN_START);
                }
                g_object_set_data(G_OBJECT(b), "pip-didx", GINT_TO_POINTER(di.index));
                g_object_set_data(G_OBJECT(b), "pip-self", pip);
                g_signal_connect(b, "clicked", G_CALLBACK(+[](GtkButton *btn, gpointer) {
                    auto *p = static_cast<SandboxPipState *>(g_object_get_data(G_OBJECT(btn), "pip-self"));
                    if (!p) return;
                    uint8_t idx = static_cast<uint8_t>(GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "pip-didx")));
                    if (p->size_popover) gtk_popover_popdown(GTK_POPOVER(p->size_popover));
                    std::shared_ptr<E2eeTunnel> tun;
                    {
                        std::lock_guard<std::mutex> lk(p->remote_mu);
                        tun = p->remote_tun;
                    }
                    if (tun) tun->send_msg(sandbox_stream::MSG_SELECT_DISPLAY, &idx, 1);
                }), nullptr);
                gtk_box_append(GTK_BOX(pip->size_popover_box), b);
            }
        }
    }

    if (!pip->remote_mode) {
        gtk_box_append(GTK_BOX(pip->size_popover_box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
        add_sec("沙箱虚拟屏分辨率");
        SandboxConfig cfg = load_sandbox_config();
        struct ResPreset {
            const char *mode;
            const char *label;
        };
        static const ResPreset kResPresets[] = {
            {"1280x720", "1280 × 720 (HD)"},
            {"1600x900", "1600 × 900"},
            {"1920x1080", "1920 × 1080 (Full HD)"},
            {"2560x1440", "2560 × 1440 (2K QHD)"},
            {"2560x1600", "2560 × 1600 (16:10)"},
            {"3840x2160", "3840 × 2160 (4K UHD)"},
        };
        for (const auto &rp : kResPresets) {
            bool active = (cfg.resolution == rp.mode);
            std::string txt = std::string(active ? "✓ " : "    ") + rp.label;
            GtkWidget *b = gtk_button_new_with_label(txt.c_str());
            gtk_button_set_has_frame(GTK_BUTTON(b), FALSE);
            gtk_widget_add_css_class(b, "spinel-ctx-item");
            if (GtkWidget *ch = gtk_button_get_child(GTK_BUTTON(b))) {
                gtk_widget_set_halign(ch, GTK_ALIGN_START);
            }
            g_object_set_data_full(G_OBJECT(b), "sb-res", g_strdup(rp.mode), g_free);
            g_object_set_data(G_OBJECT(b), "pip-self", pip);
            auto on_res_click = +[](GtkButton *btn, gpointer) {
                auto *p = static_cast<SandboxPipState *>(g_object_get_data(G_OBJECT(btn), "pip-self"));
                const char *mode = static_cast<const char *>(g_object_get_data(G_OBJECT(btn), "sb-res"));
                if (!p || !mode) return;
                int w = 1600;
                int h = 900;
                if (!is_valid_sandbox_resolution(mode, w, h)) return;
                SandboxConfig next = load_sandbox_config();
                next.resolution = std::to_string(w) + "x" + std::to_string(h);
                save_sandbox_config(next);
                if (p->size_popover) gtk_popover_popdown(GTK_POPOVER(p->size_popover));
                launch_async_task("", [p, w, h]() {
                    apply_sandbox_resolution_live(w, h);
                    g_idle_add(+[](gpointer ptr) -> gboolean {
                        apply_pip_window_geometry(static_cast<SandboxPipState *>(ptr));
                        return G_SOURCE_REMOVE;
                    }, p);
                });
            };
            g_signal_connect(b, "clicked", G_CALLBACK(on_res_click), nullptr);
            gtk_box_append(GTK_BOX(pip->size_popover_box), b);
        }
    }
}

void build_size_popover(SandboxPipState *pip) {
    GtkWidget *pop = gtk_popover_new();
    gtk_popover_set_position(GTK_POPOVER(pop), GTK_POS_BOTTOM);
    gtk_popover_set_has_arrow(GTK_POPOVER(pop), FALSE);
    gtk_widget_add_css_class(pop, "spinel-ctx-popover");

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_margin_top(box, 6);
    gtk_widget_set_margin_bottom(box, 6);
    gtk_widget_set_margin_start(box, 6);
    gtk_widget_set_margin_end(box, 6);

    gtk_popover_set_child(GTK_POPOVER(pop), box);
    pip->size_popover = pop;
    pip->size_popover_box = box;

    g_signal_connect(pop, "notify::visible", G_CALLBACK(+[](GObject *obj, GParamSpec *, gpointer d) {
        if (gtk_widget_get_visible(GTK_WIDGET(obj))) {
            rebuild_size_popover_items(static_cast<SandboxPipState *>(d));
        }
    }), pip);
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(pip->btn_size), pop);
}

void sync_pip_state(SandboxPipState *pip) {
    if (!pip) return;
    SandboxStatus st = query_sandbox_status(false);
    bool changed = (st.running != pip->last_running);
    pip->last_running = st.running;

    if (!st.running && !pip->remote_mode) {
        pip->takeover = false;
        pip->visible = false;
        disconnect_sandbox_wl(pip);
        if (pip->surface) {
            cairo_surface_destroy(pip->surface);
            pip->surface = nullptr;
            pip->surface_w = 0;
            pip->surface_h = 0;
        }
        apply_pip_window_geometry(pip);
    } else if (changed && !pip->remote_mode) {
        apply_pip_window_geometry(pip);
    }

    bool pill_show = st.running || pip->remote_mode;
    if (pip->ns && pip->ns->bar_sandbox_btn && pip->ns->bar_sandbox_lbl) {
        gtk_widget_set_visible(pip->ns->bar_sandbox_btn, pill_show ? TRUE : FALSE);
        if (pip->remote_mode) {
            gtk_label_set_text(GTK_LABEL(pip->ns->bar_sandbox_lbl),
                               pip->remote_host_mode ? "远程主机" : "远程沙箱");
        } else if (st.running) {
            SandboxConfig cfg = load_sandbox_config();
            std::string txt = "沙箱";
            if (!cfg.allow_network) txt += " · 离线";
            else if (pip->minimized) txt += " · 后台";
            gtk_label_set_text(GTK_LABEL(pip->ns->bar_sandbox_lbl), txt.c_str());
        }
    }
}

std::shared_ptr<E2eeTunnel> grab_remote_tun(SandboxPipState *pip) {
    if (!pip || !pip->remote_mode) return nullptr;
    std::lock_guard<std::mutex> lk(pip->remote_mu);
    return pip->remote_tun;
}

}  // namespace

void init_sandbox_pip(NativeShellState *ns) {
    if (!ns || ns->sandbox_pip) return;
    ensure_labwc_pip_window_rule();

    auto *pip = new SandboxPipState();
    pip->ns = ns;
    ns->sandbox_pip = pip;

    GtkWindow *win = GTK_WINDOW(gtk_window_new());
    gtk_window_set_title(win, "Spinel 平行沙箱");
    gtk_window_set_decorated(win, FALSE);
    gtk_window_set_resizable(win, FALSE);
    gtk_widget_add_css_class(GTK_WIDGET(win), "spinel-transparent");
    g_signal_connect(win, "close-request", G_CALLBACK(+[](GtkWindow *, gpointer d) -> gboolean {
        auto *p = static_cast<SandboxPipState *>(d);
        p->takeover = false;
        p->minimized = true;
        apply_pip_window_geometry(p);
        sync_pip_state(p);
        return TRUE;
    }), pip);

    GtkWidget *outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_margin_top(outer, 24);
    gtk_widget_set_margin_bottom(outer, 34);
    gtk_widget_set_margin_start(outer, 28);
    gtk_widget_set_margin_end(outer, 28);

    GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_add_css_class(card, "spinel-sandbox-pip-card");

    GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);
    gtk_widget_add_css_class(header, "spinel-sandbox-pip-head");

    GtkWidget *dot = gtk_label_new("●");
    gtk_widget_add_css_class(dot, "spinel-sandbox-dot");
    GtkWidget *shield = make_pip_glyph_da(ns, PipGlyph::Shield, false, 14);
    GtkWidget *title = gtk_label_new("平行沙箱");
    gtk_widget_add_css_class(title, "spinel-sandbox-title");
    gtk_widget_set_hexpand(title, TRUE);
    gtk_widget_set_halign(title, GTK_ALIGN_START);
    gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_END);

    GtkWidget *net_lbl = gtk_label_new("共享网络");
    gtk_widget_add_css_class(net_lbl, "spinel-sandbox-badge");

    GtkWidget *btn_launch = gtk_menu_button_new();
    gtk_menu_button_set_child(GTK_MENU_BUTTON(btn_launch), make_pip_btn_content(ns, PipGlyph::Plus, "应用", false));
    gtk_widget_add_css_class(btn_launch, "spinel-sandbox-btn");

    GtkWidget *btn_size = gtk_menu_button_new();
    gtk_menu_button_set_label(GTK_MENU_BUTTON(btn_size), "适应屏幕 ▾");
    gtk_widget_add_css_class(btn_size, "spinel-sandbox-btn");
    gtk_widget_set_tooltip_text(btn_size, "调整接管窗口显示大小或沙箱虚拟屏分辨率");
    gtk_widget_set_visible(btn_size, FALSE);

    GtkWidget *btn_reset = gtk_button_new();
    gtk_button_set_child(GTK_BUTTON(btn_reset), make_pip_btn_content(ns, PipGlyph::Refresh, "重置", false));
    gtk_widget_add_css_class(btn_reset, "spinel-sandbox-btn");
    gtk_widget_set_visible(btn_reset, FALSE);

    GtkWidget *btn_diff = gtk_button_new_with_label("合入");
    gtk_widget_add_css_class(btn_diff, "spinel-sandbox-btn");
    gtk_widget_set_tooltip_text(btn_diff, "查看沙箱产物 Diff 并选择合入宿主机");
    gtk_widget_set_visible(btn_diff, FALSE);

    GtkWidget *btn_expand = gtk_button_new();
    gtk_button_set_child(GTK_BUTTON(btn_expand),
                         make_pip_btn_content(ns, PipGlyph::Expand, "接管", false, &pip->expand_icon_da, &pip->expand_lbl));
    gtk_widget_add_css_class(btn_expand, "spinel-sandbox-btn");
    gtk_widget_add_css_class(btn_expand, "accent");

    GtkWidget *btn_min = gtk_button_new();
    gtk_button_set_child(GTK_BUTTON(btn_min), make_pip_btn_content(ns, PipGlyph::Minimize, "收起", false));
    gtk_widget_add_css_class(btn_min, "spinel-sandbox-btn");

    GtkWidget *btn_stop = gtk_button_new();
    gtk_button_set_child(GTK_BUTTON(btn_stop), make_pip_btn_content(ns, PipGlyph::Stop, "停止", true));
    gtk_widget_add_css_class(btn_stop, "spinel-sandbox-btn");
    gtk_widget_add_css_class(btn_stop, "danger");

    gtk_box_append(GTK_BOX(header), dot);
    gtk_box_append(GTK_BOX(header), shield);
    gtk_box_append(GTK_BOX(header), title);
    gtk_box_append(GTK_BOX(header), net_lbl);
    gtk_box_append(GTK_BOX(header), btn_launch);
    gtk_box_append(GTK_BOX(header), btn_size);
    gtk_box_append(GTK_BOX(header), btn_reset);
    gtk_box_append(GTK_BOX(header), btn_diff);
    gtk_box_append(GTK_BOX(header), btn_expand);
    gtk_box_append(GTK_BOX(header), btn_min);
    gtk_box_append(GTK_BOX(header), btn_stop);

    GtkWidget *da = gtk_drawing_area_new();
    gtk_widget_set_size_request(da, 384, 216);
    gtk_widget_set_focusable(da, TRUE);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(da), draw_pip_video_cb, pip, nullptr);

    gtk_box_append(GTK_BOX(card), header);
    gtk_box_append(GTK_BOX(card), da);
    gtk_box_append(GTK_BOX(outer), card);
    gtk_window_set_child(win, outer);
    gtk_widget_set_visible(GTK_WIDGET(win), FALSE);

    pip->win = win;
    pip->outer_box = outer;
    pip->card = card;
    pip->header_box = header;
    pip->dot_lbl = dot;
    pip->title_lbl = title;
    pip->net_lbl = net_lbl;
    pip->btn_launch = btn_launch;
    pip->btn_size = btn_size;
    pip->btn_reset = btn_reset;
    pip->btn_diff = btn_diff;
    pip->btn_expand = btn_expand;
    pip->btn_min = btn_min;
    pip->btn_stop = btn_stop;
    pip->video_da = da;

    build_launch_popover(pip);
    build_size_popover(pip);

    // Compositor-driven smooth window move on header press
    GtkGesture *hdr_press = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(hdr_press), 1);
    g_signal_connect(hdr_press, "pressed", G_CALLBACK(+[](GtkGestureClick *g, int, double sx, double sy, gpointer d) {
        auto *p = static_cast<SandboxPipState *>(d);
        if (!p || !p->header_box) return;
        GtkWidget *hit = gtk_widget_pick(p->header_box, sx, sy, GTK_PICK_DEFAULT);
        if (hit && (gtk_widget_get_ancestor(hit, GTK_TYPE_BUTTON) || gtk_widget_get_ancestor(hit, GTK_TYPE_MENU_BUTTON))) {
            return;
        }
        GdkEvent *ev = gtk_gesture_get_last_event(GTK_GESTURE(g), nullptr);
        gtk_gesture_set_state(GTK_GESTURE(g), GTK_EVENT_SEQUENCE_CLAIMED);
        begin_native_window_move(p, p->header_box, sx, sy, ev);
    }), pip);
    gtk_widget_add_controller(header, GTK_EVENT_CONTROLLER(hdr_press));

    GtkGesture *da_drag = gtk_gesture_drag_new();
    g_signal_connect(da_drag, "drag-begin", G_CALLBACK(+[](GtkGestureDrag *, double sx, double sy, gpointer d) {
        auto *p = static_cast<SandboxPipState *>(d);
        if (!p || p->takeover) return;
        p->canvas_press_x = sx;
        p->canvas_press_y = sy;
        p->canvas_drag_moved = false;
    }), pip);
    g_signal_connect(da_drag, "drag-update", G_CALLBACK(+[](GtkGestureDrag *g, double dx, double dy, gpointer d) {
        auto *p = static_cast<SandboxPipState *>(d);
        if (!p || p->takeover || p->canvas_drag_moved) return;
        if (std::abs(dx) > 4.0 || std::abs(dy) > 4.0) {
            p->canvas_drag_moved = true;
            GdkEvent *ev = gtk_gesture_get_last_event(GTK_GESTURE(g), nullptr);
            gtk_gesture_set_state(GTK_GESTURE(g), GTK_EVENT_SEQUENCE_CLAIMED);
            begin_native_window_move(p, p->video_da, p->canvas_press_x, p->canvas_press_y, ev);
        }
    }), pip);
    gtk_widget_add_controller(da, GTK_EVENT_CONTROLLER(da_drag));

    // Buttons
    g_signal_connect(btn_expand, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *p = static_cast<SandboxPipState *>(d);
        p->takeover = !p->takeover;
        send_remote_mode(grab_remote_tun(p), p->takeover, p->remote_max_w);
        apply_pip_window_geometry(p);
    }), pip);
    g_signal_connect(btn_min, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *p = static_cast<SandboxPipState *>(d);
        p->takeover = false;
        p->minimized = true;
        send_remote_mode(grab_remote_tun(p), false, p->remote_max_w);
        apply_pip_window_geometry(p);
        sync_pip_state(p);
    }), pip);
    g_signal_connect(btn_stop, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *p = static_cast<SandboxPipState *>(d);
        if (p->remote_mode) {
            p->takeover = false;
            p->visible = false;
            disconnect_remote_tunnel(p);
            apply_pip_window_geometry(p);
            sync_pip_state(p);
            return;
        }
        launch_async_task("", [p]() {
            std::string err;
            stop_sandbox_session(err);
            g_idle_add(+[](gpointer ptr) -> gboolean {
                sync_pip_state(static_cast<SandboxPipState *>(ptr));
                return G_SOURCE_REMOVE;
            }, p);
        });
    }), pip);
    g_signal_connect(btn_reset, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *p = static_cast<SandboxPipState *>(d);
        launch_async_task("", [p]() {
            std::string err;
            reset_sandbox_home(err);
            g_idle_add(+[](gpointer ptr) -> gboolean {
                sync_pip_state(static_cast<SandboxPipState *>(ptr));
                return G_SOURCE_REMOVE;
            }, p);
        });
    }), pip);
    g_signal_connect(btn_diff, "clicked", G_CALLBACK(+[](GtkButton *, gpointer d) {
        auto *p = static_cast<SandboxPipState *>(d);
        if (p && p->ns && p->ns->app_state) {
            shell_internal::trigger_cmd(p->ns->app_state, "sandbox:diff");
        }
    }), pip);

    // Mouse & Keyboard forwarding (local Wayland or remote E2EE tunnel)
    GtkEventController *motion = gtk_event_controller_motion_new();
    g_signal_connect(motion, "motion", G_CALLBACK(+[](GtkEventControllerMotion *, double x, double y, gpointer d) {
        auto *p = static_cast<SandboxPipState *>(d);
        if (!p || !p->takeover) return;
        uint32_t nx = 0;
        uint32_t ny = 0;
        if (!compute_video_norm_coords(p, x, y, nx, ny)) return;
        if (auto tun = grab_remote_tun(p)) {
            uint32_t t = now_msec();
            if (static_cast<uint32_t>(t - p->last_remote_move_ms) < 16u) return;
            p->last_remote_move_ms = t;
            std::vector<uint8_t> pl;
            put_u16(pl, static_cast<uint16_t>(nx));
            put_u16(pl, static_cast<uint16_t>(ny));
            tun->send_msg(sandbox_stream::MSG_MOUSE_MOVE, pl.data(), pl.size());
        } else if (p->vptr && p->wl_dpy) {
            zwlr_virtual_pointer_v1_motion_absolute(p->vptr, now_msec(), nx, ny, 10000, 10000);
            zwlr_virtual_pointer_v1_frame(p->vptr);
            wl_display_flush(p->wl_dpy);
        }
    }), pip);
    gtk_widget_add_controller(da, motion);

    GtkGesture *click = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), 0);
    g_signal_connect(click, "pressed", G_CALLBACK(+[](GtkGestureClick *g, int, double x, double y, gpointer d) {
        auto *p = static_cast<SandboxPipState *>(d);
        if (!p || !p->takeover) return;
        gtk_widget_grab_focus(p->video_da);
        uint32_t nx = 0;
        uint32_t ny = 0;
        guint btn = gtk_gesture_single_get_current_button(GTK_GESTURE_SINGLE(g));
        uint32_t evdev_btn = gdk_button_to_evdev(btn);
        if (auto tun = grab_remote_tun(p)) {
            if (compute_video_norm_coords(p, x, y, nx, ny)) {
                std::vector<uint8_t> mv;
                put_u16(mv, static_cast<uint16_t>(nx));
                put_u16(mv, static_cast<uint16_t>(ny));
                tun->send_msg(sandbox_stream::MSG_MOUSE_MOVE, mv.data(), mv.size());
            }
            std::vector<uint8_t> bp;
            put_u32(bp, evdev_btn);
            bp.push_back(1);
            tun->send_msg(sandbox_stream::MSG_MOUSE_BTN, bp.data(), bp.size());
        } else if (p->vptr && p->wl_dpy) {
            if (compute_video_norm_coords(p, x, y, nx, ny)) {
                zwlr_virtual_pointer_v1_motion_absolute(p->vptr, now_msec(), nx, ny, 10000, 10000);
            }
            zwlr_virtual_pointer_v1_button(p->vptr, now_msec(), evdev_btn, WL_POINTER_BUTTON_STATE_PRESSED);
            zwlr_virtual_pointer_v1_frame(p->vptr);
            wl_display_flush(p->wl_dpy);
        }
    }), pip);
    g_signal_connect(click, "released", G_CALLBACK(+[](GtkGestureClick *g, int, double, double, gpointer d) {
        auto *p = static_cast<SandboxPipState *>(d);
        if (!p) return;
        if (!p->takeover) {
            bool was_drag = p->canvas_drag_moved;
            p->canvas_drag_moved = false;
            if (!was_drag) {
                p->takeover = true;
                send_remote_mode(grab_remote_tun(p), true, p->remote_max_w);
                apply_pip_window_geometry(p);
            }
            return;
        }
        guint btn = gtk_gesture_single_get_current_button(GTK_GESTURE_SINGLE(g));
        uint32_t evdev_btn = gdk_button_to_evdev(btn);
        if (auto tun = grab_remote_tun(p)) {
            std::vector<uint8_t> bp;
            put_u32(bp, evdev_btn);
            bp.push_back(0);
            tun->send_msg(sandbox_stream::MSG_MOUSE_BTN, bp.data(), bp.size());
        } else if (p->vptr && p->wl_dpy) {
            zwlr_virtual_pointer_v1_button(p->vptr, now_msec(), evdev_btn, WL_POINTER_BUTTON_STATE_RELEASED);
            zwlr_virtual_pointer_v1_frame(p->vptr);
            wl_display_flush(p->wl_dpy);
        }
    }), pip);
    gtk_widget_add_controller(da, GTK_EVENT_CONTROLLER(click));

    GtkEventController *scroll = gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
    g_signal_connect(scroll, "scroll", G_CALLBACK(+[](GtkEventControllerScroll *, double dx, double dy, gpointer d) -> gboolean {
        auto *p = static_cast<SandboxPipState *>(d);
        if (!p || !p->takeover) return FALSE;
        wl_fixed_t fdx = std::abs(dx) > 1e-4 ? wl_fixed_from_double(dx * 15.0) : 0;
        wl_fixed_t fdy = std::abs(dy) > 1e-4 ? wl_fixed_from_double(dy * 15.0) : 0;
        if (auto tun = grab_remote_tun(p)) {
            std::vector<uint8_t> sp;
            put_u32(sp, static_cast<uint32_t>(fdx));
            put_u32(sp, static_cast<uint32_t>(fdy));
            tun->send_msg(sandbox_stream::MSG_MOUSE_AXIS, sp.data(), sp.size());
            return TRUE;
        }
        if (!p->vptr || !p->wl_dpy) return FALSE;
        uint32_t t = now_msec();
        if (fdy != 0) zwlr_virtual_pointer_v1_axis(p->vptr, t, WL_POINTER_AXIS_VERTICAL_SCROLL, fdy);
        if (fdx != 0) zwlr_virtual_pointer_v1_axis(p->vptr, t, WL_POINTER_AXIS_HORIZONTAL_SCROLL, fdx);
        zwlr_virtual_pointer_v1_frame(p->vptr);
        wl_display_flush(p->wl_dpy);
        return TRUE;
    }), pip);
    gtk_widget_add_controller(da, scroll);

    GtkEventController *key = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(key, GTK_PHASE_CAPTURE);
    g_signal_connect(key, "key-pressed", G_CALLBACK(+[](GtkEventControllerKey *, guint keyval, guint keycode, GdkModifierType mods, gpointer d) -> gboolean {
        auto *p = static_cast<SandboxPipState *>(d);
        if (!p || !p->takeover) return FALSE;
        if (keyval == GDK_KEY_Escape && (mods & (GDK_CONTROL_MASK | GDK_SHIFT_MASK)) == (GDK_CONTROL_MASK | GDK_SHIFT_MASK)) {
            if (p->vkbd && p->wl_dpy) {
                zwp_virtual_keyboard_v1_modifiers(p->vkbd, 0, 0, 0, 0);
                wl_display_flush(p->wl_dpy);
            }
            p->takeover = false;
            send_remote_mode(grab_remote_tun(p), false, p->remote_max_w);
            apply_pip_window_geometry(p);
            return TRUE;
        }
        uint32_t evdev = keycode >= 8 ? keycode - 8 : keycode;
        uint32_t xmods = gdk_mods_to_xkb(mods);
        if (auto tun = grab_remote_tun(p)) {
            std::vector<uint8_t> kp;
            put_u32(kp, evdev);
            kp.push_back(1);
            put_u32(kp, xmods);
            tun->send_msg(sandbox_stream::MSG_KEY_EVENT, kp.data(), kp.size());
            return TRUE;
        }
        if (!p->vkbd || !p->wl_dpy) return FALSE;
        send_virtual_keymap(p);
        zwp_virtual_keyboard_v1_modifiers(p->vkbd, xmods, 0, 0, 0);
        zwp_virtual_keyboard_v1_key(p->vkbd, now_msec(), evdev, WL_KEYBOARD_KEY_STATE_PRESSED);
        wl_display_flush(p->wl_dpy);
        return TRUE;
    }), pip);
    g_signal_connect(key, "key-released", G_CALLBACK(+[](GtkEventControllerKey *, guint, guint keycode, GdkModifierType mods, gpointer d) {
        auto *p = static_cast<SandboxPipState *>(d);
        if (!p || !p->takeover) return;
        uint32_t evdev = keycode >= 8 ? keycode - 8 : keycode;
        uint32_t xmods = gdk_mods_to_xkb(mods);
        if (auto tun = grab_remote_tun(p)) {
            std::vector<uint8_t> kp;
            put_u32(kp, evdev);
            kp.push_back(0);
            put_u32(kp, xmods);
            tun->send_msg(sandbox_stream::MSG_KEY_EVENT, kp.data(), kp.size());
            return;
        }
        if (!p->vkbd || !p->wl_dpy) return;
        zwp_virtual_keyboard_v1_modifiers(p->vkbd, xmods, 0, 0, 0);
        zwp_virtual_keyboard_v1_key(p->vkbd, now_msec(), evdev, WL_KEYBOARD_KEY_STATE_RELEASED);
        wl_display_flush(p->wl_dpy);
    }), pip);
    gtk_widget_add_controller(GTK_WIDGET(win), key);

    pip->poll_timer_id = g_timeout_add_seconds(2, +[](gpointer d) -> gboolean {
        sync_pip_state(static_cast<SandboxPipState *>(d));
        return G_SOURCE_CONTINUE;
    }, pip);
    sync_pip_state(pip);
}

void shutdown_sandbox_pip(NativeShellState *ns) {
    if (!ns || !ns->sandbox_pip) return;
    SandboxPipState *pip = ns->sandbox_pip;
    ns->sandbox_pip = nullptr;
    if (pip->poll_timer_id > 0) {
        g_source_remove(pip->poll_timer_id);
        pip->poll_timer_id = 0;
    }
    disconnect_remote_tunnel(pip);
    disconnect_sandbox_wl(pip);
    if (pip->surface) { cairo_surface_destroy(pip->surface); pip->surface = nullptr; }
    if (pip->win) { gtk_window_destroy(pip->win); pip->win = nullptr; }
    delete pip;
}

void sandbox_pip_sync_action(NativeShellState *ns, const std::string &action) {
    if (!ns || !ns->sandbox_pip) return;
    SandboxPipState *pip = ns->sandbox_pip;

    if (action.rfind("remote-host:", 0) == 0) {
        std::string target_id = action.substr(12);
        connect_remote_tunnel(pip, target_id, true);
        return;
    }
    if (action.rfind("remote:", 0) == 0) {
        std::string target_id = action.substr(7);
        connect_remote_tunnel(pip, target_id, false);
        return;
    }
    if (action == "local") {
        disconnect_remote_tunnel(pip);
    }

    SandboxStatus st = query_sandbox_status(false);
    pip->last_running = st.running;

    if (action == "show") {
        if (pip->remote_mode) disconnect_remote_tunnel(pip);
        if (st.running) {
            pip->visible = true;
            pip->minimized = false;
        }
    } else if (action == "hide") {
        pip->takeover = false;
        pip->minimized = true;
    } else if (action == "toggle") {
        if (pip->remote_mode) {
            if (pip->visible && !pip->minimized) {
                pip->takeover = false;
                pip->minimized = true;
            } else {
                pip->visible = true;
                pip->minimized = false;
            }
        } else if (!st.running) {
            launch_async_task("sandbox:start", [ns]() {
                std::string err;
                if (start_sandbox_session(err)) {
                    launch_sandbox_autostart_apps();
                    g_idle_add(+[](gpointer d) -> gboolean {
                        auto *n = static_cast<NativeShellState *>(d);
                        if (n && n->sandbox_pip) sandbox_pip_sync_action(n, "show");
                        return G_SOURCE_REMOVE;
                    }, ns);
                } else if (!err.empty()) {
                    append_app_log("[SandboxPiP] start failed: " + err);
                }
            });
            return;
        } else if (pip->visible && !pip->minimized) {
            pip->takeover = false;
            pip->minimized = true;
        } else {
            SandboxConfig cfg = load_sandbox_config();
            ensure_sandbox_shell_running(cfg, sandbox_runtime_dir(), sandbox_home_dir());
            pip->visible = true;
            pip->minimized = false;
        }
    }
    rebuild_launch_popover_items(pip);
    apply_pip_window_geometry(pip);
    sync_pip_state(pip);
}

void sandbox_pip_on_theme_changed(NativeShellState *ns) {
    if (!ns || !ns->sandbox_pip) return;
    sync_pip_state(ns->sandbox_pip);
}

std::string sandbox_pip_css(const NativeShellState *ns) {
    const ThemeSpec &t = ns->theme;
    const char *pill_bg = t.is_light ? "rgba(15, 23, 42, 0.06)" : "rgba(255, 255, 255, 0.09)";
    const char *hover_bg = t.is_light ? "rgba(15, 23, 42, 0.12)" : "rgba(255, 255, 255, 0.17)";
    const char *sub_fg = t.is_light ? "rgba(15, 23, 42, 0.65)" : "rgba(226, 232, 240, 0.72)";
    const char *shadow = t.is_light
        ? "0 10px 24px rgba(15, 23, 42, 0.16), 0 2px 6px rgba(15, 23, 42, 0.08)"
        : "0 10px 26px rgba(0, 0, 0, 0.34), 0 2px 8px rgba(0, 0, 0, 0.22)";
    return
        ".spinel-sandbox-pip-card {\n"
        "  background-color: " + t.popover_bg + ";\n"
        "  border: 1px solid " + t.bar_border + ";\n"
        "  border-radius: 16px;\n"
        "  padding: 9px 10px 10px 10px;\n"
        "  box-shadow: " + std::string(shadow) + ";\n"
        "}\n"
        ".spinel-sandbox-pip-card.is-takeover {\n"
        "  border: 1.5px solid " + t.cc_accent + ";\n"
        "}\n"
        ".spinel-sandbox-pip-head { min-height: 26px; padding: 0 2px; }\n"
        ".spinel-sandbox-dot { color: #22c55e; font-size: 10px; }\n"
        ".spinel-sandbox-title { color: " + t.bar_fg + "; font-size: 12px; font-weight: 600; }\n"
        ".spinel-sandbox-badge {\n"
        "  color: " + std::string(sub_fg) + ";\n"
        "  background-color: " + std::string(pill_bg) + ";\n"
        "  border-radius: 999px;\n"
        "  padding: 2px 8px;\n"
        "  font-size: 10.5px;\n"
        "}\n"
        ".spinel-sandbox-btn, .spinel-sandbox-btn > button {\n"
        "  min-height: 24px;\n"
        "  padding: 2px 9px;\n"
        "  border-radius: 8px;\n"
        "  font-size: 11px;\n"
        "  font-weight: 600;\n"
        "  background-color: " + std::string(pill_bg) + ";\n"
        "  background-image: none;\n"
        "  box-shadow: none;\n"
        "  color: " + t.bar_fg + ";\n"
        "  border: 1px solid " + t.bar_border + ";\n"
        "}\n"
        ".spinel-sandbox-btn.accent {\n"
        "  background-color: rgba(10, 132, 255, 0.22);\n"
        "  border-color: rgba(56, 189, 248, 0.36);\n"
        "}\n"
        ".spinel-sandbox-btn:hover, .spinel-sandbox-btn > button:hover { background-color: " + std::string(hover_bg) + "; }\n"
        ".spinel-sandbox-btn.danger:hover { background-color: rgba(239, 68, 68, 0.18); color: #f87171; }\n";
}

bool sandbox_pip_is_running(const NativeShellState *ns) {
    return ns && ns->sandbox_pip && (ns->sandbox_pip->last_running || ns->sandbox_pip->remote_mode);
}

bool sandbox_pip_is_visible(const NativeShellState *ns) {
    return ns && ns->sandbox_pip && ns->sandbox_pip->visible && !ns->sandbox_pip->minimized &&
           (ns->sandbox_pip->last_running || ns->sandbox_pip->remote_mode);
}
