#include "wayland_internal.hpp"

namespace spinel::ime::wayland_detail {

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
        if (session.composing() || magic.active()) focus_guard_until = g_get_monotonic_time() + 100000;
        release_grab(true);
        magic.clear();
        if (magic_ai_gen) magic_ai_gen->fetch_add(1);
        session.focus_out();
        have_surrounding = false;
        cleared = true;
    } else if ((external_change && !own_key_change) || was_private != private_input()) {
        cancel_voice();
        cancel_text();
        magic.clear();
        if (magic_ai_gen) magic_ai_gen->fetch_add(1);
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
            if (state_wait == StateWait::Key && clipboard_edit) owner.trace(*this, "clipboard_state",
                static_cast<std::uint32_t>(observed_text.text.size() | (raw_baseline.text.size() << 12)) |
                (pending_external ? 1u << 24 : 0) | (raw_baseline.known ? 1u << 25 : 0));
            if (state_wait == StateWait::Key && observed_text.known &&
                ((raw_final_unique && expected_text.matches_edit(observed_text)) ||
                 (clipboard_edit && raw_baseline.known && pending_external && !delayed_key_change &&
                  !raw_baseline.matches(observed_text)))) clear_state_wait();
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
        const std::string &full = result.committed;
        std::size_t off = 0;
        while (off < full.size()) {
            std::size_t end = std::min(full.size(), off + max_text_bytes);
            if (end < full.size()) {
                // Step back to a UTF-8 codepoint boundary so multibyte chars are never split.
                std::size_t boundary = end;
                while (boundary > off &&
                       (static_cast<unsigned char>(full[boundary]) & 0xC0u) == 0x80u) {
                    --boundary;
                }
                if (boundary > off) end = boundary;
            }
            Packet packet{Packet::Kind::Commit};
            packet.result = result;
            packet.result.committed = full.substr(off, end - off);
            if (private_input() || end < full.size()) {
                packet.result.learning_query.clear();
            }
            enqueue(std::move(packet));
            off = end;
        }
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

void Seat::predict_key(const Packet &packet) {
    if (state_wait != StateWait::Key) {
        raw_baseline = observed_text;
        raw_insertions.clear(); first_insertion = 0;
        clipboard_edit = false;
        only_insertions = !private_input(); rebased_insertions = false;
        raw_states.clear();
        if (expected_text.known) raw_states.emplace(std::hash<std::string_view>{}(expected_text.text), expected_text.cursor, expected_text.anchor);
    }
    clipboard_edit |= packet.edit == Packet::Edit::Clipboard;
    // A timed-out raw edit can still publish intermediate snapshots. Until its
    // final prediction arrives, this is not a trustworthy clipboard baseline.
    if (packet.edit == Packet::Edit::Clipboard && pending_key_text.known) raw_baseline.known = false;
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
        case Packet::Edit::Clipboard:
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
    // Keep application ordering, including the first commit, but do not depend
    // on clients acknowledging rejected/unchanged text. The watchdog releases
    // queued input without resending an ambiguous commit. Ordinary raw edits
    // retain the short wait; clipboard work can also be asynchronous in clients
    // that do not supply surrounding text, so it has a longer bounded fallback.
    const auto delay = (kind == StateWait::Key && clipboard_edit) ||
        (kind == StateWait::Commit && observed_text.known) ? 500u : 100u;
    state_timeout = g_timeout_add(delay, +[](gpointer data) -> gboolean {
        auto &self = *static_cast<Seat *>(data);
        const auto kind = self.state_wait;
        self.state_timeout = 0; self.state_wait = StateWait::None;
        self.owner.trace(self, "state_timeout", static_cast<std::uint32_t>(kind));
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
            // A clipboard edit is asynchronous and cannot be predicted from
            // key symbols. Release its keys/modifiers normally, but hold the
            // next press until the application changes state or the watchdog
            // expires; otherwise even raw typing can overtake a delayed paste.
            if (state_wait == StateWait::Key && outgoing.front().kind == Packet::Kind::Key &&
                outgoing.front().c == WL_KEYBOARD_KEY_STATE_PRESSED &&
                (clipboard_edit || outgoing.front().edit == Packet::Edit::Clipboard)) { owner.flush(); return; }
            auto packet = std::move(outgoing.front()); outgoing.pop_front();
            send_passthrough(packet);
            if (packet.kind == Packet::Kind::Key && virtual_ready && packet.d) {
                owner.trace(*this, "raw_edit", static_cast<std::uint32_t>(packet.edit));
                predict_key(packet);
                // Preserve a timed-out ordinary edit's exact report
                // across the clipboard boundary. It can arrive late
                // and must not be mistaken for the paste itself.
                if (packet.edit != Packet::Edit::Clipboard) pending_key_text = expected_text;
                // An edit sequence can return to an earlier value
                // (e.g. Backspace then reinsertion). Such metadata
                // cannot prove that all queued edits were applied.
                raw_final_unique = expected_text.known && raw_states.size() < max_text_bytes &&
                    raw_states.emplace(std::hash<std::string_view>{}(expected_text.text), expected_text.cursor, expected_text.anchor).second;
                await_application(StateWait::Key);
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
            next->preedit = magic.active() ? magic.preedit() : session.preedit();
            next->cursor = static_cast<std::int32_t>(magic.active() ? magic.cursor() : (session.converted().size() + session.cursor()));
        }
        dirty = false;
        frame = std::move(next);
    }
    frame->serial = serial;
    owner.trace(*this, "frame_send", static_cast<std::uint32_t>(frame->text.size()));
    if (!frame->text.empty()) zwp_input_method_v2_commit_string(method, frame->text.c_str());
    // End composition with done and no preedit event. GTK treats an explicit
    // empty string as an active preedit, which makes VTE hide its normal cursor.
    // A recovery frame still needs to invalidate Chromium's cached preedit.
    if (!frame->preedit.empty() || (frame->recover_preedit && surrounding_cursor == surrounding_anchor)) {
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
            // Recovery's explicit empty preedit clears Chromium's stale DOM
            // composition. Follow it with a normal idle frame so GTK also ends
            // preedit and restores the terminal cursor without another keypress.
            if (self.frame->recover_preedit && self.frame->preedit.empty()) self.dirty = true;
            self.frame.reset();
        }
        if (self.frame || self.dirty || !self.outgoing.empty()) self.schedule_flush();
    }};
    wl_callback_add_listener(ack, &listener, this);
    owner.flush();
}


}  // namespace spinel::ime::wayland_detail
