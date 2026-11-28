#include <gtk/gtk.h>
#include <gtk/gtkimmodule.h>
#include <gdk/gdkx.h>
#include <gdk/gdkkeysyms.h>
#include <cstring>
#include <initializer_list>
#include "control.hpp"

// Toolkit adapter only: GTK's native XIM/Wayland transport talks to the
// standalone Spinel service. No conversion engine runs in the application.
struct SpinelGtkTransport { GtkIMMulticontext parent; bool selecting; };
struct SpinelGtkTransportClass { GtkIMMulticontextClass parent; };
G_DEFINE_DYNAMIC_TYPE(SpinelGtkTransport, spinel_gtk_transport, GTK_TYPE_IM_MULTICONTEXT)
static void spinel_gtk_transport_init(SpinelGtkTransport *) {}
static void spinel_gtk_transport_class_init(SpinelGtkTransportClass *klass) {
    GTK_IM_CONTEXT_CLASS(klass)->reset = +[](GtkIMContext *context) {
        if (!reinterpret_cast<SpinelGtkTransport *>(context)->selecting)
            GTK_IM_CONTEXT_CLASS(spinel_gtk_transport_parent_class)->reset(context);
    };
}
static void spinel_gtk_transport_class_finalize(SpinelGtkTransportClass *) {}
static void select_transport(GtkIMContext *context, const char *id) {
    // GTK resets the old context before assigning an explicit ID. On a fresh
    // multicontext that would instantiate the global default (this module)
    // recursively. Suppress only that reset while choosing the transport.
    auto *self = reinterpret_cast<SpinelGtkTransport *>(context);
    if (g_strcmp0(gtk_im_multicontext_get_context_id(GTK_IM_MULTICONTEXT(context)), id) == 0) return;
    self->selecting = true;
    gtk_im_multicontext_set_context_id(GTK_IM_MULTICONTEXT(context), id);
    self->selecting = false;
}
struct SpinelGtkContext {
    GtkIMContext parent;
    GtkIMContext *transport;
    bool focused, transport_focused, bypass, muted, x11, composing, use_preedit;
    GdkRectangle cursor;
    bool have_cursor;
    guint cursor_source;
    GDBusConnection *bus;
    guint status_subscription, owner_subscription;
    bool known_mode, chinese, shift_switch, shift_tap, local_shift, direct_keys;
    guint32 shift_time;
};
struct SpinelGtkContextClass { GtkIMContextClass parent; };
G_DEFINE_DYNAMIC_TYPE(SpinelGtkContext, spinel_gtk_context, GTK_TYPE_IM_CONTEXT)

static void receive_mode(SpinelGtkContext *self, GVariant *response) {
    self->known_mode = false;
    if (!response || !g_variant_is_of_type(response, G_VARIANT_TYPE("(a{sv})"))) return;
    g_autoptr(GVariant) state = g_variant_get_child_value(response, 0);
    guint32 version = 0; gboolean chinese = true, active = false;
    if (g_variant_lookup(state, "version", "u", &version) && version == 1 &&
        g_variant_lookup(state, "active", "b", &active) && active &&
        g_variant_lookup(state, "chinese", "b", &chinese)) {
        gboolean shift_switch = false;
        g_variant_lookup(state, "shift_switch", "b", &shift_switch);
        self->known_mode = true; self->chinese = chinese; self->shift_switch = shift_switch;
    }
}
static void refresh_mode(SpinelGtkContext *self) {
    if (!self->direct_keys || !self->x11 || self->bypass) return;
    self->known_mode = false;
    if (!self->bus) {
        self->bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
        if (!self->bus) return;
        self->owner_subscription = g_dbus_connection_signal_subscribe(self->bus, "org.freedesktop.DBus",
            "org.freedesktop.DBus", "NameOwnerChanged", "/org/freedesktop/DBus", spinel::ime::control_name, G_DBUS_SIGNAL_FLAGS_NONE,
            +[](GDBusConnection *, const char *, const char *, const char *, const char *, GVariant *, void *data) {
                auto *self = static_cast<SpinelGtkContext *>(data);
                self->known_mode = false; self->shift_tap = false;
            }, self, nullptr);
        self->status_subscription = g_dbus_connection_signal_subscribe(self->bus, spinel::ime::control_name,
            spinel::ime::control_interface, "StateChanged", spinel::ime::control_path, nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
            +[](GDBusConnection *, const char *, const char *, const char *, const char *, GVariant *state, void *data) {
                auto *self = static_cast<SpinelGtkContext *>(data);
                if (self->focused && !self->bypass) receive_mode(self, state);
            }, self, nullptr);
    }
    g_autoptr(GVariant) response = g_dbus_connection_call_sync(self->bus, spinel::ime::control_name, spinel::ime::control_path,
        spinel::ime::control_interface, "GetState", nullptr, G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 150, nullptr, nullptr);
    receive_mode(self, response);
}

