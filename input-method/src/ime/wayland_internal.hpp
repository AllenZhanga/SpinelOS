#pragma once

// Private frontend state shared by the protocol, keyboard and text-sync units.
#include "wayland_frontend.hpp"
#include "bigram_model.hpp"
#include "text_state.hpp"
#include "supervisor.hpp"
#include "session.hpp"
#include "magic_commands.hpp"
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
#include <atomic>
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
#include <utility>

namespace spinel::ime::wayland_detail {

struct Frontend;

struct Output {
    Frontend *owner = nullptr;
    wl_output *output = nullptr;
    std::uint32_t id = 0;
    int scale = 1, width = 1280, height = 720, transform = 0;
};


struct Seat {
    struct KeymapFile {
        int fd = -1;
        ~KeymapFile() { if (fd >= 0) close(fd); }
    };
    struct Packet {
        enum class Kind { Keymap, Modifiers, Key, Commit } kind;
        enum class Edit { Unknown, Insert, Backspace, Delete, Left, Right, Home, End, Clipboard } edit = Edit::Unknown;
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
    MagicSession magic;
    std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
    std::shared_ptr<std::atomic<std::uint64_t>> magic_ai_gen = std::make_shared<std::atomic<std::uint64_t>>(0);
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
    bool only_insertions = false, rebased_insertions = false, clipboard_edit = false;
    bool raw_final_unique = false;
    std::set<std::tuple<std::size_t, std::size_t, std::size_t>> raw_states;
    std::uint32_t registry_id = 0, serial = 0, hints = 0, purpose = 0;
    std::uint32_t pending_hints = 0, pending_purpose = 0;
    bool active = false, pending_active = false, pending_reset = false, pending_external = false;
    bool shift_tap = false, single_quote = false, double_quote = false;
    std::uint32_t shift_time = 0, repeat_key = 0;
    int repeat_rate = 25, repeat_delay = 600;
    guint repeat_source = 0;
    VoiceInput voice;
    guint voice_timer = 0, voice_hint_timer = 0;
    std::uint32_t voice_code = 0, voice_time = 0;
    bool voice_armed = false, voice_recording = false, voice_deferred = false;
    std::string voice_hint;
    std::string voice_preview;
    bool handle_voice_key(std::uint32_t time, std::uint32_t code, std::uint32_t pressed);
    void cancel_voice();
    void show_voice_hint(std::string hint, bool transient = false);

    Seat(Frontend &parent, wl_seat *seat, std::uint32_t id);
    ~Seat();
    void initialize();
    void setup_popup();
    void setup_pointer();
    void update_popup();
    void done();
    void release_grab(bool preserve_passthrough = false);
    void cancel_text();
    void stop_repeat();
    void start_repeat(std::uint32_t code);
    void set_keymap(std::uint32_t format, int fd, std::uint32_t size);
    void queue_input(Input input);
    void key(std::uint32_t time, std::uint32_t code, std::uint32_t pressed);
    bool process_symbol(std::uint32_t code);
    void apply_magic_action(const MagicAction &act);
    void launch_magic_ai_async(const std::string &mode, const std::string &query, std::uint64_t gen);
    void publish(const KeyResult &result);
    void enqueue(Packet packet);
    void schedule_flush();
    void await_application(StateWait kind);
    void clear_state_wait();
    void flush_packets();
    void forward_key(std::uint32_t time, std::uint32_t code, std::uint32_t pressed);
    void send_passthrough(const Packet &packet);
    void predict_key(const Packet &packet);
    bool bypass() const;
    bool private_input() const;
};

struct Frontend {
    WaylandOptions options;
    UserDictionary *personal;
    Dictionary &dictionary;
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
    bool voice_ready = false;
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

    Frontend(Dictionary &dictionary, UserDictionary *user, const WaylandOptions &settings)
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
        if (!result.committed.empty() && options.bigrams && !result.prev_committed.empty()) {
            options.bigrams->record_session_pair(result.prev_committed, result.committed);
        }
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
        result.preferences = {options.page_size, options.shift_switch, options.light, options.fuzzy_pinyin};
        result.preferences.voice = options.voice;
        result.voice_ready = voice_ready;
        result.dictionary_entries = dictionary.size();
        result.personal_entries = personal ? personal->size() : 0;
        return result;
    }
    void control_changed() {
        reported_mode = control_state().chinese;
        if (control) control->changed();
    }
    void update_outputs() { for (const auto &seat : seats) if (seat->popup) seat->popup->refresh_outputs(); }
};

}  // namespace spinel::ime::wayland_detail
