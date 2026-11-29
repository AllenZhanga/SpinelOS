#include "shell/xembed_tray.hpp"

#include <glib-unix.h>
#include <xcb/xcb.h>
#include <xcb/composite.h>
#include <xcb/damage.h>
#include <xcb/xfixes.h>
#include <xcb/xtest.h>

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <set>

namespace {
template<class T> using Reply = std::unique_ptr<T, decltype(&std::free)>;
template<class T> Reply<T> reply(T *p) { return {p, &std::free}; }

struct Item {
    XembedTrayItem image;
    xcb_window_t container = 0;
    xcb_colormap_t colormap = 0;
    xcb_damage_damage_t damage = 0;
    xcb_visualid_t visual = 0;
    uint8_t depth = 0;
    bool visible = true;
    guint input_source = 0;
    std::set<guint> click_sources;
    GWeakRef drawing;
    Item() { g_weak_ref_init(&drawing, nullptr); }
    ~Item() { g_weak_ref_clear(&drawing); }
};
struct Host {
    bool initialized = false, owned = false, xtest = false;
    xcb_connection_t *connection = nullptr;
    xcb_screen_t *screen = nullptr;
    xcb_window_t manager = 0;
    xcb_atom_t selection = 0, opcode = 0, xembed = 0, info = 0, name = 0, utf8 = 0;
    uint8_t damage_event = 0;
    guint fd_source = 0, retry_source = 0, capture_source = 0, notify_source = 0;
    uint64_t next_token = 0;
    std::map<xcb_window_t, std::unique_ptr<Item>> items;
    std::set<xcb_window_t> dirty;
    void (*changed)(void *) = nullptr;
    void *data = nullptr;
} host;

xcb_atom_t atom(const char *name) {
    auto r = reply(xcb_intern_atom_reply(host.connection,
        xcb_intern_atom(host.connection, 0, std::strlen(name), name), nullptr));
    return r ? r->atom : static_cast<xcb_atom_t>(XCB_ATOM_NONE);
}
bool checked(xcb_void_cookie_t cookie) {
    auto error = reply(xcb_request_check(host.connection, cookie));
    return !error;
}
void notify() {
    if (host.notify_source || !host.initialized) return;
    host.notify_source = g_idle_add(+[](gpointer) -> gboolean {
        host.notify_source = 0;
        if (host.initialized && host.changed) host.changed(host.data);
        return G_SOURCE_REMOVE;
    }, nullptr);
}
void detach(xcb_window_t window, bool return_client) {
    const auto found = host.items.find(window);
    if (found == host.items.end()) return;
    const auto &item = *found->second;
    if (item.input_source) g_source_remove(item.input_source);
    for (const auto source : item.click_sources) g_source_remove(source);
    if (host.connection && !xcb_connection_has_error(host.connection)) {
        xcb_damage_destroy(host.connection, item.damage);
        xcb_composite_unredirect_window(host.connection, window, XCB_COMPOSITE_REDIRECT_MANUAL);
        if (return_client) {
            // Reparenting is the XEmbed disconnect signal. Do not send Close,
            // kill a Windows process, or destroy any application-owned window.
            auto tree = reply(xcb_query_tree_reply(host.connection, xcb_query_tree(host.connection, window), nullptr));
            if (tree && tree->parent == item.container) {
                xcb_unmap_window(host.connection, window);
                xcb_reparent_window(host.connection, window, host.screen->root, 0, 0);
            }
        }
        xcb_change_save_set(host.connection, XCB_SET_MODE_DELETE, window);
        xcb_destroy_window(host.connection, item.container);
        xcb_free_colormap(host.connection, item.colormap);
        xcb_flush(host.connection);
    }
    host.dirty.erase(window);
    host.items.erase(found);
    notify();
}
void release_clients() {
    // Release ownership first so Wine can restore its fallback tray safely.
    if (host.owned) {
        auto owner = reply(xcb_get_selection_owner_reply(host.connection,
            xcb_get_selection_owner(host.connection, host.selection), nullptr));
        if (owner && owner->owner == host.manager)
            xcb_set_selection_owner(host.connection, XCB_NONE, host.selection, XCB_CURRENT_TIME);
    }
    host.owned = false;
    while (!host.items.empty()) detach(host.items.begin()->first, true);
}
void disconnect() {
    if (!host.connection) return;
    release_clients();
    if (host.fd_source) { g_source_remove(host.fd_source); host.fd_source = 0; }
    xcb_disconnect(host.connection);
    host.connection = nullptr; host.screen = nullptr; host.manager = 0;
}

const xcb_visualtype_t *visual(xcb_visualid_t id) {
    for (auto depths = xcb_screen_allowed_depths_iterator(host.screen); depths.rem; xcb_depth_next(&depths))
        for (auto it = xcb_depth_visuals_iterator(depths.data); it.rem; xcb_visualtype_next(&it))
            if (it.data->visual_id == id) return it.data;
    return nullptr;
}
uint8_t channel(uint32_t pixel, uint32_t mask) {
    if (!mask) return 0;
    const unsigned shift = std::countr_zero(mask);
    return static_cast<uint8_t>(((pixel & mask) >> shift) * 255ull / (mask >> shift));
}
void capture(Item &item) {
    auto geometry = reply(xcb_get_geometry_reply(host.connection,
        xcb_get_geometry(host.connection, item.image.window), nullptr));
    if (!geometry || !geometry->width || !geometry->height || geometry->width > 128 || geometry->height > 128) return;
    const auto pixmap = xcb_generate_id(host.connection);
    if (!checked(xcb_composite_name_window_pixmap_checked(host.connection, item.image.window, pixmap))) return;
    auto image = reply(xcb_get_image_reply(host.connection,
        xcb_get_image(host.connection, XCB_IMAGE_FORMAT_Z_PIXMAP, pixmap, 0, 0,
                      geometry->width, geometry->height, ~0u), nullptr));
    xcb_free_pixmap(host.connection, pixmap);
    if (!image) return;
    const auto *v = visual(item.visual);
    if (!v) return;
    unsigned bpp = 0, pad = 0;
    const auto *setup = xcb_get_setup(host.connection);
    for (auto format = xcb_setup_pixmap_formats_iterator(setup); format.rem; xcb_format_next(&format))
        if (format.data->depth == item.depth) { bpp = format.data->bits_per_pixel; pad = format.data->scanline_pad; break; }
    if ((bpp != 16 && bpp != 24 && bpp != 32) || !pad) return;
    const auto stride = ((geometry->width * bpp + pad - 1) / pad) * (pad / 8);
    if (xcb_get_image_data_length(image.get()) < static_cast<int>(stride * geometry->height)) return;
    const auto *bytes = xcb_get_image_data(image.get());
    std::vector<uint32_t> pixels(static_cast<std::size_t>(geometry->width) * geometry->height);
    const uint32_t alpha_mask = item.depth == 32 ? ~(v->red_mask | v->green_mask | v->blue_mask) : 0;
    for (unsigned y = 0; y < geometry->height; ++y) for (unsigned x = 0; x < geometry->width; ++x) {
        uint32_t pixel = 0;
        for (unsigned byte = 0; byte < bpp / 8; ++byte) {
            const unsigned shift = setup->image_byte_order == XCB_IMAGE_ORDER_LSB_FIRST ? byte * 8 : bpp - 8 - byte * 8;
            pixel |= static_cast<uint32_t>(bytes[y * stride + x * (bpp / 8) + byte]) << shift;
        }
        const auto a = alpha_mask ? channel(pixel, alpha_mask) : 255u;
        pixels[y * geometry->width + x] = (a << 24) | (channel(pixel, v->red_mask) << 16) |
                                         (channel(pixel, v->green_mask) << 8) | channel(pixel, v->blue_mask);
    }
    item.image.width = geometry->width; item.image.height = geometry->height;
    if (item.image.pixels == pixels) return;
    item.image.pixels = std::move(pixels);
    auto *drawing = GTK_WIDGET(g_weak_ref_get(&item.drawing));
    if (drawing) { gtk_widget_queue_draw(drawing); g_object_unref(drawing); }
}
void dirty(xcb_window_t window) {
    host.dirty.insert(window);
    if (host.capture_source) return;
    host.capture_source = g_timeout_add(33, +[](gpointer) -> gboolean {
        host.capture_source = 0;
        auto pending = std::move(host.dirty); host.dirty.clear();
        if (host.connection && !xcb_connection_has_error(host.connection)) {
            for (const auto id : pending) if (const auto found = host.items.find(id); found != host.items.end()) capture(*found->second);
            xcb_flush(host.connection);
        }
        return G_SOURCE_REMOVE;
    }, nullptr);
}
void update_title(Item &item) {
    auto property = reply(xcb_get_property_reply(host.connection,
        xcb_get_property(host.connection, 0, item.image.window, host.name, host.utf8, 0, 1024), nullptr));
    if (!property || property->format != 8 || !property->value_len) {
        property = reply(xcb_get_property_reply(host.connection,
            xcb_get_property(host.connection, 0, item.image.window, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 0, 1024), nullptr));
    }
    if (!property || property->format != 8) return;
    const auto *text = static_cast<const char *>(xcb_get_property_value(property.get()));
    const auto length = xcb_get_property_value_length(property.get());
    if (!g_utf8_validate(text, length, nullptr)) return;
    std::string title(text, length);
    if (title != item.image.title) { item.image.title = std::move(title); notify(); }
}
void dock(xcb_window_t window) {
    if (!host.owned || !window || window == host.manager || host.items.contains(window) || host.items.size() >= 128) return;
    auto info = reply(xcb_get_property_reply(host.connection,
        xcb_get_property(host.connection, 0, window, host.info, host.info, 0, 2), nullptr));
    auto geometry = reply(xcb_get_geometry_reply(host.connection, xcb_get_geometry(host.connection, window), nullptr));
    auto attributes = reply(xcb_get_window_attributes_reply(host.connection, xcb_get_window_attributes(host.connection, window), nullptr));
    // Only accept explicit, bounded XEmbed tray clients, never ordinary app windows.
    if (!info || info->format != 32 || xcb_get_property_value_length(info.get()) != 8 ||
        !geometry || !attributes || geometry->width > 256 || geometry->height > 256 ||
        attributes->_class != XCB_WINDOW_CLASS_INPUT_OUTPUT || !visual(attributes->visual)) return;
    auto item = std::make_unique<Item>();
    item->image.window = window; item->image.token = ++host.next_token;
    item->visual = attributes->visual; item->depth = geometry->depth;
    item->container = xcb_generate_id(host.connection);
    item->colormap = xcb_generate_id(host.connection);
    xcb_create_colormap(host.connection, XCB_COLORMAP_ALLOC_NONE, item->colormap, host.screen->root, item->visual);
    const uint32_t values[] = {0, 0, 1, XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY | XCB_EVENT_MASK_STRUCTURE_NOTIFY,
                               item->colormap};
    if (!checked(xcb_create_window_checked(host.connection, item->depth, item->container, host.screen->root,
        -4096, -4096, 32, 32, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, item->visual,
        XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK | XCB_CW_COLORMAP, values))) {
        xcb_free_colormap(host.connection, item->colormap); return;
    }
    const uint32_t opacity = 0;
    xcb_change_property(host.connection, XCB_PROP_MODE_REPLACE, item->container,
        atom("_NET_WM_WINDOW_OPACITY"), XCB_ATOM_CARDINAL, 32, 1, &opacity);
    const xcb_atom_t type = atom("_NET_WM_WINDOW_TYPE_TOOLTIP");
    xcb_change_property(host.connection, XCB_PROP_MODE_REPLACE, item->container,
        atom("_NET_WM_WINDOW_TYPE"), XCB_ATOM_ATOM, 32, 1, &type);
    const char wm_class[] = "spinel-xembed-tray\0spinel-xembed-tray";
    xcb_change_property(host.connection, XCB_PROP_MODE_REPLACE, item->container,
        XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8, sizeof(wm_class), wm_class);
    const auto region = xcb_generate_id(host.connection);
    xcb_xfixes_create_region(host.connection, region, 0, nullptr);
    xcb_xfixes_set_window_shape_region(host.connection, item->container, XCB_SHAPE_SK_INPUT, 0, 0, region);
    xcb_xfixes_destroy_region(host.connection, region);
    if (!checked(xcb_change_save_set_checked(host.connection, XCB_SET_MODE_INSERT, window))) {
        xcb_destroy_window(host.connection, item->container); xcb_free_colormap(host.connection, item->colormap); return;
    }
    host.items.emplace(window, std::move(item));
    auto &record = *host.items.at(window);
    const uint32_t events = XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_change_window_attributes(host.connection, window, XCB_CW_EVENT_MASK, &events);
    xcb_map_window(host.connection, record.container);
    if (!checked(xcb_reparent_window_checked(host.connection, window, record.container, 0, 0)) ||
        !checked(xcb_composite_redirect_window_checked(host.connection, window, XCB_COMPOSITE_REDIRECT_MANUAL))) {
        detach(window, true); return;
    }
    const uint32_t size[] = {std::clamp<unsigned>(geometry->width, 1, 64), std::clamp<unsigned>(geometry->height, 1, 64)};
    xcb_configure_window(host.connection, window, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, size);
    xcb_configure_window(host.connection, record.container, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, size);
    xcb_client_message_event_t embedded{};
    embedded.response_type = XCB_CLIENT_MESSAGE; embedded.format = 32; embedded.window = window; embedded.type = host.xembed;
    embedded.data.data32[3] = record.container;
    xcb_send_event(host.connection, 0, window, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char *>(&embedded));
    record.damage = xcb_generate_id(host.connection);
    xcb_damage_create(host.connection, record.damage, window, XCB_DAMAGE_REPORT_LEVEL_NON_EMPTY);
    const auto *flags = static_cast<const uint32_t *>(xcb_get_property_value(info.get()));
    record.visible = (flags[1] & 1) != 0;
    if (record.visible) xcb_map_window(host.connection, window);
    update_title(record); dirty(window); notify(); xcb_flush(host.connection);
}

void events() {
    if (!host.connection || xcb_connection_has_error(host.connection)) return;
    for (unsigned count = 0; count < 512; ++count) {
        auto event = reply(xcb_poll_for_event(host.connection));
        if (!event) break;
        const auto type = event->response_type & 0x7f;
        if (type == XCB_CLIENT_MESSAGE) {
            const auto *message = reinterpret_cast<xcb_client_message_event_t *>(event.get());
            if (message->type == host.opcode && message->format == 32 && message->data.data32[1] == 0)
                dock(message->data.data32[2]);
        } else if (type == XCB_SELECTION_CLEAR) {
            const auto *clear = reinterpret_cast<xcb_selection_clear_event_t *>(event.get());
            if (clear->selection == host.selection) release_clients();
        } else if (type == XCB_DESTROY_NOTIFY) {
            detach(reinterpret_cast<xcb_destroy_notify_event_t *>(event.get())->window, false);
        } else if (type == XCB_REPARENT_NOTIFY) {
            const auto *reparent = reinterpret_cast<xcb_reparent_notify_event_t *>(event.get());
            if (const auto found = host.items.find(reparent->window); found != host.items.end() &&
                reparent->parent != found->second->container) detach(reparent->window, false);
        } else if (type == XCB_CONFIGURE_NOTIFY) {
            const auto *configure = reinterpret_cast<xcb_configure_notify_event_t *>(event.get());
            if (const auto found = host.items.find(configure->window); found != host.items.end()) {
                const uint32_t size[] = {std::clamp<unsigned>(configure->width, 1, 128), std::clamp<unsigned>(configure->height, 1, 128)};
                xcb_configure_window(host.connection, found->second->container, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, size);
                dirty(configure->window);
            }
        } else if (type == host.damage_event) {
            const auto *damage = reinterpret_cast<xcb_damage_notify_event_t *>(event.get());
            if (host.items.contains(damage->drawable)) {
                xcb_damage_subtract(host.connection, damage->damage, XCB_NONE, XCB_NONE);
                dirty(damage->drawable);
            }
        } else if (type == XCB_MAP_NOTIFY || type == XCB_UNMAP_NOTIFY) {
            const auto window = type == XCB_MAP_NOTIFY ? reinterpret_cast<xcb_map_notify_event_t *>(event.get())->window :
                                                       reinterpret_cast<xcb_unmap_notify_event_t *>(event.get())->window;
            if (const auto found = host.items.find(window); found != host.items.end()) {
                auto attributes = reply(xcb_get_window_attributes_reply(host.connection, xcb_get_window_attributes(host.connection, window), nullptr));
                const bool visible = attributes && attributes->map_state == XCB_MAP_STATE_VIEWABLE;
                if (visible != found->second->visible) { found->second->visible = visible; notify(); }
                if (visible) dirty(window);
            }
        } else if (type == XCB_PROPERTY_NOTIFY) {
            const auto *property = reinterpret_cast<xcb_property_notify_event_t *>(event.get());
            if (const auto found = host.items.find(property->window); found != host.items.end()) {
                if (property->atom == host.name || property->atom == XCB_ATOM_WM_NAME) update_title(*found->second);
                if (property->atom == host.info) {
                    auto info = reply(xcb_get_property_reply(host.connection, xcb_get_property(host.connection, 0,
                        property->window, host.info, host.info, 0, 2), nullptr));
                    if (info && info->format == 32 && xcb_get_property_value_length(info.get()) == 8) {
                        const auto *values = static_cast<const uint32_t *>(xcb_get_property_value(info.get()));
                        if (values[1] & 1) xcb_map_window(host.connection, property->window);
                        else xcb_unmap_window(host.connection, property->window);
                    }
                }
            }
        }
    }
    xcb_flush(host.connection);
}

bool connect() {
    int screen_number = 0;
    host.connection = xcb_connect(nullptr, &screen_number);
    if (!host.connection || xcb_connection_has_error(host.connection)) { disconnect(); return false; }
    auto screen = xcb_setup_roots_iterator(xcb_get_setup(host.connection));
    for (int i = 0; i < screen_number && screen.rem; ++i) xcb_screen_next(&screen);
    if (!screen.rem) { disconnect(); return false; }
    host.screen = screen.data;
    const auto *composite = xcb_get_extension_data(host.connection, &xcb_composite_id);
    const auto *damage = xcb_get_extension_data(host.connection, &xcb_damage_id);
    const auto *fixes = xcb_get_extension_data(host.connection, &xcb_xfixes_id);
    const auto *test = xcb_get_extension_data(host.connection, &xcb_test_id);
    host.xtest = test && test->present;
    if (host.xtest) {
        auto version = reply(xcb_test_get_version_reply(host.connection, xcb_test_get_version(host.connection, 2, 2), nullptr));
        host.xtest = static_cast<bool>(version);
    }
    if (!composite || !composite->present || !damage || !damage->present || !fixes || !fixes->present) {
        disconnect(); return false;
    }
    auto cv = reply(xcb_composite_query_version_reply(host.connection, xcb_composite_query_version(host.connection, 0, 4), nullptr));
    auto dv = reply(xcb_damage_query_version_reply(host.connection, xcb_damage_query_version(host.connection, 1, 1), nullptr));
    auto fv = reply(xcb_xfixes_query_version_reply(host.connection, xcb_xfixes_query_version(host.connection, 5, 0), nullptr));
    if (!cv || !dv || !fv) { disconnect(); return false; }
    host.damage_event = damage->first_event + XCB_DAMAGE_NOTIFY;
    host.selection = atom(("_NET_SYSTEM_TRAY_S" + std::to_string(screen_number)).c_str());
    host.opcode = atom("_NET_SYSTEM_TRAY_OPCODE"); host.xembed = atom("_XEMBED"); host.info = atom("_XEMBED_INFO");
    host.name = atom("_NET_WM_NAME"); host.utf8 = atom("UTF8_STRING");
    host.manager = xcb_generate_id(host.connection);
    const uint32_t values[] = {1, XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_PROPERTY_CHANGE};
    if (!checked(xcb_create_window_checked(host.connection, XCB_COPY_FROM_PARENT, host.manager, host.screen->root,
        -4096, -4096, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, host.screen->root_visual,
        XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK, values))) { disconnect(); return false; }
    xcb_visualid_t tray_visual = host.screen->root_visual;
    for (auto depths = xcb_screen_allowed_depths_iterator(host.screen); depths.rem; xcb_depth_next(&depths)) {
        if (depths.data->depth != 32) continue;
        for (auto v = xcb_depth_visuals_iterator(depths.data); v.rem; xcb_visualtype_next(&v))
            if (v.data->_class == XCB_VISUAL_CLASS_TRUE_COLOR && v.data->red_mask == 0xff0000 && v.data->green_mask == 0xff00 && v.data->blue_mask == 0xff)
                tray_visual = v.data->visual_id;
    }
    xcb_change_property(host.connection, XCB_PROP_MODE_REPLACE, host.manager, atom("_NET_SYSTEM_TRAY_VISUAL"), XCB_ATOM_VISUALID, 32, 1, &tray_visual);
    const uint32_t orientation = 0;
    xcb_change_property(host.connection, XCB_PROP_MODE_REPLACE, host.manager, atom("_NET_SYSTEM_TRAY_ORIENTATION"), XCB_ATOM_CARDINAL, 32, 1, &orientation);
    host.fd_source = g_unix_fd_add(xcb_get_file_descriptor(host.connection), static_cast<GIOCondition>(G_IO_IN | G_IO_HUP | G_IO_ERR),
        +[](gint, GIOCondition condition, gpointer) -> gboolean {
            if ((condition & (G_IO_HUP | G_IO_ERR)) || xcb_connection_has_error(host.connection)) {
                host.fd_source = 0; disconnect(); return G_SOURCE_REMOVE;
            }
            events(); return G_SOURCE_CONTINUE;
        }, nullptr);
    return true;
}
void claim() {
    xcb_grab_server(host.connection);
    auto owner = reply(xcb_get_selection_owner_reply(host.connection, xcb_get_selection_owner(host.connection, host.selection), nullptr));
    if (owner && owner->owner == XCB_NONE) {
        xcb_set_selection_owner(host.connection, host.manager, host.selection, XCB_CURRENT_TIME);
        host.owned = true;
    }
    xcb_ungrab_server(host.connection);
    if (!host.owned) { xcb_flush(host.connection); return; }
    xcb_client_message_event_t message{};
    message.response_type = XCB_CLIENT_MESSAGE; message.format = 32;
    message.window = host.screen->root; message.type = atom("MANAGER");
    message.data.data32[1] = host.selection; message.data.data32[2] = host.manager;
    xcb_send_event(host.connection, 0, host.screen->root, XCB_EVENT_MASK_STRUCTURE_NOTIFY, reinterpret_cast<const char *>(&message));
    xcb_flush(host.connection);
}

struct Action { uint32_t window; uint64_t token; };
void send_direct(uint32_t window, unsigned button, int root_x, int root_y, int x, int y, uint32_t time) {
    xcb_button_press_event_t event{};
    event.response_type = XCB_BUTTON_PRESS; event.detail = button;
    event.time = time ? time : static_cast<uint32_t>(g_get_monotonic_time() / 1000);
    event.root = host.screen->root; event.event = window;
    event.root_x = static_cast<int16_t>(std::clamp(root_x, -32768, 32767));
    event.root_y = static_cast<int16_t>(std::clamp(root_y, -32768, 32767));
    event.event_x = x; event.event_y = y; event.same_screen = 1;
    xcb_motion_notify_event_t motion{};
    motion.response_type = XCB_MOTION_NOTIFY; motion.time = event.time;
    motion.root = event.root; motion.event = window; motion.root_x = event.root_x; motion.root_y = event.root_y;
    motion.event_x = x; motion.event_y = y; motion.same_screen = 1;
    xcb_send_event(host.connection, 0, window, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char *>(&motion));
    xcb_send_event(host.connection, 0, window, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char *>(&event));
    event.response_type = XCB_BUTTON_RELEASE; event.state = static_cast<uint16_t>(1u << (button + 7));
    xcb_send_event(host.connection, 0, window, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char *>(&event));
    xcb_flush(host.connection);
}
void activate(GtkWidget *button, unsigned mouse_button) {
    const auto *action = static_cast<const Action *>(g_object_get_data(G_OBJECT(button), "xembed-action"));
    if (!action) return;
    auto *root = gtk_widget_get_root(button);
    if (!root || !GTK_IS_NATIVE(root)) return;
    graphene_point_t center{gtk_widget_get_width(button) / 2.0f, gtk_widget_get_height(button) / 2.0f}, point{};
    if (!gtk_widget_compute_point(button, GTK_WIDGET(root), &center, &point)) return;
    GdkRectangle geometry{};
    auto *surface = gtk_native_get_surface(GTK_NATIVE(root));
    if (auto *monitor = gdk_display_get_monitor_at_surface(gtk_widget_get_display(button), surface))
        gdk_monitor_get_geometry(monitor, &geometry);
    activate_xembed_tray_item(action->window, action->token, mouse_button,
        geometry.x + static_cast<int>(point.x), geometry.y + static_cast<int>(point.y));
}
}  // namespace

