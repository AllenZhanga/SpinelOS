#include <gtk/gtk.h>
#include <gio/gunixsocketaddress.h>
#include <array>
#include <string>
#include <string_view>
#include <sys/stat.h>

namespace {
struct Field { GtkWidget *entry = nullptr; std::string preedit; bool delay_burst = false; };
struct Probe {
    GtkApplication *application = nullptr;
    GtkWidget *window = nullptr;
    GSocketService *service = nullptr;
    std::array<Field, 2> fields;
    std::size_t active = 0;
    std::string socket;

    static const char *text(GtkWidget *entry) {
#if GTK_MAJOR_VERSION >= 4
        return gtk_editable_get_text(GTK_EDITABLE(entry));
#else
        return gtk_entry_get_text(GTK_ENTRY(entry));
#endif
    }
    static void clear(GtkWidget *entry) {
#if GTK_MAJOR_VERSION >= 4
        gtk_editable_set_text(GTK_EDITABLE(entry), "");
#else
        gtk_entry_set_text(GTK_ENTRY(entry), "");
#endif
    }

    ~Probe() {
        if (service) { g_socket_service_stop(service); g_object_unref(service); }
        if (window) {
#if GTK_MAJOR_VERSION >= 4
            gtk_window_destroy(GTK_WINDOW(window));
#else
            gtk_widget_destroy(window);
#endif
        }
        if (application) g_object_unref(application);
    }
    std::string command(const std::string &name) {
        auto *entry = fields[active].entry;
        if (name == "ready") {
            auto *focus = window ? gtk_window_get_focus(GTK_WINDOW(window)) : nullptr;
            return focus && gtk_window_is_active(GTK_WINDOW(window)) &&
                (focus == entry || gtk_widget_is_ancestor(focus, entry)) ? "1" : "0";
        }
        if (name == "toolkit") return GTK_MAJOR_VERSION >= 4 ? "GTK4" : "GTK3";
        if (name == "text") return text(entry);
        if (name == "text1") return text(fields[0].entry);
        if (name == "text2") return text(fields[1].entry);
        if (name == "preedit") return fields[active].preedit;
        if (name == "delay-burst") { fields[active].delay_burst = true; return "OK"; }
        if (name == "focus1" || name == "focus2") {
            active = name == "focus1" ? 0 : 1;
            gtk_widget_grab_focus(fields[active].entry);
        } else if (name == "clear") clear(entry);
        else if (name == "password" || name == "normal") {
            gtk_entry_set_visibility(GTK_ENTRY(entry), name != "password");
            gtk_entry_set_input_purpose(GTK_ENTRY(entry), name == "password" ? GTK_INPUT_PURPOSE_PASSWORD : GTK_INPUT_PURPOSE_FREE_FORM);
            clear(entry);
            gtk_widget_grab_focus(entry);
        } else if (name == "quit") g_application_quit(G_APPLICATION(application));
        else return "ERROR";
        return "OK";
    }
    void activate() {
        window = gtk_application_window_new(application);
        gtk_window_set_title(GTK_WINDOW(window), GTK_MAJOR_VERSION >= 4 ? "Spinel 输入法 · GTK4 集成测试" : "Spinel 输入法 · GTK3 集成测试");
        gtk_window_set_default_size(GTK_WINDOW(window), 620, 260);
        auto *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
        gtk_widget_set_margin_top(box, 24); gtk_widget_set_margin_bottom(box, 24);
        gtk_widget_set_margin_start(box, 24); gtk_widget_set_margin_end(box, 24);
#if GTK_MAJOR_VERSION >= 4
        gtk_window_set_child(GTK_WINDOW(window), box);
#else
        gtk_container_add(GTK_CONTAINER(window), box);
#endif
        auto *heading = gtk_label_new("原生文本输入与焦点切换");
        gtk_label_set_xalign(GTK_LABEL(heading), 0);
#if GTK_MAJOR_VERSION >= 4
        gtk_box_append(GTK_BOX(box), heading);
#else
        gtk_box_pack_start(GTK_BOX(box), heading, FALSE, FALSE, 0);
#endif
        for (std::size_t i = 0; i < fields.size(); ++i) {
            fields[i].entry = gtk_entry_new();
            gtk_entry_set_placeholder_text(GTK_ENTRY(fields[i].entry), i == 0 ? "输入区一" : "输入区二");
#if GTK_MAJOR_VERSION >= 4
            gtk_box_append(GTK_BOX(box), fields[i].entry);
            auto *delegate = gtk_editable_get_delegate(GTK_EDITABLE(fields[i].entry));
            g_signal_connect(delegate, "changed", G_CALLBACK(+[](GtkEditable *editable, gpointer data) {
                auto &field = *static_cast<Field *>(data);
                if (field.delay_burst && std::char_traits<char>::length(gtk_editable_get_text(editable)) > 4000) {
                    field.delay_burst = false;
                    // Model a busy application while processing a large commit.
                    // Only this private probe stalls, never the input service.
                    g_usleep(180000);
                }
            }), &fields[i]);
            g_signal_connect(delegate, "preedit-changed", G_CALLBACK(+[](GtkText *, const char *text, gpointer data) {
                static_cast<Field *>(data)->preedit = text ? text : "";
            }), &fields[i]);
#else
            gtk_box_pack_start(GTK_BOX(box), fields[i].entry, FALSE, FALSE, 0);
            g_signal_connect(fields[i].entry, "preedit-changed", G_CALLBACK(+[](GtkEntry *, const char *text, gpointer data) {
                static_cast<Field *>(data)->preedit = text ? text : "";
            }), &fields[i]);
#endif
        }
        service = g_socket_service_new();
        auto *address = g_unix_socket_address_new(socket.c_str());
        GError *error = nullptr;
        if (!g_socket_listener_add_address(G_SOCKET_LISTENER(service), address, G_SOCKET_TYPE_STREAM,
                                          G_SOCKET_PROTOCOL_DEFAULT, nullptr, nullptr, &error)) {
            g_printerr("Cannot open GTK probe socket: %s\n", error ? error->message : "unknown error");
            g_clear_error(&error); g_object_unref(address); g_application_quit(G_APPLICATION(application)); return;
        }
        g_object_unref(address);
        g_signal_connect(service, "incoming", G_CALLBACK(+[](GSocketService *, GSocketConnection *connection, GObject *, gpointer data) -> gboolean {
            auto &self = *static_cast<Probe *>(data);
            g_socket_set_timeout(g_socket_connection_get_socket(connection), 1);
            char buffer[1024]{};
            const auto length = g_input_stream_read(g_io_stream_get_input_stream(G_IO_STREAM(connection)), buffer, sizeof(buffer) - 1, nullptr, nullptr);
            if (length > 0) {
                std::string request(buffer, static_cast<std::size_t>(length));
                request.erase(request.find_last_not_of("\r\n") + 1);
                const auto response = self.command(request) + '\n';
                g_output_stream_write_all(g_io_stream_get_output_stream(G_IO_STREAM(connection)), response.data(), response.size(), nullptr, nullptr, nullptr);
            }
            g_io_stream_close(G_IO_STREAM(connection), nullptr, nullptr);
            return TRUE;
        }), this);
        g_socket_service_start(service);
#if GTK_MAJOR_VERSION < 4
        gtk_widget_show_all(window);
#endif
        gtk_window_present(GTK_WINDOW(window));
        gtk_widget_grab_focus(fields[0].entry);
    }
};
}

int main(int argc, char **argv) {
    if (argc != 3 || std::string_view(argv[1]) != "--socket") return 2;
    umask(0077);
    Probe probe;
    probe.socket = argv[2];
    probe.application = gtk_application_new("org.spinelos.ImeGtkProbe", G_APPLICATION_NON_UNIQUE);
    g_signal_connect(probe.application, "activate", G_CALLBACK(+[](GtkApplication *, gpointer data) { static_cast<Probe *>(data)->activate(); }), &probe);
    return g_application_run(G_APPLICATION(probe.application), 1, argv);
}
