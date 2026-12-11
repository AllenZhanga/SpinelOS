#include "selection.hpp"
#include "document.hpp"
#include <gtk/gtk.h>
#include <gtk4-layer-shell.h>
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace spinel::shot {
namespace {
struct Selection;
struct Screen {
    Selection *selection;
    GdkMonitor *monitor;
    GdkRectangle geometry;
    GtkWindow *window = nullptr;
    GtkWidget *canvas = nullptr;
    ~Screen() {
        g_signal_handlers_disconnect_by_data(monitor, this);
        g_object_unref(monitor);
    }
};
struct Selection {
    Document document;
    Surface image;
    const char *output;
    GtkApplication *app = nullptr;
    std::vector<std::unique_ptr<Screen>> screens;
    GdkRectangle bounds{};
    Point start, end;
    double sx = 1, sy = 1;
    bool dragging = false, done = false;
    int result = 2;
};
void redraw(Selection *s) {
    for (auto &screen : s->screens) gtk_widget_queue_draw(screen->canvas);
}
void finish(Selection *s, int result) {
    if (s->done) return;
    s->done = true; s->result = result;
    for (auto &screen : s->screens) if (screen->window) gtk_window_destroy(screen->window);
    g_application_quit(G_APPLICATION(s->app));
}
Point desktop_point(Screen *screen, double x, double y) {
    auto *s = screen->selection;
    return {std::clamp(x + screen->geometry.x - s->bounds.x, 0., double(s->bounds.width)),
            std::clamp(y + screen->geometry.y - s->bounds.y, 0., double(s->bounds.height))};
}
void paint_snapshot(Screen *screen, cairo_t *cr) {
    auto *s = screen->selection;
    cairo_save(cr);
    cairo_translate(cr, s->bounds.x - screen->geometry.x, s->bounds.y - screen->geometry.y);
    cairo_scale(cr, 1 / s->sx, 1 / s->sy);
    cairo_set_source_surface(cr, s->image.get(), 0, 0); cairo_paint(cr);
    cairo_restore(cr);
}
void draw(GtkDrawingArea *, cairo_t *cr, int width, int height, gpointer data) {
    auto *screen = static_cast<Screen *>(data);
    auto *s = screen->selection;
    paint_snapshot(screen, cr);
    cairo_set_source_rgba(cr, 0, 0, 0, .28); cairo_paint(cr);
    if (s->dragging) {
        const double x = std::min(s->start.x, s->end.x) + s->bounds.x - screen->geometry.x;
        const double y = std::min(s->start.y, s->end.y) + s->bounds.y - screen->geometry.y;
        const double w = std::abs(s->start.x - s->end.x), h = std::abs(s->start.y - s->end.y);
        cairo_save(cr); cairo_rectangle(cr, x, y, w, h); cairo_clip(cr);
        paint_snapshot(screen, cr); cairo_restore(cr);
        cairo_rectangle(cr, x, y, w, h); cairo_set_source_rgb(cr, 0, .48, 1);
        cairo_set_line_width(cr, 2); cairo_stroke(cr);
    }
    auto *layout = pango_cairo_create_layout(cr);
    pango_layout_set_text(layout, "拖动框选 · Esc 或右键取消", -1);
    auto *font = pango_font_description_from_string("Sans 12");
    pango_layout_set_font_description(layout, font); pango_font_description_free(font);
    int tw, th; pango_layout_get_pixel_size(layout, &tw, &th);
    const double x = (width - tw) / 2., y = height - th - 28;
    cairo_set_source_rgba(cr, 0, 0, 0, .75);
    constexpr double radius = 8;
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + tw + 12 - radius, y, radius, -G_PI_2, 0);
    cairo_arc(cr, x + tw + 12 - radius, y + th, radius, 0, G_PI_2);
    cairo_arc(cr, x - 12 + radius, y + th, radius, G_PI_2, G_PI);
    cairo_arc(cr, x - 12 + radius, y, radius, G_PI, 3 * G_PI_2);
    cairo_close_path(cr); cairo_fill(cr);
    cairo_set_source_rgb(cr, 1, 1, 1); cairo_move_to(cr, x, y); pango_cairo_show_layout(cr, layout);
    g_object_unref(layout);
}
void activate(GtkApplication *app, gpointer data) {
    auto *s = static_cast<Selection *>(data); s->app = app;
    auto *display = gdk_display_get_default();
    if (!display || !gtk_layer_is_supported()) {
        std::fputs("Frozen screenshot selection requires Wayland layer-shell.\n", stderr);
        finish(s, 1); return;
    }
    auto *monitors = gdk_display_get_monitors(display);
    const auto count = g_list_model_get_n_items(monitors);
    if (!count) { finish(s, 1); return; }
    for (guint i = 0; i < count; ++i) {
        auto screen = std::make_unique<Screen>(); screen->selection = s;
        screen->monitor = GDK_MONITOR(g_list_model_get_item(monitors, i));
        gdk_monitor_get_geometry(screen->monitor, &screen->geometry);
        if (i == 0) s->bounds = screen->geometry;
        else gdk_rectangle_union(&s->bounds, &screen->geometry, &s->bounds);
        s->screens.push_back(std::move(screen));
    }
    if (s->bounds.width <= 0 || s->bounds.height <= 0) { finish(s, 1); return; }
    s->sx = double(s->document.width()) / s->bounds.width;
    s->sy = double(s->document.height()) / s->bounds.height;
    if (std::abs(s->sx - s->sy) > 2. / std::min(s->bounds.width, s->bounds.height)) {
        std::fputs("Display layout changed since capture; retry the screenshot.\n", stderr);
        finish(s, 1); return;
    }
    g_signal_connect(monitors, "items-changed", G_CALLBACK((+[](GListModel *, guint, guint, guint, gpointer data) {
        finish(static_cast<Selection *>(data), 1);
    })), s);
    for (auto &item : s->screens) {
        auto *screen = item.get();
        screen->window = GTK_WINDOW(gtk_application_window_new(app));
        gtk_window_set_title(screen->window, "截图框选");
        gtk_window_set_decorated(screen->window, FALSE);
        gtk_layer_init_for_window(screen->window);
        gtk_layer_set_namespace(screen->window, "spinel-screenshot-selection");
        gtk_layer_set_monitor(screen->window, screen->monitor);
        gtk_layer_set_layer(screen->window, GTK_LAYER_SHELL_LAYER_OVERLAY);
        gtk_layer_set_exclusive_zone(screen->window, -1);
        gtk_layer_set_keyboard_mode(screen->window, GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE);
        for (auto edge : {GTK_LAYER_SHELL_EDGE_TOP, GTK_LAYER_SHELL_EDGE_BOTTOM, GTK_LAYER_SHELL_EDGE_LEFT, GTK_LAYER_SHELL_EDGE_RIGHT})
            gtk_layer_set_anchor(screen->window, edge, TRUE);
        screen->canvas = gtk_drawing_area_new();
        gtk_widget_set_cursor_from_name(screen->canvas, "crosshair");
        gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(screen->canvas), draw, screen, nullptr);
        gtk_accessible_update_property(GTK_ACCESSIBLE(screen->canvas), GTK_ACCESSIBLE_PROPERTY_LABEL, "截图区域，拖动框选，Esc 取消", -1);
        gtk_window_set_child(screen->window, screen->canvas);
        auto *drag = gtk_gesture_drag_new();
        gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(drag), GDK_BUTTON_PRIMARY);
        g_signal_connect(drag, "drag-begin", G_CALLBACK((+[](GtkGestureDrag *, double x, double y, gpointer data) {
            auto *screen = static_cast<Screen *>(data); auto *s = screen->selection;
            if (s->done) return;
            s->start = s->end = desktop_point(screen, x, y); s->dragging = true; redraw(s);
        })), screen);
        g_signal_connect(drag, "drag-update", G_CALLBACK((+[](GtkGestureDrag *, double dx, double dy, gpointer data) {
            auto *screen = static_cast<Screen *>(data); auto *s = screen->selection;
            if (s->done) return;
            s->end = {std::clamp(s->start.x + dx, 0., double(s->bounds.width)),
                      std::clamp(s->start.y + dy, 0., double(s->bounds.height))}; redraw(s);
        })), screen);
        g_signal_connect(drag, "drag-end", G_CALLBACK((+[](GtkGestureDrag *, double dx, double dy, gpointer data) {
            auto *s = static_cast<Screen *>(data)->selection;
            if (s->done) return;
            s->end = {std::clamp(s->start.x + dx, 0., double(s->bounds.width)),
                      std::clamp(s->start.y + dy, 0., double(s->bounds.height))};
            if (std::abs(dx) < 2 || std::abs(dy) < 2) { s->dragging = false; redraw(s); return; }
            std::string error;
            if (!s->document.crop({s->start.x * s->sx, s->start.y * s->sy}, {s->end.x * s->sx, s->end.y * s->sy}) ||
                !s->document.save(s->output, error)) {
                std::fprintf(stderr, "Screenshot crop failed: %s\n", error.c_str()); finish(s, 1); return;
            }
            finish(s, 0);
        })), screen);
        gtk_widget_add_controller(screen->canvas, GTK_EVENT_CONTROLLER(drag));
        auto *click = gtk_gesture_click_new();
        gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), GDK_BUTTON_SECONDARY);
        g_signal_connect(click, "pressed", G_CALLBACK((+[](GtkGestureClick *, int, double, double, gpointer data) {
            finish(static_cast<Selection *>(data), 2);
        })), s);
        gtk_widget_add_controller(screen->canvas, GTK_EVENT_CONTROLLER(click));
        auto *key = gtk_event_controller_key_new();
        g_signal_connect(key, "key-pressed", G_CALLBACK((+[](GtkEventControllerKey *, guint key, guint, GdkModifierType, gpointer data) -> gboolean {
            if (key != GDK_KEY_Escape) return FALSE;
            finish(static_cast<Selection *>(data), 2); return TRUE;
        })), s);
        gtk_widget_add_controller(GTK_WIDGET(screen->window), key);
        g_signal_connect(screen->window, "close-request", G_CALLBACK((+[](GtkWindow *, gpointer data) -> gboolean {
            finish(static_cast<Selection *>(data), 2); return TRUE;
        })), s);
        g_signal_connect(screen->monitor, "notify::geometry", G_CALLBACK((+[](GObject *, GParamSpec *, gpointer data) {
            auto *screen = static_cast<Screen *>(data); GdkRectangle geometry{};
            gdk_monitor_get_geometry(screen->monitor, &geometry);
            if (!gdk_rectangle_equal(&geometry, &screen->geometry)) finish(screen->selection, 1);
        })), screen);
        gtk_window_present(screen->window);
    }
}
}
int select_frozen_area(const char *input, const char *output) {
    Selection s{}; s.output = output;
    std::string error;
    if (!s.document.load(input, error)) { std::fprintf(stderr, "%s\n", error.c_str()); return 1; }
    s.image = s.document.render();
    auto *app = gtk_application_new("org.spinelos.Screenshot.Selection", G_APPLICATION_NON_UNIQUE);
    g_signal_connect(app, "activate", G_CALLBACK(activate), &s);
    char name[] = "spinel-screenshot-selection"; char *argv[] = {name, nullptr};
    const int result = g_application_run(G_APPLICATION(app), 1, argv);
    auto *display = gdk_display_get_default();
    if (display) g_signal_handlers_disconnect_by_data(gdk_display_get_monitors(display), &s);
    g_object_unref(app);
    return result ? 1 : s.result;
}
}
