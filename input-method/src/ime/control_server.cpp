#include "control_server.hpp"
#include <gio/gio.h>
#include <set>
#include <stdexcept>
#include <optional>

namespace spinel::ime {
struct ControlServer::Impl {
    std::function<ControlState()> state;
    std::function<void(bool)> mode;
    std::function<bool(const Preferences &, std::string &)> preferences;
    std::function<void()> disconnected;
    std::function<void()> shutdown;
    std::function<bool(const std::string &, std::string &)> voice_key;
    std::function<bool(const std::string &, std::string &)> reload_dictionary;
    std::function<bool(std::string &)> clear_personal;
    GDBusConnection *bus = nullptr;
    GDBusNodeInfo *node = nullptr;
    guint registration = 0;
    gulong closed = 0;
    bool named = false;
    std::optional<ControlState> last;
    ~Impl() {
        if (closed) g_signal_handler_disconnect(bus, closed);
        if (registration) g_dbus_connection_unregister_object(bus, registration);
        if (named && !g_dbus_connection_is_closed(bus)) {
            g_autoptr(GVariant) reply = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                "org.freedesktop.DBus", "ReleaseName", g_variant_new("(s)", control_name), G_VARIANT_TYPE("(u)"),
                G_DBUS_CALL_FLAGS_NO_AUTO_START, 200, nullptr, nullptr);
        }
        if (node) g_dbus_node_info_unref(node);
        if (bus) g_object_unref(bus);
    }
    GVariant *snapshot(const ControlState &value) {
        GVariantBuilder builder;
        g_variant_builder_init(&builder, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&builder, "{sv}", "version", g_variant_new_uint32(1));
        g_variant_builder_add(&builder, "{sv}", "chinese", g_variant_new_boolean(value.chinese));
        g_variant_builder_add(&builder, "{sv}", "active", g_variant_new_boolean(value.active));
        g_variant_builder_add(&builder, "{sv}", "learning", g_variant_new_boolean(value.learning));
        g_variant_builder_add(&builder, "{sv}", "xim", g_variant_new_boolean(value.xim));
        g_variant_builder_add(&builder, "{sv}", "page_size", g_variant_new_uint32(value.preferences.page_size));
        g_variant_builder_add(&builder, "{sv}", "shift_switch", g_variant_new_boolean(value.preferences.shift_switch));
        g_variant_builder_add(&builder, "{sv}", "light", g_variant_new_boolean(value.preferences.light));
        g_variant_builder_add(&builder, "{sv}", "fuzzy_pinyin", g_variant_new_boolean(value.preferences.fuzzy_pinyin));
        g_variant_builder_add(&builder, "{sv}", "dictionary_entries", g_variant_new_uint64(value.dictionary_entries));
        g_variant_builder_add(&builder, "{sv}", "personal_entries", g_variant_new_uint64(value.personal_entries));
        g_variant_builder_add(&builder, "{sv}", "voice_enabled", g_variant_new_boolean(value.preferences.voice.enabled));
        g_variant_builder_add(&builder, "{sv}", "voice_polish", g_variant_new_boolean(value.preferences.voice.polish));
        g_variant_builder_add(&builder, "{sv}", "voice_ready", g_variant_new_boolean(value.voice_ready));
        for (auto [key, text] : {std::pair{"voice_key", &value.preferences.voice.key}, {"voice_provider", &value.preferences.voice.provider},
             {"voice_endpoint", &value.preferences.voice.endpoint}, {"voice_model", &value.preferences.voice.model}})
            g_variant_builder_add(&builder, "{sv}", key, g_variant_new_string(text->c_str()));
        return g_variant_builder_end(&builder);
    }
    void method(const char *method, GVariant *parameters, GDBusMethodInvocation *invocation) {
        if (g_str_equal(method, "Stop")) {
            g_dbus_method_invocation_return_value(invocation, g_variant_new("()"));
            shutdown(); return;
        }
        if (g_str_equal(method, "GetState")) {
            g_dbus_method_invocation_return_value(invocation, g_variant_new("(@a{sv})", snapshot(state()))); return;
        }
        if (g_str_equal(method, "ReloadDictionary")) {
            const char *path = nullptr;
            g_variant_get(parameters, "(&s)", &path);
            std::string error;
            if (!reload_dictionary || !reload_dictionary(path ? path : "", error)) {
                g_dbus_method_invocation_return_dbus_error(invocation, "org.spinelos.InputMethod1.Error.ReloadFailed",
                    error.empty() ? "无法重载词库" : error.c_str());
                return;
            }
            g_dbus_method_invocation_return_value(invocation, nullptr);
            return;
        }
        if (g_str_equal(method, "ClearPersonalLearning")) {
            std::string error;
            if (!clear_personal || !clear_personal(error)) {
                g_dbus_method_invocation_return_dbus_error(invocation, "org.spinelos.InputMethod1.Error.ClearFailed",
                    error.empty() ? "无法清空个人学习记录" : error.c_str());
                return;
            }
            g_dbus_method_invocation_return_value(invocation, nullptr);
            return;
        }
        if (g_str_equal(method, "SetVoiceKey")) {
            const char *key = nullptr;
            g_variant_get(parameters, "(&s)", &key);
            std::string error;
            if (!voice_key || !voice_key(key, error)) {
                g_dbus_method_invocation_return_dbus_error(invocation, "org.spinelos.InputMethod1.Error.SaveFailed", "无法保存语音凭证"); return;
            }
            changed_after_key();
        } else if (g_str_equal(method, "SetChinese")) {
            gboolean chinese;
            g_variant_get(parameters, "(b)", &chinese); mode(chinese);
        } else {
            auto next = state().preferences;
            g_autoptr(GVariant) values = g_variant_get_child_value(parameters, 0);
            const auto count = g_variant_n_children(values);
            if (!count || count > 10) throw std::invalid_argument("expected one to ten input preferences");
            std::set<std::string> keys;
            GVariantIter iterator; g_variant_iter_init(&iterator, values);
            const char *key; GVariant *value;
            while (g_variant_iter_next(&iterator, "{&sv}", &key, &value)) {
                g_autoptr(GVariant) owned = value;
                if (!keys.insert(key).second) throw std::invalid_argument("duplicate input preference");
                if (g_str_equal(key, "page_size") && g_variant_is_of_type(value, G_VARIANT_TYPE_UINT32)) {
                    const auto size = g_variant_get_uint32(value);
                    if (size < 3 || size > 9) throw std::invalid_argument("candidate page size must be between 3 and 9");
                    next.page_size = size;
                } else if (g_str_equal(key, "voice_enabled") && g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN)) {
                    next.voice.enabled = g_variant_get_boolean(value);
                } else if (g_str_equal(key, "voice_polish") && g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN)) {
                    next.voice.polish = g_variant_get_boolean(value);
                } else if (g_variant_is_of_type(value, G_VARIANT_TYPE_STRING) &&
                    (g_str_equal(key, "voice_key") || g_str_equal(key, "voice_provider") || g_str_equal(key, "voice_endpoint") || g_str_equal(key, "voice_model"))) {
                    const std::string text = g_variant_get_string(value, nullptr);
                    if (g_str_equal(key, "voice_key")) next.voice.key = text;
                    else if (g_str_equal(key, "voice_provider")) next.voice.provider = text;
                    else if (g_str_equal(key, "voice_endpoint")) next.voice.endpoint = text;
                    else next.voice.model = text;
                } else if (g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN) &&
                           (g_str_equal(key, "shift_switch") || g_str_equal(key, "light") || g_str_equal(key, "fuzzy_pinyin"))) {
                    const bool flag = g_variant_get_boolean(value);
                    if (g_str_equal(key, "light")) next.light = flag;
                    else if (g_str_equal(key, "shift_switch")) next.shift_switch = flag;
                    else next.fuzzy_pinyin = flag;
                } else throw std::invalid_argument("unknown or invalid input preference");
            }
            std::string error;
            if (!valid_voice_preferences(next.voice)) throw std::invalid_argument("invalid voice preferences");
            if (!preferences(next, error)) {
                g_dbus_method_invocation_return_dbus_error(invocation, "org.spinelos.InputMethod1.Error.SaveFailed", error.c_str()); return;
            }
        }
        g_dbus_method_invocation_return_value(invocation, nullptr);
    }
    void changed_after_key() {
        last.reset();
        if (registration) g_dbus_connection_emit_signal(bus, nullptr, control_path, control_interface, "StateChanged",
            g_variant_new("(@a{sv})", snapshot(state())), nullptr);
    }
};

