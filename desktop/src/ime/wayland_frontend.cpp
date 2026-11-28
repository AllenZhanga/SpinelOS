#include "wayland_frontend.hpp"
#include "session.hpp"
#include "user_dictionary.hpp"

#include "input-method-unstable-v2-client-protocol.h"
#include "text-input-unstable-v3-client-protocol.h"
#include "virtual-keyboard-unstable-v1-client-protocol.h"

#include <glib-unix.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <iostream>
#include <memory>
#include <set>
#include <sys/mman.h>
#include <unordered_map>
#include <unistd.h>

namespace spinel::ime {
namespace {

struct Frontend;

struct Seat {
    struct KeymapFile {
        int fd = -1;
        ~KeymapFile() { if (fd >= 0) close(fd); }
    };
    struct Packet {
        enum class Kind { Keymap, Modifiers, Key, Commit } kind;
        std::uint32_t a = 0, b = 0, c = 0, d = 0;
        std::shared_ptr<KeymapFile> file{};
        KeyResult result{};
    };
    struct Frame {
        std::string text, preedit;
        std::int32_t cursor = 0;
        std::uint32_t serial = 0;
        std::vector<KeyResult> records;
    };
    Frontend &owner;
    wl_seat *seat = nullptr;
    zwp_input_method_v2 *method = nullptr;
    zwp_virtual_keyboard_v1 *keyboard = nullptr;
    zwp_input_method_keyboard_grab_v2 *grab = nullptr;
    xkb_keymap *keymap = nullptr;
    xkb_state *state = nullptr;
    Decoder decoder;
    Session session;
    std::unordered_map<std::uint32_t, bool> down;
    std::set<std::uint32_t> emulated_down;
    std::deque<Packet> outgoing;
    std::unique_ptr<Frame> frame;
    wl_callback *ack = nullptr;
    guint flush_source = 0;
    bool dirty = false, virtual_ready = false;
    std::array<std::uint32_t, 4> last_modifiers{};
    bool modifiers_known = false;
    std::uint32_t registry_id = 0, serial = 0, hints = 0, purpose = 0;
    std::uint32_t pending_hints = 0, pending_purpose = 0;
    bool active = false, pending_active = false, pending_reset = false, pending_external = false;
    bool shift_tap = false, single_quote = false, double_quote = false;
    std::uint32_t shift_time = 0, repeat_key = 0;
    int repeat_rate = 25, repeat_delay = 600;
    guint repeat_source = 0;

    Seat(Frontend &parent, wl_seat *seat, std::uint32_t id);
    ~Seat();
    void initialize();
    void done();
    void release_grab();
    void stop_repeat();
    void start_repeat(std::uint32_t code);
    void set_keymap(std::uint32_t format, int fd, std::uint32_t size);
    void key(std::uint32_t time, std::uint32_t code, std::uint32_t pressed);
    bool process_symbol(std::uint32_t code);
    void publish(const KeyResult &result);
    void enqueue(Packet packet);
    void schedule_flush();
    void flush_packets();
    void forward_key(std::uint32_t time, std::uint32_t code, std::uint32_t pressed);
    bool bypass() const;
    bool private_input() const;
    std::string punctuation(std::uint32_t character);
};

struct Frontend {
    const WaylandOptions &options;
    UserDictionary *personal;
    const Dictionary &dictionary;
    wl_display *display = nullptr;
    wl_registry *registry = nullptr;
    zwp_input_method_manager_v2 *manager = nullptr;
    zwp_virtual_keyboard_manager_v1 *virtual_manager = nullptr;
    xkb_context *context = nullptr;
    GMainLoop *loop = nullptr;
    std::vector<std::unique_ptr<Seat>> seats;
    std::deque<std::pair<std::string, std::string>> learning;
    guint input_source = 0, output_source = 0, learning_source = 0;
    std::vector<guint> sources;
    bool running = false;
    int exit_code = 0;
    std::size_t consumed = 0, forwarded = 0, commits = 0, retries = 0;

