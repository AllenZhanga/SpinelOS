#include "wayland_frontend.hpp"
#include "supervisor.hpp"
#include "session.hpp"
#include "input_rules.hpp"
#include "user_dictionary.hpp"
#include "candidate_window.hpp"
#include "control_server.hpp"
#if SPINEL_HAS_XIM
#include "xim_frontend.hpp"
#endif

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
#include <linux/input-event-codes.h>
#include <limits>
#include <memory>
#include <set>
#include <sys/mman.h>
#include <tuple>
#include <unordered_map>
#include <unistd.h>

namespace spinel::ime {
namespace {

struct Frontend;

struct Output {
    Frontend *owner = nullptr;
    wl_output *output = nullptr;
    std::uint32_t id = 0;
    int scale = 1, width = 1280, height = 720, transform = 0;
};

// Transient, bounded context used only to recognize application acknowledgments.
// It never supplies text to an application, a log, or the learning dictionary.
struct TextState {
    std::string text;
    std::size_t cursor = 0, anchor = 0;
    bool known = false, windowed = false;

    void clear() { std::fill(text.begin(), text.end(), '\0'); text.clear(); cursor = anchor = 0; known = windowed = false; }
    void assign(std::string_view value, std::size_t next_cursor, std::size_t next_anchor) {
        const auto boundary = [&](std::size_t offset) {
            return offset <= value.size() && (offset == value.size() || (static_cast<unsigned char>(value[offset]) & 0xc0) != 0x80);
        };
        if (value.size() > max_text_bytes || !boundary(next_cursor) || !boundary(next_anchor) ||
            !g_utf8_validate(value.data(), static_cast<gssize>(value.size()), nullptr)) { clear(); return; }
        text = value; cursor = next_cursor; anchor = next_anchor; known = true;
        windowed = value.size() >= max_text_bytes - 4;
    }
    bool matches(const TextState &other) const {
        return known && other.known && cursor == other.cursor && anchor == other.anchor && text == other.text;
    }
    bool matches_edit(const TextState &other) const {
        if (matches(other)) return true;
        // After Backspace at the end of a large field, toolkits replenish the
        // left side of their 4 KiB context window. Compare the unchanged suffix,
        // never a short fragment or a context with a selection/interior cursor.
        return known && other.known && (windowed || other.windowed) &&
            text.size() >= 64 && other.text.size() >= 64 && cursor == text.size() && anchor == cursor &&
            other.cursor == other.text.size() && other.anchor == other.cursor &&
            (text.ends_with(other.text) || other.text.ends_with(text));
    }
    void insert(std::string_view value) {
        if (!known) return;
        const auto first = std::min(cursor, anchor), last = std::max(cursor, anchor);
        if (text.size() - (last - first) + value.size() > max_text_bytes) { clear(); return; }
        text.replace(first, last - first, value);
        cursor = anchor = first + value.size();
    }
    std::size_t previous() const {
        return cursor ? static_cast<std::size_t>(g_utf8_find_prev_char(text.data(), text.data() + cursor) - text.data()) : 0;
    }
    std::size_t next() const {
        return cursor < text.size() ? static_cast<std::size_t>(g_utf8_next_char(text.data() + cursor) - text.data()) : text.size();
    }
};

struct Seat {
    struct KeymapFile {
        int fd = -1;
        ~KeymapFile() { if (fd >= 0) close(fd); }
    };
    struct Packet {
        enum class Kind { Keymap, Modifiers, Key, Commit } kind;
        enum class Edit { Unknown, Insert, Backspace, Delete, Left, Right, Home, End } edit = Edit::Unknown;
        std::uint32_t a = 0, b = 0, c = 0, d = 0;
        std::string literal{};
        bool extend = false;
        std::shared_ptr<KeymapFile> file{};
        KeyResult result{};
    };
    struct Frame {
        std::string text, preedit;
        bool recover_preedit = false;
        std::int32_t cursor = 0;
        std::uint32_t serial = 0;
        std::vector<KeyResult> records;
    };
    struct Input {
        enum class Kind { Keymap, Modifiers, Key, Repeat } kind;
        std::uint32_t a = 0, b = 0, c = 0, d = 0;
        std::shared_ptr<KeymapFile> file;
    };
    Frontend &owner;
    wl_seat *seat = nullptr;
    wl_pointer *pointer = nullptr;
    bool pointer_focus = false;
    double pointer_x = 0, pointer_y = 0, scroll = 0;
    std::unique_ptr<CandidateWindow> popup;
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
    std::deque<Input> incoming;
    guint keys_source = 0;
    std::unique_ptr<Frame> frame;
    wl_callback *ack = nullptr;
    guint flush_source = 0;
    guint focus_source = 0;
    gint64 focus_guard_until = 0;
    bool recovery_pending = false;
    enum class StateWait { None, Commit, Key } state_wait = StateWait::None;
    guint state_timeout = 0;
    bool dirty = false, virtual_ready = false;
    std::array<std::uint32_t, 4> last_modifiers{};
    bool modifiers_known = false;
    bool last_digit = false, pending_digit = false, have_surrounding = false, pending_surrounding = false;
    std::size_t surrounding_hash = 0, pending_hash = 0;
    std::uint32_t surrounding_cursor = 0, surrounding_anchor = 0, pending_cursor = 0, pending_anchor = 0;
    std::string pending_text;
    TextState observed_text, expected_text;
    // A bounded-wait timeout is not proof that the application consumed a key.
    // Retain its exact predicted report until it arrives or context changes.
    TextState pending_key_text;
    TextState raw_baseline;
    std::string raw_insertions;
    std::size_t first_insertion = 0;
    bool only_insertions = false, rebased_insertions = false;
    bool raw_final_unique = false;
    std::set<std::tuple<std::size_t, std::size_t, std::size_t>> raw_states;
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
    void setup_popup();
    void setup_pointer();
    void update_popup();
    void done();
    void release_grab();
    void cancel_text();
    void stop_repeat();
    void start_repeat(std::uint32_t code);
    void set_keymap(std::uint32_t format, int fd, std::uint32_t size);
    void queue_input(Input input);
    void key(std::uint32_t time, std::uint32_t code, std::uint32_t pressed);
    bool process_symbol(std::uint32_t code);
    void publish(const KeyResult &result);
    void enqueue(Packet packet);
    void schedule_flush();
    void await_application(StateWait kind);
    void clear_state_wait();
    void flush_packets();
    void forward_key(std::uint32_t time, std::uint32_t code, std::uint32_t pressed);
    void predict_key(const Packet &packet);
    bool bypass() const;
    bool private_input() const;
};

struct Frontend {
    WaylandOptions options;
    UserDictionary *personal;
    const Dictionary &dictionary;
    wl_display *display = nullptr;
    wl_registry *registry = nullptr;
    wl_compositor *compositor = nullptr;
    wl_shm *shm = nullptr;
    std::unordered_map<wl_output *, std::unique_ptr<Output>> outputs;
    zwp_input_method_manager_v2 *manager = nullptr;
    zwp_virtual_keyboard_manager_v1 *virtual_manager = nullptr;
    xkb_context *context = nullptr;
    GMainLoop *loop = nullptr;
    std::unique_ptr<ControlServer> control;
#if SPINEL_HAS_XIM
    std::unique_ptr<XimFrontend> xim;
#endif
    bool reported_mode = true;
    std::vector<std::unique_ptr<Seat>> seats;
    struct Learning { std::string query, text; std::uint32_t count = 1; };
    std::deque<Learning> learning;
    guint input_source = 0, output_source = 0, learning_source = 0;
    std::vector<guint> sources;
    bool running = false;
    int exit_code = 0;
    std::size_t consumed = 0, forwarded = 0, commits = 0, retries = 0, state_timeouts = 0, learning_dropped = 0;
    std::size_t external_resets = 0, canceled_commits = 0;
    std::size_t context_resets = 0, context_canceled_commits = 0;
    struct Flow {
        gint64 time;
        const char *event;
        std::uint32_t serial, queued, records, input, wait, detail;
    };
    bool trace_flow = g_strcmp0(g_getenv("SPINEL_IME_TRACE_FLOW"), "1") == 0;
    std::array<Flow, 256> flow{};
    std::size_t flow_count = 0;

