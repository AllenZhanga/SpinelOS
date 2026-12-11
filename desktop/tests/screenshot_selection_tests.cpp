#include "screenshot/document.hpp"
#include "ime_wayland_test_support.hpp"
#include <gtk/gtk.h>
#include <iostream>
#include <filesystem>

using namespace spinel::shot;
using namespace spinel::ime::testing;
namespace fs = std::filesystem;
void pump(int milliseconds) {
    auto end = Clock::now() + std::chrono::milliseconds(milliseconds);
    while (Clock::now() < end) {
        while (g_main_context_iteration(nullptr, FALSE)) {}
        g_usleep(1000);
    }
}
void capture(const fs::path &path) {
    gchar *args[] = {const_cast<char *>("grim"), const_cast<char *>(path.c_str()), nullptr};
    int status = -1;
    require(g_spawn_sync(nullptr, args, nullptr, G_SPAWN_SEARCH_PATH, nullptr, nullptr, nullptr, nullptr, &status, nullptr) && status == 0,
        "cannot capture private test display");
}
std::uint32_t pixel(cairo_surface_t *image, int x, int y) {
    return reinterpret_cast<std::uint32_t *>(cairo_image_surface_get_data(image) + y * cairo_image_surface_get_stride(image))[x];
}
int main(int argc, char **argv) {
    if (argc != 3) return 2;
    try {
        gtk_init(); g_object_set(gtk_settings_get_default(), "gtk-enable-animations", FALSE, nullptr);
        auto *window = GTK_WINDOW(gtk_window_new());
        gtk_window_fullscreen(window);
        auto *area = gtk_drawing_area_new();
        gtk_widget_set_focusable(area, TRUE);
        bool changed = false;
        gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(area), +[](GtkDrawingArea *, cairo_t *cr, int, int, gpointer data) {
            cairo_set_source_rgb(cr, *static_cast<bool *>(data) ? 1 : .05, .1, .6); cairo_paint(cr);
        }, &changed, nullptr);
        gtk_window_set_child(window, area); gtk_window_present(window); pump(250);
        gtk_widget_grab_focus(area);
        auto *popup = gtk_popover_new(); gtk_widget_set_parent(popup, area);
        auto *content = gtk_drawing_area_new(); gtk_widget_set_size_request(content, 220, 100);
        gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(content), +[](GtkDrawingArea *, cairo_t *cr, int, int, gpointer) {
            cairo_set_source_rgb(cr, 0, 1, 0); cairo_paint(cr);
        }, nullptr, nullptr);
        gtk_popover_set_child(GTK_POPOVER(popup), content);
        GdkRectangle anchor{100,100,1,1}; gtk_popover_set_pointing_to(GTK_POPOVER(popup), &anchor);
        gtk_popover_popup(GTK_POPOVER(popup)); pump(200);
        require(gtk_widget_get_mapped(popup), "test popup did not open");
        const auto root = fs::path(argv[2]), original = root / "original.png";
        auto output = root / "crop.png";
        capture(original);
        Document snapshot; std::string error; require(snapshot.load(original, error), "snapshot missing");
        if (const char *scale = std::getenv("SHOT_TEST_IMAGE_SCALE"); scale && std::strcmp(scale, "2") == 0) {
            auto source = snapshot.render();
            Surface doubled(cairo_image_surface_create(CAIRO_FORMAT_ARGB32, snapshot.width() * 2, snapshot.height() * 2));
            auto *cr = cairo_create(doubled.get()); cairo_scale(cr, 2, 2);
            cairo_set_source_surface(cr, source.get(), 0, 0); cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_NEAREST);
            cairo_paint(cr); cairo_destroy(cr);
            require(cairo_surface_write_to_png(doubled.get(), original.c_str()) == CAIRO_STATUS_SUCCESS &&
                    snapshot.load(original, error), "cannot prepare scaled snapshot");
        }
        auto before = snapshot.render();
        int greens = 0;
        for (int y = 0; y < snapshot.height(); ++y) for (int x = 0; x < snapshot.width(); ++x)
            if ((pixel(before.get(), x, y) & 0xffffff) == 0x00ff00) ++greens;
        require(greens > 1000, "test capture did not include the popup");
        auto *monitors = gdk_display_get_monitors(gdk_display_get_default());
        GdkRectangle bounds{};
        for (guint i = 0; i < g_list_model_get_n_items(monitors); ++i) {
            auto *monitor = GDK_MONITOR(g_list_model_get_item(monitors, i)); GdkRectangle box;
            gdk_monitor_get_geometry(monitor, &box); g_object_unref(monitor);
            if (!i) bounds = box; else gdk_rectangle_union(&bounds, &box, &bounds);
        }
        // The live application changes after capture. The selector must still
        // show and export the old popup and pixels, never this new frame.
        changed = true; gtk_widget_queue_draw(area);
        Injector input; input.initialize();
        Child selector; selector.start_args({argv[1], "--select-area", original.string(), output.string()}); pump(350);
        // GTK popovers may retain their grab until the first click, whereas
        // browser dropdowns close on focus loss. Reproduce the latter explicitly.
        gtk_popover_popdown(GTK_POPOVER(popup)); pump(150);
        require(!gtk_widget_get_mapped(popup), "test popup did not close");
        const auto preview = root / "frozen-preview.png"; capture(preview);
        Document frozen; require(frozen.load(preview, error), "frozen preview missing"); auto visible = frozen.render();
        int visible_green = 0;
        for (int y = 0; y < frozen.height(); ++y) for (int x = 0; x < frozen.width(); ++x) {
            const auto p = pixel(visible.get(), x, y);
            if (((p >> 8) & 255) > 150 && ((p >> 16) & 255) < 40 && (p & 255) < 40) ++visible_green;
        }
        require(visible_green > 1000, "selector did not display the frozen popup");
        auto motion = [&](unsigned x, unsigned y) {
            zwlr_virtual_pointer_v1_motion_absolute(input.pointer, 1, x, y, bounds.width, bounds.height);
            zwlr_virtual_pointer_v1_frame(input.pointer); wl_display_flush(input.display); pump(60);
        };
        motion(bounds.width - 20, bounds.height - 20);
        zwlr_virtual_pointer_v1_button(input.pointer, 2, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
        zwlr_virtual_pointer_v1_frame(input.pointer); wl_display_flush(input.display); pump(50);
        motion(20, 20);
        zwlr_virtual_pointer_v1_button(input.pointer, 3, BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED);
        zwlr_virtual_pointer_v1_frame(input.pointer); wl_display_flush(input.display); pump(150);
        const int result = selector.stop(0);
        require(WIFEXITED(result) && WEXITSTATUS(result) == 0, "frozen selector did not save");
        Document crop; require(crop.load(output, error), "crop missing"); auto image = crop.render();
        const double sx = double(snapshot.width()) / bounds.width, sy = double(snapshot.height()) / bounds.height;
        const int left = std::floor(20 * sx), top = std::floor(20 * sy);
        require(crop.width() == int(std::ceil((bounds.width - 20) * sx)) - left &&
                crop.height() == int(std::ceil((bounds.height - 20) * sy)) - top, "scaled crop size incorrect");
        for (int y = 0; y < crop.height(); ++y) for (int x = 0; x < crop.width(); ++x)
            require(pixel(image.get(), x, y) == pixel(before.get(), x + left, y + top), "crop lost frozen popup pixels");
        output = root / "cancel.png";
        Child canceled; canceled.start_args({argv[1], "--select-area", original.string(), output.string()}); pump(250);
        input.tap(KEY_ESC); pump(100);
        const int cancel = canceled.stop(0);
        require(WIFEXITED(cancel) && WEXITSTATUS(cancel) == 2 && !fs::exists(output), "Esc left a screenshot behind");
        gtk_widget_unparent(popup); gtk_window_destroy(window); pump(20);
        std::cout << "PASS frozen popup pixels, reverse/cross-output crop and Escape privacy\n";
        return 0;
    } catch (const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
}
