#include "ime_editor_test_support.hpp"
#include "ime/control.hpp"
#include <filesystem>
#include <X11/Xlib.h>
#include <X11/Xatom.h>

using namespace spinel::ime::testing;

namespace {
struct Directory {
    Display *display = nullptr;
    Window owner = 0;
    Atom servers = 0, sentinel = 0, selection = 0;
    std::vector<Atom> read() {
        Atom type = 0; int format = 0; unsigned long count = 0, after = 0; unsigned char *data = nullptr;
        const auto status = XGetWindowProperty(display, DefaultRootWindow(display), servers, 0, 256, False, XA_ATOM, &type, &format, &count, &after, &data);
        require(status == Success && !after && (type == None || (type == XA_ATOM && format == 32)), "invalid private XIM directory");
        const auto *values = reinterpret_cast<Atom *>(data);
        std::vector<Atom> result; if (count) result.assign(values, values + count);
        if (data) XFree(data);
        return result;
    }
    void write(const std::vector<Atom> &names) {
        XChangeProperty(display, DefaultRootWindow(display), servers, XA_ATOM, 32, PropModeReplace, reinterpret_cast<const unsigned char *>(names.data()), names.size()); XSync(display, False);
    }
    Directory() {
        display = XOpenDisplay(nullptr); require(display, "cannot open the private XIM directory");
        servers = XInternAtom(display, "XIM_SERVERS", False); sentinel = XInternAtom(display, "@server=spinel-test-foreign", False);
        selection = XInternAtom(display, "@server=spinel", False);
        owner = XCreateSimpleWindow(display, DefaultRootWindow(display), 0, 0, 1, 1, 0, 0, 0);
        auto names = read(); names.push_back(sentinel); write(names);
    }
    ~Directory() {
        if (!display) return;
        if (XGetSelectionOwner(display, selection) == owner) XSetSelectionOwner(display, selection, None, CurrentTime);
        auto names = read(); std::erase(names, sentinel); write(names);
        XDestroyWindow(display, owner); XCloseDisplay(display);
    }
};
void click_candidate(Injector &injector) {
    auto *display = XOpenDisplay(nullptr); require(display, "cannot inspect the private XIM popup");
    Window root = 0, parent = 0, *children = nullptr; unsigned count = 0;
    require(XQueryTree(display, DefaultRootWindow(display), &root, &parent, &children, &count), "cannot inspect XIM popup windows");
    bool clicked = false;
    for (unsigned i = 0; i < count; ++i) {
        char *name = nullptr;
        if (XFetchName(display, children[i], &name) && name && std::string_view(name) == "Spinel Input Method") {
            XWindowAttributes geometry{}; XGetWindowAttributes(display, children[i], &geometry);
            if (geometry.map_state == IsViewable) {
                injector.click(geometry.x + 68, geometry.y + 76, DisplayWidth(display, DefaultScreen(display)), DisplayHeight(display, DefaultScreen(display)));
                clicked = true;
            }
        }
        if (name) XFree(name);
    }
    if (children) XFree(children);
    XCloseDisplay(display);
    require(clicked, "XIM candidate popup was not mapped");
}
}