static void update(SpinelGtkContext *self) {
    if (!self->transport) return;
    GtkInputPurpose purpose = GTK_INPUT_PURPOSE_FREE_FORM;
    GtkInputHints hints = GTK_INPUT_HINT_NONE;
    g_object_get(self, "input-purpose", &purpose, "input-hints", &hints, nullptr);
    const bool bypass = purpose == GTK_INPUT_PURPOSE_PASSWORD || purpose == GTK_INPUT_PURPOSE_PIN ||
        purpose == GTK_INPUT_PURPOSE_DIGITS || purpose == GTK_INPUT_PURPOSE_NUMBER ||
        purpose == GTK_INPUT_PURPOSE_PHONE || purpose == GTK_INPUT_PURPOSE_EMAIL || purpose == GTK_INPUT_PURPOSE_URL;
    const bool changed = bypass != self->bypass;
    self->bypass = bypass;
    if (changed) {
        self->composing = false; self->known_mode = false; self->shift_tap = false;
        if (self->cursor_source) { g_source_remove(self->cursor_source); self->cursor_source = 0; }
        self->have_cursor = false;
        self->muted = true;
        if (self->transport_focused) gtk_im_context_focus_out(self->transport);
        gtk_im_context_reset(self->transport);
        self->transport_focused = false;
        // Destroy the XIC while bypassing: returning FALSE alone leaves Xlib
        // window filters installed and can consume password key events.
        select_transport(self->transport, bypass ? "gtk-im-context-simple" : self->x11 ? "xim" : "wayland");
        self->muted = false;
    }
    g_object_set(self->transport, "input-purpose", purpose, "input-hints", hints, nullptr);
    if (self->focused && !self->transport_focused) {
        gtk_im_context_focus_in(self->transport);
        self->transport_focused = true;
    }
    if (changed && self->focused && self->x11 && !self->bypass) {
        const GdkRectangle cursor{0, 0, 1, 1};
        gtk_im_context_set_cursor_location(self->transport, &cursor); refresh_mode(self);
    }
    if (changed) g_signal_emit_by_name(self, "preedit-changed");
}

static void spinel_gtk_context_init(SpinelGtkContext *self) {
    self->transport = GTK_IM_CONTEXT(g_object_new(spinel_gtk_transport_get_type(), nullptr));
    self->x11 = true;
    self->use_preedit = true;
    self->direct_keys = g_strcmp0(g_getenv("SPINEL_IME_GTK3_DIRECT_KEYS"), "1") == 0;
    select_transport(self->transport, "xim");
    g_signal_connect(self, "notify::input-purpose", G_CALLBACK(+[](GObject *object, GParamSpec *, void *) {
        update(reinterpret_cast<SpinelGtkContext *>(object));
    }), nullptr);
    g_signal_connect(self, "notify::input-hints", G_CALLBACK(+[](GObject *object, GParamSpec *, void *) {
        update(reinterpret_cast<SpinelGtkContext *>(object));
    }), nullptr);
    for (const auto *name : {"preedit-start", "preedit-changed", "preedit-end"}) {
        g_signal_connect(self->transport, name, G_CALLBACK(+[](GtkIMContext *transport, void *data) {
            auto *self = static_cast<SpinelGtkContext *>(data);
            auto *hint = g_signal_get_invocation_hint(transport);
            if (!self->muted && !self->bypass && hint) {
                char *text = nullptr; gtk_im_context_get_preedit_string(transport, &text, nullptr, nullptr);
                self->composing = text && *text; g_free(text);
                g_signal_emit_by_name(self, g_signal_name(hint->signal_id));
            }
        }), self);
    }
    g_signal_connect(self->transport, "commit", G_CALLBACK(+[](GtkIMContext *, const char *text, void *data) {
        auto *self = static_cast<SpinelGtkContext *>(data);
        if (!self->muted) g_signal_emit_by_name(self, "commit", text);
    }), self);
    g_signal_connect(self->transport, "retrieve-surrounding", G_CALLBACK(+[](GtkIMContext *, void *data) -> gboolean {
        auto *self = static_cast<SpinelGtkContext *>(data); gboolean result = FALSE;
        if (!self->muted && !self->bypass) g_signal_emit_by_name(self, "retrieve-surrounding", &result);
        return result;
    }), self);
    g_signal_connect(self->transport, "delete-surrounding", G_CALLBACK(+[](GtkIMContext *, int offset, int count, void *data) -> gboolean {
        auto *self = static_cast<SpinelGtkContext *>(data); gboolean result = FALSE;
        if (!self->muted && !self->bypass) g_signal_emit_by_name(self, "delete-surrounding", offset, count, &result);
        return result;
    }), self);
}

