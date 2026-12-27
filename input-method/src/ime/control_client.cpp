#include "control.hpp"
#include <gio/gio.h>

namespace spinel::ime {
namespace {
GVariant *call(const char *method, GVariant *parameters, const GVariantType *reply, GError **error, bool *connected = nullptr) {
    g_autoptr(GVariant) owned = parameters ? g_variant_ref_sink(parameters) : nullptr;
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, error);
    if (connected) *connected = bus != nullptr;
    return bus ? g_dbus_connection_call_sync(bus, control_name, control_path, control_interface, method,
        owned, reply, G_DBUS_CALL_FLAGS_NO_AUTO_START, g_str_equal(method, "GetState") ? 150 : 1000, nullptr, error) : nullptr;
}
}

ControlState query_native_input() {
    ControlState state;
    bool connected = false;
    g_autoptr(GError) error = nullptr;
    g_autoptr(GVariant) response = call("GetState", nullptr, G_VARIANT_TYPE("(a{sv})"), &error, &connected);
    if (!response) {
        state.present = connected && error && !g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_SERVICE_UNKNOWN) &&
            !g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_NAME_HAS_NO_OWNER) &&
            !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
        return state;
    }
    state.present = true;
    g_autoptr(GVariant) dictionary = g_variant_get_child_value(response, 0);
    guint32 version = 0, page_size = 0;
    gboolean chinese, active, learning, shift, light;
    if (!g_variant_lookup(dictionary, "version", "u", &version) || version != 1 ||
        !g_variant_lookup(dictionary, "chinese", "b", &chinese) || !g_variant_lookup(dictionary, "active", "b", &active) ||
        !g_variant_lookup(dictionary, "learning", "b", &learning) || !g_variant_lookup(dictionary, "shift_switch", "b", &shift) ||
        !g_variant_lookup(dictionary, "light", "b", &light) || !g_variant_lookup(dictionary, "page_size", "u", &page_size) ||
        !g_variant_lookup(dictionary, "dictionary_entries", "t", &state.dictionary_entries) || page_size < 3 || page_size > 9) return state;
    state.running = true; state.chinese = chinese; state.active = active; state.learning = learning;
    gboolean xim = false, fuzzy = false;
    g_variant_lookup(dictionary, "xim", "b", &xim); state.xim = xim;
    g_variant_lookup(dictionary, "fuzzy_pinyin", "b", &fuzzy);
    g_variant_lookup(dictionary, "personal_entries", "t", &state.personal_entries);
    state.preferences = {page_size, static_cast<bool>(shift), static_cast<bool>(light), static_cast<bool>(fuzzy)};
    gboolean voice_enabled = false, voice_polish = true, voice_ready = false;
    g_variant_lookup(dictionary, "voice_enabled", "b", &voice_enabled);
    g_variant_lookup(dictionary, "voice_polish", "b", &voice_polish);
    g_variant_lookup(dictionary, "voice_ready", "b", &voice_ready);
    state.preferences.voice.enabled = voice_enabled;
    state.preferences.voice.polish = voice_polish;
    state.voice_ready = voice_ready;
    for (auto [key, target] : {std::pair{"voice_key", &state.preferences.voice.key},
        {"voice_provider", &state.preferences.voice.provider}, {"voice_endpoint", &state.preferences.voice.endpoint},
        {"voice_model", &state.preferences.voice.model}}) {
        const char *text = nullptr;
        if (g_variant_lookup(dictionary, key, "&s", &text)) *target = text;
    }
    return state;
}

bool set_native_input_mode(bool chinese, std::string &error) {
    g_autoptr(GError) failure = nullptr;
    g_autoptr(GVariant) result = call("SetChinese", g_variant_new("(b)", chinese), G_VARIANT_TYPE("()"), &failure);
    if (!result) error = failure ? failure->message : "input control is unavailable";
    return result;
}

bool stop_native_input(std::string &error) {
    g_autoptr(GError) failure = nullptr;
    g_autoptr(GVariant) result = call("Stop", nullptr, G_VARIANT_TYPE("()"), &failure);
    if (!result) error = failure ? failure->message : "input control is unavailable";
    return result;
}

bool set_native_input_preferences(const PreferencePatch &preferences, std::string &error) {
    if ((!preferences.page_size && !preferences.shift_switch && !preferences.light && !preferences.fuzzy_pinyin &&
         !preferences.voice_enabled && !preferences.voice_polish && !preferences.voice_key && !preferences.voice_provider && !preferences.voice_endpoint && !preferences.voice_model) ||
        (preferences.page_size && (*preferences.page_size < 3 || *preferences.page_size > 9))) {
        error = "invalid input preference update"; return false;
    }
    GVariantBuilder builder;
    g_variant_builder_init(&builder, G_VARIANT_TYPE_VARDICT);
    if (preferences.page_size) g_variant_builder_add(&builder, "{sv}", "page_size", g_variant_new_uint32(*preferences.page_size));
    if (preferences.shift_switch) g_variant_builder_add(&builder, "{sv}", "shift_switch", g_variant_new_boolean(*preferences.shift_switch));
    if (preferences.light) g_variant_builder_add(&builder, "{sv}", "light", g_variant_new_boolean(*preferences.light));
    if (preferences.fuzzy_pinyin) g_variant_builder_add(&builder, "{sv}", "fuzzy_pinyin", g_variant_new_boolean(*preferences.fuzzy_pinyin));
    if (preferences.voice_enabled) g_variant_builder_add(&builder, "{sv}", "voice_enabled", g_variant_new_boolean(*preferences.voice_enabled));
    if (preferences.voice_polish) g_variant_builder_add(&builder, "{sv}", "voice_polish", g_variant_new_boolean(*preferences.voice_polish));
    for (auto [key, value] : {std::pair{"voice_key", &preferences.voice_key}, {"voice_provider", &preferences.voice_provider},
         {"voice_endpoint", &preferences.voice_endpoint}, {"voice_model", &preferences.voice_model}})
        if (*value) g_variant_builder_add(&builder, "{sv}", key, g_variant_new_string(value->value().c_str()));
    g_autoptr(GError) failure = nullptr;
    g_autoptr(GVariant) result = call("SetPreferences", g_variant_new("(a{sv})", &builder), G_VARIANT_TYPE("()"), &failure);
    if (!result) error = failure ? failure->message : "input control is unavailable";
    return result;
}

bool set_native_voice_key(const std::string &key, std::string &error) {
    g_autoptr(GError) failure = nullptr;
    g_autoptr(GVariant) result = call("SetVoiceKey", g_variant_new("(s)", key.c_str()), G_VARIANT_TYPE("()"), &failure);
    if (!result) error = failure ? failure->message : "input control is unavailable";
    return result;
}

bool reload_native_dictionary(const std::string &path, std::string &error) {
    g_autoptr(GError) failure = nullptr;
    g_autoptr(GVariant) result = call("ReloadDictionary", g_variant_new("(s)", path.c_str()), G_VARIANT_TYPE("()"), &failure);
    if (!result) error = failure ? failure->message : "input control is unavailable";
    return result;
}

bool clear_native_personal_learning(std::string &error) {
    g_autoptr(GError) failure = nullptr;
    g_autoptr(GVariant) result = call("ClearPersonalLearning", nullptr, G_VARIANT_TYPE("()"), &failure);
    if (!result) error = failure ? failure->message : "input control is unavailable";
    return result;
}

}  // namespace spinel::ime
