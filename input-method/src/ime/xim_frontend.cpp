#include "xim_frontend.hpp"
#include "xim_protocol.hpp"
#include "session.hpp"
#include "candidate_renderer.hpp"

#include <glib-unix.h>
#include <xcb/xcb.h>
#include <xkbcommon/xkbcommon-x11.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <cairo-xcb.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <iostream>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <utility>

namespace spinel::ime {
namespace {
using namespace xim;
template<class T> auto owned(T *pointer) { return std::unique_ptr<T, decltype(&std::free)>(pointer, &std::free); }
constexpr std::uint32_t preedit_callbacks = 0x2, preedit_position = 0x4, preedit_nothing = 0x8, status_nothing = 0x400;
constexpr std::uint16_t input_style = 1, client_window = 2, focus_window = 3, filter_events = 4,
    preedit_attributes = 5, status_attributes = 6, spot_location = 7, preedit_state = 16, reset_state = 17;
struct Values {
    std::uint32_t style = preedit_nothing | status_nothing;
    xcb_window_t client = 0, focus = 0;
    int x = 0, y = 0;
    bool spot = false, enabled = true;
    std::map<std::uint16_t, Bytes> stored;
};
struct Context {
    Decoder decoder;
    Session session;
    Values values;
    std::map<std::uint8_t, bool> down;
    bool focused = false, started = false, starting = false, pending_sync = false, key_barrier = false;
    std::size_t waiting_client = 0;
    bool shift_tap = false, last_digit = false, single_quote = false, double_quote = false;
    std::uint32_t shift_time = 0;
    std::size_t preedit_length = 0;
    std::size_t preedit_limit = max_text_bytes;
    std::uint64_t preedit_revision = 0, callback_epoch = 0;
    std::uint32_t debug_flags = 0;
    Context(const Dictionary &dictionary, Preferences preferences, bool chinese) : decoder(dictionary), session(decoder, preferences.page_size) { session.set_chinese(chinese); }
};
struct Client {
    xcb_window_t window = 0, communication = 0;
    std::optional<Order> order;
    bool connected = false, opened = false, utf8 = false, conversion = false;
    Bytes buffer;
    std::map<xcb_atom_t, std::uint32_t> property_offsets;
    std::map<std::uint16_t, std::unique_ptr<Context>> contexts;
    std::deque<Bytes> pending;
    std::uint16_t next_id = 1;
    std::uint16_t error_context = 0;
};
}

struct XimFrontend::Impl {
    const Dictionary &dictionary;
    Preferences preferences;
    bool default_chinese;
    std::function<void()> changed;
    xcb_connection_t *connection = nullptr;
    xcb_screen_t *screen = nullptr;
    xcb_window_t window = 0, popup = 0;
    xcb_colormap_t colormap = 0;
    xcb_visualtype_t *visual = nullptr;
    xkb_context *keyboard_context = nullptr;
    xkb_keymap *keymap = nullptr;
    xkb_state *keyboard_state = nullptr;
    std::map<std::string, xcb_atom_t> atoms;
    std::map<xcb_window_t, std::unique_ptr<Client>> clients;
    std::optional<std::pair<xcb_window_t, std::uint16_t>> focused;
    CandidateView popup_view;
    CandidateLayout popup_layout;
    std::optional<std::pair<xcb_window_t, std::uint16_t>> popup_owner;
    std::uint32_t popup_sequence = 0;
    bool popup_visible = false;
    guint source = 0, idle = 0;
    bool registered = false;
    bool tracing = g_strcmp0(g_getenv("SPINEL_IME_TRACE_XIM"), "1") == 0;
    std::deque<std::pair<unsigned, std::size_t>> trace;
    std::deque<std::pair<unsigned, std::size_t>> transitions;

    void record(unsigned kind, std::size_t value) {
        if (!tracing) return;
        if (kind >= 512) {
            if (transitions.size() == 32) transitions.pop_front();
            transitions.emplace_back(kind, value); return;
        }
        if (trace.size() == 256) trace.pop_front();
        trace.emplace_back(kind, value);
    }