static void spinel_gtk_context_class_init(SpinelGtkContextClass *klass) {
    auto *object = G_OBJECT_CLASS(klass);
    object->dispose = +[](GObject *object) {
        auto *self = reinterpret_cast<SpinelGtkContext *>(object);
        if (self->bus) {
            if (self->status_subscription) g_dbus_connection_signal_unsubscribe(self->bus, self->status_subscription);
            if (self->owner_subscription) g_dbus_connection_signal_unsubscribe(self->bus, self->owner_subscription);
            self->status_subscription = self->owner_subscription = 0; g_clear_object(&self->bus);
        }
        if (self->transport) {
            if (self->cursor_source) { g_source_remove(self->cursor_source); self->cursor_source = 0; }
            g_signal_handlers_disconnect_by_data(self->transport, self);
            g_clear_object(&self->transport);
        }
        G_OBJECT_CLASS(spinel_gtk_context_parent_class)->dispose(object);
    };
    auto *context = GTK_IM_CONTEXT_CLASS(klass);
    context->set_client_window = +[](GtkIMContext *context, GdkWindow *window) {
        auto *self = reinterpret_cast<SpinelGtkContext *>(context);
        if (self->cursor_source) { g_source_remove(self->cursor_source); self->cursor_source = 0; }
        self->have_cursor = false;
        if (window) self->x11 = GDK_IS_X11_WINDOW(window);
        select_transport(self->transport, self->bypass ? "gtk-im-context-simple" : self->x11 ? "xim" : "wayland");
        gtk_im_context_set_client_window(self->transport, window);
        update(self);
    };
    context->filter_keypress = +[](GtkIMContext *context, GdkEventKey *event) -> gboolean {
        auto *self = reinterpret_cast<SpinelGtkContext *>(context);
        const bool shift = event->keyval == GDK_KEY_Shift_L || event->keyval == GDK_KEY_Shift_R;
        if (event->type == GDK_KEY_PRESS && !shift) self->shift_tap = false;
        if (self->direct_keys && self->x11 && !self->bypass && shift) {
            if (event->type == GDK_KEY_PRESS) {
                self->local_shift = self->known_mode;
                self->shift_tap = self->local_shift && !(event->state & (GDK_CONTROL_MASK | GDK_MOD1_MASK | GDK_SUPER_MASK | GDK_SHIFT_MASK));
                self->shift_time = event->time;
            }
            // Handle taps locally so Shift+selection keys that bypass XIM
            // cannot look like an isolated Shift tap to the server. The
            // standalone control interface supplies mode and preference state.
            if (self->local_shift) {
                if (event->type == GDK_KEY_RELEASE) {
                    if (self->shift_tap && self->known_mode && self->shift_switch && event->time - self->shift_time < 400) {
                        g_autoptr(GVariant) response = g_dbus_connection_call_sync(self->bus, spinel::ime::control_name,
                            spinel::ime::control_path, spinel::ime::control_interface, "SetChinese",
                            g_variant_new("(b)", !self->chinese), G_VARIANT_TYPE("()"), G_DBUS_CALL_FLAGS_NO_AUTO_START, 150, nullptr, nullptr);
                        refresh_mode(self);
                    }
                    self->shift_tap = false; self->local_shift = false;
                }
                return FALSE;
            }
        }
        if (self->direct_keys && self->x11 && !self->bypass) switch (event->keyval) {
            // Modifier state is already present on subsequent XKeyEvents.
            // Replaying these through XIM can re-press Control in Chromium
            // after its physical release and turn later pinyin into shortcuts.
            case GDK_KEY_Control_L: case GDK_KEY_Control_R: case GDK_KEY_Alt_L: case GDK_KEY_Alt_R:
            case GDK_KEY_Super_L: case GDK_KEY_Super_R: case GDK_KEY_ISO_Level3_Shift: return FALSE;
            default: break;
        }
        const bool toggle = event->keyval == GDK_KEY_space && (event->state & GDK_CONTROL_MASK) &&
            !(event->state & (GDK_MOD1_MASK | GDK_SUPER_MASK));
        if (self->x11 && !self->bypass && self->known_mode && !self->chinese && !toggle && !shift)
            return FALSE;
        bool editing = false;
        switch (event->keyval) {
            case GDK_KEY_BackSpace: case GDK_KEY_Delete: case GDK_KEY_Left: case GDK_KEY_Right:
            case GDK_KEY_Up: case GDK_KEY_Down: case GDK_KEY_Home: case GDK_KEY_End:
            case GDK_KEY_Page_Up: case GDK_KEY_Page_Down: case GDK_KEY_Tab: case GDK_KEY_ISO_Left_Tab:
            case GDK_KEY_Return: case GDK_KEY_KP_Enter: case GDK_KEY_Escape: editing = true; break;
            default: break;
        }
        if (self->direct_keys && self->x11 && !self->bypass && self->use_preedit && !self->composing && editing) {
            // Outside composition, deliver editor keys directly to the app.
            // Looping them through XIM re-inserts XEvents after Chromium has
            // already accepted later composition events. Reset the empty IC
            // through focus notifications so server-side editing state also
            // advances before the next converted key, without a raw echo.
            if (event->type == GDK_KEY_PRESS && self->transport_focused) {
                gtk_im_context_focus_out(self->transport); gtk_im_context_focus_in(self->transport);
            }
            return FALSE;
        }
        const auto filtered = gtk_im_context_filter_keypress(self->transport, event);
        if (self->x11 && (toggle || (shift && event->type == GDK_KEY_RELEASE))) refresh_mode(self);
        return filtered;
    };
    context->get_preedit_string = +[](GtkIMContext *context, char **text, PangoAttrList **attributes, int *cursor) {
        auto *self = reinterpret_cast<SpinelGtkContext *>(context);
        if (!self->bypass) { gtk_im_context_get_preedit_string(self->transport, text, attributes, cursor); return; }
        if (text) *text = g_strdup("");
        if (attributes) *attributes = pango_attr_list_new();
        if (cursor) *cursor = 0;
    };
    context->focus_in = +[](GtkIMContext *context) {
        auto *self = reinterpret_cast<SpinelGtkContext *>(context); self->focused = true; update(self);
        if (self->x11 && !self->bypass) {
            // Flush focus registration before querying this IC's mode.
            const GdkRectangle cursor = self->have_cursor ? self->cursor : GdkRectangle{0, 0, 1, 1};
            gtk_im_context_set_cursor_location(self->transport, &cursor); refresh_mode(self);
        }
    };
    context->focus_out = +[](GtkIMContext *context) {
        auto *self = reinterpret_cast<SpinelGtkContext *>(context); self->focused = false;
        self->known_mode = false; self->shift_tap = false; self->local_shift = false;
        if (self->cursor_source) { g_source_remove(self->cursor_source); self->cursor_source = 0; }
        self->have_cursor = false;
        if (self->transport_focused) gtk_im_context_focus_out(self->transport);
        self->transport_focused = false;
    };
    context->reset = +[](GtkIMContext *context) { gtk_im_context_reset(reinterpret_cast<SpinelGtkContext *>(context)->transport); };
    context->set_cursor_location = +[](GtkIMContext *context, GdkRectangle *area) {
        auto *self = reinterpret_cast<SpinelGtkContext *>(context);
        if (self->bypass) return;
        if (self->have_cursor && self->cursor.x == area->x && self->cursor.y == area->y &&
            self->cursor.width == area->width && self->cursor.height == area->height) return;
        self->cursor = *area; self->have_cursor = true;
        if (!self->cursor_source) self->cursor_source = g_idle_add_full(G_PRIORITY_DEFAULT, +[](void *data) -> gboolean {
            auto *self = static_cast<SpinelGtkContext *>(data); self->cursor_source = 0;
            if (self->transport && !self->bypass) gtk_im_context_set_cursor_location(self->transport, &self->cursor);
            return G_SOURCE_REMOVE;
        }, self, nullptr);
    };
    context->set_use_preedit = +[](GtkIMContext *context, gboolean enabled) {
        auto *self = reinterpret_cast<SpinelGtkContext *>(context); self->have_cursor = false; self->use_preedit = enabled;
        gtk_im_context_set_use_preedit(self->transport, enabled);
    };
    context->set_surrounding = +[](GtkIMContext *context, const char *text, int length, int cursor) {
        auto *self = reinterpret_cast<SpinelGtkContext *>(context);
        if (!self->bypass) gtk_im_context_set_surrounding(self->transport, text, length, cursor);
    };
}
static void spinel_gtk_context_class_finalize(SpinelGtkContextClass *) {}

extern "C" {
G_MODULE_EXPORT void im_module_init(GTypeModule *module) { spinel_gtk_transport_register_type(module); spinel_gtk_context_register_type(module); }
G_MODULE_EXPORT void im_module_exit() {}
G_MODULE_EXPORT void im_module_list(const GtkIMContextInfo ***contexts, int *count) {
    static const GtkIMContextInfo info{"spinel", "Spinel Input Method", "spinel-ime", "", "zh"};
    static const GtkIMContextInfo *list[]{&info}; *contexts = list; *count = 1;
}
G_MODULE_EXPORT GtkIMContext *im_module_create(const char *id) {
    return std::strcmp(id, "spinel") == 0 ? GTK_IM_CONTEXT(g_object_new(spinel_gtk_context_get_type(), nullptr)) : nullptr;
}
}