    Frontend(const Dictionary &dictionary, UserDictionary *user, const WaylandOptions &settings)
        : options(settings), personal(user), dictionary(dictionary) {}
    ~Frontend() {
        if (loop) {
            for (const auto id : sources) remove_source(id);
            remove_source(input_source);
            remove_source(output_source);
            remove_source(learning_source);
        }
        seats.clear();
        if (manager) zwp_input_method_manager_v2_destroy(manager);
        if (virtual_manager) zwp_virtual_keyboard_manager_v1_destroy(virtual_manager);
        if (registry) wl_registry_destroy(registry);
        if (display) { wl_display_flush(display); wl_display_disconnect(display); }
        if (context) xkb_context_unref(context);
        if (loop) g_main_loop_unref(loop);
    }
    static void remove_source(guint id) {
        if (id && g_main_context_find_source_by_id(nullptr, id)) g_source_remove(id);
    }
    void stop(int code, const char *message) {
        exit_code = code;
        if (message) std::cerr << message << '\n';
        if (loop) g_main_loop_quit(loop);
    }
    void flush() {
        if (!display) return;
        if (wl_display_flush(display) >= 0) return;
        if (errno != EAGAIN) { stop(1, "Wayland connection closed"); return; }
        if (!output_source) output_source = g_unix_fd_add(wl_display_get_fd(display), G_IO_OUT, +[](gint, GIOCondition, gpointer data) -> gboolean {
            auto &self = *static_cast<Frontend *>(data);
            if (wl_display_flush(self.display) < 0 && errno == EAGAIN) return G_SOURCE_CONTINUE;
            self.output_source = 0;
            if (wl_display_get_error(self.display)) self.stop(1, "Wayland write failed");
            return G_SOURCE_REMOVE;
        }, this);
    }
    void learn(const KeyResult &result) {
        if (!personal || !options.learning || result.learning_query.empty() || result.committed.empty()) return;
        if (learning.size() >= 256) { std::cerr << "Learning queue is full\n"; return; }
        learning.emplace_back(result.learning_query, result.learning_text.empty() ? result.committed : result.learning_text);
        if (learning_source) return;
        learning_source = g_idle_add(+[](gpointer data) -> gboolean {
            auto &self = *static_cast<Frontend *>(data);
            auto entry = std::move(self.learning.front());
            self.learning.pop_front();
            std::string error;
            if (!self.personal->record(entry.first, entry.second, error)) std::cerr << "Cannot save learning: " << error << '\n';
            if (!self.learning.empty()) return G_SOURCE_CONTINUE;
            self.learning_source = 0;
            return G_SOURCE_REMOVE;
        }, this);
    }
    int run();
};

Seat::Seat(Frontend &parent, wl_seat *surface_seat, std::uint32_t id)
    : owner(parent), seat(surface_seat), decoder(parent.dictionary, parent.personal), session(decoder, parent.options.page_size), registry_id(id) {
    static const wl_seat_listener listener = {
        .capabilities = +[](void *, wl_seat *, std::uint32_t) {},
        .name = +[](void *, wl_seat *, const char *) {}
    };
    wl_seat_add_listener(seat, &listener, this);
    session.set_chinese(parent.options.chinese);
}

Seat::~Seat() {
    release_grab();
    if (state) xkb_state_unref(state);
    if (keymap) xkb_keymap_unref(keymap);
    if (keyboard) zwp_virtual_keyboard_v1_destroy(keyboard);
    if (method) zwp_input_method_v2_destroy(method);
    if (seat) wl_seat_release(seat);
}

bool Seat::private_input() const {
    return purpose == ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PASSWORD || purpose == ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PIN ||
           (hints & (ZWP_TEXT_INPUT_V3_CONTENT_HINT_HIDDEN_TEXT | ZWP_TEXT_INPUT_V3_CONTENT_HINT_SENSITIVE_DATA));
}

bool Seat::bypass() const {
    return purpose == ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PASSWORD || purpose == ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PIN ||
           purpose == ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NUMBER || purpose == ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_DIGITS ||
           purpose == ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PHONE || purpose == ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_EMAIL ||
           purpose == ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_URL || (hints & ZWP_TEXT_INPUT_V3_CONTENT_HINT_HIDDEN_TEXT);
}

void Seat::stop_repeat() { Frontend::remove_source(repeat_source); repeat_source = 0; }

void Seat::release_grab() {
    stop_repeat();
    Frontend::remove_source(flush_source); flush_source = 0;
    if (ack) { wl_callback_destroy(ack); ack = nullptr; }
    frame.reset(); outgoing.clear(); dirty = false;
    modifiers_known = false;
    if (keyboard && virtual_ready) {
        const auto now = static_cast<std::uint32_t>(g_get_monotonic_time() / 1000);
        for (const auto code : emulated_down) zwp_virtual_keyboard_v1_key(keyboard, now, code, WL_KEYBOARD_KEY_STATE_RELEASED);
        zwp_virtual_keyboard_v1_modifiers(keyboard, 0, 0, 0, 0);
    }
    emulated_down.clear();
    down.clear();
    shift_tap = false;
    if (grab) { zwp_input_method_keyboard_grab_v2_release(grab); grab = nullptr; }
}

void Seat::set_keymap(std::uint32_t format, int fd, std::uint32_t size) {
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || size == 0 || size > 16 * 1024 * 1024) {
        close(fd); owner.stop(1, "Unsupported keyboard map"); return;
    }
    void *mapping = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (mapping == MAP_FAILED) { close(fd); owner.stop(1, "Cannot map keyboard layout"); return; }
    const std::string text(static_cast<const char *>(mapping), size);
    xkb_keymap *next = xkb_keymap_new_from_string(owner.context, text.c_str(), XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(mapping, size);
    if (!next) { close(fd); owner.stop(1, "Cannot parse keyboard layout"); return; }
    xkb_state *next_state = xkb_state_new(next);
    if (!next_state) { xkb_keymap_unref(next); close(fd); owner.stop(1, "Cannot initialize keyboard state"); return; }
    if (state) xkb_state_unref(state);
    if (keymap) xkb_keymap_unref(keymap);
    keymap = next;
    state = next_state;
    auto file = std::make_shared<KeymapFile>();
    file->fd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    if (file->fd < 0) { close(fd); owner.stop(1, "Cannot retain keyboard map"); return; }
    Packet packet{Packet::Kind::Keymap};
    packet.a = format; packet.b = size; packet.file = std::move(file);
    enqueue(std::move(packet));
    modifiers_known = false;
    close(fd);
    owner.flush();
}

void Seat::initialize() {
    keyboard = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(owner.virtual_manager, seat);
    method = zwp_input_method_manager_v2_get_input_method(owner.manager, seat);
    static const zwp_input_method_v2_listener listener = {
        .activate = +[](void *data, zwp_input_method_v2 *) {
            auto &self = *static_cast<Seat *>(data);
            self.pending_active = true; self.pending_reset = true;
            self.pending_hints = 0; self.pending_purpose = 0;
        },
        .deactivate = +[](void *data, zwp_input_method_v2 *) { static_cast<Seat *>(data)->pending_active = false; },
        .surrounding_text = +[](void *, zwp_input_method_v2 *, const char *, std::uint32_t, std::uint32_t) {},
        .text_change_cause = +[](void *data, zwp_input_method_v2 *, std::uint32_t cause) {
            static_cast<Seat *>(data)->pending_external = cause == ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER;
        },
        .content_type = +[](void *data, zwp_input_method_v2 *, std::uint32_t hint, std::uint32_t purpose) {
            auto &self = *static_cast<Seat *>(data); self.pending_hints = hint; self.pending_purpose = purpose;
        },
        .done = +[](void *data, zwp_input_method_v2 *) { static_cast<Seat *>(data)->done(); },
        .unavailable = +[](void *data, zwp_input_method_v2 *) {
            static_cast<Seat *>(data)->owner.stop(4, "Input method is unavailable on this seat; another service may own it");
        }
    };
    zwp_input_method_v2_add_listener(method, &listener, this);
}

void Seat::done() {
    ++serial;
    const bool was_private = private_input();
    hints = pending_hints;
    purpose = pending_purpose;
    decoder.set_user_dictionary(private_input() ? nullptr : owner.personal);
    bool cleared = false;
    if (pending_reset || !pending_active || bypass()) {
        release_grab();
        session.focus_out();
        cleared = true;
    } else if (pending_external || was_private != private_input()) {
        release_grab();
        session.focus_out();
        cleared = true;
    }
    if (cleared) { single_quote = false; double_quote = false; }
    active = pending_active;
    pending_reset = false;
    pending_external = false;
    if (!active || bypass()) { owner.flush(); return; }
    if (!grab) {
        grab = zwp_input_method_v2_grab_keyboard(method);
        static const zwp_input_method_keyboard_grab_v2_listener listener = {
            .keymap = +[](void *data, zwp_input_method_keyboard_grab_v2 *, std::uint32_t format, int fd, std::uint32_t size) {
                static_cast<Seat *>(data)->set_keymap(format, fd, size);
            },
            .key = +[](void *data, zwp_input_method_keyboard_grab_v2 *, std::uint32_t, std::uint32_t time, std::uint32_t code, std::uint32_t pressed) {
                auto &self = *static_cast<Seat *>(data);
                try { self.key(time, code, pressed); } catch (const std::exception &) { self.owner.stop(1, "Cannot process keyboard event"); }
            },
            .modifiers = +[](void *data, zwp_input_method_keyboard_grab_v2 *, std::uint32_t, std::uint32_t depressed,
                            std::uint32_t latched, std::uint32_t locked, std::uint32_t group) {
                auto &self = *static_cast<Seat *>(data);
                if (self.state) xkb_state_update_mask(self.state, depressed, latched, locked, 0, 0, group);
                const std::array<std::uint32_t, 4> modifiers = {depressed, latched, locked, group};
                if (self.modifiers_known && self.last_modifiers == modifiers) return;
                self.last_modifiers = modifiers; self.modifiers_known = true;
                Packet packet{Packet::Kind::Modifiers};
                packet.a = depressed; packet.b = latched; packet.c = locked; packet.d = group;
                self.enqueue(std::move(packet));
            },
            .repeat_info = +[](void *data, zwp_input_method_keyboard_grab_v2 *, std::int32_t rate, std::int32_t delay) {
                auto &self = *static_cast<Seat *>(data);
                self.repeat_rate = std::clamp(rate, 0, 200); self.repeat_delay = std::clamp(delay, 1, 5000);
                if (!self.repeat_rate) self.stop_repeat();
            }
        };
        zwp_input_method_keyboard_grab_v2_add_listener(grab, &listener, this);
    }
    if (cleared) publish({true, {}, false});
    owner.flush();
}

void Seat::publish(const KeyResult &result) {
    if (!active || !method || bypass()) return;
    if (!result.committed.empty()) {
        Packet packet{Packet::Kind::Commit};
        packet.result = result;
        if (private_input()) packet.result.learning_query.clear();
        enqueue(std::move(packet));
    }
    dirty = true;
    schedule_flush();
}

void Seat::enqueue(Packet packet) {
    if (outgoing.size() >= 65536) { owner.stop(1, "Input output queue is full"); return; }
    outgoing.push_back(std::move(packet));
    schedule_flush();
}

void Seat::forward_key(std::uint32_t time, std::uint32_t code, std::uint32_t pressed) {
    Packet packet{Packet::Kind::Key}; packet.a = time; packet.b = code; packet.c = pressed;
    enqueue(std::move(packet));
}

void Seat::schedule_flush() {
    if (flush_source || ack) return;
    flush_source = g_idle_add(+[](gpointer data) -> gboolean {
        auto &self = *static_cast<Seat *>(data);
        self.flush_source = 0;
        try { self.flush_packets(); } catch (const std::exception &) { self.owner.stop(1, "Cannot publish input events"); }
        return G_SOURCE_REMOVE;
    }, this);
}

void Seat::flush_packets() {
    if (ack || !active || bypass()) return;
    if (!frame) {
        while (!outgoing.empty() && outgoing.front().kind != Packet::Kind::Commit) {
            auto packet = std::move(outgoing.front()); outgoing.pop_front();
            switch (packet.kind) {
                case Packet::Kind::Keymap:
                    zwp_virtual_keyboard_v1_keymap(keyboard, packet.a, packet.file->fd, packet.b);
                    virtual_ready = true; break;
                case Packet::Kind::Modifiers:
                    if (virtual_ready) zwp_virtual_keyboard_v1_modifiers(keyboard, packet.a, packet.b, packet.c, packet.d);
                    break;
                case Packet::Kind::Key:
                    if (virtual_ready) {
                        zwp_virtual_keyboard_v1_key(keyboard, packet.a, packet.b, packet.c);
                        if (packet.c == WL_KEYBOARD_KEY_STATE_PRESSED) emulated_down.insert(packet.b);
                        else emulated_down.erase(packet.b);
                    }
                    break;
                case Packet::Kind::Commit: break;
            }
        }
        auto next = std::make_unique<Frame>();
        while (!outgoing.empty() && outgoing.front().kind == Packet::Kind::Commit &&
               next->text.size() + outgoing.front().result.committed.size() <= max_text_bytes) {
            next->text += outgoing.front().result.committed;
            next->records.push_back(std::move(outgoing.front().result));
            outgoing.pop_front();
        }
        if (!dirty && next->text.empty()) { owner.flush(); return; }
        if (outgoing.empty()) {
            next->preedit = session.preedit();
            next->cursor = static_cast<std::int32_t>(session.converted().size() + session.cursor());
        }
        dirty = false;
        frame = std::move(next);
    }
    frame->serial = serial;
    if (!frame->text.empty()) zwp_input_method_v2_commit_string(method, frame->text.c_str());
    zwp_input_method_v2_set_preedit_string(method, frame->preedit.c_str(), frame->cursor, frame->cursor);
    zwp_input_method_v2_commit(method, frame->serial);
    // Keep the commit and sync in the same flush. labwc processes this client's
    // requests in order. A done event preceding the sync reply identifies a
    // stale commit; retain its text and retry against the updated state.
    ack = wl_display_sync(owner.display);
    static const wl_callback_listener listener = {.done = +[](void *data, wl_callback *callback, std::uint32_t) {
        auto &self = *static_cast<Seat *>(data);
        wl_callback_destroy(callback); self.ack = nullptr;
        if (!self.frame) return;
        if (self.frame->serial != self.serial) {
            ++self.owner.retries;
        } else {
            self.owner.commits += self.frame->records.size();
            for (const auto &record : self.frame->records) self.owner.learn(record);
            self.frame.reset();
        }
        if (self.frame || self.dirty || !self.outgoing.empty()) self.schedule_flush();
    }};
    wl_callback_add_listener(ack, &listener, this);
    owner.flush();
}

std::string Seat::punctuation(std::uint32_t character) {
    switch (character) {
        case ',': return "，"; case '.': return "。"; case '?': return "？"; case '!': return "！";
        case ':': return "："; case ';': return "；"; case '(': return "（"; case ')': return "）";
        case '[': return "【"; case ']': return "】"; case '<': return "《"; case '>': return "》";
        case '"': double_quote = !double_quote; return double_quote ? "“" : "”";
        case '\'': single_quote = !single_quote; return single_quote ? "‘" : "’";
        default: return {};
    }
}

bool Seat::process_symbol(std::uint32_t code) {
    if (!state || !active || bypass()) return false;
    const auto symbol = xkb_state_key_get_one_sym(state, code + 8);
    const auto modifier = [&](const char *name) { return xkb_state_mod_name_is_active(state, name, XKB_STATE_MODS_EFFECTIVE) > 0; };
    if (modifier(XKB_MOD_NAME_CTRL) && !modifier(XKB_MOD_NAME_ALT) && !modifier(XKB_MOD_NAME_LOGO) && symbol == XKB_KEY_space) {
        publish(session.set_chinese(!session.chinese()));
        return true;
    }
    if (modifier(XKB_MOD_NAME_CTRL) || modifier(XKB_MOD_NAME_ALT) || modifier(XKB_MOD_NAME_LOGO) || modifier(XKB_MOD_NAME_CAPS)) {
        if (session.composing()) publish(session.handle(Key::Enter));
        return false;
    }
    if (!session.chinese()) return false;
    const auto character = xkb_state_key_get_utf32(state, code + 8);
    Key key = Key::Other;
    if ((character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
        (character == '\'' && session.composing())) key = Key::Character;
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
    auto result = session.handle(key, static_cast<char>(character));
    if (result.consumed) { publish(result); return true; }
    const auto punctuation_text = punctuation(character);
    if (!punctuation_text.empty()) {
        // Finalize any remaining segments before committing the punctuation.
        std::string converted;
        std::string original = session.raw_input();
        bool learnable = false;
        for (std::size_t segment = 0; session.composing() && segment < max_input_bytes; ++segment) {
            const auto part = session.handle(Key::Space);
            learnable |= !part.learning_query.empty();
            converted += part.committed;
            if (part.rejected) { converted += session.handle(Key::Enter).committed; break; }
        }
        KeyResult commit{true, converted + punctuation_text, false};
        if (learnable && !original.empty()) commit.learning_query = std::move(original);
        // Learn the converted phrase, excluding punctuation that has no pinyin.
        if (commit.committed.size() > max_text_bytes) {
            publish({true, converted, false, commit.learning_query});
            commit.committed = punctuation_text;
            commit.learning_query.clear();
        } else {
            commit.learning_text = converted;
        }
        publish(commit);
        return true;
    }
    if (session.composing()) publish(session.handle(Key::Enter));
    return false;
}

void Seat::start_repeat(std::uint32_t code) {
    if (repeat_rate <= 0 || !keymap || !xkb_keymap_key_repeats(keymap, code + 8)) return;
    repeat_key = code;
    repeat_source = g_timeout_add(static_cast<guint>(repeat_delay), +[](gpointer data) -> gboolean {
        auto &self = *static_cast<Seat *>(data);
        if (!self.active || !self.down.contains(self.repeat_key) || self.repeat_rate <= 0) { self.repeat_source = 0; return G_SOURCE_REMOVE; }
        self.process_symbol(self.repeat_key);
        self.repeat_source = g_timeout_add(static_cast<guint>(std::max(1, 1000 / self.repeat_rate)), +[](gpointer data) -> gboolean {
            auto &self = *static_cast<Seat *>(data);
            if (!self.active || !self.down.contains(self.repeat_key)) { self.repeat_source = 0; return G_SOURCE_REMOVE; }
            self.process_symbol(self.repeat_key);
            return G_SOURCE_CONTINUE;
        }, &self);
        return G_SOURCE_REMOVE;
    }, this);
}

void Seat::key(std::uint32_t time, std::uint32_t code, std::uint32_t pressed) {
    const auto symbol = state ? xkb_state_key_get_one_sym(state, code + 8) : XKB_KEY_NoSymbol;
    const bool shift = symbol == XKB_KEY_Shift_L || symbol == XKB_KEY_Shift_R;
    if (pressed == WL_KEYBOARD_KEY_STATE_RELEASED) {
        if (repeat_source && repeat_key == code) stop_repeat();
        const auto route = down.find(code);
        const bool consumed = route != down.end() && route->second;
        if (!consumed) forward_key(time, code, pressed);
        down.erase(code);
        if (shift && shift_tap && time - shift_time < 400 && owner.options.shift_switch) publish(session.set_chinese(!session.chinese()));
        if (shift) shift_tap = false;
    } else {
        stop_repeat();
        if (shift) { shift_tap = down.empty(); shift_time = time; }
        else shift_tap = false;
        const bool consumed = !shift && process_symbol(code);
        down[code] = consumed;
        if (consumed) { ++owner.consumed; start_repeat(code); }
        else { ++owner.forwarded; forward_key(time, code, pressed); }
    }
    owner.flush();
}

int Frontend::run() {
    display = wl_display_connect(nullptr);
    if (!display) { std::cerr << "Cannot connect to Wayland display\n"; return 1; }
    context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    loop = g_main_loop_new(nullptr, FALSE);
    if (!context || !loop) return 1;
    registry = wl_display_get_registry(display);
    static const wl_registry_listener listener = {
        .global = +[](void *data, wl_registry *registry, std::uint32_t id, const char *name, std::uint32_t version) {
            auto &self = *static_cast<Frontend *>(data);
            if (std::strcmp(name, zwp_input_method_manager_v2_interface.name) == 0) {
                self.manager = static_cast<zwp_input_method_manager_v2 *>(wl_registry_bind(registry, id, &zwp_input_method_manager_v2_interface, 1));
            } else if (std::strcmp(name, zwp_virtual_keyboard_manager_v1_interface.name) == 0) {
                self.virtual_manager = static_cast<zwp_virtual_keyboard_manager_v1 *>(wl_registry_bind(registry, id, &zwp_virtual_keyboard_manager_v1_interface, 1));
            } else if (std::strcmp(name, wl_seat_interface.name) == 0 && version >= 5) {
                auto seat = std::make_unique<Seat>(self, static_cast<wl_seat *>(wl_registry_bind(registry, id, &wl_seat_interface, std::min(version, 7u))), id);
                if (self.running) seat->initialize();
                self.seats.push_back(std::move(seat));
            }
        },
        .global_remove = +[](void *data, wl_registry *, std::uint32_t id) {
            auto &self = *static_cast<Frontend *>(data);
            for (const auto &seat : self.seats) if (seat->registry_id == id) self.stop(1, "Wayland seat was removed");
        }
    };
    wl_registry_add_listener(registry, &listener, this);
    if (wl_display_roundtrip(display) < 0) return 1;
    if (!manager || !virtual_manager || seats.empty()) { std::cerr << "Required Wayland input protocols or seat are unavailable\n"; return 3; }
    for (auto &seat : seats) seat->initialize();
    if (wl_display_roundtrip(display) < 0 || exit_code) return exit_code ? exit_code : 1;
    running = true;
    input_source = g_unix_fd_add(wl_display_get_fd(display), static_cast<GIOCondition>(G_IO_IN | G_IO_HUP | G_IO_ERR),
        +[](gint, GIOCondition condition, gpointer data) -> gboolean {
            auto &self = *static_cast<Frontend *>(data);
            if ((condition & (G_IO_HUP | G_IO_ERR)) || wl_display_dispatch(self.display) < 0) {
                self.stop(1, "Wayland input connection closed"); return G_SOURCE_REMOVE;
            }
            self.flush(); return G_SOURCE_CONTINUE;
        }, this);
    for (const int signal : {SIGTERM, SIGINT}) sources.push_back(g_unix_signal_add(signal, +[](gpointer data) -> gboolean {
        static_cast<Frontend *>(data)->stop(0, nullptr); return G_SOURCE_REMOVE;
    }, this));
    if (options.exit_after_ms) sources.push_back(g_timeout_add(options.exit_after_ms, +[](gpointer data) -> gboolean {
        static_cast<Frontend *>(data)->stop(0, nullptr); return G_SOURCE_REMOVE;
    }, this));
    std::cerr << "Spinel input service ready, seats=" << seats.size() << '\n';
    flush();
    g_main_loop_run(loop);
    while (!learning.empty()) {
        const auto entry = std::move(learning.front()); learning.pop_front();
        std::string error;
        if (personal && !personal->record(entry.first, entry.second, error)) std::cerr << "Cannot save learning: " << error << '\n';
    }
    std::cerr << "Input service stopped: consumed=" << consumed << " forwarded=" << forwarded << " commits=" << commits << " serial_retries=" << retries << '\n';
    return exit_code;
}

}  // namespace

int run_wayland(const Dictionary &dictionary, UserDictionary *personal, const WaylandOptions &options) {
    Frontend frontend(dictionary, personal, options);
    return frontend.run();
}

}  // namespace spinel::ime