    Impl(const Dictionary &dictionary, Preferences preferences, bool chinese, std::function<void()> changed)
        : dictionary(dictionary), preferences(preferences), default_chinese(chinese), changed(std::move(changed)) {}
    ~Impl() {
        if (tracing) {
            for (const auto &[kind, value] : transitions)
                std::cerr << "XIM " << (kind == 512 ? "state=" : "style=") << value << '\n';
            for (const auto &[kind, bytes] : trace)
                std::cerr << "XIM " << (kind & 256 ? "send=" : "opcode=") << (kind & 255) << " bytes=" << bytes << '\n';
        }
        if (source) g_source_remove(source);
        if (idle) g_source_remove(idle);
        if (connection && !xcb_connection_has_error(connection)) {
            if (registered) directory(false);
            for (const auto &[id, client] : clients) xcb_destroy_window(connection, id);
            if (popup) xcb_destroy_window(connection, popup);
            if (colormap) xcb_free_colormap(connection, colormap);
            if (window) xcb_destroy_window(connection, window);
            xcb_flush(connection);
            // Process exit is not a server-side X11 barrier. Ensure removal
            // of our directory entry has been processed before disconnecting,
            // so another client cannot observe a stale registration on exit.
            auto barrier = owned(xcb_get_input_focus_reply(connection, xcb_get_input_focus(connection), nullptr));
        }
        if (keyboard_state) xkb_state_unref(keyboard_state);
        if (keymap) xkb_keymap_unref(keymap);
        if (keyboard_context) xkb_context_unref(keyboard_context);
        if (connection) xcb_disconnect(connection);
    }
    xcb_atom_t atom(const char *name) { return atoms.at(name); }
    bool directory(bool add) {
        xcb_grab_server(connection);
        auto owner = owned(xcb_get_selection_owner_reply(connection, xcb_get_selection_owner(connection, atom("@server=spinel")), nullptr));
        auto property = owned(xcb_get_property_reply(connection, xcb_get_property(connection, 0, screen->root, atom("XIM_SERVERS"), XCB_ATOM_ATOM, 0, 256), nullptr));
        if (!owner || (owner->owner && owner->owner != window) || !property ||
            (property->type != XCB_ATOM_NONE && (property->format != 32 || property->bytes_after || property->type != XCB_ATOM_ATOM))) {
            xcb_ungrab_server(connection); xcb_flush(connection); return false;
        }
        std::vector<xcb_atom_t> names;
        if (property && property->format == 32 && !property->bytes_after && property->type == XCB_ATOM_ATOM) {
            const auto *values = static_cast<xcb_atom_t *>(xcb_get_property_value(property.get()));
            names.assign(values, values + xcb_get_property_value_length(property.get()) / 4);
        }
        const auto selection = atom("@server=spinel");
        std::erase(names, selection);
        if (add && names.size() >= 256) { xcb_ungrab_server(connection); xcb_flush(connection); return false; }
        if (add) names.push_back(selection);
        xcb_change_property(connection, XCB_PROP_MODE_REPLACE, screen->root, atom("XIM_SERVERS"), XCB_ATOM_ATOM, 32, names.size(), names.data());
        xcb_ungrab_server(connection); xcb_flush(connection); return true;
    }
    bool rebuild_keymap() {
        const auto device = xkb_x11_get_core_keyboard_device_id(connection);
        auto *map = device >= 0 ? xkb_x11_keymap_new_from_device(keyboard_context, connection, device, XKB_KEYMAP_COMPILE_NO_FLAGS) : nullptr;
        auto *state = map ? xkb_state_new(map) : nullptr;
        if (!state) { if (map) xkb_keymap_unref(map); return false; }
        if (keyboard_state) xkb_state_unref(keyboard_state);
        if (keymap) xkb_keymap_unref(keymap);
        keymap = map; keyboard_state = state; return true;
    }
    std::pair<Client *, Context *> current() {
        if (!focused) return {};
        const auto client = clients.find(focused->first);
        if (client == clients.end()) return {};
        const auto context = client->second->contexts.find(focused->second);
        return context == client->second->contexts.end() ? std::pair<Client *, Context *>{} : std::pair{client->second.get(), context->second.get()};
    }
    Writer response(Client &client, std::uint16_t id = 0) {
        Writer output(*client.order); output.u16(1); if (id) output.u16(id); return output;
    }
    void send(Client &client, std::uint8_t opcode, const Writer &body) {
        const auto packet = body.packet(opcode);
        record(256 | opcode, packet.size());
        for (std::size_t at = 0; at < packet.size(); at += 20) {
            xcb_client_message_event_t event{};
            event.response_type = XCB_CLIENT_MESSAGE; event.format = 8; event.window = client.window;
            event.type = atom(at + 20 < packet.size() ? "_XIM_MOREDATA" : "_XIM_PROTOCOL");
            std::memcpy(event.data.data8, packet.data() + at, std::min<std::size_t>(20, packet.size() - at));
            xcb_send_event(connection, 0, client.window, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char *>(&event));
        }
        xcb_flush(connection);
    }
    void sync_reply(Client &client, std::uint16_t id) { auto output = response(client, id); send(client, 62, output); }
    void finish_key(Client &client, std::uint16_t id, Context &context) {
        if (!context.pending_sync || context.starting || context.key_barrier) return;
        // A callback may issue a nested synchronous IC request. Wait until
        // the callback stream has reached the client before releasing its
        // original key wait, so the nested IC reply stays ahead of key ACKs.
        context.key_barrier = true; ++context.waiting_client;
        auto output = response(client, id); send(client, 61, output);
    }
    void error(Client &client, std::uint16_t id, std::uint16_t code) {
        auto output = response(client); output.u16(id); output.u16(client.opened ? (id ? 3 : 1) : 0);
        output.u16(code); output.u16(0); output.u16(0); send(client, 20, output);
    }
    void preedit(Client &client, std::uint16_t id, Context &context) {
        if (!(context.values.style & preedit_callbacks)) return;
        auto text = context.session.preedit();
        const bool composing = !text.empty();
        if (!text.empty() && !context.started) {
            if (!context.starting) { auto output = response(client, id); send(client, 73, output); context.starting = true; ++context.callback_epoch; }
            return;
        }
        if (!context.started) return;
        if (!composing) {
            // PREEDIT_DONE ends and clears the client composition. A redundant
            // empty DRAW after RESET races toolkits that already cleared it.
            auto done = response(client, id); send(client, 78, done);
            context.started = false; context.preedit_length = 0;
            context.preedit_revision = context.session.revision(); ++context.callback_epoch;
            return;
        }
        if (context.preedit_revision == context.session.revision()) return;
        const auto characters = static_cast<std::size_t>(g_utf8_strlen(text.c_str(), text.size()));
        if (characters > context.preedit_limit) text.resize(g_utf8_offset_to_pointer(text.c_str(), context.preedit_limit) - text.c_str());
        auto output = response(client, id);
        const auto caret = g_utf8_strlen(text.data(), std::min(text.size(), context.session.converted().size() + context.session.cursor()));
        const auto length = static_cast<std::size_t>(g_utf8_strlen(text.c_str(), text.size()));
        // Include one feedback value per character. GTK3's XIM context reads
        // this array whenever replacement text is present.
        output.u32(caret); output.u32(0); output.u32(context.preedit_length); output.u32(text.empty() ? 3 : 0);
        const auto encoded = client.utf8 ? text : compound_text(text);
        output.u16(encoded.size()); output.string(encoded); output.align(); output.u16(length * 4); output.u16(0);
        for (std::size_t i = 0; i < length; ++i) output.u32(2); // XIMUnderline
        send(client, 75, output);
        context.preedit_revision = context.session.revision(); ++context.callback_epoch;
        context.preedit_length = g_utf8_strlen(text.c_str(), text.size());
    }
    void commit(Client &client, std::uint16_t id, Context &context, std::string_view text, bool synchronous) {
        while (!text.empty()) {
            auto length = std::min(text.size(), max_text_bytes);
            while (length < text.size() && (static_cast<unsigned char>(text[length]) & 0xc0) == 0x80) --length;
            if (!length) throw ProtocolError("invalid XIM commit boundary");
            const auto encoded = client.utf8 ? std::string(text.substr(0, length)) : compound_text(text.substr(0, length));
            auto output = response(client, id); output.u16(synchronous ? 3 : 2); output.u16(encoded.size()); output.string(encoded); output.align();
            send(client, 63, output); if (synchronous) ++context.waiting_client;
            text.remove_prefix(length);
        }
    }
    void cancel(Client &client, std::uint16_t id, Context &context, bool notify = true) {
        context.session.focus_out(); if (notify) preedit(client, id, context);
        context.down.clear(); context.shift_tap = false; context.last_digit = false;
    }
    void focus(Client &client, std::uint16_t id, Context &context) {
        const auto [previous_client, previous] = current();
        if (previous && previous != &context) { cancel(*previous_client, focused->second, *previous); previous->focused = false; }
        focused = {client.communication, id}; context.focused = true;
        draw_popup(); changed();
    }
    void drop(xcb_window_t communication) {
        if (focused && focused->first == communication) { focused.reset(); hide_popup(); changed(); }
        const auto found = clients.find(communication);
        if (found != clients.end()) { xcb_destroy_window(connection, communication); clients.erase(found); }
    }
    void hide_popup() { if (popup && popup_visible) xcb_unmap_window(connection, popup); popup_visible = false; popup_owner.reset(); xcb_flush(connection); }
    void draw_popup(bool force = false, bool reposition = false);
    void forward(Client &client, Reader &input, std::span<const std::uint8_t> body);
    void packet(Client &client, std::span<const std::uint8_t> bytes);
    void event(xcb_generic_event_t *event);
    bool dispatch();
    bool start(std::string &error);
    Bytes value(const Context &context, std::uint16_t key, Order order) {
        Writer output(order);
        if (key == input_style) output.u32(context.values.style);
        else if (key == client_window) output.u32(context.values.client);
        else if (key == focus_window) output.u32(context.values.focus);
        else if (key == filter_events) output.u32(XCB_EVENT_MASK_KEY_PRESS | XCB_EVENT_MASK_KEY_RELEASE);
        else if (key == preedit_state) output.u32(context.values.enabled ? 1 : 2);
        else if (const auto stored = context.values.stored.find(key); stored != context.values.stored.end()) output.bytes(stored->second);
        else if (key == spot_location) { output.u16(0); output.u16(0); }
        else if (key == 8 || key == 9) { output.u16(0); output.u16(0); output.u16(250); output.u16(80); }
        else if (key == reset_state) output.u32(1);
        else throw ProtocolError("unknown XIM context attribute");
        return std::move(output.data);
    }
    Values values(Values before, std::span<const std::uint8_t> data, Order order, bool nested = false) {
        for (const auto &attribute : attributes(data, order)) {
            Reader input(attribute.value, order);
            if (nested && attribute.id < spot_location) throw ProtocolError("invalid nested XIM attribute");
            if (attribute.id == preedit_attributes || attribute.id == status_attributes) {
                if (nested) throw ProtocolError("nested XIM attribute depth exceeded");
                before = values(std::move(before), attribute.value, order, true); continue;
            }
            if (attribute.id == input_style) {
                const auto style = input.u32(); input.finish();
                if (style != (preedit_callbacks | status_nothing) && style != (preedit_position | status_nothing) && style != (preedit_nothing | status_nothing)) throw ProtocolError("unsupported XIM input style");
                before.style = style;
            } else if (attribute.id == client_window || attribute.id == focus_window) {
                const auto window = input.u32(); input.finish();
                auto attributes = owned(xcb_get_window_attributes_reply(connection, xcb_get_window_attributes(connection, window), nullptr));
                if (!attributes) throw ProtocolError("invalid XIM input window");
                (attribute.id == client_window ? before.client : before.focus) = window;
            } else if (attribute.id == spot_location) {
                before.x = static_cast<std::int16_t>(input.u16()); before.y = static_cast<std::int16_t>(input.u16()); input.finish(); before.spot = true;
            } else if (attribute.id == preedit_state) {
                const auto state = input.u32(); input.finish();
                if (state != 1 && state != 2) throw ProtocolError("invalid XIM preedit state");
                before.enabled = state == 1;
            } else if (attribute.id == 8 || attribute.id == 9) { input.skip(8); input.finish(); }
            else if (attribute.id == 10) { const auto size = input.u16(); if (size > 4096) throw ProtocolError("XIM font description is too long"); input.skip(size); input.finish(); }
            else if (attribute.id >= 11 && attribute.id <= 17) { const auto value = input.u32(); input.finish(); if (attribute.id == reset_state && value != 1 && value != 2) throw ProtocolError("invalid XIM reset state"); }
            else if (attribute.id == 18) input.finish();
            else throw ProtocolError("unknown XIM attribute");
            before.stored[attribute.id] = Bytes(attribute.value.begin(), attribute.value.end());
        }
        return before;
    }
};

bool XimFrontend::Impl::start(std::string &error) {
    int screen_number = 0;
    connection = xcb_connect(nullptr, &screen_number);
    if (!connection || xcb_connection_has_error(connection)) { error = "cannot connect to the X display"; return false; }
    auto screens = xcb_setup_roots_iterator(xcb_get_setup(connection));
    for (int i = 0; i < screen_number && screens.rem; ++i) xcb_screen_next(&screens);
    if (!screens.rem) { error = "X display has no screen"; return false; }
    screen = screens.data;
    for (const auto *name : {"XIM_SERVERS", "@server=spinel", "LOCALES", "TRANSPORT", "TARGETS", "_XIM_XCONNECT", "_XIM_CONNECT", "_XIM_PROTOCOL", "_XIM_MOREDATA"}) {
        auto reply = owned(xcb_intern_atom_reply(connection, xcb_intern_atom(connection, 0, std::strlen(name), name), nullptr));
        if (!reply) { error = "cannot register XIM atoms"; return false; } atoms[name] = reply->atom;
    }
    xcb_grab_server(connection);
    auto owner = owned(xcb_get_selection_owner_reply(connection, xcb_get_selection_owner(connection, atom("@server=spinel")), nullptr));
    if (!owner || owner->owner) { xcb_ungrab_server(connection); xcb_flush(connection); error = "Spinel XIM selection is already owned"; return false; }
    window = xcb_generate_id(connection);
    const std::uint32_t mask = XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_create_window(connection, XCB_COPY_FROM_PARENT, window, screen->root, 0, 0, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, XCB_CW_EVENT_MASK, &mask);
    xcb_set_selection_owner(connection, window, atom("@server=spinel"), XCB_CURRENT_TIME);
    owner = owned(xcb_get_selection_owner_reply(connection, xcb_get_selection_owner(connection, atom("@server=spinel")), nullptr));
    xcb_ungrab_server(connection);
    if (!owner || owner->owner != window) { error = "cannot own Spinel XIM selection"; return false; }
    registered = true;
    if (!directory(true)) { error = "cannot update the XIM server directory"; return false; }
    keyboard_context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!keyboard_context || !xkb_x11_setup_xkb_extension(connection, 1, 0, XKB_X11_SETUP_XKB_EXTENSION_NO_FLAGS, nullptr, nullptr, nullptr, nullptr) || !rebuild_keymap()) {
        error = "cannot initialize the X keyboard map"; return false;
    }
    source = g_unix_fd_add(xcb_get_file_descriptor(connection), static_cast<GIOCondition>(G_IO_IN | G_IO_HUP | G_IO_ERR), +[](gint, GIOCondition condition, void *data) -> gboolean {
        auto &self = *static_cast<Impl *>(data);
        if ((condition & (G_IO_HUP | G_IO_ERR)) || xcb_connection_has_error(self.connection)) {
            self.source = 0; self.focused.reset(); self.registered = false; self.changed(); return G_SOURCE_REMOVE;
        }
        self.dispatch(); return G_SOURCE_CONTINUE;
    }, this);
    dispatch(); return true;
}

