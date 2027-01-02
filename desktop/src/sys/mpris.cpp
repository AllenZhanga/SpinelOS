#include "system_control.hpp"
#include "common.hpp"

#include <gio/gio.h>

#include <cstdlib>
#include <string>
#include <vector>

namespace {

std::string variant_get_str(GVariant *v) {
    if (!v) return {};
    if (g_variant_is_of_type(v, G_VARIANT_TYPE_STRING)) {
        const char *s = g_variant_get_string(v, nullptr);
        return s ? std::string(s) : std::string{};
    }
    if (g_variant_is_of_type(v, G_VARIANT_TYPE_STRING_ARRAY)) {
        gsize n = g_variant_n_children(v);
        std::string joined;
        for (gsize i = 0; i < n; ++i) {
            const char *el = nullptr;
            g_variant_get_child(v, i, "&s", &el);
            if (el && *el) {
                if (!joined.empty()) joined += ", ";
                joined += el;
            }
        }
        return joined;
    }
    return {};
}

GVariant *dbus_get_prop(GDBusConnection *bus,
                        const std::string &dest,
                        const char *iface,
                        const char *prop) {
    GVariant *res = g_dbus_connection_call_sync(
        bus, dest.c_str(), "/org/mpris/MediaPlayer2", "org.freedesktop.DBus.Properties",
        "Get", g_variant_new("(ss)", iface, prop), G_VARIANT_TYPE("(v)"),
        G_DBUS_CALL_FLAGS_NO_AUTO_START, 180, nullptr, nullptr);
    if (!res) return nullptr;
    GVariant *inner = nullptr;
    g_variant_get(res, "(v)", &inner);
    g_variant_unref(res);
    return inner;
}

std::vector<std::string> list_mpris_bus_names(GDBusConnection *bus) {
    std::vector<std::string> names;
    GVariant *res = g_dbus_connection_call_sync(
        bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
        "ListNames", nullptr, G_VARIANT_TYPE("(as)"),
        G_DBUS_CALL_FLAGS_NONE, 180, nullptr, nullptr);
    if (!res) return names;
    GVariantIter *iter = nullptr;
    g_variant_get(res, "(as)", &iter);
    const char *name = nullptr;
    const std::string prefix = "org.mpris.MediaPlayer2.";
    while (iter && g_variant_iter_next(iter, "&s", &name)) {
        if (name && std::string(name).rfind(prefix, 0) == 0) {
            names.emplace_back(name);
        }
    }
    if (iter) g_variant_iter_free(iter);
    g_variant_unref(res);
    return names;
}

}  // namespace

MprisPlayerInfo query_active_mpris_player() {
    MprisPlayerInfo best;
    const char *isolated = std::getenv("SPINEL_TEST_ISOLATED");
    if (isolated && *isolated == '1') return best;

    g_autoptr(GError) err = nullptr;
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
    if (!bus) return best;

    auto names = list_mpris_bus_names(bus);
    for (const auto &bn : names) {
        g_autoptr(GVariant) st_v = dbus_get_prop(bus, bn, "org.mpris.MediaPlayer2.Player", "PlaybackStatus");
        std::string status = variant_get_str(st_v);
        if (status != "Playing" && status != "Paused") continue;

        MprisPlayerInfo cur;
        cur.bus_name = bn;
        cur.status = status;
        cur.active = true;

        g_autoptr(GVariant) id_v = dbus_get_prop(bus, bn, "org.mpris.MediaPlayer2", "Identity");
        cur.player_name = variant_get_str(id_v);
        if (cur.player_name.empty()) {
            const std::string pfx = "org.mpris.MediaPlayer2.";
            cur.player_name = bn.size() > pfx.size() ? bn.substr(pfx.size()) : bn;
        }

        g_autoptr(GVariant) meta_v = dbus_get_prop(bus, bn, "org.mpris.MediaPlayer2.Player", "Metadata");
        if (meta_v && g_variant_is_of_type(meta_v, G_VARIANT_TYPE("a{sv}"))) {
            g_autoptr(GVariant) tv = g_variant_lookup_value(meta_v, "xesam:title", nullptr);
            g_autoptr(GVariant) av = g_variant_lookup_value(meta_v, "xesam:artist", nullptr);
            cur.title = trim_copy(variant_get_str(tv));
            cur.artist = trim_copy(variant_get_str(av));
        }

        if (status == "Playing") return cur;  // Highest priority
        if (!best.active) best = std::move(cur);
    }
    return best;
}

bool send_mpris_command(const std::string &action, const std::string &bus_name) {
    const char *method = nullptr;
    if (action == "play-pause" || action == "toggle") method = "PlayPause";
    else if (action == "next") method = "Next";
    else if (action == "prev" || action == "previous") method = "Previous";
    else if (action == "stop") method = "Stop";
    else return false;

    std::string target = bus_name;
    if (target.empty()) {
        MprisPlayerInfo active = query_active_mpris_player();
        if (!active.active) return false;
        target = active.bus_name;
    }

    g_autoptr(GError) err = nullptr;
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
    if (!bus) return false;

    g_autoptr(GVariant) res = g_dbus_connection_call_sync(
        bus, target.c_str(), "/org/mpris/MediaPlayer2", "org.mpris.MediaPlayer2.Player",
        method, nullptr, nullptr, G_DBUS_CALL_FLAGS_NO_AUTO_START, 300, nullptr, &err);
    return res != nullptr;
}
