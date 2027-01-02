#include "wayland_internal.hpp"
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <thread>

extern char **environ;

namespace spinel::ime::wayland_detail {

Seat::Seat(Frontend &parent, wl_seat *surface_seat, std::uint32_t id)
    : owner(parent), seat(surface_seat),
      decoder(parent.dictionary, parent.personal, parent.options.english_lexicon, parent.options.fuzzy_pinyin, parent.options.bigrams),
      session(decoder, parent.options.page_size), magic(parent.options.page_size), registry_id(id) {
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
    if (alive) alive->store(false);
    if (magic_ai_gen) magic_ai_gen->fetch_add(1);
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
    if (active && !private_input() && !voice_hint.empty()) {
        view.preedit = voice_hint;
        view.cursor = view.preedit.size();
        view.plain_rows = true;
        if (!voice_preview.empty()) {
            std::vector<std::string> lines;
            std::string current;
            std::size_t codepoints = 0;
            for (std::size_t i = 0; i < voice_preview.size(); ) {
                const unsigned char ch = static_cast<unsigned char>(voice_preview[i]);
                if (ch == '\r') { ++i; continue; }
                if (ch == '\n') {
                    if (!current.empty()) { lines.push_back(std::move(current)); current.clear(); codepoints = 0; }
                    ++i;
                    continue;
                }
                std::size_t step = 1;
                if ((ch & 0xE0) == 0xC0) step = 2;
                else if ((ch & 0xF0) == 0xE0) step = 3;
                else if ((ch & 0xF8) == 0xF0) step = 4;
                if (i + step > voice_preview.size()) step = voice_preview.size() - i;
                current.append(voice_preview, i, step);
                i += step;
                ++codepoints;
                if (codepoints >= 26) {
                    lines.push_back(std::move(current));
                    current.clear();
                    codepoints = 0;
                }
            }
            if (!current.empty()) lines.push_back(std::move(current));
            if (lines.size() > 3) {
                lines.erase(lines.begin(), lines.end() - 3);
                lines.front().insert(0, "…");
            }
            view.words = std::move(lines);
            view.selected = 0;
        } else {
            view.words = {"Esc 取消 · 其他组合键照常使用"};
            view.selected = static_cast<std::size_t>(-1);
        }
        popup->update(std::move(view));
        return;
    }
    if (active && !bypass() && session.chinese()) {
        if (magic.active()) {
            view.preedit = magic.preedit();
            view.cursor = magic.cursor();
            view.revision = magic.revision();
            view.words = magic.candidate_page_labels();
            view.selected = magic.selected_in_page();
            view.previous = magic.has_previous_page();
            view.next = magic.has_next_page();
            popup->update(std::move(view));
            return;
        }
        view.preedit = session.preedit();
    }
    view.cursor = session.converted().size() + session.cursor();
    view.revision = session.revision();
    const auto page = session.candidate_page();
    for (const auto &candidate : page) view.words.push_back(candidate.text);
    view.selected = session.selected() - session.page() * owner.options.page_size;
    view.previous = session.page() > 0;
    view.next = (session.page() + 1) * owner.options.page_size < session.candidates().size();
    popup->update(std::move(view));
}

void Seat::apply_magic_action(const MagicAction &act) {
    if (!act.consumed) return;
    if (!act.committed.empty()) {
        publish(KeyResult{true, act.committed, false});
    } else {
        publish(KeyResult{true, {}, false});
    }
    if (act.trigger_ai && !act.ai_query.empty()) {
        launch_magic_ai_async(act.ai_mode, act.ai_query, act.ai_generation);
    }
}

void Seat::launch_magic_ai_async(const std::string &mode, const std::string &query, std::uint64_t gen) {
    auto seat_alive = alive;
    auto seat_ai_gen = magic_ai_gen;
    if (seat_ai_gen) seat_ai_gen->store(gen);
    Seat *seat_ptr = this;
    std::thread([seat_alive, seat_ai_gen, seat_ptr, mode, query, gen]() {
        int in_pipe[2]{-1, -1};
        int pipefd[2]{-1, -1};
        std::vector<std::string> lines;
        std::string err_hint;
        if (::pipe2(in_pipe, O_CLOEXEC) != 0) {
            err_hint = "创建 AI 输入管道失败";
        } else if (::pipe2(pipefd, O_CLOEXEC) != 0) {
            ::close(in_pipe[0]);
            ::close(in_pipe[1]);
            err_hint = "创建 AI 管道失败";
        } else {
            posix_spawn_file_actions_t actions{};
            posix_spawn_file_actions_init(&actions);
            posix_spawn_file_actions_adddup2(&actions, in_pipe[0], STDIN_FILENO);
            posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
            posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDERR_FILENO);

            const char *bin = (::access("/usr/local/bin/spinel-agent-ctl", X_OK) == 0)
                ? "/usr/local/bin/spinel-agent-ctl"
                : "spinel-agent-ctl";
            char *const spawn_argv[] = {
                const_cast<char *>("spinel-agent-ctl"),
                const_cast<char *>("ime-magic"),
                const_cast<char *>("--mode"),
                const_cast<char *>(mode.c_str()),
                const_cast<char *>("--query-stdin"),
                nullptr
            };
            pid_t pid = -1;
            const int sp_rc = ::posix_spawnp(&pid, bin, &actions, nullptr, spawn_argv, environ);
            posix_spawn_file_actions_destroy(&actions);
            ::close(in_pipe[0]);
            ::close(pipefd[1]);

            if (sp_rc == 0 && pid > 0) {
                std::size_t woff = 0;
                const std::size_t wlen = std::min<std::size_t>(query.size(), 16384);
                while (woff < wlen) {
                    ssize_t wn = ::write(in_pipe[1], query.data() + woff, wlen - woff);
                    if (wn > 0) woff += static_cast<std::size_t>(wn);
                    else if (wn < 0 && errno == EINTR) continue;
                    else break;
                }
                ::close(in_pipe[1]);

                std::string raw;
                const auto deadline = g_get_monotonic_time() + 9000000;
                char buf[1024];
                while (g_get_monotonic_time() < deadline && raw.size() < 16384) {
                    struct pollfd pfd{pipefd[0], POLLIN, 0};
                    int prc = ::poll(&pfd, 1, 200);
                    if (prc > 0 && (pfd.revents & (POLLIN | POLLHUP))) {
                        ssize_t n = ::read(pipefd[0], buf, sizeof(buf));
                        if (n <= 0) break;
                        raw.append(buf, static_cast<std::size_t>(n));
                    } else if (prc < 0 && errno != EINTR) {
                        break;
                    }
                    if (!seat_alive->load() || (seat_ai_gen && seat_ai_gen->load() != gen)) break;
                }
                ::close(pipefd[0]);
                int st = 0;
                if (::waitpid(pid, &st, WNOHANG) == 0) {
                    ::kill(pid, SIGKILL);
                    ::waitpid(pid, &st, 0);
                    if (raw.empty()) err_hint = "请求 Spinel AI 超时";
                }
                if (!seat_alive->load() || (seat_ai_gen && seat_ai_gen->load() != gen)) return;

                std::size_t pos = 0;
                while (pos < raw.size()) {
                    std::size_t nl = raw.find('\n', pos);
                    std::string ln = (nl == std::string::npos) ? raw.substr(pos) : raw.substr(pos, nl - pos);
                    if (!ln.empty() && ln.back() == '\r') ln.pop_back();
                    if (!ln.empty()) {
                        if (ln.rfind("ERR:", 0) == 0) err_hint = ln.substr(4);
                        else lines.push_back(ln);
                    }
                    if (nl == std::string::npos) break;
                    pos = nl + 1;
                }
            } else {
                ::close(in_pipe[1]);
                ::close(pipefd[0]);
                err_hint = "无法启动 spinel-agent-ctl";
            }
        }

        struct UiResult {
            std::shared_ptr<std::atomic<bool>> alive;
            Seat *seat;
            std::uint64_t gen;
            std::vector<std::string> lines;
            std::string err_hint;
        };
        auto *ctx = new UiResult{seat_alive, seat_ptr, gen, std::move(lines), std::move(err_hint)};
        g_idle_add(+[](gpointer d) -> gboolean {
            std::unique_ptr<UiResult> res(static_cast<UiResult *>(d));
            if (res->alive && res->alive->load() && res->seat) {
                res->seat->magic.apply_async_ai_results(res->gen, res->lines, res->err_hint);
                res->seat->publish(KeyResult{true, {}, false});
                res->seat->owner.flush();
            }
            return G_SOURCE_REMOVE;
        }, ctx);
    }).detach();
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
            if (self.magic.active()) {
                const auto hit = self.popup->hit(self.pointer_x, self.pointer_y, self.magic.revision());
                if (hit == -2) self.apply_magic_action(self.magic.handle_page(-1));
                else if (hit == -3) self.apply_magic_action(self.magic.handle_page(+1));
                else if (hit >= 0 && hit < 9) self.apply_magic_action(self.magic.handle_click(static_cast<std::size_t>(hit)));
                return;
            }
            const auto hit = self.popup->hit(self.pointer_x, self.pointer_y, self.session.revision());
            if (hit == -2) self.publish(self.session.handle(Key::PreviousPage));
            else if (hit == -3) self.publish(self.session.handle(Key::NextPage));
            else if (hit >= 0 && hit < 9) self.publish(self.session.handle(Key::Digit, static_cast<char>('1' + hit)));
        },
        .axis = +[](void *data, wl_pointer *, std::uint32_t, std::uint32_t axis, wl_fixed_t value) {
            auto &self = *static_cast<Seat *>(data);
            if (!self.pointer_focus || axis != WL_POINTER_AXIS_VERTICAL_SCROLL) return;
            self.scroll += wl_fixed_to_double(value);
            if (self.magic.active()) {
                if (self.scroll >= 10) { self.apply_magic_action(self.magic.handle_page(+1)); self.scroll -= 10; }
                else if (self.scroll <= -10) { self.apply_magic_action(self.magic.handle_page(-1)); self.scroll += 10; }
                return;
            }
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

void Seat::release_grab(bool preserve_passthrough) {
    cancel_voice();
    owner.trace(*this, "release_context");
    stop_repeat();
    Frontend::remove_source(keys_source); keys_source = 0; incoming.clear();
    clear_state_wait();
    Frontend::remove_source(focus_source); focus_source = 0;
    Frontend::remove_source(flush_source); flush_source = 0;
    if (ack) { wl_callback_destroy(ack); ack = nullptr; }
    frame.reset();
    // Converted text belongs to the old context. Already-routed raw keyboard
    // events belong to the seat and must survive toolkit focus transitions
    // (e.g. Escape from search, followed immediately by Ctrl+V).
    if (preserve_passthrough) for (const auto &packet : outgoing)
        if (packet.kind != Packet::Kind::Commit) send_passthrough(packet);
    outgoing.clear(); dirty = false;
    modifiers_known = false;
    observed_text.clear(); expected_text.clear(); pending_key_text.clear(); raw_baseline.clear(); raw_insertions.clear(); raw_states.clear();
    if (keyboard && virtual_ready) {
        const auto now = static_cast<std::uint32_t>(g_get_monotonic_time() / 1000);
        for (const auto code : emulated_down) zwp_virtual_keyboard_v1_key(keyboard, now, code, WL_KEYBOARD_KEY_STATE_RELEASED);
        // Release depressed/latched modifiers while preserving locked state (CapsLock/NumLock) and layout group.
        zwp_virtual_keyboard_v1_modifiers(keyboard, 0, 0, last_modifiers[2], last_modifiers[3]);
    }
    emulated_down.clear();
    down.clear();
    shift_tap = false;
    if (grab) { zwp_input_method_keyboard_grab_v2_release(grab); grab = nullptr; }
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
        xim = std::make_unique<XimFrontend>(dictionary, Preferences{options.page_size, options.shift_switch, options.light, options.fuzzy_pinyin}, options.chinese, [&] { control_changed(); });
        std::string error;
        if (!xim->start(error)) { std::cerr << "Cannot start XIM: " << error << '\n'; return 1; }
#else
        std::cerr << "XIM is not enabled in this build\n"; return 1;
#endif
    }
    voice_ready = voice_key_ready(options.preferences_path, options.voice);
    if (options.control_bus) {
        control = std::make_unique<ControlServer>([&] { return control_state(); }, [&](bool chinese) {
            options.chinese = chinese;
#if SPINEL_HAS_XIM
            if (xim) xim->set_chinese(chinese);
#endif
            for (const auto &seat : seats) {
                seat->cancel_voice();
                seat->magic.clear();
                if (seat->magic_ai_gen) seat->magic_ai_gen->fetch_add(1);
                seat->publish(seat->session.set_chinese(chinese));
            }
            control_changed();
        }, [&](const Preferences &preferences, std::string &error) {
            if (!save_preferences(options.preferences_path, preferences, error)) return false;
            options.page_size = preferences.page_size; options.shift_switch = preferences.shift_switch;
            options.light = preferences.light; options.fuzzy_pinyin = preferences.fuzzy_pinyin;
            options.voice = preferences.voice;
            voice_ready = voice_key_ready(options.preferences_path, options.voice);
#if SPINEL_HAS_XIM
            if (xim) xim->set_preferences(preferences);
#endif
            for (const auto &seat : seats) {
                seat->cancel_voice();
                seat->shift_tap = false;
                seat->decoder.set_fuzzy_pinyin(preferences.fuzzy_pinyin);
                seat->session.set_page_size(preferences.page_size);
                seat->magic.set_page_size(preferences.page_size);
                seat->popup->set_light(preferences.light);
                seat->update_popup();
            }
            control_changed(); return true;
        }, [&] { stop(1, "Input control bus connection closed"); }, [&] { stop(0, nullptr); },
        [&](const std::string &key, std::string &error) {
            for (const auto &seat : seats) seat->cancel_voice();
            const bool ok = save_voice_key(options.preferences_path, options.voice, key, error);
            voice_ready = voice_key_ready(options.preferences_path, options.voice);
            return ok;
        },
        [&](const std::string &path, std::string &error) {
            std::filesystem::path target = path;
            if (target.empty()) {
                const char *data = std::getenv("XDG_DATA_HOME"), *home = std::getenv("HOME");
                std::filesystem::path merged;
                if (data && *data) merged = std::filesystem::path(data) / "spinel-ime/dictionaries/merged.spindict";
                else if (home && *home) merged = std::filesystem::path(home) / ".local/share/spinel-ime/dictionaries/merged.spindict";
                std::error_code ec;
                if (!merged.empty() && std::filesystem::is_regular_file(merged, ec) && !ec) target = merged;
                else target = options.system_dictionary_path;
            }
            if (target.empty()) { error = "未指定有效词库路径"; return false; }
            Dictionary next;
            const auto loaded = next.load_binary(target);
            if (!loaded.ok) { error = loaded.error.empty() ? "无法加载词库文件" : loaded.error; return false; }
            for (const auto &seat : seats) {
                seat->session.focus_out();
                seat->update_popup();
            }
            dictionary = std::move(next);
            control_changed();
            return true;
        },
        [&](std::string &error) {
            learning.clear();
            if (learning_source) {
                remove_source(learning_source);
                learning_source = 0;
            }
            if (options.bigrams) options.bigrams->clear_session_pairs();
            if (!personal) {
                control_changed();
                return true;
            }
            const bool ok = personal->clear(error);
            control_changed();
            return ok;
        });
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

}  // namespace spinel::ime::wayland_detail

namespace spinel::ime {

int run_wayland(Dictionary &dictionary, UserDictionary *personal, const WaylandOptions &options) {
    wayland_detail::Frontend frontend(dictionary, personal, options);
    return frontend.run();
}

}  // namespace spinel::ime