void XimFrontend::Impl::packet(Client &client, std::span<const std::uint8_t> bytes) {
    if (bytes[1]) throw ProtocolError("unsupported XIM minor opcode");
    const auto opcode = bytes[0];
    record(opcode, bytes.size());
    Reader input(bytes.subspan(4), *client.order);
    if (opcode == 1) {
        if (client.connected) throw ProtocolError("duplicate XIM connection");
        const auto order = input.u8(); input.skip(1); const auto major = input.u16(), minor = input.u16(), auth = input.u16();
        if ((order != 'l' && order != 'B') || major > 1 || minor || auth) throw ProtocolError("unsupported XIM connection setup");
        input.finish(); Writer output(*client.order); output.u16(major); output.u16(0); send(client, 2, output); client.connected = true; return;
    }
    if (!client.connected) throw ProtocolError("XIM connection is not established");
    if (opcode == 20) {
        input.u16(); input.u16(); const auto flags = input.u16(), code = input.u16();
        if (g_strcmp0(g_getenv("SPINEL_IME_TRACE_XIM"), "1") == 0) std::cerr << "XIM client-error flags=" << flags << " code=" << code << '\n';
        return;
    }
    if (opcode == 3) { Writer output(*client.order); send(client, 4, output); client.connected = false; return; }
    if (opcode == 30) {
        if (client.opened) throw ProtocolError("XIM is already open");
        const auto locale = input.string(input.u8()); input.align(); input.finish();
        if (locale.empty() || locale.find('\0') != locale.npos) throw ProtocolError("invalid XIM locale");
        Writer im(*client.order), ic(*client.order);
        descriptor(im, 1, 10, "queryInputStyle");
        for (const auto &[id, type, name] : std::vector<std::tuple<std::uint16_t, std::uint16_t, const char *>>{
            {1,3,"inputStyle"},{2,5,"clientWindow"},{3,5,"focusWindow"},{4,3,"filterEvents"},{5,0x7fff,"preeditAttributes"},
            {6,0x7fff,"statusAttributes"},{7,12,"spotLocation"},{8,11,"area"},{9,11,"areaNeeded"},{10,13,"fontSet"},
            {11,3,"foreground"},{12,3,"background"},{13,3,"lineSpace"},{14,3,"cursor"},{15,3,"colorMap"},
            {16,3,"preeditState"},{17,3,"resetState"},{18,0,"separatorofNestedList"}}) descriptor(ic, id, type, name);
        auto output = response(client); output.u16(im.data.size()); output.bytes(im.data); output.u16(ic.data.size()); output.u16(0); output.bytes(ic.data);
        send(client, 31, output); client.opened = true;
        auto mask = response(client); mask.u16(0); mask.u32(XCB_EVENT_MASK_KEY_PRESS | XCB_EVENT_MASK_KEY_RELEASE); mask.u32(XCB_EVENT_MASK_KEY_PRESS | XCB_EVENT_MASK_KEY_RELEASE);
        send(client, 37, mask); return;
    }
    if (!client.opened || input.u16() != 1) throw ProtocolError("invalid XIM method identifier");
    if (opcode == 32) { auto output = response(client); output.u16(0); send(client, 33, output); if (focused && focused->first == client.communication) { focused.reset(); hide_popup(); changed(); } client.contexts.clear(); client.opened = false; return; }
    if (opcode == 38) {
        Reader names(input.bytes(input.u16()), *client.order);
        int selected = -1, index = 0; bool utf8 = false;
        while (names.remaining()) { const auto name = names.string(names.u8()); if (name == "UTF8_STRING" || (selected < 0 && name == "COMPOUND_TEXT")) { selected = index; utf8 = name == "UTF8_STRING"; } ++index; }
        input.align(); const auto size = input.u16(); input.skip(2); input.skip(size); input.align(); input.finish();
        auto output = response(client); output.u16(0); output.u16(static_cast<std::uint16_t>(selected)); output.u16(0); send(client, 39, output);
        client.utf8 = utf8; client.conversion = selected >= 0; return;
    }
    if (opcode == 40) { auto output = response(client); output.u16(0); send(client, 41, output); return; }
    if (opcode == 44) {
        Reader requested(input.bytes(input.u16()), *client.order); Writer values(*client.order);
        while (requested.remaining()) {
            if (requested.u16() != 1) throw ProtocolError("unknown XIM method attribute");
            Writer styles(*client.order); styles.u16(3); styles.u16(0);
            for (const auto style : {preedit_callbacks, preedit_position, preedit_nothing}) styles.u32(style | status_nothing);
            attribute(values, 1, styles.data);
        }
        auto output = response(client); output.u16(values.data.size()); output.bytes(values.data); send(client, 45, output); return;
    }
    if (opcode == 50) {
        std::size_t count = 0; for (const auto &[id, entry] : clients) count += entry->contexts.size();
        if (count >= 256) { error(client, 0, 1); return; }
        auto context = std::make_unique<Context>(dictionary, preferences, default_chinese);
        context->values = values({}, input.bytes(input.u16()), *client.order);
        if (!context->values.client) throw ProtocolError("XIM client window is required");
        if (!context->values.focus) context->values.focus = context->values.client;
        record(513, context->values.style);
        while (!client.next_id || client.contexts.contains(client.next_id)) ++client.next_id;
        const auto id = client.next_id++; client.contexts.emplace(id, std::move(context));
        auto output = response(client, id); send(client, 51, output); return;
    }
    const auto id = input.u16();
    const auto found = client.contexts.find(id);
    if (found == client.contexts.end()) throw ProtocolError("unknown XIM context");
    auto &context = *found->second;
    client.error_context = id;
    if (opcode == 52) {
        cancel(client, id, context);
        if (focused == std::pair{client.communication,id}) { focused.reset(); hide_popup(); changed(); }
        auto output = response(client, id); send(client, 53, output); client.contexts.erase(id); return;
    }
    if (opcode == 54) {
        const auto size = input.u16(); input.skip(2);
        auto next = values(context.values, input.bytes(size), *client.order);
        const bool disabled = context.values.enabled && !next.enabled;
        if (disabled) cancel(client, id, context, false);
        context.values = std::move(next);
        auto output = response(client, id); send(client, 55, output);
        if (disabled) preedit(client, id, context);
        draw_popup(false, true); return;
    }
    if (opcode == 56) {
        Reader requested(input.bytes(input.u16()), *client.order); Writer values(*client.order);
        while (requested.remaining()) {
            const auto key = requested.u16();
            if (key == preedit_attributes || key == status_attributes) {
                Writer nested(*client.order); bool terminated = false;
                while (requested.remaining()) {
                    const auto child = requested.u16();
                    if (child == 18) { terminated = true; break; }
                    if (child < spot_location) throw ProtocolError("invalid XIM nested query");
                    attribute(nested, child, value(context, child, *client.order));
                }
                if (!terminated) throw ProtocolError("unterminated XIM nested query");
                attribute(values, key, nested.data);
            } else attribute(values, key, value(context, key, *client.order));
        }
        auto output = response(client, id); output.u16(values.data.size()); output.u16(0); output.bytes(values.data); send(client, 57, output); return;
    }
    if (opcode == 58) { focus(client, id, context); return; }
    if (opcode == 59) { cancel(client, id, context); context.focused = false; if (focused == std::pair{client.communication,id}) { focused.reset(); hide_popup(); changed(); } return; }
    if (opcode == 60) {
        if (context.starting || context.waiting_client) { if (client.pending.size() >= 64) throw ProtocolError("XIM synchronization queue is full"); client.pending.emplace_back(bytes.begin(), bytes.end()); return; }
        forward(client, input, bytes.subspan(4)); return;
    }
    if (opcode == 61) { sync_reply(client, id); return; }
    if (opcode == 62) {
        if (!context.waiting_client) throw ProtocolError("unexpected XIM acknowledgment");
        --context.waiting_client;
        if (!context.waiting_client && context.key_barrier) {
            context.key_barrier = false; context.pending_sync = false; sync_reply(client, id);
        }
    }
    else if (opcode == 74) {
        if (!context.starting) throw ProtocolError("unexpected XIM preedit acknowledgment");
        const auto maximum = static_cast<std::int32_t>(input.u32());
        if (maximum < -1) throw ProtocolError("invalid XIM preedit capacity");
        context.preedit_limit = maximum < 0 ? max_text_bytes : std::min<std::size_t>(maximum, max_text_bytes);
        context.starting = false; context.started = true; preedit(client, id, context);
        finish_key(client, id, context);
    } else if (opcode == 64) {
        const auto raw = context.session.raw_input(); cancel(client, id, context, false);
        const auto encoded = client.utf8 ? raw : compound_text(raw);
        auto output = response(client, id); output.u16(encoded.size()); output.string(encoded); output.align(); send(client, 65, output);
        // libX11 defers callbacks during its synchronous reset. Send the reply
        // first so the final draw/done is dispatched rather than stranded in
        // the client's per-IC pending callback queue when that IC is destroyed.
        preedit(client, id, context); draw_popup(); return;
    } else throw ProtocolError("unsupported XIM opcode");
    auto pending = std::move(client.pending); client.pending.clear();
    for (const auto &packet : pending) this->packet(client, packet);
}