    void trace(const Seat &seat, const char *event, std::uint32_t detail = 0) {
        if (!trace_flow) return;
        flow[flow_count++ % flow.size()] = {g_get_monotonic_time(), event, seat.serial,
            static_cast<std::uint32_t>(seat.outgoing.size()), static_cast<std::uint32_t>(seat.frame ? seat.frame->records.size() : 0),
            static_cast<std::uint32_t>(seat.session.input().size()), static_cast<std::uint32_t>(seat.state_wait), detail};
    }
    void dump_flow() {
        // Opt-in diagnostic contains event categories and counts, never text,
        // key values, surrounding contents, dictionary words, or client names.
        const auto begin = flow_count > flow.size() ? flow_count - flow.size() : 0;
        for (auto i = begin; i < flow_count; ++i) {
            const auto &entry = flow[i % flow.size()];
            std::cerr << "IME_FLOW " << entry.time << ' ' << entry.event << " serial=" << entry.serial << " queue=" << entry.queued
                      << " records=" << entry.records << " input_bytes=" << entry.input << " wait=" << entry.wait << " detail=" << entry.detail << '\n';
        }
    }

    Frontend(const Dictionary &dictionary, UserDictionary *user, const WaylandOptions &settings)
        : options(settings), personal(user), dictionary(dictionary) {}
    ~Frontend() {
        control.reset();
#if SPINEL_HAS_XIM
        xim.reset();
#endif
        if (loop) {
            for (const auto id : sources) remove_source(id);
            remove_source(input_source);
            remove_source(output_source);
            remove_source(learning_source);
        }
        seats.clear();
        for (const auto &[proxy, output] : outputs) {
            if (wl_proxy_get_version(reinterpret_cast<wl_proxy *>(proxy)) >= 3) wl_output_release(proxy);
            else wl_output_destroy(proxy);
        }
        if (manager) zwp_input_method_manager_v2_destroy(manager);
        if (virtual_manager) zwp_virtual_keyboard_manager_v1_destroy(virtual_manager);
        if (shm) wl_shm_destroy(shm);
        if (compositor) wl_compositor_destroy(compositor);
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
        const auto &text = result.learning_text.empty() ? result.committed : result.learning_text;
        // Longer phrases can be committed, but do not fit a personal word record.
        if (!valid_dictionary_text(text)) return;
        if (!learning.empty() && learning.back().query == result.learning_query && learning.back().text == text) {
            if (learning.back().count < std::numeric_limits<std::uint32_t>::max()) ++learning.back().count;
            return;
        }
        if (learning.size() >= 4096) {
            if (!learning_dropped++) std::cerr << "Learning queue capacity exceeded\n";
            return;
        }
        learning.push_back({result.learning_query, text});
        if (learning_source) return;
        learning_source = g_idle_add(+[](gpointer data) -> gboolean {
            auto &self = *static_cast<Frontend *>(data);
            auto entry = std::move(self.learning.front());
            self.learning.pop_front();
            std::string error;
            if (!self.personal->record_many(entry.query, entry.text, entry.count, error)) std::cerr << "Cannot save learning: " << error << '\n';
            if (!self.learning.empty()) return G_SOURCE_CONTINUE;
            self.learning_source = 0;
            return G_SOURCE_REMOVE;
        }, this);
    }
    int run();
    ControlState control_state() const {
        ControlState result;
        result.present = result.running = true;
        result.xim = options.xim;
        result.chinese = seats.empty() ? options.chinese : seats.front()->session.chinese();
        for (const auto &seat : seats) if (seat->active) { result.active = true; result.chinese = seat->session.chinese(); break; }
        result.learning = personal && options.learning;
#if SPINEL_HAS_XIM
        if (!result.active && xim && xim->active()) { result.active = true; result.chinese = xim->chinese(); result.learning = false; }
#endif
        result.preferences = {options.page_size, options.shift_switch, options.light};
        result.dictionary_entries = dictionary.size();
        return result;
    }
    void control_changed() {
        reported_mode = control_state().chinese;
        if (control) control->changed();
    }
    void update_outputs() { for (const auto &seat : seats) if (seat->popup) seat->popup->refresh_outputs(); }
};

Seat::Seat(Frontend &parent, wl_seat *surface_seat, std::uint32_t id)
    : owner(parent), seat(surface_seat), decoder(parent.dictionary, parent.personal), session(decoder, parent.options.page_size), registry_id(id) {
    recovery_pending = parent.options.recover_preedit;
    static const wl_seat_listener listener = {
        .capabilities = +[](void *data, wl_seat *, std::uint32_t capabilities) {
            auto &self = *static_cast<Seat *>(data);
            if (capabilities & WL_SEAT_CAPABILITY_POINTER) self.setup_pointer();
            else if (self.pointer) { wl_pointer_release(self.pointer); self.pointer = nullptr; self.pointer_focus = false; }
        },
        .name = +[](void *, wl_seat *, const char *) {}
    };
    wl_seat_add_listener(seat, &listener, this);
    session.set_chinese(parent.options.chinese);
}

Seat::~Seat() {
    release_grab();
    popup.reset();
    if (pointer) wl_pointer_release(pointer);
    if (state) xkb_state_unref(state);
    if (keymap) xkb_keymap_unref(keymap);
    if (keyboard) zwp_virtual_keyboard_v1_destroy(keyboard);
    if (method) zwp_input_method_v2_destroy(method);
    if (seat) wl_seat_release(seat);
}

void Seat::setup_popup() {
    if (popup) return;
    popup = std::make_unique<CandidateWindow>(owner.compositor, owner.shm, method, [&] { owner.flush(); },
        [&](void *proxy) {
            const auto found = owner.outputs.find(static_cast<wl_output *>(proxy));
            if (found == owner.outputs.end()) return std::pair{1, 1280};
            const auto &output = *found->second;
            return std::pair{output.scale, (output.transform % 2 ? output.height : output.width) / std::max(1, output.scale)};
        }, [&](const char *error) { owner.stop(1, error); });
    popup->set_light(owner.options.light);
    update_popup();
}

void Seat::update_popup() {
    if (!popup) return;
    CandidateView view;
    if (active && !bypass() && session.chinese()) view.preedit = session.preedit();
    view.cursor = session.converted().size() + session.cursor();
    view.revision = session.revision();
    const auto page = session.candidate_page();
    for (const auto &candidate : page) view.words.push_back(candidate.text);
    view.selected = session.selected() - session.page() * owner.options.page_size;
    view.previous = session.page() > 0;
    view.next = (session.page() + 1) * owner.options.page_size < session.candidates().size();
    popup->update(std::move(view));
}

void Seat::setup_pointer() {
    if (pointer) return;
    pointer = wl_seat_get_pointer(seat);
    static const wl_pointer_listener listener = {
        .enter = +[](void *data, wl_pointer *, std::uint32_t, wl_surface *surface, wl_fixed_t x, wl_fixed_t y) {
            auto &self = *static_cast<Seat *>(data);
            self.pointer_focus = self.popup && self.popup->surface() == surface;
            self.pointer_x = wl_fixed_to_double(x); self.pointer_y = wl_fixed_to_double(y);
        },
        .leave = +[](void *data, wl_pointer *, std::uint32_t, wl_surface *) { static_cast<Seat *>(data)->pointer_focus = false; },
        .motion = +[](void *data, wl_pointer *, std::uint32_t, wl_fixed_t x, wl_fixed_t y) {
            auto &self = *static_cast<Seat *>(data); self.pointer_x=wl_fixed_to_double(x); self.pointer_y=wl_fixed_to_double(y);
        },
        .button = +[](void *data, wl_pointer *, std::uint32_t, std::uint32_t, std::uint32_t button, std::uint32_t state) {
            auto &self = *static_cast<Seat *>(data);
            if (!self.pointer_focus || !self.popup || button != BTN_LEFT || state != WL_POINTER_BUTTON_STATE_PRESSED) return;
            const auto hit = self.popup->hit(self.pointer_x, self.pointer_y, self.session.revision());
            if (hit == -2) self.publish(self.session.handle(Key::PreviousPage));
            else if (hit == -3) self.publish(self.session.handle(Key::NextPage));
            else if (hit >= 0 && hit < 9) self.publish(self.session.handle(Key::Digit, static_cast<char>('1' + hit)));
        },
        .axis = +[](void *data, wl_pointer *, std::uint32_t, std::uint32_t axis, wl_fixed_t value) {
            auto &self = *static_cast<Seat *>(data);
            if (!self.pointer_focus || axis != WL_POINTER_AXIS_VERTICAL_SCROLL) return;
            self.scroll += wl_fixed_to_double(value);
            if (self.scroll >= 10) { self.publish(self.session.handle(Key::NextPage)); self.scroll -= 10; }
            else if (self.scroll <= -10) { self.publish(self.session.handle(Key::PreviousPage)); self.scroll += 10; }
        },
        .frame = +[](void *, wl_pointer *) {},
        .axis_source = +[](void *, wl_pointer *, std::uint32_t) {},
        .axis_stop = +[](void *data, wl_pointer *, std::uint32_t, std::uint32_t) { static_cast<Seat *>(data)->scroll = 0; },
        .axis_discrete = +[](void *, wl_pointer *, std::uint32_t, std::int32_t) {},
#ifdef WL_POINTER_AXIS_VALUE120_SINCE_VERSION
        .axis_value120 = +[](void *, wl_pointer *, std::uint32_t, std::int32_t) {},
#endif
#ifdef WL_POINTER_AXIS_RELATIVE_DIRECTION_SINCE_VERSION
        .axis_relative_direction = +[](void *, wl_pointer *, std::uint32_t, std::uint32_t) {},
#endif
#ifdef WL_POINTER_WARP_SINCE_VERSION
        .warp = +[](void *data, wl_pointer *, wl_fixed_t x, wl_fixed_t y) {
            auto &self = *static_cast<Seat *>(data); self.pointer_x=wl_fixed_to_double(x); self.pointer_y=wl_fixed_to_double(y);
        },
#endif
    };
    wl_pointer_add_listener(pointer, &listener, this);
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

void Seat::cancel_text() {
    owner.trace(*this, "external_cancel");
    ++owner.external_resets;
    owner.canceled_commits += frame ? frame->records.size() : 0;
    for (const auto &packet : outgoing) if (packet.kind == Packet::Kind::Commit) ++owner.canceled_commits;
    clear_state_wait();
    Frontend::remove_source(flush_source); flush_source = 0;
    if (ack) { wl_callback_destroy(ack); ack = nullptr; }
    frame.reset();
    pending_key_text.clear();
    std::erase_if(outgoing, [](const Packet &packet) { return packet.kind == Packet::Kind::Commit; });
    dirty = false;
}

void Seat::release_grab() {
    owner.trace(*this, "release_context");
    stop_repeat();
    Frontend::remove_source(keys_source); keys_source = 0; incoming.clear();
    clear_state_wait();
    Frontend::remove_source(focus_source); focus_source = 0;
    Frontend::remove_source(flush_source); flush_source = 0;
    if (ack) { wl_callback_destroy(ack); ack = nullptr; }
    frame.reset(); outgoing.clear(); dirty = false;
    modifiers_known = false;
    observed_text.clear(); expected_text.clear(); pending_key_text.clear(); raw_baseline.clear(); raw_insertions.clear(); raw_states.clear();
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
    close(fd);
    owner.flush();
}

void Seat::queue_input(Input input) {
    if (incoming.size() >= 32768) { owner.stop(1, "Input key queue is full"); return; }
    incoming.push_back(std::move(input));
    if (keys_source) return;
    keys_source = g_idle_add(+[](gpointer data) -> gboolean {
        auto &self = *static_cast<Seat *>(data);
        const auto until = g_get_monotonic_time() + 4000;
        try {
            // Yield between bounded batches so text acknowledgments, output,
            // focus changes and control requests do not wait for a whole burst.
            for (int count = 0; count < 32 && !self.incoming.empty(); ++count) {
                auto input = std::move(self.incoming.front()); self.incoming.pop_front();
                switch (input.kind) {
                    case Input::Kind::Keymap: self.set_keymap(input.a, std::exchange(input.file->fd, -1), input.b); break;
                    case Input::Kind::Key: self.key(input.a, input.b, input.c); break;
                    case Input::Kind::Modifiers: {
                        if (self.state) xkb_state_update_mask(self.state, input.a, input.b, input.c, 0, 0, input.d);
                        Packet packet{Packet::Kind::Modifiers};
                        packet.a = input.a; packet.b = input.b; packet.c = input.c; packet.d = input.d;
                        self.enqueue(std::move(packet)); break;
                    }
                    case Input::Kind::Repeat:
                        self.repeat_rate = std::clamp(static_cast<std::int32_t>(input.a), 0, 200);
                        self.repeat_delay = std::clamp(static_cast<std::int32_t>(input.b), 1, 5000);
                        if (!self.repeat_rate) self.stop_repeat();
                        break;
                }
                if (g_get_monotonic_time() >= until) break;
            }
        } catch (const std::exception &) { self.owner.stop(1, "Cannot process keyboard event"); }
        if (!self.incoming.empty() && !self.owner.exit_code) return G_SOURCE_CONTINUE;
        self.keys_source = 0; return G_SOURCE_REMOVE;
    }, this);
}

void Seat::initialize() {
    keyboard = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(owner.virtual_manager, seat);
    method = zwp_input_method_manager_v2_get_input_method(owner.manager, seat);
    static const zwp_input_method_v2_listener listener = {
        .activate = +[](void *data, zwp_input_method_v2 *) {
            auto &self = *static_cast<Seat *>(data);
            self.pending_active = true; self.pending_reset = true;
            self.pending_hints = 0; self.pending_purpose = 0;
            self.pending_surrounding = false; self.pending_external = false; self.pending_digit = false;
        },
        .deactivate = +[](void *data, zwp_input_method_v2 *) { static_cast<Seat *>(data)->pending_active = false; },
        .surrounding_text = +[](void *data, zwp_input_method_v2 *, const char *text, std::uint32_t cursor, std::uint32_t anchor) {
            auto &self = *static_cast<Seat *>(data);
            const std::string_view surrounding(text ? text : "");
            self.pending_hash = std::hash<std::string_view>{}(surrounding);
            self.pending_text.assign(surrounding.substr(0, max_text_bytes + 1));
            self.pending_cursor = cursor; self.pending_anchor = anchor;
            self.pending_digit = cursor > 0 && cursor <= surrounding.size() && surrounding[cursor - 1] >= '0' && surrounding[cursor - 1] <= '9';
            self.pending_surrounding = true;
        },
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
    owner.trace(*this, "state", pending_reset | (pending_active << 1) | (pending_external << 2) | (pending_surrounding << 3));
    const bool was_private = private_input();
    hints = pending_hints;
    purpose = pending_purpose;
    TextState reported;
    if (pending_surrounding && !private_input()) reported.assign(pending_text, pending_cursor, pending_anchor);
    const bool delayed_key_change = pending_key_text.matches_edit(reported);
    const bool own_key_change = (state_wait == StateWait::Key && pending_surrounding) || delayed_key_change;
    decoder.set_user_dictionary(private_input() ? nullptr : owner.personal);
    const bool external_change = pending_external && (!pending_surrounding || !have_surrounding ||
        pending_hash != surrounding_hash || pending_cursor != surrounding_cursor || pending_anchor != surrounding_anchor);
    owner.trace(*this, "context", (external_change ? 1u : 0u) | (own_key_change ? 2u : 0u));
    bool cleared = false;
    if (pending_reset || !pending_active || bypass()) {
        ++owner.context_resets;
        owner.context_canceled_commits += frame ? frame->records.size() : 0;
        for (const auto &packet : outgoing) if (packet.kind == Packet::Kind::Commit) ++owner.context_canceled_commits;
        // Chromium suppresses non-key IM updates for 100 ms when resetting an
        // open composition. Keep new text queued through that interval instead
        // of losing it after a field switch. Raw keys still pass normally.
        if (session.composing()) focus_guard_until = g_get_monotonic_time() + 100000;
        release_grab();
        session.focus_out();
        have_surrounding = false;
        cleared = true;
    } else if ((external_change && !own_key_change) || was_private != private_input()) {
        cancel_text();
        session.focus_out();
        cleared = true;
    }
    if (cleared) { single_quote = false; double_quote = false; }
    if (cleared || (pending_surrounding && !have_surrounding)) last_digit = pending_digit;
    if (pending_surrounding) {
        surrounding_hash = pending_hash; surrounding_cursor = pending_cursor; surrounding_anchor = pending_anchor;
        have_surrounding = !private_input();
        if (!private_input()) {
            observed_text.assign(pending_text, pending_cursor, pending_anchor);
            if (delayed_key_change) pending_key_text.clear();
            if (state_wait == StateWait::Key && !expected_text.matches(observed_text) && only_insertions && !rebased_insertions &&
                observed_text.known && !observed_text.matches(raw_baseline) &&
                observed_text.cursor == observed_text.anchor && observed_text.cursor >= first_insertion &&
                std::string_view(observed_text.text).substr(observed_text.cursor - first_insertion, first_insertion) ==
                    std::string_view(raw_insertions).substr(0, first_insertion)) {
                // An application may clear its field without sending context
                // until its first raw edit. Treat this report as at least one
                // insertion, then replay the rest for acknowledgment matching.
                // Coalesced reports overestimate remaining edits and fall back
                // to the bounded wait, rather than acknowledging too early.
                expected_text = observed_text;
                expected_text.insert(std::string_view(raw_insertions).substr(first_insertion));
                rebased_insertions = true;
                raw_final_unique = true;
            }
            if (state_wait == StateWait::Commit && observed_text.known && !pending_external) {
                clear_state_wait();
            }
            if (state_wait == StateWait::Key && observed_text.known &&
                raw_final_unique && expected_text.matches_edit(observed_text)) clear_state_wait();
            if (state_wait == StateWait::None) expected_text = observed_text;
        }
        std::fill(pending_text.begin(), pending_text.end(), '\0'); pending_text.clear();
        pending_surrounding = false;
    }
    if (private_input()) { observed_text.clear(); expected_text.clear(); pending_key_text.clear(); raw_baseline.clear(); raw_insertions.clear(); raw_states.clear(); }
    active = pending_active;
    pending_reset = false;
    pending_external = false;
    update_popup();
    owner.control_changed();
    if (!active || bypass()) { owner.flush(); return; }
    if (!grab) {
        grab = zwp_input_method_v2_grab_keyboard(method);
        static const zwp_input_method_keyboard_grab_v2_listener listener = {
            .keymap = +[](void *data, zwp_input_method_keyboard_grab_v2 *grab, std::uint32_t format, int fd, std::uint32_t size) {
                auto &self = *static_cast<Seat *>(data);
                if (self.grab != grab) { close(fd); return; }
                auto file = std::make_shared<KeymapFile>(); file->fd = fd;
                self.modifiers_known = false;
                self.queue_input({Input::Kind::Keymap, format, size, 0, 0, std::move(file)});
            },
            .key = +[](void *data, zwp_input_method_keyboard_grab_v2 *grab, std::uint32_t, std::uint32_t time, std::uint32_t code, std::uint32_t pressed) {
                auto &self = *static_cast<Seat *>(data);
                if (self.grab == grab) self.queue_input({Input::Kind::Key, time, code, pressed, 0, {}});
            },
            .modifiers = +[](void *data, zwp_input_method_keyboard_grab_v2 *grab, std::uint32_t, std::uint32_t depressed,
                            std::uint32_t latched, std::uint32_t locked, std::uint32_t group) {
                auto &self = *static_cast<Seat *>(data);
                if (self.grab != grab) return;
                const std::array<std::uint32_t, 4> modifiers = {depressed, latched, locked, group};
                if (self.modifiers_known && self.last_modifiers == modifiers) return;
                self.last_modifiers = modifiers; self.modifiers_known = true;
                self.queue_input({Input::Kind::Modifiers, depressed, latched, locked, group, {}});
            },
            .repeat_info = +[](void *data, zwp_input_method_keyboard_grab_v2 *grab, std::int32_t rate, std::int32_t delay) {
                auto &self = *static_cast<Seat *>(data);
                if (self.grab == grab) self.queue_input({Input::Kind::Repeat, static_cast<std::uint32_t>(rate), static_cast<std::uint32_t>(delay), 0, 0, {}});
            }
        };
        zwp_input_method_keyboard_grab_v2_add_listener(grab, &listener, this);
    }
    if (cleared) publish({true, {}, false});
    if (!state_timeout && (dirty || !outgoing.empty())) schedule_flush();
    owner.flush();
}

void Seat::publish(const KeyResult &result) {
    if (owner.control && owner.reported_mode != session.chinese()) owner.control_changed();
    if (!active || !method || bypass()) return;
    owner.trace(*this, "publish", static_cast<std::uint32_t>(result.committed.size()));
    if (!result.committed.empty()) {
        last_digit = result.committed.back() >= '0' && result.committed.back() <= '9';
        Packet packet{Packet::Kind::Commit};
        packet.result = result;
        if (private_input()) packet.result.learning_query.clear();
        enqueue(std::move(packet));
    }
    dirty = true;
    update_popup();
    schedule_flush();
}

void Seat::enqueue(Packet packet) {
    if (outgoing.size() >= 65536) { owner.stop(1, "Input output queue is full"); return; }
    outgoing.push_back(std::move(packet));
    schedule_flush();
}

void Seat::forward_key(std::uint32_t time, std::uint32_t code, std::uint32_t pressed) {
    Packet packet{Packet::Kind::Key}; packet.a = time; packet.b = code; packet.c = pressed;
    if (state && pressed == WL_KEYBOARD_KEY_STATE_PRESSED) {
        const auto symbol = xkb_state_key_get_one_sym(state, code + 8);
        const auto character = xkb_state_key_get_utf32(state, code + 8);
        // Only a boundary between raw editing and IM text needs an application
        // acknowledgment. Raw keys remain ordered on the same output stream.
        packet.d = character >= 0x20 || symbol == XKB_KEY_BackSpace || symbol == XKB_KEY_Delete ||
            symbol == XKB_KEY_Left || symbol == XKB_KEY_Right || symbol == XKB_KEY_Up || symbol == XKB_KEY_Down ||
            symbol == XKB_KEY_Home || symbol == XKB_KEY_End || symbol == XKB_KEY_Return || symbol == XKB_KEY_Tab;
        const auto modified = [&](const char *name) { return xkb_state_mod_name_is_active(state, name, XKB_STATE_MODS_EFFECTIVE) > 0; };
        packet.extend = modified(XKB_MOD_NAME_SHIFT);
        if (!modified(XKB_MOD_NAME_CTRL) && !modified(XKB_MOD_NAME_ALT) && !modified(XKB_MOD_NAME_LOGO)) {
            if (character >= 0x20 && character != 0x7f) {
                char value[16]{};
                const auto size = xkb_state_key_get_utf8(state, code + 8, value, sizeof(value));
                if (size > 0 && size < static_cast<int>(sizeof(value))) { packet.edit = Packet::Edit::Insert; packet.literal.assign(value, size); }
            } else switch (symbol) {
                case XKB_KEY_BackSpace: packet.edit = Packet::Edit::Backspace; break;
                case XKB_KEY_Delete: packet.edit = Packet::Edit::Delete; break;
                case XKB_KEY_Left: packet.edit = Packet::Edit::Left; break;
                case XKB_KEY_Right: packet.edit = Packet::Edit::Right; break;
                case XKB_KEY_Home: packet.edit = Packet::Edit::Home; break;
                case XKB_KEY_End: packet.edit = Packet::Edit::End; break;
                default: break;
            }
        }
    }
    enqueue(std::move(packet));
}

void Seat::predict_key(const Packet &packet) {
    if (state_wait != StateWait::Key) {
        raw_baseline = observed_text;
        raw_insertions.clear(); first_insertion = 0;
        only_insertions = !private_input(); rebased_insertions = false;
        raw_states.clear();
        if (expected_text.known) raw_states.emplace(std::hash<std::string_view>{}(expected_text.text), expected_text.cursor, expected_text.anchor);
    }
    if (only_insertions && packet.edit == Packet::Edit::Insert && raw_insertions.size() + packet.literal.size() <= max_text_bytes) {
        if (raw_insertions.empty()) first_insertion = packet.literal.size();
        raw_insertions += packet.literal;
    } else { only_insertions = false; raw_insertions.clear(); }
    auto &text = expected_text;
    if (!text.known) return;
    const auto first = std::min(text.cursor, text.anchor), last = std::max(text.cursor, text.anchor);
    auto position = text.cursor;
    switch (packet.edit) {
        case Packet::Edit::Insert: text.insert(packet.literal); return;
        case Packet::Edit::Backspace:
            if (first == last) text.anchor = text.previous();
            text.insert({}); return;
        case Packet::Edit::Delete:
            if (first == last) text.anchor = text.next();
            text.insert({}); return;
        case Packet::Edit::Left: position = !packet.extend && first != last ? first : text.previous(); break;
        case Packet::Edit::Right: position = !packet.extend && first != last ? last : text.next(); break;
        case Packet::Edit::Home: {
            const auto newline = position ? text.text.rfind('\n', position - 1) : std::string::npos;
            position = newline == std::string::npos ? 0 : newline + 1; break;
        }
        case Packet::Edit::End: {
            const auto newline = text.text.find('\n', position);
            position = newline == std::string::npos ? text.text.size() : newline; break;
        }
        case Packet::Edit::Unknown: text.clear(); return;
    }
    text.cursor = position;
    if (!packet.extend) text.anchor = position;
}

void Seat::clear_state_wait() {
    Frontend::remove_source(state_timeout); state_timeout = 0;
    state_wait = StateWait::None;
}

void Seat::await_application(StateWait kind) {
    clear_state_wait();
    state_wait = kind;
    // A client providing valid surrounding state must finish the transaction,
    // including its first commit, before we send the next one. A compositor
    // sync acknowledges receipt, not application of the text by the client.
    if (kind == StateWait::Commit && observed_text.known) return;
    state_timeout = g_timeout_add(100, +[](gpointer data) -> gboolean {
        auto &self = *static_cast<Seat *>(data);
        self.state_timeout = 0; self.state_wait = StateWait::None;
        self.owner.trace(self, "state_timeout");
        self.expected_text = self.observed_text;
        ++self.owner.state_timeouts;
        self.schedule_flush();
        return G_SOURCE_REMOVE;
    }, this);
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
        if (state_wait == StateWait::Commit) { owner.flush(); return; }
        while (!outgoing.empty() && outgoing.front().kind != Packet::Kind::Commit) {
            if (outgoing.front().kind == Packet::Kind::Key && outgoing.front().d && state_wait == StateWait::Commit) {
                owner.flush(); return;
            }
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
                        if (packet.d) {
                            owner.trace(*this, "raw_edit", static_cast<std::uint32_t>(packet.edit));
                            predict_key(packet);
                            pending_key_text = expected_text;
                            // An edit sequence can return to an earlier value
                            // (e.g. Backspace then reinsertion). Such metadata
                            // cannot prove that all queued edits were applied.
                            raw_final_unique = expected_text.known && raw_states.size() < max_text_bytes &&
                                raw_states.emplace(std::hash<std::string_view>{}(expected_text.text), expected_text.cursor, expected_text.anchor).second;
                            await_application(StateWait::Key);
                        }
                    }
                    break;
                case Packet::Kind::Commit: break;
            }
        }
        if (state_wait == StateWait::Key) { owner.flush(); return; }
        const auto delay = focus_guard_until - g_get_monotonic_time();
        if (delay > 0) {
            if (!focus_source) focus_source = g_timeout_add(static_cast<guint>((delay + 999) / 1000), +[](gpointer data) -> gboolean {
                auto &self = *static_cast<Seat *>(data);
                self.focus_source = 0; self.schedule_flush();
                return G_SOURCE_REMOVE;
            }, this);
            owner.flush(); return;
        }
        auto next = std::make_unique<Frame>();
        while (!outgoing.empty() && outgoing.front().kind == Packet::Kind::Commit &&
               next->text.size() + outgoing.front().result.committed.size() <= max_text_bytes) {
            next->text += outgoing.front().result.committed;
            next->records.push_back(std::move(outgoing.front().result));
            outgoing.pop_front();
        }
        if (!dirty && next->text.empty()) { owner.flush(); return; }
        next->recover_preedit = recovery_pending;
        recovery_pending = false;
        if (outgoing.empty()) {
            next->preedit = session.preedit();
            next->cursor = static_cast<std::int32_t>(session.converted().size() + session.cursor());
        }
        dirty = false;
        frame = std::move(next);
    }
    frame->serial = serial;
    owner.trace(*this, "frame_send", static_cast<std::uint32_t>(frame->text.size()));
    if (!frame->text.empty()) zwp_input_method_v2_commit_string(method, frame->text.c_str());
    // An empty preedit can delete a selection. A freshly attached worker must
    // preserve selected application text rather than treating it as its own.
    if (!frame->preedit.empty() || !frame->text.empty() || surrounding_cursor == surrounding_anchor) {
        // On worker recovery Chromium may have reset its protocol cache while
        // keeping old DOM preedit. Hidden cursor distinguishes cancellation
        // from its cached (empty, 0, 0) state. Normal activation stays unchanged.
        const auto cursor = frame->recover_preedit && frame->preedit.empty() ? -1 : frame->cursor;
        zwp_input_method_v2_set_preedit_string(method, frame->preedit.c_str(), cursor, cursor);
    }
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
            self.owner.trace(self, "frame_retry");
            ++self.owner.retries;
        } else {
            self.owner.trace(self, "frame_accepted");
            self.owner.commits += self.frame->records.size();
            for (const auto &record : self.frame->records) self.owner.learn(record);
            if (!self.frame->text.empty()) {
                self.await_application(StateWait::Commit);
            }
            self.frame.reset();
        }
        if (self.frame || self.dirty || !self.outgoing.empty()) self.schedule_flush();
    }};
    wl_callback_add_listener(ack, &listener, this);
    owner.flush();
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
    const auto key = composition_key(symbol, character, session.composing());
    auto result = session.handle(key, static_cast<char>(character));
    if (result.consumed) { publish(result); return true; }
    auto punctuation_text = chinese_punctuation(character, last_digit && !session.composing(), single_quote, double_quote);
    if (punctuation_text.empty() && character >= 0x20 && character != 0x7f) {
        char literal[16]{};
        const auto length = xkb_state_key_get_utf8(state, code + 8, literal, sizeof(literal));
        if (length > 0 && length < static_cast<int>(sizeof(literal))) punctuation_text.assign(literal, static_cast<std::size_t>(length));
    }
    if (!punctuation_text.empty()) {
        const bool selected_prefix = !session.converted().empty();
        const bool had_input = session.composing();
        const auto finalized = session.finalize();
        const auto &converted = finalized.committed;
        if (had_input && !selected_prefix && finalized.learning_query.empty() && character < 128) punctuation_text.assign(1, static_cast<char>(character));
        KeyResult commit{true, converted + punctuation_text, false, finalized.learning_query};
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
        const auto character = state ? xkb_state_key_get_utf32(state, code + 8) : 0;
        if (!consumed && character >= 0x20) last_digit = character >= '0' && character <= '9';
        else if (symbol == XKB_KEY_BackSpace || symbol == XKB_KEY_Delete) last_digit = false;
        down[code] = consumed;
        if (consumed) { ++owner.consumed; start_repeat(code); }
        else { ++owner.forwarded; forward_key(time, code, pressed); }
    }
    owner.flush();
}