void init_xembed_tray(void (*changed)(void *), void *data) {
    if (host.initialized) return;
    host.initialized = true; host.changed = changed; host.data = data;
    if (connect()) claim();
    host.retry_source = g_timeout_add_seconds(2, +[](gpointer) -> gboolean {
        if (host.connection && xcb_connection_has_error(host.connection)) disconnect();
        if (!host.connection) connect();
        if (host.connection) { events(); if (!host.owned) claim(); }
        return G_SOURCE_CONTINUE;
    }, nullptr);
}
void shutdown_xembed_tray() {
    host.initialized = false;
    for (auto *source : {&host.retry_source, &host.capture_source, &host.notify_source})
        if (*source) { g_source_remove(*source); *source = 0; }
    disconnect(); host.dirty.clear(); host.changed = nullptr; host.data = nullptr;
}
std::vector<XembedTrayItem> list_xembed_tray_items() {
    std::vector<XembedTrayItem> items;
    for (const auto &[window, item] : host.items) if (item->visible) items.push_back(item->image);
    return items;
}
bool activate_xembed_tray_item(uint32_t window, uint64_t token, unsigned button, int root_x, int root_y, uint32_t time) {
    const auto found = host.items.find(window);
    if (!host.owned || found == host.items.end() || found->second->image.token != token || !found->second->visible || button < 1 || button > 7) return false;
    const auto &item = *found->second;
    const int x = std::clamp(item.image.width / 2, 0, 127), y = std::clamp(item.image.height / 2, 0, 127);
    const uint32_t position[] = {static_cast<uint32_t>(std::clamp(root_x - x, -32768, 32767)),
                                 static_cast<uint32_t>(std::clamp(root_y - y, -32768, 32767))};
    xcb_configure_window(host.connection, item.container, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, position);
    // Wine validates the pointer against the embedded icon's input shape.
    // Temporarily expose only this icon at the clicked top-bar position.
    const auto input_region = xcb_generate_id(host.connection);
    const xcb_rectangle_t rectangle{0, 0, static_cast<uint16_t>(std::max(item.image.width, 1)),
                                        static_cast<uint16_t>(std::max(item.image.height, 1))};
    xcb_xfixes_create_region(host.connection, input_region, 1, &rectangle);
    xcb_xfixes_set_window_shape_region(host.connection, item.container, XCB_SHAPE_SK_INPUT, 0, 0, input_region);
    xcb_xfixes_destroy_region(host.connection, input_region);
    xcb_warp_pointer(host.connection, XCB_NONE, window, 0, 0, 0, 0, x, y);
    if (item.input_source) g_source_remove(item.input_source);
    found->second->input_source = g_timeout_add(300, +[](gpointer data) -> gboolean {
        const auto id = GPOINTER_TO_UINT(data);
        if (const auto current = host.items.find(id); current != host.items.end()) {
            current->second->input_source = 0;
            const auto region = xcb_generate_id(host.connection);
            xcb_xfixes_create_region(host.connection, region, 0, nullptr);
            xcb_xfixes_set_window_shape_region(host.connection, current->second->container, XCB_SHAPE_SK_INPUT, 0, 0, region);
            xcb_xfixes_destroy_region(host.connection, region); xcb_flush(host.connection);
        }
        return G_SOURCE_REMOVE;
    }, GUINT_TO_POINTER(window));
    if (host.xtest) {
        // XTEST delivers the normal X11 input path; Wine/GTK can reject synthetic
        // SendEvent button messages. The temporary region contains only this icon.
        struct Click { uint32_t window; uint64_t token; unsigned button; int root_x, root_y, x, y; uint32_t time; guint source = 0; };
        auto *click = new Click{window, token, button, root_x, root_y, x, y, time};
        // Let Xwayland publish the new input region before dispatching input.
        click->source = g_timeout_add_full(G_PRIORITY_DEFAULT, 80, +[](gpointer data) -> gboolean {
            const auto *click = static_cast<const Click *>(data);
            const auto current = host.items.find(click->window);
            if (!host.initialized || !host.owned || current == host.items.end() || current->second->image.token != click->token)
                return G_SOURCE_REMOVE;
            current->second->click_sources.erase(click->source);
            auto pointer = reply(xcb_query_pointer_reply(host.connection, xcb_query_pointer(host.connection, click->window), nullptr));
            auto root = reply(xcb_query_pointer_reply(host.connection, xcb_query_pointer(host.connection, host.screen->root), nullptr));
            // A compositor can reject an Xwayland pointer warp. Never inject a
            // global click into whatever application happens to be underneath.
            if (pointer && root && pointer->same_screen && root->child == current->second->container &&
                pointer->win_x == click->x && pointer->win_y == click->y &&
                pointer->root_x == click->root_x && pointer->root_y == click->root_y) {
                xcb_test_fake_input(host.connection, XCB_BUTTON_PRESS, click->button, XCB_CURRENT_TIME, XCB_NONE, 0, 0, 0);
                xcb_test_fake_input(host.connection, XCB_BUTTON_RELEASE, click->button, XCB_CURRENT_TIME, XCB_NONE, 0, 0, 0);
            } else {
                send_direct(click->window, click->button, click->root_x, click->root_y, click->x, click->y, click->time);
            }
            xcb_flush(host.connection); return G_SOURCE_REMOVE;
        }, click, +[](gpointer data) { delete static_cast<Click *>(data); });
        found->second->click_sources.insert(click->source);
        xcb_flush(host.connection); return true;
    }
    send_direct(window, button, root_x, root_y, x, y, time); return true;
}
void append_xembed_tray_box(GtkWidget *box, int icon_px) {
    if (!box) return;
    for (auto &[window, item] : host.items) {
        if (!item->visible) continue;
        auto *button = gtk_button_new();
        gtk_widget_add_css_class(button, "spinel-bar-icon-btn"); gtk_widget_add_css_class(button, "spinel-tray-btn");
        const auto title = item->image.title.empty() ? "Windows 应用托盘" : item->image.title.c_str();
        gtk_widget_set_tooltip_text(button, title);
        gtk_accessible_update_property(GTK_ACCESSIBLE(button), GTK_ACCESSIBLE_PROPERTY_LABEL, title, -1);
        auto *action = new Action{window, item->image.token};
        g_object_set_data_full(G_OBJECT(button), "xembed-action", action, +[](gpointer data) { delete static_cast<Action *>(data); });
        auto *drawing = gtk_drawing_area_new(); gtk_widget_set_size_request(drawing, icon_px, icon_px);
        g_weak_ref_set(&item->drawing, drawing);
        gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(drawing), +[](GtkDrawingArea *, cairo_t *cr, int width, int height, gpointer data) {
            const auto *action = static_cast<const Action *>(data);
            const auto found = host.items.find(action->window);
            if (found == host.items.end() || found->second->image.token != action->token) return;
            auto &image = found->second->image;
            if (image.pixels.empty()) return;
            auto *surface = cairo_image_surface_create_for_data(reinterpret_cast<unsigned char *>(image.pixels.data()),
                CAIRO_FORMAT_ARGB32, image.width, image.height, image.width * 4);
            cairo_scale(cr, static_cast<double>(width) / image.width, static_cast<double>(height) / image.height);
            cairo_set_source_surface(cr, surface, 0, 0); cairo_paint(cr); cairo_surface_destroy(surface);
        }, new Action(*action), +[](gpointer data) { delete static_cast<Action *>(data); });
        gtk_button_set_child(GTK_BUTTON(button), drawing);
        g_signal_connect(button, "clicked", G_CALLBACK(+[](GtkButton *button, gpointer) { activate(GTK_WIDGET(button), 1); }), nullptr);
        for (const unsigned mouse_button : {2u, 3u}) {
            auto *gesture = gtk_gesture_click_new(); gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(gesture), mouse_button);
            g_signal_connect(gesture, "pressed", G_CALLBACK(+[](GtkGestureClick *gesture, int, double, double, gpointer button) {
                gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
                activate(GTK_WIDGET(button), gtk_gesture_single_get_current_button(GTK_GESTURE_SINGLE(gesture)));
            }), button);
            gtk_widget_add_controller(button, GTK_EVENT_CONTROLLER(gesture));
        }
        auto *scroll = gtk_event_controller_scroll_new(static_cast<GtkEventControllerScrollFlags>(
            GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES | GTK_EVENT_CONTROLLER_SCROLL_DISCRETE));
        g_signal_connect(scroll, "scroll", G_CALLBACK(+[](GtkEventControllerScroll *, double dx, double dy, gpointer button) -> gboolean {
            if (dy != 0) activate(GTK_WIDGET(button), dy < 0 ? 4 : 5);
            else if (dx != 0) activate(GTK_WIDGET(button), dx < 0 ? 6 : 7);
            return TRUE;
        }), button);
        gtk_widget_add_controller(button, scroll);
        gtk_box_append(GTK_BOX(box), button); gtk_widget_set_visible(box, TRUE);
    }
}