void XimFrontend::Impl::event(xcb_generic_event_t *generic) {
    const auto type = generic->response_type & 0x7f;
    if (type == XCB_SELECTION_REQUEST) {
        const auto &request = *reinterpret_cast<xcb_selection_request_event_t *>(generic);
        xcb_selection_notify_event_t response{}; response.response_type = XCB_SELECTION_NOTIFY;
        response.time = request.time; response.requestor = request.requestor; response.selection = request.selection; response.target = request.target;
        response.property = request.property ? request.property : request.target;
        if (request.selection != atom("@server=spinel")) response.property = XCB_ATOM_NONE;
        else if (request.target == atom("LOCALES") || request.target == atom("TRANSPORT")) {
            const std::string value = request.target == atom("TRANSPORT") ? "@transport=X/" : "@locale=C,C.UTF-8,C.utf8,en_US.UTF-8,en_US.utf8,zh_CN.UTF-8,zh_CN.utf8,zh_TW.UTF-8";
            xcb_change_property(connection, XCB_PROP_MODE_REPLACE, request.requestor, response.property, request.target, 8, value.size(), value.data());
        } else if (request.target == atom("TARGETS")) {
            const std::array values{atom("LOCALES"), atom("TRANSPORT"), atom("TARGETS")};
            xcb_change_property(connection, XCB_PROP_MODE_REPLACE, request.requestor, response.property, XCB_ATOM_ATOM, 32, values.size(), values.data());
        } else response.property = XCB_ATOM_NONE;
        xcb_send_event(connection, 0, request.requestor, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char *>(&response)); return;
    }
    if (type == XCB_DESTROY_NOTIFY) {
        const auto destroyed = reinterpret_cast<xcb_destroy_notify_event_t *>(generic)->window;
        for (auto iterator = clients.begin(); iterator != clients.end();) {
            if (iterator->second->window == destroyed) { const auto id = iterator->first; ++iterator; drop(id); } else ++iterator;
        }
        return;
    }
    if (type == XCB_MAPPING_NOTIFY) { rebuild_keymap(); return; }
    if (type == XCB_SELECTION_CLEAR && reinterpret_cast<xcb_selection_clear_event_t *>(generic)->selection == atom("@server=spinel")) {
        registered = false; focused.reset(); hide_popup(); changed(); return;
    }
    if (type == XCB_EXPOSE && reinterpret_cast<xcb_expose_event_t *>(generic)->window == popup) { draw_popup(true); return; }
    if (type == XCB_BUTTON_PRESS && reinterpret_cast<xcb_button_press_event_t *>(generic)->event == popup) {
        const auto [client, context] = current(); const auto &event = *reinterpret_cast<xcb_button_press_event_t *>(generic);
        if (!context || context->waiting_client || context->starting || popup_owner != focused ||
            static_cast<std::int16_t>(event.sequence - popup_sequence) < 0 || popup_view.revision != context->session.revision() || event.detail != 1) return;
        const auto hit = popup_layout.hit(event.event_x, event.event_y, popup_view);
        KeyResult result;
        if (hit == -2) result = context->session.handle(Key::PreviousPage);
        else if (hit == -3) result = context->session.handle(Key::NextPage);
        else if (hit >= 0 && hit < 9) result = context->session.handle(Key::Digit, '1' + hit);
        preedit(*client, focused->second, *context); commit(*client, focused->second, *context, result.committed, true); draw_popup(); return;
    }
    if (type != XCB_CLIENT_MESSAGE || !registered) return;
    const auto &event = *reinterpret_cast<xcb_client_message_event_t *>(generic);
    if ((event.type == atom("_XIM_XCONNECT") || event.type == atom("_XIM_CONNECT")) && event.window == window && event.format == 32) {
        if (clients.size() >= 64 || !event.data.data32[0]) return;
        auto attributes = owned(xcb_get_window_attributes_reply(connection, xcb_get_window_attributes(connection, event.data.data32[0]), nullptr));
        if (!attributes) return;
        auto client = std::make_unique<Client>(); client->window = event.data.data32[0]; client->communication = xcb_generate_id(connection);
        const auto mask = XCB_EVENT_MASK_STRUCTURE_NOTIFY;
        xcb_change_window_attributes(connection, client->window, XCB_CW_EVENT_MASK, &mask);
        xcb_create_window(connection, XCB_COPY_FROM_PARENT, client->communication, screen->root, 0, 0, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, 0, nullptr);
        xcb_client_message_event_t reply{}; reply.response_type = XCB_CLIENT_MESSAGE; reply.format = 32; reply.window = client->window; reply.type = event.type;
        reply.data.data32[0] = client->communication; reply.data.data32[1] = 0; reply.data.data32[2] = 1; reply.data.data32[3] = 20;
        xcb_send_event(connection, 0, client->window, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char *>(&reply));
        clients.emplace(client->communication, std::move(client)); return;
    }
    const auto found = clients.find(event.window);
    if (found == clients.end() || (event.type != atom("_XIM_PROTOCOL") && event.type != atom("_XIM_MOREDATA"))) return;
    auto &client = *found->second;
    client.error_context = 0;
    try {
        if (event.format == 8) {
            if (client.buffer.size() + 20 > max_packet_bytes + 19) throw ProtocolError("XIM carrier exceeds bound");
            client.buffer.insert(client.buffer.end(), std::begin(event.data.data8), std::end(event.data.data8));
            if (event.type == atom("_XIM_MOREDATA")) return;
        } else if (event.format == 32 && event.type == atom("_XIM_PROTOCOL")) {
            if (!client.buffer.empty()) throw ProtocolError("mixed XIM carrier fragments");
            const auto count = event.data.data32[0], property = event.data.data32[1];
            if (!count || count % 4 || count > max_packet_bytes || client.property_offsets.size() >= 16) throw ProtocolError("invalid XIM property size");
            auto &offset = client.property_offsets[property];
            auto data = owned(xcb_get_property_reply(connection, xcb_get_property(connection, 1, client.communication, property, XCB_GET_PROPERTY_TYPE_ANY, offset / 4, count / 4), nullptr));
            if (!data || data->format != 8 || xcb_get_property_value_length(data.get()) != static_cast<int>(count) || data->bytes_after > 4 * 1024 * 1024) throw ProtocolError("invalid XIM property transport");
            const auto *bytes = static_cast<const std::uint8_t *>(xcb_get_property_value(data.get())); client.buffer.insert(client.buffer.end(), bytes, bytes + count);
            if (data->bytes_after) offset += count; else client.property_offsets.erase(property);
        } else throw ProtocolError("invalid XIM carrier format");
        if (!client.order) {
            if (client.buffer.size() < 5 || client.buffer[0] != 1 || (client.buffer[4] != 'l' && client.buffer[4] != 'B')) throw ProtocolError("XIM connect must be first");
            client.order = client.buffer[4] == 'l' ? Order::Little : Order::Big;
        }
        const auto length = packet_size(client.buffer, *client.order);
        if (length > client.buffer.size()) throw ProtocolError("truncated XIM packet");
        if (std::any_of(client.buffer.begin() + length, client.buffer.end(), [](auto byte) { return byte != 0; })) throw ProtocolError("unexpected XIM carrier suffix");
        auto payload = std::move(client.buffer); client.buffer.clear(); packet(client, std::span(payload).first(length));
    } catch (const ProtocolError &failure) {
        if (g_strcmp0(g_getenv("SPINEL_IME_TRACE_XIM"), "1") == 0) std::cerr << "XIM rejected: " << failure.what() << '\n';
        if (client.order) error(client, client.error_context, 13);
        client.buffer.clear();
    }
}

