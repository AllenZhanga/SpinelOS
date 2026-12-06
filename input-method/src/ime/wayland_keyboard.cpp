#include "wayland_internal.hpp"

namespace spinel::ime::wayland_detail {

void Seat::stop_repeat() { Frontend::remove_source(repeat_source); repeat_source = 0; }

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
                        if (self.voice_deferred && self.voice_armed && self.state &&
                            (xkb_state_serialize_mods(self.state, XKB_STATE_MODS_DEPRESSED) != input.a ||
                             xkb_state_serialize_mods(self.state, XKB_STATE_MODS_LATCHED) != input.b)) self.cancel_voice();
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

void Seat::send_passthrough(const Packet &packet) {
    if (!keyboard) return;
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
        const auto lower = xkb_keysym_to_lower(symbol);
        const bool clipboard = !modified(XKB_MOD_NAME_ALT) && !modified(XKB_MOD_NAME_LOGO) &&
            ((modified(XKB_MOD_NAME_CTRL) && (lower == XKB_KEY_v || lower == XKB_KEY_x)) ||
             (!modified(XKB_MOD_NAME_CTRL) && packet.extend && (symbol == XKB_KEY_Insert || symbol == XKB_KEY_Delete)));
        if (clipboard) { packet.d = 1; packet.edit = Packet::Edit::Clipboard; }
        if (!clipboard && !modified(XKB_MOD_NAME_CTRL) && !modified(XKB_MOD_NAME_ALT) && !modified(XKB_MOD_NAME_LOGO)) {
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

bool Seat::process_symbol(std::uint32_t code) {
    if (!state || !active || bypass()) return false;
    const auto symbol = xkb_state_key_get_one_sym(state, code + 8);
    const auto modifier = [&](const char *name) { return xkb_state_mod_name_is_active(state, name, XKB_STATE_MODS_EFFECTIVE) > 0; };
    if (modifier(XKB_MOD_NAME_CTRL) && !modifier(XKB_MOD_NAME_ALT) && !modifier(XKB_MOD_NAME_LOGO) && symbol == XKB_KEY_space) {
        magic.clear();
        if (magic_ai_gen) magic_ai_gen->fetch_add(1);
        publish(session.set_chinese(!session.chinese()));
        return true;
    }
    if (modifier(XKB_MOD_NAME_CTRL) || modifier(XKB_MOD_NAME_ALT) || modifier(XKB_MOD_NAME_LOGO) || modifier(XKB_MOD_NAME_CAPS)) {
        if (magic.active()) {
            std::string raw = magic.buffer();
            magic.clear();
            if (magic_ai_gen) magic_ai_gen->fetch_add(1);
            publish({true, std::move(raw), false});
        }
        if (session.composing()) publish(session.handle(Key::Enter));
        return false;
    }
    if (!session.chinese()) return false;
    const auto character = xkb_state_key_get_utf32(state, code + 8);
    if (magic.active()) {
        MagicAction act;
        switch (symbol) {
            case XKB_KEY_Escape:
                act = magic.handle_escape();
                if (magic_ai_gen) magic_ai_gen->fetch_add(1);
                break;
            case XKB_KEY_BackSpace: act = magic.handle_backspace(); break;
            case XKB_KEY_Return: case XKB_KEY_KP_Enter: act = magic.handle_enter(); break;
            case XKB_KEY_Tab: case XKB_KEY_ISO_Left_Tab: act = magic.handle_tab(); break;
            case XKB_KEY_space: act = magic.handle_space(); break;
            case XKB_KEY_Up: act = magic.handle_nav(-1); break;
            case XKB_KEY_Down: act = magic.handle_nav(+1); break;
            case XKB_KEY_Page_Up: act = magic.handle_page(-1); break;
            case XKB_KEY_Page_Down: act = magic.handle_page(+1); break;
            default: {
                char literal[16]{};
                const int len = xkb_state_key_get_utf8(state, code + 8, literal, sizeof(literal));
                if (len > 0 && len < static_cast<int>(sizeof(literal)) &&
                    !(len == 1 && static_cast<unsigned char>(literal[0]) < 0x20)) {
                    act = magic.handle_utf8(std::string(literal, static_cast<std::size_t>(len)));
                } else {
                    act.consumed = true;
                }
                break;
            }
        }
        apply_magic_action(act);
        return true;
    }
    if (!session.composing() && !magic.active() && character == '/' && magic.try_start('/')) {
        publish({true, {}, false});
        return true;
    }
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
    const bool voice_consumed = handle_voice_key(time, code, pressed);
    const auto symbol = state ? xkb_state_key_get_one_sym(state, code + 8) : XKB_KEY_NoSymbol;
    const bool shift = symbol == XKB_KEY_Shift_L || symbol == XKB_KEY_Shift_R;
    if (pressed == WL_KEYBOARD_KEY_STATE_RELEASED) {
        if (repeat_source && repeat_key == code) stop_repeat();
        const auto route = down.find(code);
        const bool consumed = route != down.end() && route->second;
        if (!consumed) forward_key(time, code, pressed);
        down.erase(code);
        if (shift && shift_tap && time - shift_time < 400 && owner.options.shift_switch) {
            magic.clear();
            if (magic_ai_gen) magic_ai_gen->fetch_add(1);
            publish(session.set_chinese(!session.chinese()));
        }
        if (shift) shift_tap = false;
    } else {
        stop_repeat();
        if (shift) { shift_tap = down.empty(); shift_time = time; }
        else shift_tap = false;
        const bool consumed = voice_consumed || (!shift && process_symbol(code));
        const auto character = state ? xkb_state_key_get_utf32(state, code + 8) : 0;
        if (!consumed && character >= 0x20) last_digit = character >= '0' && character <= '9';
        else if (symbol == XKB_KEY_BackSpace || symbol == XKB_KEY_Delete) last_digit = false;
        down[code] = consumed;
        if (consumed) { ++owner.consumed; start_repeat(code); }
        else { ++owner.forwarded; forward_key(time, code, pressed); }
    }
    owner.flush();
}


}  // namespace spinel::ime::wayland_detail
