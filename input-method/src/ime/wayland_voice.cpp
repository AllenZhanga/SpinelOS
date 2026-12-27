#include "wayland_internal.hpp"

namespace spinel::ime::wayland_detail {
void Seat::show_voice_hint(std::string hint, bool transient) {
    Frontend::remove_source(voice_hint_timer); voice_hint_timer = 0;
    voice_hint = std::move(hint);
    update_popup(); owner.flush();
    if (transient) voice_hint_timer = g_timeout_add(3500, +[](gpointer data) -> gboolean {
        auto &self = *static_cast<Seat *>(data);
        self.voice_hint_timer = 0; self.voice_hint.clear(); self.update_popup(); self.owner.flush();
        return G_SOURCE_REMOVE;
    }, this);
}
void Seat::cancel_voice() {
    Frontend::remove_source(voice_timer); voice_timer = 0;
    Frontend::remove_source(voice_hint_timer); voice_hint_timer = 0;
    // A delayed function key must rejoin its original chord, including release.
    if (voice_deferred) {
        forward_key(voice_time, voice_code, WL_KEYBOARD_KEY_STATE_PRESSED);
        down[voice_code] = false;
    }
    voice_deferred = voice_armed = voice_recording = false;
    voice.cancel(); voice_hint.clear(); voice_preview.clear();
    update_popup();
}
bool Seat::handle_voice_key(std::uint32_t time, std::uint32_t code, std::uint32_t pressed) {
    const bool press = pressed == WL_KEYBOARD_KEY_STATE_PRESSED;
    const auto symbol = state ? xkb_state_key_get_one_sym(state, code + 8) : XKB_KEY_NoSymbol;
    if (voice_armed && code == voice_code) {
        if (press) return voice_deferred; // Ignore duplicate physical presses.
        Frontend::remove_source(voice_timer); voice_timer = 0;
        voice_armed = false;
        if (voice_recording) {
            voice_recording = false;
            voice_deferred = false; // A successful long function-key hold is consumed.
            if (voice.finish()) show_voice_hint(owner.options.voice.polish ? "正在转写与智能整理…" : "正在识别…");
            else { voice_preview.clear(); show_voice_hint("录音未正常结束，请重试", true); }
        } else if (voice_deferred) {
            forward_key(voice_time, code, WL_KEYBOARD_KEY_STATE_PRESSED);
            down[code] = false;
            voice_deferred = false;
        }
        return false;
    }
    if (press && (voice_armed || voice.busy() || !voice_hint.empty())) {
        const bool escape = symbol == XKB_KEY_Escape && (voice.busy() || voice_recording);
        cancel_voice();
        if (escape) return true;
    }
    if (!press || !state || !active || bypass() || private_input() || !owner.options.voice.enabled ||
        session.composing() || magic.active() || !down.empty() || voice.busy()) return false;
    const auto target = xkb_keysym_from_name(owner.options.voice.key.c_str(), XKB_KEYSYM_NO_FLAGS);
    if (symbol != target) return false;
    // A modifier may already be held when this grab is acquired. Never arm
    // inside an existing shortcut even if the down map did not see its press.
    const auto held = [&](const char *name) { return xkb_state_mod_name_is_active(state, name, XKB_STATE_MODS_EFFECTIVE) > 0; };
    const bool control = symbol == XKB_KEY_Control_R || symbol == XKB_KEY_Control_L;
    if (held(XKB_MOD_NAME_ALT) || held(XKB_MOD_NAME_LOGO) || held(XKB_MOD_NAME_SHIFT) ||
        (!control && held(XKB_MOD_NAME_CTRL))) return false;
    if (!owner.voice_ready) return false;
    voice_code = code; voice_time = time; voice_armed = true;
    voice_deferred = !control;
    voice_timer = g_timeout_add(350, +[](gpointer data) -> gboolean {
        auto &self = *static_cast<Seat *>(data);
        self.voice_timer = 0;
        if (!self.voice_armed || !self.active || self.private_input() || self.bypass()) return G_SOURCE_REMOVE;
        if (!self.voice.start(self.owner.options.preferences_path, [&self](std::string text, std::string error) {
            self.voice_recording = false;
            self.voice_preview.clear();
            if (!error.empty()) self.show_voice_hint(std::move(error), true);
            else {
                self.show_voice_hint({});
                if (self.active && !self.private_input() && !self.bypass() && !text.empty())
                    self.publish(KeyResult{true, std::move(text), false});
            }
        }, [&self](std::string status, std::string preview) {
            if (!self.active || self.private_input() || self.bypass()) return;
            self.voice_preview = std::move(preview);
            if (!status.empty()) {
                self.show_voice_hint(std::move(status));
            } else if (self.voice_recording) {
                self.show_voice_hint(self.voice_preview.empty()
                    ? (self.owner.options.voice.polish ? "正在聆听 · 松开后智能整理" : "正在录音 · 松开后识别")
                    : "正在聆听 · 实时转写中（Esc 取消）");
            } else {
                self.update_popup();
                self.owner.flush();
            }
        })) {
            self.voice_preview.clear();
            self.show_voice_hint("无法启动语音识别服务", true);
        } else {
            self.voice_recording = true;
            self.voice_preview.clear();
            self.show_voice_hint(self.owner.options.voice.polish ? "正在聆听 · 松开后智能整理" : "正在录音 · 松开后识别");
        }
        return G_SOURCE_REMOVE;
    }, this);
    return voice_deferred;
}
} // namespace spinel::ime::wayland_detail
