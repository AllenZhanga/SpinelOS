#include <gtk/gtk.h>
#include <gtk/gtkimmodule.h>
#include <gdk/gdkx.h>
#include <cstring>
#include <initializer_list>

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
    bool focused, transport_focused, bypass, muted, x11;
    GdkRectangle cursor;
    bool have_cursor;
    guint cursor_source;
};
struct SpinelGtkContextClass { GtkIMContextClass parent; };
G_DEFINE_DYNAMIC_TYPE(SpinelGtkContext, spinel_gtk_context, GTK_TYPE_IM_CONTEXT)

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
    if (changed) g_signal_emit_by_name(self, "preedit-changed");
}

static void spinel_gtk_context_init(SpinelGtkContext *self) {
    self->transport = GTK_IM_CONTEXT(g_object_new(spinel_gtk_transport_get_type(), nullptr));
    self->x11 = true;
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
            if (!self->muted && !self->bypass && hint) g_signal_emit_by_name(self, g_signal_name(hint->signal_id));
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
        return gtk_im_context_filter_keypress(self->transport, event);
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
    };
    context->focus_out = +[](GtkIMContext *context) {
        auto *self = reinterpret_cast<SpinelGtkContext *>(context); self->focused = false;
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
        auto *self = reinterpret_cast<SpinelGtkContext *>(context); self->have_cursor = false;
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