bool XimFrontend::Impl::dispatch() {
    const auto deadline = g_get_monotonic_time() + 4000;
    int count = 0;
    for (; count < 64; ++count) {
        auto next = owned(xcb_poll_for_event(connection));
        if (!next) break;
        try { event(next.get()); } catch (const std::exception &) { /* Invalid clients cannot unwind through GLib. */ }
        if (g_get_monotonic_time() >= deadline) { ++count; break; }
    }
    xcb_flush(connection);
    if (count && !idle) idle = g_idle_add(+[](void *data) -> gboolean {
        auto &self = *static_cast<Impl *>(data); self.idle = 0; self.dispatch(); return G_SOURCE_REMOVE;
    }, this);
    return count != 0;
}

void XimFrontend::Impl::forward(Client &client, Reader &input, std::span<const std::uint8_t> body) {
    Reader identity(body, *client.order); identity.u16(); const auto id = identity.u16();
    auto &context = *client.contexts.at(id);
    const auto flags = input.u16(), sequence = input.u16();
    const auto wire = input.bytes(32); input.finish();
    Reader event(wire, *client.order);
    const auto type = event.u8() & 0x7f; const auto code = event.u8(); event.u16(); const auto time = event.u32();
    event.u32(); const auto target = event.u32(); event.skip(12); const auto state = event.u16(); event.skip(2);
    if (type != XCB_KEY_PRESS && type != XCB_KEY_RELEASE) throw ProtocolError("invalid XIM key event type");
    if (code < xkb_keymap_min_keycode(keymap) || code > xkb_keymap_max_keycode(keymap)) throw ProtocolError("XIM keycode is outside the keyboard map");
    // XIM routes by the focused IC, not the event's window. GTK3 filters a
    // toplevel XKeyEvent through an IC attached to the entry's child window.
    const bool active = client.conversion && context.focused && focused == std::pair{client.communication,id} && context.values.enabled;
    const std::uint32_t debug_flags = context.focused | ((focused == std::pair{client.communication,id}) << 1) |
        ((target == context.values.focus) << 2) | (context.values.enabled << 3) | (client.conversion << 4) | (context.session.chinese() << 5) | ((state & 255) << 8);
    if (debug_flags != context.debug_flags) record(512, debug_flags);
    context.debug_flags = debug_flags;
    xkb_state_update_mask(keyboard_state, state & 255, 0, 0, 0, 0, (state >> 13) & 3);
    const auto symbol = xkb_state_key_get_one_sym(keyboard_state, code);
    const bool shift = symbol == XKB_KEY_Shift_L || symbol == XKB_KEY_Shift_R;
    bool consumed = false;
    KeyResult result;
    if (type == XCB_KEY_RELEASE) {
        const auto down = context.down.find(code); consumed = down != context.down.end() && down->second;
        context.down.erase(code);
        if (active && shift && context.shift_tap && preferences.shift_switch && time - context.shift_time < 400) result = context.session.set_chinese(!context.session.chinese());
        if (shift) context.shift_tap = false;
    } else {
        if (shift) { context.shift_tap = context.down.empty() && !(state & (XCB_MOD_MASK_CONTROL | XCB_MOD_MASK_1 | XCB_MOD_MASK_4)); context.shift_time = time; }
        else context.shift_tap = false;
        const auto character = xkb_keysym_to_utf32(symbol);
        if (active && (state & XCB_MOD_MASK_CONTROL) && !(state & (XCB_MOD_MASK_1 | XCB_MOD_MASK_4)) && symbol == XKB_KEY_space) {
            result = context.session.set_chinese(!context.session.chinese()); consumed = true;
        } else if (active && (state & (XCB_MOD_MASK_CONTROL | XCB_MOD_MASK_1 | XCB_MOD_MASK_4 | XCB_MOD_MASK_LOCK))) {
            if (context.session.composing()) result = context.session.handle(Key::Enter);
        } else if (active && context.session.chinese() && !shift) {
            Key key = Key::Other;
            if ((character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') || (character == '\'' && context.session.composing())) key = Key::Character;
            else if (character >= '0' && character <= '9') key = Key::Digit;
            else switch (symbol) {
                case XKB_KEY_BackSpace: key = Key::Backspace; break;
                case XKB_KEY_Delete: key = Key::Delete; break;
                case XKB_KEY_Left: key = Key::Left; break;
                case XKB_KEY_Right: key = Key::Right; break;
                case XKB_KEY_Home: key = Key::Home; break;
                case XKB_KEY_End: key = Key::End; break;
                case XKB_KEY_Up: key = Key::PreviousCandidate; break;
                case XKB_KEY_Down: key = Key::NextCandidate; break;
                case XKB_KEY_Page_Up: key = Key::PreviousPage; break;
                case XKB_KEY_Page_Down: key = Key::NextPage; break;
                case XKB_KEY_space: key = Key::Space; break;
                case XKB_KEY_Return: case XKB_KEY_KP_Enter: key = Key::Enter; break;
                case XKB_KEY_Escape: key = Key::Escape; break;
                default: break;
            }
            result = context.session.handle(key, static_cast<char>(character)); consumed = result.consumed;
            if (!consumed && character >= 0x20 && character != 0x7f) {
                std::string punctuation;
                switch (character) {
                    case ',': punctuation = "，"; break;
                    case '.': punctuation = context.last_digit && !context.session.composing() ? "." : "。"; break;
                    case '?': punctuation = "？"; break; case '!': punctuation = "！"; break;
                    case ':': punctuation = "："; break; case ';': punctuation = "；"; break;
                    case '(': punctuation = "（"; break; case ')': punctuation = "）"; break;
                    case '[': punctuation = "【"; break; case ']': punctuation = "】"; break;
                    case '<': punctuation = "《"; break; case '>': punctuation = "》"; break;
                    case '"': context.double_quote = !context.double_quote; punctuation = context.double_quote ? "“" : "”"; break;
                    case '\'': context.single_quote = !context.single_quote; punctuation = context.single_quote ? "‘" : "’"; break;
                    default: { char text[8]{}; if (xkb_keysym_to_utf8(symbol, text, sizeof(text)) > 0) punctuation = text; break; }
                }
                if (!punctuation.empty()) {
                    const bool had_input = context.session.composing(), selected_prefix = !context.session.converted().empty();
                    auto converted = context.session.finalize();
                    if (had_input && !selected_prefix && converted.learning_query.empty() && character < 128) punctuation.assign(1, static_cast<char>(character));
                    result.committed = converted.committed + punctuation; consumed = true;
                }
            } else if (!consumed && context.session.composing()) result = context.session.handle(Key::Enter);
        }
        context.down[code] = consumed;
        if (!result.committed.empty()) context.last_digit = result.committed.back() >= '0' && result.committed.back() <= '9';
        else if (!consumed && character >= 0x20) context.last_digit = character >= '0' && character <= '9';
        else if (symbol == XKB_KEY_BackSpace || symbol == XKB_KEY_Delete) context.last_digit = false;
    }
    const auto callback_epoch = context.callback_epoch;
    context.pending_sync = flags & 1;
    preedit(client, id, context);
    commit(client, id, context, result.committed, !(flags & 1));
    if (!consumed) {
        auto output = response(client, id); output.u16(flags & 1 ? flags & ~1u : flags | 1u); output.u16(sequence); output.bytes(wire);
        if (!(flags & 1)) ++context.waiting_client;
        send(client, 60, output);
    }
    if (context.pending_sync && !context.starting && callback_epoch == context.callback_epoch) {
        context.pending_sync = false; sync_reply(client, id);
    } else finish_key(client, id, context);
    draw_popup(); changed();
}

