#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <gio/gunixsocketaddress.h>
#include <glib-unix.h>
#include <array>
#include <clocale>
#include <cstring>
#include <iostream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {
struct Field { XIC context = nullptr; std::string text, preedit; std::size_t cursor = 0; };
struct Probe {
    Display *display = nullptr;
    Window window = 0;
    XIM im = nullptr;
    XFontSet fonts = nullptr;
    std::array<Field, 2> fields;
    std::size_t active = 0;
    bool focused = false;
    GMainLoop *loop = nullptr;
    GSocketService *socket = nullptr;
    guint source = 0;
    std::string path;
    ~Probe() {
        if (source) g_source_remove(source);
        if (socket) { g_socket_service_stop(socket); g_object_unref(socket); }
        for (auto &field : fields) if (field.context) XDestroyIC(field.context);
        if (im) XCloseIM(im);
        if (fonts) XFreeFontSet(display, fonts);
        if (window) XDestroyWindow(display, window);
        if (display) XCloseDisplay(display);
        if (loop) g_main_loop_unref(loop);
        if (!path.empty()) unlink(path.c_str());
    }
    std::string command(const std::string &name) {
        auto &field = fields[active];
        if (name == "ready") return focused && field.context ? "1" : "0";
        if (name == "text") return field.text;
        if (name == "text1") return fields[0].text;
        if (name == "text2") return fields[1].text;
        if (name == "preedit") return field.preedit;
        if (name == "spot") {
            XPoint *spot = nullptr; auto *nested = XVaCreateNestedList(0, XNSpotLocation, &spot, nullptr);
            const auto *error = XGetICValues(field.context, XNPreeditAttributes, nested, nullptr); XFree(nested);
            if (error) std::cerr << "XGetICValues rejected " << error << '\n';
            const auto result = error || !spot ? "ERROR" : std::to_string(spot->x) + "," + std::to_string(spot->y);
            if (spot) XFree(spot);
            return result;
        }
        if (name == "focus1" || name == "focus2") {
            XUnsetICFocus(field.context); active = name == "focus1" ? 0 : 1; XSetICFocus(fields[active].context); XFlush(display);
        } else if (name == "clear") { auto *raw = Xutf8ResetIC(field.context); if (raw) XFree(raw); field.text.clear(); field.preedit.clear(); field.cursor = 0; }
        else if (name == "reset") {
            auto *raw = Xutf8ResetIC(field.context); const std::string result = raw ? raw : ""; if (raw) XFree(raw); return result;
        } else if (name == "disabled" || name == "normal") {
            auto *nested = XVaCreateNestedList(0, XNPreeditState, name == "disabled" ? XIMPreeditDisable : XIMPreeditEnable, nullptr);
            const auto *error = XSetICValues(field.context, XNPreeditAttributes, nested, nullptr); XFree(nested);
            if (error) { std::cerr << "XSetICValues rejected " << error << '\n'; return "ERROR"; }
        } else if (name == "quit") g_main_loop_quit(loop);
        else return "ERROR";
        return "OK";
    }
    void key(XKeyEvent &key) {
        auto &field = fields[active];
        std::array<char, 8192> text{}; KeySym symbol = 0; Status status = 0;
        const auto length = Xutf8LookupString(field.context, &key, text.data(), text.size(), &symbol, &status);
        if (status == XBufferOverflow) throw std::runtime_error("XIM fixture lookup overflow");
        if (symbol == XK_BackSpace) {
            if (field.cursor) { const auto before = g_utf8_find_prev_char(field.text.data(), field.text.data() + field.cursor) - field.text.data(); field.text.erase(before, field.cursor - before); field.cursor = before; }
        } else if (symbol == XK_Left) {
            if (field.cursor) field.cursor = g_utf8_find_prev_char(field.text.data(), field.text.data() + field.cursor) - field.text.data();
        } else if (symbol == XK_Right) {
            if (field.cursor < field.text.size()) field.cursor = g_utf8_next_char(field.text.data() + field.cursor) - field.text.data();
        } else if ((status == XLookupChars || status == XLookupBoth) && length > 0) {
            const std::string_view inserted(text.data(), length);
            if (static_cast<unsigned char>(inserted[0]) >= 0x20 || inserted[0] == '\r') {
                field.text.insert(field.cursor, inserted == "\r" ? "\n" : std::string(inserted)); field.cursor += length;
            }
        }
    }
    void dispatch() {
        while (XPending(display)) {
            XEvent event{}; XNextEvent(display, &event);
            if (XFilterEvent(&event, None)) continue;
            if (event.type == FocusIn) { focused = true; XSetICFocus(fields[active].context); }
            else if (event.type == FocusOut) { focused = false; XUnsetICFocus(fields[active].context); }
            else if (event.type == KeyPress) key(event.xkey);
        }
    }
    void open(const std::string &style_name) {
        display = XOpenDisplay(nullptr); if (!display) throw std::runtime_error("private XWayland display is unavailable");
        window = XCreateSimpleWindow(display, DefaultRootWindow(display), 40, 40, 620, 260, 0, 0, 0xffffff);
        XStoreName(display, window, "Spinel XIM · Xlib integration probe");
        XSelectInput(display, window, KeyPressMask | KeyReleaseMask | FocusChangeMask | ExposureMask);
        XSetLocaleModifiers("@im=spinel"); im = XOpenIM(display, nullptr, nullptr, nullptr);
        if (!im) throw std::runtime_error("XOpenIM did not discover the Spinel server");
        XIMStyles *styles = nullptr;
        if (XGetIMValues(im, XNQueryInputStyle, &styles, nullptr) || !styles) throw std::runtime_error("cannot query XIM styles");
        const XIMStyle style = (style_name == "callbacks" ? XIMPreeditCallbacks : style_name == "position" ? XIMPreeditPosition : XIMPreeditNothing) | XIMStatusNothing;
        bool supported = false; for (unsigned i = 0; i < styles->count_styles; ++i) supported |= styles->supported_styles[i] == style; XFree(styles);
        if (!supported) throw std::runtime_error("XIM test style is not supported");
        if (style_name == "position") {
            char **missing = nullptr, *fallback = nullptr; int count = 0;
            fonts = XCreateFontSet(display, "fixed", &missing, &count, &fallback);
            if (missing) XFreeStringList(missing);
            if (!fonts) throw std::runtime_error("XIM position probe needs an X font set");
        }
        for (auto &field : fields) {
            XIMCallback start{reinterpret_cast<XPointer>(&field), reinterpret_cast<XIMProc>(+[](XIM, XPointer, XPointer) -> int { return -1; })};
            XIMCallback draw{reinterpret_cast<XPointer>(&field), +[](XIM, XPointer pointer, XPointer payload) {
                auto &field = *reinterpret_cast<Field *>(pointer); auto &change = *reinterpret_cast<XIMPreeditDrawCallbackStruct *>(payload);
                std::string text;
                if (change.text) {
                    if (change.text->encoding_is_wchar) {
                        auto *utf8 = g_ucs4_to_utf8(reinterpret_cast<const gunichar *>(change.text->string.wide_char), change.text->length, nullptr, nullptr, nullptr);
                        if (utf8) { text = utf8; g_free(utf8); }
                    } else if (change.text->string.multi_byte) text = change.text->string.multi_byte;
                }
                const auto begin = g_utf8_offset_to_pointer(field.preedit.c_str(), std::min<glong>(change.chg_first, g_utf8_strlen(field.preedit.c_str(), -1))) - field.preedit.c_str();
                const auto end = g_utf8_offset_to_pointer(field.preedit.c_str() + begin, std::min<glong>(change.chg_length, g_utf8_strlen(field.preedit.c_str() + begin, -1))) - field.preedit.c_str();
                field.preedit.replace(begin, end - begin, text);
            }};
            XIMCallback done{reinterpret_cast<XPointer>(&field), +[](XIM, XPointer pointer, XPointer) { reinterpret_cast<Field *>(pointer)->preedit.clear(); }};
            XPoint spot{24,80};
            auto *nested = fonts ? XVaCreateNestedList(0, XNFontSet, fonts, XNSpotLocation, &spot, nullptr) :
                XVaCreateNestedList(0, XNPreeditStartCallback, &start, XNPreeditDrawCallback, &draw, XNPreeditDoneCallback, &done, XNSpotLocation, &spot, nullptr);
            field.context = XCreateIC(im, XNInputStyle, style, XNClientWindow, window, XNFocusWindow, window, XNPreeditAttributes, nested, nullptr);
            XFree(nested);
            if (!field.context) throw std::runtime_error("XCreateIC failed");
            // Xlib installs a filter when creating an IC. These two fields
            // share a window, so only the actively focused IC may keep it.
            XUnsetICFocus(field.context);
        }
        XMapWindow(display, window); XFlush(display);
        loop = g_main_loop_new(nullptr, FALSE);
        source = g_unix_fd_add(ConnectionNumber(display), static_cast<GIOCondition>(G_IO_IN | G_IO_HUP | G_IO_ERR), +[](gint, GIOCondition condition, void *data) -> gboolean {
            auto &self = *static_cast<Probe *>(data);
            if (condition & (G_IO_HUP | G_IO_ERR)) { self.source = 0; g_main_loop_quit(self.loop); return G_SOURCE_REMOVE; }
            try { self.dispatch(); } catch (const std::exception &error) { g_printerr("%s\n", error.what()); g_main_loop_quit(self.loop); }
            return G_SOURCE_CONTINUE;
        }, this);
        socket = g_socket_service_new();
        auto *address = g_unix_socket_address_new(path.c_str()); GError *error = nullptr;
        const bool bound = g_socket_listener_add_address(G_SOCKET_LISTENER(socket), address, G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_DEFAULT, nullptr, nullptr, &error);
        g_object_unref(address); if (!bound) { const std::string message = error ? error->message : "cannot create XIM probe socket"; g_clear_error(&error); throw std::runtime_error(message); }
        g_signal_connect(socket, "incoming", G_CALLBACK(+[](GSocketService *, GSocketConnection *connection, GObject *, void *data) -> gboolean {
            auto &self = *static_cast<Probe *>(data); g_socket_set_timeout(g_socket_connection_get_socket(connection), 1);
            char buffer[1024]{};
            const auto count = g_input_stream_read(g_io_stream_get_input_stream(G_IO_STREAM(connection)), buffer, sizeof(buffer)-1, nullptr, nullptr);
            if (count > 0) {
                std::string command(buffer, count); command.erase(command.find_last_not_of("\r\n") + 1);
                const auto reply = self.command(command) + '\n';
                g_output_stream_write_all(g_io_stream_get_output_stream(G_IO_STREAM(connection)), reply.data(), reply.size(), nullptr, nullptr, nullptr);
            }
            g_io_stream_close(G_IO_STREAM(connection), nullptr, nullptr); return TRUE;
        }), this);
        g_socket_service_start(socket); dispatch();
    }
};
}

int main(int argc, char **argv) {
    if (argc != 4 || std::string_view(argv[1]) != "--socket") return 2;
    std::setlocale(LC_ALL, "C.UTF-8"); umask(0077);
    try { Probe probe; probe.path = argv[2]; probe.open(argv[3]); g_main_loop_run(probe.loop); return 0; }
    catch (const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
}
