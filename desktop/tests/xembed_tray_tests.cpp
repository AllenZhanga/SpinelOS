#include "shell/xembed_tray.hpp"
#include <xcb/xcb.h>
#include <glib.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <thread>

namespace {
int failures = 0;
#define CHECK(expr) do { if (!(expr)) { std::cerr << "FAIL " << __LINE__ << ": " #expr "\n"; ++failures; } } while (0)
xcb_connection_t *client;
xcb_screen_t *screen;
xcb_atom_t selection, opcode, info, manager_atom;
xcb_window_t icon = 0;
unsigned presses[8]{}, releases[8]{};
bool redock = false;
xcb_atom_t atom(const char *name) {
    auto *r = xcb_intern_atom_reply(client, xcb_intern_atom(client, 0, std::strlen(name), name), nullptr);
    auto result = r ? r->atom : 0; std::free(r); return result;
}
xcb_window_t owner() {
    auto *r = xcb_get_selection_owner_reply(client, xcb_get_selection_owner(client, selection), nullptr);
    auto result = r ? r->owner : 0; std::free(r); return result;
}
xcb_window_t parent(xcb_window_t window) {
    auto *r = xcb_query_tree_reply(client, xcb_query_tree(client, window), nullptr);
    auto result = r ? r->parent : 0; std::free(r); return result;
}
void request(xcb_window_t window) {
    const auto manager = owner(); if (!manager) return;
    xcb_client_message_event_t event{};
    event.response_type = XCB_CLIENT_MESSAGE; event.format = 32; event.type = opcode; event.window = manager;
    event.data.data32[1] = 0; event.data.data32[2] = window;
    xcb_send_event(client, 0, manager, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char *>(&event));
    xcb_flush(client);
}
void pump() {
    while (g_main_context_iteration(nullptr, FALSE)) {}
    while (auto *event = xcb_poll_for_event(client)) {
        const auto type = event->response_type & 0x7f;
        if (type == XCB_BUTTON_PRESS || type == XCB_BUTTON_RELEASE) {
            const auto *button = reinterpret_cast<xcb_button_press_event_t *>(event);
            if (button->detail < 8) (type == XCB_BUTTON_PRESS ? presses : releases)[button->detail]++;
        } else if (type == XCB_CLIENT_MESSAGE) {
            const auto *message = reinterpret_cast<xcb_client_message_event_t *>(event);
            if (redock && message->type == manager_atom && message->data.data32[1] == selection && icon) request(icon);
        }
        std::free(event);
    }
}
bool until(const std::function<bool()> &condition, unsigned seconds = 4) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    do { pump(); if (condition()) return true; std::this_thread::sleep_for(std::chrono::milliseconds(3)); }
    while (std::chrono::steady_clock::now() < deadline);
    return false;
}
xcb_window_t window(bool tray, bool alpha = false) {
    auto id = xcb_generate_id(client);
    auto visual = screen->root_visual; uint8_t depth = screen->root_depth;
    auto colormap = screen->default_colormap;
    if (alpha) {
        for (auto depths = xcb_screen_allowed_depths_iterator(screen); depths.rem; xcb_depth_next(&depths)) {
            if (depths.data->depth != 32) continue;
            for (auto v = xcb_depth_visuals_iterator(depths.data); v.rem; xcb_visualtype_next(&v))
                if (v.data->_class == XCB_VISUAL_CLASS_TRUE_COLOR) { visual = v.data->visual_id; depth = 32; break; }
        }
        CHECK(depth == 32);
        colormap = xcb_generate_id(client); xcb_create_colormap(client, XCB_COLORMAP_ALLOC_NONE, colormap, screen->root, visual);
    }
    const uint32_t values[] = {alpha ? 0x80800000u : 0xcc1020u, 0,
        XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE, colormap};
    xcb_create_window(client, depth, id, screen->root, 0, 0, tray ? 24 : 400, tray ? 24 : 300,
        0, XCB_WINDOW_CLASS_INPUT_OUTPUT, visual, XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL | XCB_CW_EVENT_MASK | XCB_CW_COLORMAP, values);
    if (tray) {
        const uint32_t data[] = {0, 1};
        xcb_change_property(client, XCB_PROP_MODE_REPLACE, id, info, info, 32, 2, data);
        const char title[] = "Wine tray fixture";
        xcb_change_property(client, XCB_PROP_MODE_REPLACE, id, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8, sizeof(title) - 1, title);
    }
    xcb_map_window(client, id); xcb_flush(client); return id;
}
void paint(xcb_window_t window, uint32_t color) {
    const auto gc = xcb_generate_id(client); xcb_create_gc(client, gc, window, XCB_GC_FOREGROUND, &color);
    const xcb_rectangle_t rect{0, 0, 32, 32}; xcb_poly_fill_rectangle(client, window, gc, 1, &rect);
    xcb_free_gc(client, gc); xcb_flush(client);
}
}