void XimFrontend::Impl::draw_popup(bool force, bool reposition) {
    const auto [client, context] = current();
    if (!context || !context->values.enabled || !context->session.composing()) { hide_popup(); return; }
    const bool unchanged = popup_visible && popup_owner == focused && popup_view.revision == context->session.revision();
    if (!force && !reposition && unchanged) return;
    if (!popup) {
        auto depths = xcb_screen_allowed_depths_iterator(screen);
        std::uint8_t depth = 0;
        for (; depths.rem; xcb_depth_next(&depths)) {
            if (depths.data->depth != 32 && visual) continue;
            auto visuals = xcb_depth_visuals_iterator(depths.data);
            for (; visuals.rem; xcb_visualtype_next(&visuals)) if (visuals.data->visual_id == screen->root_visual || depths.data->depth == 32) { visual = visuals.data; depth = depths.data->depth; break; }
            if (depth == 32) break;
        }
        if (!visual) return;
        colormap = xcb_generate_id(connection); xcb_create_colormap(connection, XCB_COLORMAP_ALLOC_NONE, colormap, screen->root, visual->visual_id);
        popup = xcb_generate_id(connection);
        const std::array<std::uint32_t, 5> values{0, 0, 1, XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_BUTTON_PRESS, colormap};
        xcb_create_window(connection, depth, popup, screen->root, 0, 0, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, visual->visual_id,
            XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK | XCB_CW_COLORMAP, values.data());
        constexpr char name[] = "Spinel Input Method";
        xcb_change_property(connection, XCB_PROP_MODE_REPLACE, popup, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8, sizeof(name) - 1, name);
    }
    CandidateView view; view.preedit = context->session.preedit(); view.cursor = context->session.converted().size() + context->session.cursor();
    view.selected = context->session.selected() - context->session.page() * preferences.page_size; view.revision = context->session.revision();
    for (const auto &candidate : context->session.candidate_page()) view.words.push_back(candidate.text);
    view.previous = context->session.page() > 0;
    view.next = (context->session.page() + 1) * preferences.page_size < context->session.candidates().size();
    CandidateStyle style; style.light = preferences.light; style.max_width = std::min<int>(1100, screen->width_in_pixels - style.shadow * 2);
    const auto layout = unchanged ? popup_layout : layout_candidates(view, style);
    const int x = context->values.spot ? context->values.x : 8, y = context->values.spot ? context->values.y + 4 : 48;
    auto position = owned(xcb_translate_coordinates_reply(connection, xcb_translate_coordinates(connection, context->values.focus, screen->root, x, y), nullptr));
    if (!position) { hide_popup(); return; }
    const std::array<std::uint32_t, 5> geometry{static_cast<std::uint32_t>(std::clamp<int>(position->dst_x - style.shadow, 0, std::max(0, screen->width_in_pixels - layout.width))),
        static_cast<std::uint32_t>(std::clamp<int>(position->dst_y, 0, std::max(0, screen->height_in_pixels - layout.height))),
        static_cast<std::uint32_t>(layout.width), static_cast<std::uint32_t>(layout.height), XCB_STACK_MODE_ABOVE};
    xcb_configure_window(connection, popup, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT | XCB_CONFIG_WINDOW_STACK_MODE, geometry.data());
    if (force || !unchanged) {
        auto *surface = cairo_xcb_surface_create(connection, popup, visual, layout.width, layout.height);
        auto *drawing = cairo_create(surface); render_candidates(drawing, view, style, layout);
        cairo_destroy(drawing); cairo_surface_destroy(surface);
    }
    const auto sequence = xcb_map_window(connection, popup).sequence;
    if (!popup_visible || popup_owner != focused || popup_view.revision != view.revision) popup_sequence = sequence;
    xcb_flush(connection); popup_visible = true; popup_owner = focused;
    popup_view = std::move(view); popup_layout = layout;
}

