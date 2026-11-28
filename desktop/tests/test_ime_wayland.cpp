#include "ime/user_dictionary.hpp"
#include "text-input-unstable-v3-client-protocol.h"
#include "virtual-keyboard-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstring>
#include <functional>
#include <iostream>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <spawn.h>
#include <stdexcept>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

namespace {

void require(bool condition, const char *message) { if (!condition) throw std::runtime_error(message); }
using Clock = std::chrono::steady_clock;

struct Child {
    pid_t pid = -1;
    ~Child() { stop(); }
    void start(const char *program, const char *dictionary, const std::string &personal, bool learning = true) {
        std::vector<std::string> values{program, "--dictionary", dictionary, "--user-dictionary", personal};
        if (!learning) values.push_back("--no-learning");
        std::vector<char *> args;
        for (auto &value : values) args.push_back(value.data());
        args.push_back(nullptr);
        require(posix_spawn(&pid, program, nullptr, nullptr, args.data(), environ) == 0, "cannot start input service");
    }
    void stop(int signal = SIGTERM) {
        if (pid <= 0) return;
        kill(pid, signal);
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        pid = -1;
    }
};

struct Injector {
    wl_display *display = nullptr;
    wl_registry *registry = nullptr;
    wl_seat *seat = nullptr;
    zwp_virtual_keyboard_manager_v1 *manager = nullptr;
    zwp_virtual_keyboard_v1 *keyboard = nullptr;
    xkb_context *context = nullptr;
    xkb_keymap *keymap = nullptr;
    xkb_state *state = nullptr;
    ~Injector() {
        if (keyboard) zwp_virtual_keyboard_v1_destroy(keyboard);
        if (manager) zwp_virtual_keyboard_manager_v1_destroy(manager);
        if (seat) wl_seat_release(seat);
        if (registry) wl_registry_destroy(registry);
        if (display) { wl_display_flush(display); wl_display_disconnect(display); }
        if (state) xkb_state_unref(state);
        if (keymap) xkb_keymap_unref(keymap);
        if (context) xkb_context_unref(context);
    }
    void initialize() {
        display = wl_display_connect(nullptr);
        require(display, "cannot connect injector");
        registry = wl_display_get_registry(display);
        static const wl_registry_listener listener = {
            .global = +[](void *data, wl_registry *registry, std::uint32_t id, const char *name, std::uint32_t version) {
                auto &self = *static_cast<Injector *>(data);
                if (std::strcmp(name, wl_seat_interface.name) == 0 && !self.seat) {
                    self.seat = static_cast<wl_seat *>(wl_registry_bind(registry, id, &wl_seat_interface, std::min(version, 5u)));
                    static const wl_seat_listener seat_listener = {
                        .capabilities = +[](void *, wl_seat *, std::uint32_t) {}, .name = +[](void *, wl_seat *, const char *) {}
                    };
                    wl_seat_add_listener(self.seat, &seat_listener, &self);
                } else if (std::strcmp(name, zwp_virtual_keyboard_manager_v1_interface.name) == 0) {
                    self.manager = static_cast<zwp_virtual_keyboard_manager_v1 *>(wl_registry_bind(registry, id, &zwp_virtual_keyboard_manager_v1_interface, 1));
                }
            },
            .global_remove = +[](void *, wl_registry *, std::uint32_t) {}
        };
        wl_registry_add_listener(registry, &listener, this);
        require(wl_display_roundtrip(display) >= 0 && seat && manager, "injector protocols unavailable");
        context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        xkb_rule_names names{}; names.layout = "us";
        keymap = xkb_keymap_new_from_names(context, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
        require(keymap, "cannot make test keymap");
        state = xkb_state_new(keymap);
        char *text = xkb_keymap_get_as_string(keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
        require(text, "cannot serialize test keymap");
        const auto size = std::strlen(text) + 1;
        const int fd = memfd_create("spinel-ime-test-keymap", MFD_CLOEXEC);
        require(fd >= 0 && ftruncate(fd, static_cast<off_t>(size)) == 0, "cannot allocate test keymap");
        require(write(fd, text, size) == static_cast<ssize_t>(size), "cannot write test keymap");
        free(text);
        keyboard = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(manager, seat);
        zwp_virtual_keyboard_v1_keymap(keyboard, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, static_cast<std::uint32_t>(size));
        close(fd);
        require(wl_display_roundtrip(display) >= 0, "cannot register virtual keyboard");
    }
    void key(std::uint32_t code, bool pressed) {
        const auto now = static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count());
        zwp_virtual_keyboard_v1_key(keyboard, now, code, pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);
        xkb_state_update_key(state, code + 8, pressed ? XKB_KEY_DOWN : XKB_KEY_UP);
        zwp_virtual_keyboard_v1_modifiers(keyboard, xkb_state_serialize_mods(state, XKB_STATE_MODS_DEPRESSED),
            xkb_state_serialize_mods(state, XKB_STATE_MODS_LATCHED), xkb_state_serialize_mods(state, XKB_STATE_MODS_LOCKED),
            xkb_state_serialize_layout(state, XKB_STATE_LAYOUT_EFFECTIVE));
        wl_display_flush(display);
    }
    void tap(std::uint32_t code) { key(code, true); key(code, false); }
    void type(std::string_view text) {
        static const std::uint32_t codes[] = {KEY_A,KEY_B,KEY_C,KEY_D,KEY_E,KEY_F,KEY_G,KEY_H,KEY_I,KEY_J,KEY_K,KEY_L,KEY_M,
            KEY_N,KEY_O,KEY_P,KEY_Q,KEY_R,KEY_S,KEY_T,KEY_U,KEY_V,KEY_W,KEY_X,KEY_Y,KEY_Z};
        for (char value : text) { require(value >= 'a' && value <= 'z', "test input is not ASCII pinyin"); tap(codes[value - 'a']); }
    }
    void toggle() { key(KEY_LEFTCTRL, true); tap(KEY_SPACE); key(KEY_LEFTCTRL, false); }
};

struct Application {
    wl_display *display = nullptr;
    wl_registry *registry = nullptr;
    wl_compositor *compositor = nullptr;
    wl_shm *shm = nullptr;
    wl_seat *seat = nullptr;
    wl_keyboard *keyboard = nullptr;
    zwp_text_input_manager_v3 *manager = nullptr;
    zwp_text_input_v3 *input = nullptr;
    xdg_wm_base *wm = nullptr;
    wl_surface *surface = nullptr;
    xdg_surface *xdg = nullptr;
    xdg_toplevel *toplevel = nullptr;
    wl_buffer *buffer = nullptr;
    void *pixels = MAP_FAILED;
    bool text_focus = false, keyboard_focus = false, configured = false, surrounding_dirty = false;
    std::uint32_t purpose = 0, hints = 0, serial = 0;
    std::string preedit, pending_preedit, pending_commit, committed;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> raw_keys;
    ~Application() {
        if (input) zwp_text_input_v3_destroy(input);
        if (keyboard) wl_keyboard_release(keyboard);
        if (buffer) wl_buffer_destroy(buffer);
        if (pixels != MAP_FAILED) munmap(pixels, 640 * 240 * 4);
        if (toplevel) xdg_toplevel_destroy(toplevel);
        if (xdg) xdg_surface_destroy(xdg);
        if (surface) wl_surface_destroy(surface);
        if (wm) xdg_wm_base_destroy(wm);
        if (manager) zwp_text_input_manager_v3_destroy(manager);
        if (seat) wl_seat_release(seat);
        if (shm) wl_shm_destroy(shm);
        if (compositor) wl_compositor_destroy(compositor);
        if (registry) wl_registry_destroy(registry);
        if (display) { wl_display_flush(display); wl_display_disconnect(display); }
    }
    void keyboard_setup() {
        if (keyboard) return;
        keyboard = wl_seat_get_keyboard(seat);
        static const wl_keyboard_listener listener = {
            .keymap = +[](void *, wl_keyboard *, std::uint32_t, int fd, std::uint32_t) { close(fd); },
            .enter = +[](void *data, wl_keyboard *, std::uint32_t, wl_surface *, wl_array *) { static_cast<Application *>(data)->keyboard_focus = true; },
            .leave = +[](void *data, wl_keyboard *, std::uint32_t, wl_surface *) { static_cast<Application *>(data)->keyboard_focus = false; },
            .key = +[](void *data, wl_keyboard *, std::uint32_t, std::uint32_t, std::uint32_t code, std::uint32_t state) {
                static_cast<Application *>(data)->raw_keys.emplace_back(code, state);
            },
            .modifiers = +[](void *, wl_keyboard *, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t) {},
            .repeat_info = +[](void *, wl_keyboard *, std::int32_t, std::int32_t) {}
        };
        wl_keyboard_add_listener(keyboard, &listener, this);
    }
    void input_commit() { ++serial; zwp_text_input_v3_commit(input); wl_display_flush(display); }
    void configure_input(bool enable = true) {
        if (enable) zwp_text_input_v3_enable(input);
        zwp_text_input_v3_set_content_type(input, hints, purpose);
        zwp_text_input_v3_set_cursor_rectangle(input, 30, 40, 1, 24);
        zwp_text_input_v3_set_surrounding_text(input, "", 0, 0);
        input_commit();
    }
    void initialize() {
        display = wl_display_connect(nullptr);
        require(display, "cannot connect application");
        registry = wl_display_get_registry(display);
        static const wl_registry_listener registry_listener = {
            .global = +[](void *data, wl_registry *registry, std::uint32_t id, const char *name, std::uint32_t version) {
                auto &self = *static_cast<Application *>(data);
                if (std::strcmp(name, wl_compositor_interface.name) == 0) self.compositor = static_cast<wl_compositor *>(wl_registry_bind(registry,id,&wl_compositor_interface,std::min(version,4u)));
                else if (std::strcmp(name, wl_shm_interface.name) == 0) self.shm = static_cast<wl_shm *>(wl_registry_bind(registry,id,&wl_shm_interface,1));
                else if (std::strcmp(name, xdg_wm_base_interface.name) == 0) {
                    self.wm = static_cast<xdg_wm_base *>(wl_registry_bind(registry,id,&xdg_wm_base_interface,1));
                    static const xdg_wm_base_listener listener = {.ping = +[](void *, xdg_wm_base *wm, std::uint32_t serial) { xdg_wm_base_pong(wm,serial); }};
                    xdg_wm_base_add_listener(self.wm,&listener,&self);
                } else if (std::strcmp(name, zwp_text_input_manager_v3_interface.name) == 0) self.manager = static_cast<zwp_text_input_manager_v3 *>(wl_registry_bind(registry,id,&zwp_text_input_manager_v3_interface,1));
                else if (std::strcmp(name, wl_seat_interface.name) == 0 && !self.seat) {
                    self.seat = static_cast<wl_seat *>(wl_registry_bind(registry,id,&wl_seat_interface,std::min(version,5u)));
                    static const wl_seat_listener listener = {
                        .capabilities = +[](void *data, wl_seat *, std::uint32_t capabilities) {
                            if (capabilities & WL_SEAT_CAPABILITY_KEYBOARD) static_cast<Application *>(data)->keyboard_setup();
                        },
                        .name = +[](void *, wl_seat *, const char *) {}
                    };
                    wl_seat_add_listener(self.seat,&listener,&self);
                }
            },
            .global_remove = +[](void *, wl_registry *, std::uint32_t) {}
        };
        wl_registry_add_listener(registry,&registry_listener,this);
        require(wl_display_roundtrip(display) >= 0 && compositor && shm && wm && manager && seat,"application protocols unavailable");
        static const wl_shm_listener shm_listener = {.format = +[](void *, wl_shm *, std::uint32_t) {}};
        wl_shm_add_listener(shm, &shm_listener, this);
        input = zwp_text_input_manager_v3_get_text_input(manager,seat);
        static const zwp_text_input_v3_listener input_listener = {
            .enter = +[](void *data, zwp_text_input_v3 *, wl_surface *) { auto &self=*static_cast<Application *>(data); self.text_focus=true; self.configure_input(); },
            .leave = +[](void *data, zwp_text_input_v3 *, wl_surface *) { auto &self=*static_cast<Application *>(data); self.text_focus=false; self.preedit.clear(); },
            .preedit_string = +[](void *data, zwp_text_input_v3 *, const char *text, std::int32_t, std::int32_t) { static_cast<Application *>(data)->pending_preedit=text ? text : ""; },
            .commit_string = +[](void *data, zwp_text_input_v3 *, const char *text) { static_cast<Application *>(data)->pending_commit += text ? text : ""; },
            .delete_surrounding_text = +[](void *, zwp_text_input_v3 *, std::uint32_t, std::uint32_t) {},
            .done = +[](void *data, zwp_text_input_v3 *, std::uint32_t serial) {
                auto &self=*static_cast<Application *>(data);
                self.preedit=std::move(self.pending_preedit); self.pending_preedit.clear();
                self.surrounding_dirty |= !self.pending_commit.empty();
                self.committed += self.pending_commit; self.pending_commit.clear();
                if (serial == self.serial && self.surrounding_dirty && self.committed.size() <= 4000) {
                    self.surrounding_dirty = false;
                    zwp_text_input_v3_set_surrounding_text(self.input,self.committed.c_str(),static_cast<std::int32_t>(self.committed.size()),static_cast<std::int32_t>(self.committed.size()));
                    self.input_commit();
                }
            },
#ifdef ZWP_TEXT_INPUT_V3_ACTION_SINCE_VERSION
            .action = +[](void *, zwp_text_input_v3 *, std::uint32_t, std::uint32_t) {},
#endif
#ifdef ZWP_TEXT_INPUT_V3_LANGUAGE_SINCE_VERSION
            .language = +[](void *, zwp_text_input_v3 *, const char *) {},
#endif
#ifdef ZWP_TEXT_INPUT_V3_PREEDIT_HINT_SINCE_VERSION
            .preedit_hint = +[](void *, zwp_text_input_v3 *, std::uint32_t, std::uint32_t, std::uint32_t) {},
#endif
        };
        zwp_text_input_v3_add_listener(input,&input_listener,this);
        surface = wl_compositor_create_surface(compositor);
        xdg = xdg_wm_base_get_xdg_surface(wm,surface);
        toplevel = xdg_surface_get_toplevel(xdg);
        xdg_toplevel_set_title(toplevel,"Spinel IME protocol regression");
        static const xdg_toplevel_listener toplevel_listener = {
            .configure = +[](void *, xdg_toplevel *, std::int32_t, std::int32_t, wl_array *) {},
            .close = +[](void *, xdg_toplevel *) {},
            .configure_bounds = +[](void *, xdg_toplevel *, std::int32_t, std::int32_t) {},
            .wm_capabilities = +[](void *, xdg_toplevel *, wl_array *) {}
        };
        xdg_toplevel_add_listener(toplevel,&toplevel_listener,this);
        const int fd=memfd_create("spinel-ime-test-window",MFD_CLOEXEC);
        require(fd>=0 && ftruncate(fd,640*240*4)==0,"cannot allocate test window");
        pixels=mmap(nullptr,640*240*4,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
        require(pixels!=MAP_FAILED,"cannot map test window");
        std::fill_n(static_cast<std::uint32_t *>(pixels),640*240,0xfff8f8f8u);
        auto *pool=wl_shm_create_pool(shm,fd,640*240*4);
        buffer=wl_shm_pool_create_buffer(pool,0,640,240,640*4,WL_SHM_FORMAT_XRGB8888);
        static const wl_buffer_listener buffer_listener = {.release = +[](void *, wl_buffer *) {}};
        wl_buffer_add_listener(buffer,&buffer_listener,this);
        wl_shm_pool_destroy(pool); close(fd);
        static const xdg_surface_listener surface_listener={.configure=+[](void *data,xdg_surface *xdg,std::uint32_t serial) {
            auto &self=*static_cast<Application *>(data); xdg_surface_ack_configure(xdg,serial);
            wl_surface_attach(self.surface,self.buffer,0,0);wl_surface_damage(self.surface,0,0,640,240);wl_surface_commit(self.surface);self.configured=true;
        }};
        xdg_surface_add_listener(xdg,&surface_listener,this);
        wl_surface_commit(surface);wl_display_flush(display);
    }
};

void pump(Application &app, Injector &injector, int milliseconds) {
    const auto deadline=Clock::now()+std::chrono::milliseconds(milliseconds);
    while (Clock::now()<deadline) {
        for (auto *display : {app.display,injector.display}) {
            require(wl_display_dispatch_pending(display)>=0,"Wayland pending dispatch failed");
            wl_display_flush(display);
        }
        pollfd fds[]={{wl_display_get_fd(app.display),POLLIN,0},{wl_display_get_fd(injector.display),POLLIN,0}};
        const auto rc=poll(fds,2,10);
        if (rc<0 && errno==EINTR) continue;
        require(rc>=0,"Wayland poll failed");
        for (std::size_t i=0;i<2;++i) if (fds[i].revents) {
            require(!(fds[i].revents&(POLLHUP|POLLERR)),"Wayland test connection closed");
            require(wl_display_dispatch(i==0 ? app.display : injector.display)>=0,"Wayland dispatch failed");
        }
    }
}

void until(Application &app, Injector &injector, const std::function<bool()> &condition, const char *message) {
    const auto deadline=Clock::now()+std::chrono::seconds(3);
    while (!condition() && Clock::now()<deadline) pump(app,injector,10);
    if (!condition()) {
        std::cerr << "preedit='" << app.preedit << "' committed='" << app.committed << "' raw_events=" << app.raw_keys.size() << '\n';
        throw std::runtime_error(message);
    }
}

}  // namespace

int main(int argc,char **argv) {
    if (argc!=3) { std::cerr << "Usage: spinel-ime-wayland-tests SERVICE BINARY_DICTIONARY\n";return 2; }
    try {
        const char *runtime=std::getenv("XDG_RUNTIME_DIR");require(runtime,"test runtime is missing");
        const auto personal=(std::filesystem::path(runtime)/"ime-personal.log").string();
        Child service;service.start(argv[1],argv[2],personal);
        Injector injector;injector.initialize();
        Application app;app.initialize();
        until(app,injector,[&] { return app.configured&&app.text_focus&&app.keyboard_focus; },"test field did not get focus");
        pump(app,injector,100);

        Child conflicting;
        conflicting.start(argv[1],argv[2],personal,false);
        int conflict_status=0;
        bool conflict_exited=false;
        until(app,injector,[&] {
            if (!conflict_exited) conflict_exited=waitpid(conflicting.pid,&conflict_status,WNOHANG)==conflicting.pid;
            return conflict_exited;
        },"conflicting service did not exit");
        conflicting.pid=-1;
        require(WIFEXITED(conflict_status)&&WEXITSTATUS(conflict_status)==4,"duplicate service did not reject seat ownership");
        std::cout<<"PASS exclusive seat ownership\n";

        // Send the whole word without waiting between letters, including h.
        injector.type("shurufa");
        until(app,injector,[&] { return app.preedit=="shurufa"; },"composition dropped a letter");
        require(app.raw_keys.empty(),"pinyin leaked through as application key events");
        injector.tap(KEY_SPACE);
        until(app,injector,[&] { return app.committed=="输入法"&&app.preedit.empty(); },"Chinese candidate did not commit");
        require(app.raw_keys.empty(),"candidate selection leaked raw keys");
        std::cout<<"PASS fast shurufa and Chinese commit\n";

        app.committed.clear();
        std::string expected;
        for (int word=0;word<100;++word) { injector.type("shurufa");injector.tap(KEY_SPACE);expected+="输入法"; }
        until(app,injector,[&] { return app.committed==expected&&app.preedit.empty(); },"continuous input dropped or duplicated text");
        require(app.raw_keys.empty(),"continuous pinyin leaked raw key events");
        std::cout<<"PASS 100 continuous words without lost or duplicated keys\n";

        app.committed.clear();injector.type("shurfa");injector.tap(KEY_LEFT);injector.tap(KEY_LEFT);injector.type("u");injector.tap(KEY_END);
        until(app,injector,[&] { return app.preedit=="shurufa"; },"cursor insertion failed");
        injector.tap(KEY_ENTER);
        until(app,injector,[&] { return app.committed=="shurufa"; },"raw Enter commit failed");
        std::cout<<"PASS cursor editing and raw commit\n";

        app.committed.clear();injector.type("shurufa");
        until(app,injector,[&] { return app.preedit=="shurufa"; },"composition failed before Escape");
        injector.tap(KEY_ESC);
        until(app,injector,[&] { return app.preedit.empty(); },"Escape did not clear composition");
        pump(app,injector,50);require(app.committed.empty(),"Escape committed text");

        injector.toggle();pump(app,injector,40);app.raw_keys.clear();injector.type("abc");
        until(app,injector,[&] { return app.raw_keys.size()==6; },"English keys did not forward in pairs");
        for (std::size_t i=0;i<6;i+=2) require(app.raw_keys[i].first==app.raw_keys[i+1].first&&app.raw_keys[i].second==1&&app.raw_keys[i+1].second==0,"English key routing mismatch");
        require(app.committed.empty()&&app.preedit.empty(),"English mode generated Chinese text");
        injector.toggle();pump(app,injector,40);app.raw_keys.clear();
        std::cout<<"PASS English passthrough and Ctrl+Space\n";

        injector.tap(KEY_LEFTSHIFT);pump(app,injector,30);app.raw_keys.clear();injector.type("abc");
        until(app,injector,[&] { return app.raw_keys.size()==6; },"Shift tap did not switch to English");
        injector.tap(KEY_LEFTSHIFT);pump(app,injector,30);app.raw_keys.clear();
        injector.type("shurufa");injector.tap(KEY_DOT);
        until(app,injector,[&] { return app.committed=="输入法。"; },"Chinese punctuation did not commit composition");
        require(app.raw_keys.empty(),"Chinese punctuation leaked raw keys");
        app.committed.clear();
        std::cout<<"PASS Shift switching and Chinese punctuation\n";

        injector.type("shurufa");until(app,injector,[&] { return app.preedit=="shurufa"; },"composition failed before repeat test");
        injector.key(KEY_BACKSPACE,true);
        until(app,injector,[&] { return app.preedit.empty(); },"held Backspace did not repeat");
        injector.key(KEY_BACKSPACE,false);pump(app,injector,30);
        require(app.raw_keys.empty(),"consumed repeat key leaked to application");
        std::cout<<"PASS held-key repeat\n";

        app.purpose=ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PASSWORD;
        app.configure_input();pump(app,injector,50);injector.type("mimaceshi");
        until(app,injector,[&] { return app.raw_keys.size()==18; },"password field did not receive raw keys");
        require(app.preedit.empty()&&app.committed.empty(),"password field was converted");
        app.purpose=ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NORMAL;app.configure_input();pump(app,injector,50);app.raw_keys.clear();
        std::cout<<"PASS password passthrough\n";

        injector.type("shu");until(app,injector,[&] { return app.preedit=="shu"; },"composition did not resume after password field");
        zwp_text_input_v3_set_text_change_cause(app.input,ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER);
        app.input_commit();until(app,injector,[&] { return app.preedit.empty(); },"external cursor reset did not clear composition");
        injector.type("shurufa");injector.tap(KEY_SPACE);
        until(app,injector,[&] { return app.committed=="输入法"; },"input failed after external reset");
        std::cout<<"PASS external reset and subsequent input\n";

        service.stop(SIGKILL);pump(app,injector,50);app.raw_keys.clear();injector.type("abc");
        until(app,injector,[&] { return app.raw_keys.size()==6; },"service exit left keyboard grabbed");
        app.committed.clear();app.raw_keys.clear();
        service.start(argv[1],argv[2],personal);
        until(app,injector,[&] { return app.text_focus; },"service did not recover after restart");
        pump(app,injector,50);injector.type("shurufa");injector.tap(KEY_SPACE);
        until(app,injector,[&] { return app.committed=="输入法"; },"Chinese input failed after service restart");
        service.stop();
        {
            spinel::ime::UserDictionary learned;require(learned.open(personal).ok,"cannot reopen service learning log");
            require(!learned.lookup("shurufa").empty(),"normal commits were not learned");
            require(learned.lookup("mimaceshi").empty(),"password was learned");
        }
        std::cout<<"PASS service exit recovery and learning privacy\n";
        std::cout<<"Spinel Wayland input protocol tests passed\n";
        return 0;
    } catch (const std::exception &error) { std::cerr<<"[FAIL] "<<error.what()<<'\n';return 1; }
}