int main(int argc, char **argv) {
    const char *guard = std::getenv("SPINEL_XEMBED_TEST_PRIVATE");
    if (!guard || !std::string(guard).starts_with("/tmp/spinel-xembed-")) return 2;
    if (argc == 2 && std::string(argv[1]) == "--child-host") {
        init_xembed_tray(nullptr, nullptr);
        auto *loop = g_main_loop_new(nullptr, FALSE); g_main_loop_run(loop); return 0;
    }
    int number = 0; client = xcb_connect(nullptr, &number);
    if (xcb_connection_has_error(client)) return 2;
    auto screens = xcb_setup_roots_iterator(xcb_get_setup(client));
    for (int i = 0; i < number; ++i) xcb_screen_next(&screens);
    screen = screens.data;
    selection = atom(("_NET_SYSTEM_TRAY_S" + std::to_string(number)).c_str());
    opcode = atom("_NET_SYSTEM_TRAY_OPCODE"); info = atom("_XEMBED_INFO"); manager_atom = atom("MANAGER");
    const uint32_t root_events = XCB_EVENT_MASK_STRUCTURE_NOTIFY;
    xcb_change_window_attributes(client, screen->root, XCB_CW_EVENT_MASK, &root_events);
    auto main = window(false); icon = window(true);
    auto external = window(false);
    xcb_set_selection_owner(client, external, selection, XCB_CURRENT_TIME); xcb_flush(client);
    init_xembed_tray(nullptr, nullptr);
    CHECK(owner() == external); CHECK(list_xembed_tray_items().empty());
    xcb_set_selection_owner(client, XCB_NONE, selection, XCB_CURRENT_TIME); xcb_flush(client);
    CHECK(until([] { return owner() != 0; }));
    request(main); request(icon); request(icon);
    CHECK(until([] { return list_xembed_tray_items().size() == 1 && !list_xembed_tray_items()[0].pixels.empty(); }));
    auto items = list_xembed_tray_items();
    CHECK(parent(main) == screen->root); CHECK(parent(icon) != screen->root);
    if (items.size() == 1) {
        const auto item = items[0];
        CHECK(item.title == "Wine tray fixture");
        CHECK(item.width == 24 && item.height == 24);
        CHECK(item.pixels[0] == 0xffcc1020);
        CHECK(!activate_xembed_tray_item(icon, item.token + 1, 1, 200, 20));
        for (unsigned button : {1u, 2u, 3u}) CHECK(activate_xembed_tray_item(icon, item.token, button, 200, 20));
        CHECK(until([] { return presses[1] == 1 && presses[2] == 1 && presses[3] == 1 && releases[1] == 1 && releases[2] == 1 && releases[3] == 1; }));
        paint(icon, 0x1244ee);
        CHECK(until([] { auto current = list_xembed_tray_items(); return current.size() == 1 && !current[0].pixels.empty() && current[0].pixels[0] == 0xff1244ee; }));
        const uint32_t hidden[] = {0, 0}; xcb_change_property(client, XCB_PROP_MODE_REPLACE, icon, info, info, 32, 2, hidden); xcb_flush(client);
        CHECK(until([] { return list_xembed_tray_items().empty(); }));
        const uint32_t visible[] = {0, 1}; xcb_change_property(client, XCB_PROP_MODE_REPLACE, icon, info, info, 32, 2, visible); xcb_flush(client);
        CHECK(until([] { return list_xembed_tray_items().size() == 1; }));
    }
    const auto translucent = window(true, true); request(translucent);
    CHECK(until([&] {
        for (const auto &item : list_xembed_tray_items())
            if (item.window == translucent && !item.pixels.empty()) return item.pixels[0] == 0x80800000u;
        return false;
    }));
    xcb_destroy_window(client, translucent); xcb_flush(client);
    CHECK(until([] { return list_xembed_tray_items().size() == 1; }));
    shutdown_xembed_tray(); CHECK(parent(icon) == screen->root); CHECK(parent(main) == screen->root);
    redock = true; init_xembed_tray(nullptr, nullptr);
    CHECK(until([] { return list_xembed_tray_items().size() == 1; }));
    xcb_set_selection_owner(client, external, selection, XCB_CURRENT_TIME); xcb_flush(client);
    CHECK(until([&] { return list_xembed_tray_items().empty() && parent(icon) == screen->root; }));
    CHECK(owner() == external); shutdown_xembed_tray(); CHECK(owner() == external);
    xcb_set_selection_owner(client, XCB_NONE, selection, XCB_CURRENT_TIME); xcb_flush(client); redock = false;
    auto child = fork();
    if (child == 0) { execl(argv[0], argv[0], "--child-host", nullptr); _exit(127); }
    if (child < 0) { xcb_disconnect(client); return 2; }
    CHECK(child > 0); CHECK(until([] { return owner() != 0; })); request(icon);
    CHECK(until([] { return parent(icon) != screen->root; }));
    kill(child, SIGKILL); waitpid(child, nullptr, 0);
    CHECK(until([] { return parent(icon) == screen->root; })); CHECK(parent(main) == screen->root);
    init_xembed_tray(nullptr, nullptr); request(icon);
    CHECK(until([] { return list_xembed_tray_items().size() == 1; }));
    xcb_destroy_window(client, icon); xcb_flush(client);
    CHECK(until([] { return list_xembed_tray_items().empty(); }));
    shutdown_xembed_tray();
    auto *geometry = xcb_get_geometry_reply(client, xcb_get_geometry(client, main), nullptr);
    CHECK(geometry && geometry->width == 400 && geometry->height == 300); std::free(geometry);
    xcb_disconnect(client);
    if (!failures) std::cout << "PASS XEmbed selection, capture, clicks, updates, hiding, restart, crash save set and application preservation\n";
    return failures ? 1 : 0;
}