int Frontend::run() {
    display = wl_display_connect(nullptr);
    if (!display) { std::cerr << "Cannot connect to Wayland display\n"; return temporary_start_failure; }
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
            } else if (std::strcmp(name, wl_compositor_interface.name) == 0 && version >= 4) {
                self.compositor = static_cast<wl_compositor *>(wl_registry_bind(registry, id, &wl_compositor_interface, std::min(version, 6u)));
            } else if (std::strcmp(name, wl_shm_interface.name) == 0) {
                self.shm = static_cast<wl_shm *>(wl_registry_bind(registry, id, &wl_shm_interface, 1));
                static const wl_shm_listener listener = {.format = +[](void *, wl_shm *, std::uint32_t) {}};
                wl_shm_add_listener(self.shm, &listener, &self);
            } else if (std::strcmp(name, wl_output_interface.name) == 0) {
                auto output = std::make_unique<Output>(); output->owner = &self; output->id = id;
                output->output = static_cast<wl_output *>(wl_registry_bind(registry, id, &wl_output_interface, std::min(version, 4u)));
                static const wl_output_listener listener = {
                    .geometry = +[](void *data, wl_output *, std::int32_t, std::int32_t, std::int32_t, std::int32_t,
                                    std::int32_t, const char *, const char *, std::int32_t transform) { static_cast<Output *>(data)->transform = transform; },
                    .mode = +[](void *data, wl_output *, std::uint32_t flags, std::int32_t width, std::int32_t height, std::int32_t) {
                        auto &self = *static_cast<Output *>(data); if (flags & WL_OUTPUT_MODE_CURRENT) { self.width = width; self.height = height; }
                    },
                    .done = +[](void *data, wl_output *) { static_cast<Output *>(data)->owner->update_outputs(); },
                    .scale = +[](void *data, wl_output *, std::int32_t scale) { static_cast<Output *>(data)->scale = std::max(1, scale); },
#ifdef WL_OUTPUT_NAME_SINCE_VERSION
                    .name = +[](void *, wl_output *, const char *) {},
#endif
#ifdef WL_OUTPUT_DESCRIPTION_SINCE_VERSION
                    .description = +[](void *, wl_output *, const char *) {},
#endif
                };
                wl_output_add_listener(output->output, &listener, output.get());
                self.outputs.emplace(output->output, std::move(output));
            } else if (std::strcmp(name, wl_seat_interface.name) == 0 && version >= 5) {
                auto seat = std::make_unique<Seat>(self, static_cast<wl_seat *>(wl_registry_bind(registry, id, &wl_seat_interface, std::min(version, 7u))), id);
                if (self.running) { seat->initialize(); seat->setup_popup(); }
                self.seats.push_back(std::move(seat));
            }
        },
        .global_remove = +[](void *data, wl_registry *, std::uint32_t id) {
            auto &self = *static_cast<Frontend *>(data);
            for (const auto &seat : self.seats) if (seat->registry_id == id) self.stop(1, "Wayland seat was removed");
            for (auto it = self.outputs.begin(); it != self.outputs.end(); ++it) if (it->second->id == id) {
                auto *output = it->first;
                self.outputs.erase(it);
                for (const auto &seat : self.seats) if (seat->popup) seat->popup->remove_output(output);
                if (wl_proxy_get_version(reinterpret_cast<wl_proxy *>(output)) >= 3) wl_output_release(output);
                else wl_output_destroy(output);
                break;
            }
        }
    };
    wl_registry_add_listener(registry, &listener, this);
    if (wl_display_roundtrip(display) < 0) return temporary_start_failure;
    if (!manager || !virtual_manager || !compositor || !shm || seats.empty()) { std::cerr << "Required Wayland input protocols or seat are unavailable\n"; return 3; }
    for (auto &seat : seats) seat->initialize();
    if (wl_display_roundtrip(display) < 0 || exit_code) return exit_code ? exit_code : temporary_start_failure;
    for (auto &seat : seats) seat->setup_popup();
    if (options.xim) {
#if SPINEL_HAS_XIM
        xim = std::make_unique<XimFrontend>(dictionary, Preferences{options.page_size, options.shift_switch, options.light}, options.chinese, [&] { control_changed(); });
        std::string error;
        if (!xim->start(error)) { std::cerr << "Cannot start XIM: " << error << '\n'; return 1; }
#else
        std::cerr << "XIM is not enabled in this build\n"; return 1;
#endif
    }
    if (options.control_bus) {
        control = std::make_unique<ControlServer>([&] { return control_state(); }, [&](bool chinese) {
            options.chinese = chinese;
#if SPINEL_HAS_XIM
            if (xim) xim->set_chinese(chinese);
#endif
            for (const auto &seat : seats) seat->publish(seat->session.set_chinese(chinese));
            control_changed();
        }, [&](const Preferences &preferences, std::string &error) {
            if (!save_preferences(options.preferences_path, preferences, error)) return false;
            options.page_size = preferences.page_size; options.shift_switch = preferences.shift_switch; options.light = preferences.light;
#if SPINEL_HAS_XIM
            if (xim) xim->set_preferences(preferences);
#endif
            for (const auto &seat : seats) {
                seat->shift_tap = false;
                seat->session.set_page_size(preferences.page_size);
                seat->popup->set_light(preferences.light);
                seat->update_popup();
            }
            control_changed(); return true;
        }, [&] { stop(1, "Input control bus connection closed"); }, [&] { stop(0, nullptr); });
        std::string error;
        bool temporary = false;
        if (!control->start(error, temporary)) {
            std::cerr << "Cannot start input control: " << error << '\n';
            return temporary ? temporary_start_failure : 1;
        }
        control_changed();
    }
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
    if (options.ready_fd >= 0) {
        ssize_t result;
        do { result = write(options.ready_fd, "R", 1); } while (result < 0 && errno == EINTR);
        close(options.ready_fd);
        if (result != 1) { std::cerr << "Cannot notify input service readiness\n"; return 1; }
    }
    g_main_loop_run(loop);
    for (const auto &seat : seats) trace(*seat, "stopped");
    if (trace_flow) dump_flow();
    while (!learning.empty()) {
        const auto entry = std::move(learning.front()); learning.pop_front();
        std::string error;
        if (personal && !personal->record_many(entry.query, entry.text, entry.count, error)) std::cerr << "Cannot save learning: " << error << '\n';
    }
    std::cerr << "Input service stopped: consumed=" << consumed << " forwarded=" << forwarded << " commits=" << commits << " serial_retries=" << retries << " state_timeouts=" << state_timeouts << " learning_dropped=" << learning_dropped
              << " external_resets=" << external_resets << " canceled_commits=" << canceled_commits
              << " context_resets=" << context_resets << " context_canceled_commits=" << context_canceled_commits << '\n';
    return exit_code;
}

}  // namespace

int run_wayland(const Dictionary &dictionary, UserDictionary *personal, const WaylandOptions &options) {
    Frontend frontend(dictionary, personal, options);
    return frontend.run();
}

}  // namespace spinel::ime