XimFrontend::XimFrontend(const Dictionary &dictionary, Preferences preferences, bool chinese, std::function<void()> changed)
    : impl_(std::make_unique<Impl>(dictionary, preferences, chinese, std::move(changed))) {}
XimFrontend::~XimFrontend() = default;
bool XimFrontend::start(std::string &error) { return impl_->start(error); }
bool XimFrontend::active() const { const auto [client, context] = impl_->current(); return context && context->focused; }
bool XimFrontend::chinese() const { const auto [client, context] = impl_->current(); return context ? context->session.chinese() : impl_->default_chinese; }
void XimFrontend::set_chinese(bool enabled) {
    impl_->default_chinese = enabled;
    for (const auto &[window, client] : impl_->clients) for (const auto &[id, context] : client->contexts) {
        const auto result = context->session.set_chinese(enabled); impl_->preedit(*client, id, *context);
        impl_->commit(*client, id, *context, result.committed, true);
    }
    impl_->draw_popup(); impl_->changed();
}
void XimFrontend::set_preferences(Preferences preferences) {
    impl_->preferences = preferences;
    for (const auto &[window, client] : impl_->clients) for (const auto &[id, context] : client->contexts) context->session.set_page_size(preferences.page_size);
    impl_->draw_popup();
}

}  // namespace spinel::ime