ControlServer::ControlServer(std::function<ControlState()> state, std::function<void(bool)> mode,
    std::function<bool(const Preferences &, std::string &)> preferences, std::function<void()> disconnected,
    std::function<void()> shutdown, std::function<bool(const std::string &, std::string &)> voice_key,
    std::function<bool(const std::string &, std::string &)> reload_dictionary,
    std::function<bool(std::string &)> clear_personal)
    : impl_(std::make_unique<Impl>()) {
    impl_->state = std::move(state); impl_->mode = std::move(mode); impl_->preferences = std::move(preferences);
    impl_->disconnected = std::move(disconnected);
    impl_->shutdown = std::move(shutdown);
    impl_->voice_key = std::move(voice_key);
    impl_->reload_dictionary = std::move(reload_dictionary);
    impl_->clear_personal = std::move(clear_personal);
}
ControlServer::~ControlServer() = default;

bool ControlServer::start(std::string &error, bool &temporary) {
    temporary = false;
    const auto connection_failure = [](GError *failure) {
        return g_error_matches(failure, G_IO_ERROR, G_IO_ERROR_CONNECTION_REFUSED) ||
            g_error_matches(failure, G_IO_ERROR, G_IO_ERROR_CONNECTION_CLOSED) ||
            g_error_matches(failure, G_IO_ERROR, G_IO_ERROR_NOT_FOUND) ||
            g_error_matches(failure, G_IO_ERROR, G_IO_ERROR_TIMED_OUT) ||
            g_error_matches(failure, G_DBUS_ERROR, G_DBUS_ERROR_NO_SERVER) ||
            g_error_matches(failure, G_DBUS_ERROR, G_DBUS_ERROR_DISCONNECTED) ||
            g_error_matches(failure, G_DBUS_ERROR, G_DBUS_ERROR_NO_REPLY);
    };
    auto &self = *impl_;
    g_autoptr(GError) failure = nullptr;
    self.bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &failure);
    if (!self.bus) { error = failure->message; temporary = connection_failure(failure); return false; }
    g_dbus_connection_set_exit_on_close(self.bus, FALSE);
    g_autoptr(GVariant) response = g_dbus_connection_call_sync(self.bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "RequestName", g_variant_new("(su)", control_name, 4u), G_VARIANT_TYPE("(u)"),
        G_DBUS_CALL_FLAGS_NO_AUTO_START, 500, nullptr, &failure);
    guint32 result = 0;
    if (response) g_variant_get(response, "(u)", &result);
    if (result != 1) {
        error = failure ? failure->message : "input control name is already owned";
        temporary = failure && connection_failure(failure);
        return false;
    }
    self.named = true;
    self.node = g_dbus_node_info_new_for_xml(
        "<node><interface name='org.spinelos.InputMethod1'>"
        "<method name='GetState'><arg type='a{sv}' direction='out'/></method>"
        "<method name='Stop'/>"
        "<method name='SetChinese'><arg type='b' direction='in'/></method>"
        "<method name='SetPreferences'><arg type='a{sv}' direction='in'/></method>"
        "<method name='SetVoiceKey'><arg type='s' direction='in'/></method>"
        "<method name='ReloadDictionary'><arg type='s' direction='in'/></method>"
        "<method name='ClearPersonalLearning'/>"
        "<signal name='StateChanged'><arg type='a{sv}'/></signal></interface></node>", &failure);
    if (!self.node) { error = failure->message; return false; }
    static const GDBusInterfaceVTable table = {
        .method_call = +[](GDBusConnection *, const char *, const char *, const char *, const char *method,
                          GVariant *parameters, GDBusMethodInvocation *invocation, void *data) {
            try { static_cast<Impl *>(data)->method(method, parameters, invocation); }
            catch (const std::invalid_argument &error) { g_dbus_method_invocation_return_error(invocation, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS, "%s", error.what()); }
            catch (const std::exception &) { g_dbus_method_invocation_return_dbus_error(invocation, "org.spinelos.InputMethod1.Error.Failed", "input control operation failed"); }
        }, .get_property = nullptr, .set_property = nullptr, .padding = {}
    };
    self.registration = g_dbus_connection_register_object(self.bus, control_path, self.node->interfaces[0], &table, &self, nullptr, &failure);
    if (!self.registration) { error = failure->message; return false; }
    self.closed = g_signal_connect(self.bus, "closed", G_CALLBACK(+[](GDBusConnection *, gboolean, GError *, void *data) {
        static_cast<Impl *>(data)->disconnected();
    }), &self);
    return true;
}

void ControlServer::changed() {
    const auto current = impl_->state();
    if (impl_->last && impl_->last->chinese == current.chinese && impl_->last->active == current.active &&
        impl_->last->learning == current.learning && impl_->last->voice_ready == current.voice_ready &&
        impl_->last->dictionary_entries == current.dictionary_entries &&
        impl_->last->personal_entries == current.personal_entries &&
        impl_->last->preferences == current.preferences) return;
    impl_->last = current;
    if (impl_->registration && !g_dbus_connection_is_closed(impl_->bus))
        g_dbus_connection_emit_signal(impl_->bus, nullptr, control_path, control_interface, "StateChanged",
            g_variant_new("(@a{sv})", impl_->snapshot(current)), nullptr);
}

}  // namespace spinel::ime