int main(int argc, char **argv) {
    if (argc != 4) return 2;
    try {
        const char *runtime = std::getenv("XDG_RUNTIME_DIR"), *display = std::getenv("DISPLAY");
        require(runtime && std::string_view(runtime).starts_with("/tmp/spinel-ime-wayland-") && display && *display, "private XWayland display is missing");
        Directory directory;
        const auto personal = std::string(runtime) + "/xim-personal.log";
        Child service; service.start(argv[1], argv[2], personal, false, true, true);
        Injector injector; injector.initialize();
        for (const std::string style : {"callbacks", "root", "position"}) {
            const auto socket = std::string(runtime) + "/xim-" + style + ".sock";
            Child application; application.start_args({argv[3], "--socket", socket, style});
            expect(injector, socket, "ready", "1", "Xlib editor did not become active");
            expect(injector, socket, "spot", "24,80", "XIM nested cursor-location query failed");
            injector.type("shurufa");
            if (style == "callbacks") expect(injector, socket, "preedit", "shurufa", "XIM preedit dropped pinyin letters");
            pump(injector, 30);
            const auto raw = request(socket, "text");
            if (!raw.empty()) std::cerr << "XIM unexpected raw text: " << raw << '\n';
            require(raw.empty(), "XIM raw pinyin leaked into the editor");
            if (style == "position") if (const char *path = std::getenv("SPINEL_IME_XIM_SCREENSHOT")) {
                Child capture; capture.start_args({"/usr/bin/grim", path});
                const auto status = capture.stop(0); require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "XIM candidate screenshot failed");
            }
            injector.tap(KEY_SPACE);
            expect(injector, socket, "text", "输入法", "Xutf8LookupString did not receive Chinese text");
            std::cout << "PASS Xlib " << style << " connection, style negotiation and Chinese commit\n";
            request(socket, "clear"); pump(injector, 30);
            injector.type("shurufa");
            if (style == "callbacks") expect(injector, socket, "preedit", "shurufa", "XIM mouse selection preedit did not start");
            pump(injector, 50); click_candidate(injector);
            expect(injector, socket, "text", "输入法", "XIM mouse selection did not commit a candidate");
            request(socket, "clear"); pump(injector, 30);
            injector.type("ji"); injector.tap(KEY_SPACE); injector.type("biaoqing"); injector.tap(KEY_SPACE);
            expect(injector, socket, "text", "𠮷🙂", "XIM Compound Text lost supplementary-plane characters");
            request(socket, "clear"); pump(injector, 30);
            injector.type("abc"); injector.tap(KEY_COMMA);
            expect(injector, socket, "text", "abc,", "XIM changed punctuation in unconverted Latin text");
            request(socket, "clear"); pump(injector, 30);
            injector.tap(KEY_3); injector.tap(KEY_DOT); injector.tap(KEY_1); injector.tap(KEY_4);
            expect(injector, socket, "text", "3.14", "XIM changed the decimal point");
            request(socket, "clear"); pump(injector, 30);
            std::string expected;
            for (int i = 0; i < 100; ++i) { injector.type("shurufa"); injector.tap(KEY_SPACE); expected += "输入法"; }
            expect(injector, socket, "text", expected, "XIM continuous conversion lost or duplicated text", std::chrono::seconds(10));
            request(socket, "clear"); pump(injector, 30);
            injector.type("shurufa"); injector.tap(KEY_SPACE); injector.tap(KEY_BACKSPACE); injector.type("shurufa"); injector.tap(KEY_SPACE);
            expect(injector, socket, "text", "输入输入法", "XIM raw editing crossed converted text");
            request(socket, "clear"); pump(injector, 30);
            injector.toggle(); injector.type("abc"); injector.toggle(); injector.type("shurufa"); injector.tap(KEY_SPACE);
            expect(injector, socket, "text", "abc输入法", "XIM English and Chinese mode switching lost text");
            request(socket, "clear"); pump(injector, 30);
            injector.type("shu");
            if (style == "callbacks") expect(injector, socket, "preedit", "shu", "XIM reset composition did not start");
            else pump(injector, 50);
            require(request(socket, "reset") == "shu", "Xutf8ResetIC lost original pinyin");
            request(socket, "focus2"); pump(injector, 30);
            injector.type("shurufa"); injector.tap(KEY_SPACE);
            expect(injector, socket, "text2", "输入法", "XIM field focus switch failed");
            require(request(socket, "text1").empty(), "XIM committed to the old field");
            request(socket, "clear");
            require(request(socket, "disabled") == "OK", "XIM client could not disable preedit");
            pump(injector, 30); injector.type("mimaceshi");
            expect(injector, socket, "text", "mimaceshi", "XIM disabled context was converted");
            require(request(socket, "preedit").empty(), "XIM disabled context kept preedit");
            require(request(socket, "normal") == "OK", "XIM client could not reenable preedit");
            std::cout << "PASS Xlib " << style << " burst, editing, focus, reset and disabled-context input\n";
            request(socket, "quit"); const auto status = application.stop(0);
            require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "Xlib probe did not close cleanly");
        }
        const auto status = service.stop(); require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "XIM service did not stop cleanly");
        require(!std::filesystem::exists(personal), "legacy XIM input unexpectedly created learning data");
        const auto names = directory.read();
        require(std::find(names.begin(), names.end(), directory.sentinel) != names.end(), "XIM shutdown removed another server's registration");
        require(std::find(names.begin(), names.end(), directory.selection) == names.end(), "XIM shutdown left its own registration behind");
        XSetSelectionOwner(directory.display, directory.selection, directory.owner, CurrentTime); XSync(directory.display, False);
        Child conflict; conflict.start_args({argv[1], "--dictionary", argv[2], "--no-learning", "--xim"});
        const auto conflict_status = conflict.stop(0);
        require(WIFEXITED(conflict_status) && WEXITSTATUS(conflict_status) == 1 &&
            XGetSelectionOwner(directory.display, directory.selection) == directory.owner, "XIM startup stole an existing selection");
        std::cout << "PASS XIM directory preservation and selection ownership\n";
        std::cout << "Native XIM/Xlib integration tests passed\n"; return 0;
    } catch (const std::exception &error) { std::cerr << "[FAIL] " << error.what() << '\n'; return 1; }
}
