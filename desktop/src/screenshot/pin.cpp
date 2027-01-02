#include "screenshot/pin.hpp"
#include "screenshot/document.hpp"
#include "screenshot/ocr.hpp"
#include "common.hpp"
#include "spinel_dialog.hpp"

#include <gtk/gtk.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <thread>

namespace fs = std::filesystem;

namespace spinel::shot {
namespace {

struct PinState {
    Surface image;
    int img_w = 1;
    int img_h = 1;
    double scale = 1.0;
    double opacity = 1.0;
    GtkWindow *win = nullptr;
    GtkWidget *canvas = nullptr;
    GtkWidget *popover = nullptr;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
    std::atomic<bool> ocr_busy{false};
};

void apply_pin_size(PinState *p) {
    if (!p || !p->win) return;
    int w = std::clamp(static_cast<int>(std::round(p->img_w * p->scale)), 80, 3200);
    int h = std::clamp(static_cast<int>(std::round(p->img_h * p->scale)), 60, 2000);
    gtk_window_set_default_size(p->win, w, h);
    if (p->canvas) {
        gtk_widget_set_size_request(p->canvas, w, h);
        gtk_widget_queue_draw(p->canvas);
    }
}

bool write_pin_surface_png(PinState *p, const std::string &path) {
    if (!p || !p->image) return false;
    return cairo_surface_write_to_png(p->image.get(), path.c_str()) == CAIRO_STATUS_SUCCESS;
}

void copy_pin_image(PinState *p) {
    if (!p || !p->image) return;
    char tmpl[] = "/tmp/spinel-pin-copy-XXXXXX";
    int fd = ::mkstemp(tmpl);
    if (fd < 0) return;
    ::close(fd);
    std::string tmp_png = std::string(tmpl) + ".png";
    ::unlink(tmpl);
    if (!write_pin_surface_png(p, tmp_png)) {
        ::unlink(tmp_png.c_str());
        return;
    }
    if (has_executable("wl-copy")) {
        std::ifstream ifs(tmp_png, std::ios::binary);
        std::string bytes((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        std::string out;
        int rc = 1;
        run_argv_stdin_capture({"wl-copy", "--type", "image/png"}, bytes, out, rc);
    } else if (GdkDisplay *dpy = gdk_display_get_default()) {
        g_autoptr(GdkTexture) tex = gdk_texture_new_from_filename(tmp_png.c_str(), nullptr);
        if (tex) gdk_clipboard_set_texture(gdk_display_get_clipboard(dpy), tex);
    }
    ::unlink(tmp_png.c_str());
}

void save_pin_image(PinState *p) {
    if (!p || !p->image) return;
    fs::path dir = fs::path(home_dir()) / "Pictures/Screenshots";
    std::error_code ec;
    fs::create_directories(dir, ec);
    std::time_t now = std::time(nullptr);
    std::tm tmv{};
    localtime_r(&now, &tmv);
    char ts[32]{};
    std::strftime(ts, sizeof(ts), "%Y-%m-%d_%H-%M-%S", &tmv);
    fs::path dst = dir / ("SpinelOS_Pin_" + std::string(ts) + ".png");
    for (int idx = 2; fs::exists(dst, ec) && idx < 100; ++idx) {
        dst = dir / ("SpinelOS_Pin_" + std::string(ts) + "_" + std::to_string(idx) + ".png");
    }
    if (write_pin_surface_png(p, dst.string())) {
        if (has_executable("notify-send")) {
            spawn_argv_detached({"notify-send", "-a", "SpinelOS 贴图", "-t", "3000",
                                 "贴图已保存", dst.filename().string() + " → " + dir.string()});
        }
    } else {
        spinel_show_alert(p->win, "保存贴图失败", "无法写入 " + dst.string());
    }
}

void run_pin_ocr(PinState *p) {
    if (!p || !p->image || p->ocr_busy.exchange(true)) return;
    char tmpl[] = "/tmp/spinel-pin-ocr-XXXXXX";
    int fd = ::mkstemp(tmpl);
    if (fd < 0) {
        p->ocr_busy.store(false);
        return;
    }
    ::close(fd);
    std::string tmp_png = std::string(tmpl) + ".png";
    ::unlink(tmpl);
    if (!write_pin_surface_png(p, tmp_png)) {
        ::unlink(tmp_png.c_str());
        p->ocr_busy.store(false);
        return;
    }
    auto alive = p->alive;
    std::thread([p, alive, tmp_png]() {
        std::string text, err;
        bool ok = run_local_ocr(tmp_png, text, err);
        ::unlink(tmp_png.c_str());

        struct OcrIdle {
            PinState *p = nullptr;
            std::shared_ptr<std::atomic<bool>> alive;
            bool ok = false;
            std::string text;
            std::string err;
        };
        auto *msg = new OcrIdle{p, alive, ok, std::move(text), std::move(err)};
        g_idle_add(+[](gpointer d) -> gboolean {
            std::unique_ptr<OcrIdle> m(static_cast<OcrIdle *>(d));
            if (!m->alive || !m->alive->load() || !m->p) return G_SOURCE_REMOVE;
            m->p->ocr_busy.store(false);
            if (m->ok) {
                bool copied = copy_ocr_text_to_clipboard(m->text);
                show_ocr_result_dialog(m->p->win, m->text, copied);
            } else {
                spinel_show_alert(m->p->win, "离线文字识别失败", m->err);
            }
            return G_SOURCE_REMOVE;
        }, msg);
    }).detach();
}

void show_pin_menu(PinState *p, double x, double y) {
    if (!p || !p->canvas) return;
    if (!p->popover) {
        p->popover = gtk_popover_new();
        gtk_widget_set_parent(p->popover, p->canvas);
        gtk_popover_set_has_arrow(GTK_POPOVER(p->popover), FALSE);

        GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
        gtk_widget_set_margin_start(box, 6);
        gtk_widget_set_margin_end(box, 6);
        gtk_widget_set_margin_top(box, 6);
        gtk_widget_set_margin_bottom(box, 6);

        auto add_item = [&](const char *label, GCallback cb) {
            GtkWidget *btn = gtk_button_new_with_label(label);
            gtk_button_set_has_frame(GTK_BUTTON(btn), FALSE);
            GtkWidget *lbl = gtk_button_get_child(GTK_BUTTON(btn));
            if (GTK_IS_LABEL(lbl)) gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
            g_signal_connect(btn, "clicked", cb, p);
            gtk_box_append(GTK_BOX(box), btn);
        };

        add_item("复制图片  (Ctrl+C)", G_CALLBACK(+[](GtkButton *, gpointer d) {
            auto *ps = static_cast<PinState *>(d);
            if (ps->popover) gtk_popover_popdown(GTK_POPOVER(ps->popover));
            copy_pin_image(ps);
        }));
        add_item("提取文字 (OCR)  (Ctrl+O)", G_CALLBACK(+[](GtkButton *, gpointer d) {
            auto *ps = static_cast<PinState *>(d);
            if (ps->popover) gtk_popover_popdown(GTK_POPOVER(ps->popover));
            run_pin_ocr(ps);
        }));
        add_item("还原 100% 大小", G_CALLBACK(+[](GtkButton *, gpointer d) {
            auto *ps = static_cast<PinState *>(d);
            if (ps->popover) gtk_popover_popdown(GTK_POPOVER(ps->popover));
            ps->scale = 1.0;
            ps->opacity = 1.0;
            gtk_widget_set_opacity(GTK_WIDGET(ps->win), 1.0);
            apply_pin_size(ps);
        }));
        add_item("保存图片  (Ctrl+S)", G_CALLBACK(+[](GtkButton *, gpointer d) {
            auto *ps = static_cast<PinState *>(d);
            if (ps->popover) gtk_popover_popdown(GTK_POPOVER(ps->popover));
            save_pin_image(ps);
        }));
        gtk_box_append(GTK_BOX(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
        add_item("关闭贴图  (Esc / 双击)", G_CALLBACK(+[](GtkButton *, gpointer d) {
            auto *ps = static_cast<PinState *>(d);
            if (ps->popover) gtk_popover_popdown(GTK_POPOVER(ps->popover));
            gtk_window_close(ps->win);
        }));

        gtk_popover_set_child(GTK_POPOVER(p->popover), box);
    }
    GdkRectangle rect{static_cast<int>(x), static_cast<int>(y), 1, 1};
    gtk_popover_set_pointing_to(GTK_POPOVER(p->popover), &rect);
    gtk_popover_popup(GTK_POPOVER(p->popover));
}

void draw_pin(GtkDrawingArea *, cairo_t *cr, int width, int height, gpointer data) {
    auto *p = static_cast<PinState *>(data);
    if (!p || !p->image || width <= 0 || height <= 0) return;

    cairo_save(cr);
    cairo_scale(cr,
                static_cast<double>(width) / static_cast<double>(p->img_w),
                static_cast<double>(height) / static_cast<double>(p->img_h));
    cairo_set_source_surface(cr, p->image.get(), 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
    cairo_paint(cr);
    cairo_restore(cr);

    // Crisp subtle accent border so pinned white screenshots stand out clearly on white pages.
    cairo_set_source_rgba(cr, 0.22, 0.74, 0.97, 0.85);
    cairo_set_line_width(cr, 2.0);
    cairo_rectangle(cr, 1.0, 1.0, width - 2.0, height - 2.0);
    cairo_stroke(cr);
}

void on_pin_activate(GtkApplication *app, gpointer data) {
    auto *p = static_cast<PinState *>(data);
    const auto theme = spinel_load_theme_colors();
    spinel_sync_gtk_color_scheme(gdk_display_get_default(), theme.is_light);

    p->win = GTK_WINDOW(gtk_application_window_new(app));
    gtk_window_set_title(p->win, "Spinel 贴图");
    gtk_window_set_decorated(p->win, FALSE);
    gtk_window_set_resizable(p->win, TRUE);

    // Clamp initial scale if the pinned capture is very large
    if (p->img_w > 1200 || p->img_h > 800) {
        p->scale = std::min(1200.0 / p->img_w, 800.0 / p->img_h);
    }

    p->canvas = gtk_drawing_area_new();
    gtk_widget_set_hexpand(p->canvas, TRUE);
    gtk_widget_set_vexpand(p->canvas, TRUE);
    gtk_widget_set_cursor_from_name(p->canvas, "grab");
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(p->canvas), draw_pin, p, nullptr);
    gtk_window_set_child(p->win, p->canvas);
    apply_pin_size(p);

    // Left click: single press starts smooth compositor window move; double click closes pin.
    GtkGesture *lclick = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(lclick), GDK_BUTTON_PRIMARY);
    g_signal_connect(lclick, "pressed", G_CALLBACK(+[](GtkGestureClick *g, int n_press, double x, double y, gpointer d) {
        auto *ps = static_cast<PinState *>(d);
        if (n_press >= 2) {
            gtk_window_close(ps->win);
            return;
        }
        GtkNative *nat = gtk_widget_get_native(GTK_WIDGET(ps->win));
        GdkSurface *surf = nat ? gtk_native_get_surface(nat) : nullptr;
        if (!surf || !GDK_IS_TOPLEVEL(surf)) return;
        GdkEvent *ev = gtk_gesture_get_last_event(GTK_GESTURE(g), gtk_gesture_single_get_current_sequence(GTK_GESTURE_SINGLE(g)));
        GdkDevice *dev = ev ? gdk_event_get_device(ev) : nullptr;
        guint32 ts = ev ? gdk_event_get_time(ev) : GDK_CURRENT_TIME;
        gdk_toplevel_begin_move(GDK_TOPLEVEL(surf), dev, GDK_BUTTON_PRIMARY, x, y, ts);
    }), p);
    gtk_widget_add_controller(p->canvas, GTK_EVENT_CONTROLLER(lclick));

    // Right click: actions popover
    GtkGesture *rclick = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(rclick), GDK_BUTTON_SECONDARY);
    g_signal_connect(rclick, "pressed", G_CALLBACK(+[](GtkGestureClick *g, int, double x, double y, gpointer d) {
        gtk_gesture_set_state(GTK_GESTURE(g), GTK_EVENT_SEQUENCE_CLAIMED);
        show_pin_menu(static_cast<PinState *>(d), x, y);
    }), p);
    gtk_widget_add_controller(p->canvas, GTK_EVENT_CONTROLLER(rclick));

    // Scroll: zoom size; Ctrl+Scroll: adjust opacity
    GtkEventController *scroll = gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_VERTICAL);
    g_signal_connect(scroll, "scroll", G_CALLBACK(+[](GtkEventControllerScroll *ctl, double, double dy, gpointer d) -> gboolean {
        auto *ps = static_cast<PinState *>(d);
        GdkModifierType mods = gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(ctl));
        if (mods & GDK_CONTROL_MASK) {
            ps->opacity = std::clamp(ps->opacity - dy * 0.08, 0.28, 1.0);
            gtk_widget_set_opacity(GTK_WIDGET(ps->win), ps->opacity);
            return TRUE;
        }
        const double factor = (dy < 0) ? 1.08 : (1.0 / 1.08);
        ps->scale = std::clamp(ps->scale * factor, 0.25, 3.0);
        apply_pin_size(ps);
        return TRUE;
    }), p);
    gtk_widget_add_controller(p->canvas, scroll);

    // Keyboard shortcuts
    GtkEventController *keys = gtk_event_controller_key_new();
    g_signal_connect(keys, "key-pressed", G_CALLBACK(+[](GtkEventControllerKey *, guint key, guint, GdkModifierType mods, gpointer d) -> gboolean {
        auto *ps = static_cast<PinState *>(d);
        if (key == GDK_KEY_Escape || key == GDK_KEY_q) {
            gtk_window_close(ps->win);
            return TRUE;
        }
        if ((mods & GDK_CONTROL_MASK) != 0) {
            guint lk = gdk_keyval_to_lower(key);
            if (lk == GDK_KEY_c) { copy_pin_image(ps); return TRUE; }
            if (lk == GDK_KEY_o) { run_pin_ocr(ps); return TRUE; }
            if (lk == GDK_KEY_s) { save_pin_image(ps); return TRUE; }
            if (lk == GDK_KEY_0) {
                ps->scale = 1.0;
                ps->opacity = 1.0;
                gtk_widget_set_opacity(GTK_WIDGET(ps->win), 1.0);
                apply_pin_size(ps);
                return TRUE;
            }
        }
        return FALSE;
    }), p);
    gtk_widget_add_controller(GTK_WIDGET(p->win), keys);

    g_signal_connect(p->win, "destroy", G_CALLBACK(+[](GtkWidget *, gpointer d) {
        auto *ps = static_cast<PinState *>(d);
        if (ps->alive) ps->alive->store(false);
        if (ps->popover) {
            gtk_widget_unparent(ps->popover);
            ps->popover = nullptr;
        }
    }), p);

    gtk_window_present(p->win);
}

}  // namespace

int run_pin_window(const std::string &image_path, bool delete_temp_after_load) {
    Surface img(cairo_image_surface_create_from_png(image_path.c_str()));
    if (delete_temp_after_load) {
        std::error_code ec;
        fs::remove(image_path, ec);
    }
    if (!img || cairo_surface_status(img.get()) != CAIRO_STATUS_SUCCESS) {
        std::fprintf(stderr, "无法打开贴图文件: %s\n", image_path.c_str());
        return 1;
    }
    const int w = cairo_image_surface_get_width(img.get());
    const int h = cairo_image_surface_get_height(img.get());
    if (w <= 0 || h <= 0) return 1;

    ensure_display_env();
    const char *wlr = std::getenv("WLR_RENDERER");
    if (wlr && std::string(wlr) == "pixman") {
        setenv("GSK_RENDERER", "cairo", 1);
    } else {
        setenv("GSK_RENDERER", "gl", 0);
    }

    PinState state;
    state.image = std::move(img);
    state.img_w = w;
    state.img_h = h;

    GtkApplication *app = gtk_application_new("org.spinelos.ScreenshotPin", G_APPLICATION_NON_UNIQUE);
    g_signal_connect(app, "activate", G_CALLBACK(on_pin_activate), &state);
    int rc = g_application_run(G_APPLICATION(app), 0, nullptr);
    g_object_unref(app);
    return rc;
}

}  // namespace spinel::shot
