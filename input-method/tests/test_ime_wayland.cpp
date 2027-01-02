#include "ime_wayland_test_support.hpp"
#include "ime/user_dictionary.hpp"
#include "text-input-unstable-v3-client-protocol.h"
#include "virtual-keyboard-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"

#include <cairo.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fstream>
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

using namespace spinel::ime::testing;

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
    bool edit_raw = false, hold_reports = false, reject_commits = false;
    bool preedit_active = false, pending_preedit_active = false;
    std::size_t commit_batches = 0;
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
                auto &self = *static_cast<Application *>(data);
                self.raw_keys.emplace_back(code, state);
                if (self.edit_raw && state == WL_KEYBOARD_KEY_STATE_PRESSED && code == KEY_BACKSPACE && !self.committed.empty()) {
                    auto end = self.committed.size() - 1;
                    while (end && (static_cast<unsigned char>(self.committed[end]) & 0xc0) == 0x80) --end;
                    self.committed.resize(end);
                }
            },
            .modifiers = +[](void *, wl_keyboard *, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t) {},
            .repeat_info = +[](void *, wl_keyboard *, std::int32_t, std::int32_t) {}
        };
        wl_keyboard_add_listener(keyboard, &listener, this);
    }
    void input_commit() { ++serial; zwp_text_input_v3_commit(input); wl_display_flush(display); }
    void report_surrounding(std::uint32_t cause) {
        auto begin = committed.size() > 4000 ? committed.size() - 4000 : 0;
        while (begin < committed.size() && (static_cast<unsigned char>(committed[begin]) & 0xc0) == 0x80) ++begin;
        const auto cursor = committed.size() - begin;
        zwp_text_input_v3_set_surrounding_text(input, committed.c_str() + begin, cursor, cursor);
        zwp_text_input_v3_set_text_change_cause(input, cause);
        surrounding_dirty = false;
        input_commit();
    }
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
            .preedit_string = +[](void *data, zwp_text_input_v3 *, const char *text, std::int32_t, std::int32_t) {
                auto &self = *static_cast<Application *>(data);
                self.pending_preedit = text ? text : "";
                self.pending_preedit_active = text != nullptr;
            },
            .commit_string = +[](void *data, zwp_text_input_v3 *, const char *text) { static_cast<Application *>(data)->pending_commit += text ? text : ""; },
            .delete_surrounding_text = +[](void *, zwp_text_input_v3 *, std::uint32_t, std::uint32_t) {},
            .done = +[](void *data, zwp_text_input_v3 *, std::uint32_t serial) {
                auto &self=*static_cast<Application *>(data);
                self.preedit=std::move(self.pending_preedit); self.pending_preedit.clear();
                self.preedit_active = self.pending_preedit_active;
                self.pending_preedit_active = false;
                self.surrounding_dirty |= !self.pending_commit.empty();
                if (!self.pending_commit.empty()) ++self.commit_batches;
                if (!self.reject_commits) self.committed += self.pending_commit;
                self.pending_commit.clear();
                if (!self.hold_reports && serial == self.serial && self.surrounding_dirty) {
                    self.report_surrounding(ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_INPUT_METHOD);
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

void click_selected(Application &app,Injector &injector,const std::string &file) {
    pump(app,injector,40);
    char *args[]={const_cast<char *>("grim"),const_cast<char *>(file.c_str()),nullptr};
    pid_t pid=-1;
    require(posix_spawnp(&pid,"grim",nullptr,nullptr,args,environ)==0,"cannot start test screen capture");
    int status=0;
    while (waitpid(pid,&status,0)<0&&errno==EINTR) {}
    require(WIFEXITED(status)&&WEXITSTATUS(status)==0,"candidate screen capture failed");
    auto *image=cairo_image_surface_create_from_png(file.c_str());
    require(cairo_surface_status(image)==CAIRO_STATUS_SUCCESS,"cannot read candidate capture");
    cairo_surface_flush(image);
    const int width=cairo_image_surface_get_width(image),height=cairo_image_surface_get_height(image);
    const int stride=cairo_image_surface_get_stride(image)/4;
    const auto *pixels=reinterpret_cast<const std::uint32_t *>(cairo_image_surface_get_data(image));
    int left=width,right=-1,top=height,bottom=-1;
    for (int y=0;y<height;++y) for (int x=0;x<width;++x) {
        if ((pixels[y*stride+x]&0xffffffu)==0x026fa8u) {
            left=std::min(left,x);right=std::max(right,x);top=std::min(top,y);bottom=std::max(bottom,y);
        }
    }
    cairo_surface_destroy(image);
    require(left<=right&&top<=bottom,"selected candidate was not visible in compositor output");
    injector.click(static_cast<unsigned>((left+right)/2),static_cast<unsigned>((top+bottom)/2),width,height);
}

}  // namespace

int main(int argc,char **argv) {
    if (argc!=3) { std::cerr << "Usage: spinel-ime-wayland-tests SERVICE BINARY_DICTIONARY\n";return 2; }
    try {
        const char *runtime=std::getenv("XDG_RUNTIME_DIR");require(runtime,"test runtime is missing");
        Child check; check.start_args({argv[1], "--check-environment"});
        const auto checked = check.stop(0);
        require(WIFEXITED(checked) && WEXITSTATUS(checked) == 0, "environment inspection rejected the compatible private session");
        const auto personal=(std::filesystem::path(runtime)/"ime-personal.log").string();
        Child service;service.start(argv[1],argv[2],personal);
        Injector injector;injector.initialize();
        Application app;app.initialize();
        until(app,injector,[&] { return app.configured&&app.text_focus&&app.keyboard_focus; },"test field did not get focus");
        pump(app,injector,100);
        require(!app.preedit_active, "idle activation left GTK in preedit and hid the terminal cursor");

        Child conflicting;
        conflicting.start(argv[1],argv[2],personal,false,false);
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
        app.hold_reports = true;
        injector.tap(KEY_SPACE);
        until(app,injector,[&] { return app.committed=="输入法"&&app.preedit.empty(); },"Chinese candidate did not commit");
        require(!app.preedit_active, "candidate commit left an explicit empty preedit active");
        require(app.raw_keys.empty(),"candidate selection leaked raw keys");
        std::cout<<"PASS fast shurufa and Chinese commit\n";

        pump(app,injector,30);
        app.hold_reports = true; app.edit_raw = true;
        injector.type("shurufa"); injector.tap(KEY_SPACE); injector.tap(KEY_BACKSPACE);
        pump(app,injector,150);
        require(app.committed == "输入法" && app.raw_keys.empty(),
                "unacknowledged text was crossed by another commit or raw editing");
        app.report_surrounding(ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_INPUT_METHOD);
        until(app,injector,[&] { return app.committed == "输入法输入法"; }, "second transaction did not resume after acknowledgment");
        require(app.raw_keys.empty(), "raw editing crossed the second unacknowledged commit");
        app.hold_reports = false;
        app.report_surrounding(ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_INPUT_METHOD);
        until(app,injector,[&] { return app.committed == "输入法输入"; }, "raw editing did not resume after final acknowledgment");
        app.report_surrounding(ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER);
        pump(app,injector,30);
        app.committed = "输入法";
        app.report_surrounding(ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER);
        pump(app,injector,30); app.raw_keys.clear();
        std::cout<<"PASS application acknowledgment orders consecutive commits and raw editing\n";

        app.edit_raw = true;
        for (const int copies : {1, 500}) {
            app.committed.clear();
            for (int i = 0; i < copies; ++i) app.committed += "输入法";
            app.report_surrounding(ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER);
            pump(app,injector,30);
            const auto before = app.committed;
            const auto edited = before.substr(0, before.size() - 3);
            injector.tap(KEY_BACKSPACE);
            until(app,injector,[&] { return app.committed == edited; }, "raw Backspace was not delivered");
            // Apply the key now but publish its report after the bounded wait
            // and after a new composition has started. The large case also
            // shifts the toolkit's surrounding-text window on the left.
            pump(app,injector,150);
            injector.type("shurufa");
            until(app,injector,[&] { return app.preedit == "shurufa"; }, "composition failed after delayed raw edit");
            app.report_surrounding(ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER);
            pump(app,injector,30);
            require(app.preedit == "shurufa", "late own-key report canceled a newer composition");
            injector.tap(KEY_SPACE);
            until(app,injector,[&] { return app.committed == edited + "输入法"; }, "late own-key report lost the next commit");
        }
        app.edit_raw = false; app.raw_keys.clear();
        std::cout<<"PASS delayed raw-edit reports and shifted context windows preserve composition\n";

        app.hold_reports = true;
        app.committed = "old"; app.report_surrounding(ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER);
        pump(app,injector,30); injector.toggle(); pump(app,injector,30);
        injector.key(KEY_LEFTCTRL,true); injector.tap(KEY_V); injector.key(KEY_LEFTCTRL,false);
        until(app,injector,[&] {
            return std::find(app.raw_keys.begin(),app.raw_keys.end(),std::pair<std::uint32_t,std::uint32_t>{KEY_V,1}) != app.raw_keys.end();
        }, "clipboard key was not forwarded");
        // A late IM preedit-clear report is not a clipboard acknowledgment,
        // even when its contents differ from the last observed baseline.
        app.committed.clear(); app.report_surrounding(ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_INPUT_METHOD);
        app.raw_keys.clear(); injector.type("abc"); pump(app,injector,120);
        for (const auto code : {KEY_A,KEY_B,KEY_C}) require(
            std::find(app.raw_keys.begin(),app.raw_keys.end(),std::pair<std::uint32_t,std::uint32_t>{code,1}) == app.raw_keys.end(),
            "stale input-method report prematurely released clipboard barrier");
        app.committed = "粘贴🙂"; app.report_surrounding(ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER);
        until(app,injector,[&] {
            return std::find(app.raw_keys.begin(),app.raw_keys.end(),std::pair<std::uint32_t,std::uint32_t>{KEY_C,1}) != app.raw_keys.end();
        }, "clipboard report did not release following English keys");
        pump(app,injector,150); injector.toggle(); app.hold_reports = false;
        app.committed.clear(); app.report_surrounding(ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER);
        pump(app,injector,150); app.raw_keys.clear();
        std::cout<<"PASS stale IM reports cannot acknowledge asynchronous clipboard edits\n";

        app.hold_reports = true; app.committed.clear();
        app.report_surrounding(ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER); pump(app,injector,30);
        injector.toggle(); injector.type("ab");
        until(app,injector,[&] {
            return std::find(app.raw_keys.begin(),app.raw_keys.end(),std::pair<std::uint32_t,std::uint32_t>{KEY_B,1}) != app.raw_keys.end();
        }, "baseline English keys were not delivered");
        pump(app,injector,150); // The ordinary key wait expires before its report.
        injector.key(KEY_LEFTCTRL,true); injector.tap(KEY_V); injector.key(KEY_LEFTCTRL,false);
        until(app,injector,[&] {
            return std::find(app.raw_keys.begin(),app.raw_keys.end(),std::pair<std::uint32_t,std::uint32_t>{KEY_V,1}) != app.raw_keys.end();
        }, "clipboard key after raw editing was not delivered");
        app.committed = "a"; app.report_surrounding(ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER);
        app.raw_keys.clear(); injector.type("c"); pump(app,injector,120);
        require(std::find(app.raw_keys.begin(),app.raw_keys.end(),std::pair<std::uint32_t,std::uint32_t>{KEY_C,1}) == app.raw_keys.end(),
                "late raw-key report prematurely released clipboard barrier");
        app.committed = "ab"; app.report_surrounding(ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER); pump(app,injector,80);
        require(std::find(app.raw_keys.begin(),app.raw_keys.end(),std::pair<std::uint32_t,std::uint32_t>{KEY_C,1}) == app.raw_keys.end(),
                "late final raw-key report prematurely released clipboard barrier");
        app.committed = "ab粘贴🙂"; app.report_surrounding(ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER);
        until(app,injector,[&] {
            return std::find(app.raw_keys.begin(),app.raw_keys.end(),std::pair<std::uint32_t,std::uint32_t>{KEY_C,1}) != app.raw_keys.end();
        }, "actual paste report did not release the next raw key");
        pump(app,injector,150); injector.toggle(); app.hold_reports = false;
        app.committed.clear(); app.report_surrounding(ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER);
        pump(app,injector,150); app.raw_keys.clear();
        std::cout<<"PASS late ordinary-key reports cannot acknowledge a later paste\n";

        app.hold_reports = true; app.committed.clear();
        app.report_surrounding(ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER); pump(app,injector,30);
        injector.toggle();
        injector.key(KEY_LEFTCTRL,true); injector.tap(KEY_V); injector.key(KEY_LEFTCTRL,false);
        until(app,injector,[&] {
            return std::find(app.raw_keys.begin(),app.raw_keys.end(),std::pair<std::uint32_t,std::uint32_t>{KEY_V,1}) != app.raw_keys.end();
        }, "clipboard key before focus reset was not delivered");
        app.raw_keys.clear(); injector.type("abc"); injector.toggle(); injector.type("shurufa"); injector.tap(KEY_SPACE);
        pump(app,injector,50);
        for (const auto code : {KEY_A,KEY_B,KEY_C}) require(
            std::find(app.raw_keys.begin(),app.raw_keys.end(),std::pair<std::uint32_t,std::uint32_t>{code,1}) == app.raw_keys.end(),
            "pending raw input escaped before the clipboard wait");
        zwp_text_input_v3_disable(app.input); app.input_commit();
        until(app,injector,[&] {
            return std::find(app.raw_keys.begin(),app.raw_keys.end(),std::pair<std::uint32_t,std::uint32_t>{KEY_C,1}) != app.raw_keys.end();
        }, "focus reset discarded already-routed raw keys");
        require(app.committed.empty(), "focus reset delivered a stale converted commit");
        app.hold_reports = false; app.configure_input(); pump(app,injector,150); app.raw_keys.clear();
        std::cout<<"PASS context reset preserves passthrough keys and cancels old Chinese commits\n";

        for (const bool unchanged_other : {false, true}) {
            app.committed = "x";
            app.report_surrounding(ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER);
            pump(app,injector,30);
            app.hold_reports = app.reject_commits = true;
            const auto previous_batches = app.commit_batches;
            injector.type("shurufa"); injector.tap(KEY_SPACE);
            until(app,injector,[&] { return app.commit_batches > previous_batches; }, "rejected commit was not offered to client");
            if (unchanged_other) app.report_surrounding(ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER);
            app.raw_keys.clear();
            injector.toggle(); injector.type("abc");
            injector.tap(KEY_BACKSPACE); injector.tap(KEY_ENTER); injector.tap(KEY_ESC);
            until(app,injector,[&] {
                for (const auto code : {KEY_A, KEY_B, KEY_C, KEY_BACKSPACE, KEY_ENTER, KEY_ESC}) {
                    if (std::find(app.raw_keys.begin(),app.raw_keys.end(),std::pair<std::uint32_t,std::uint32_t>{code,1}) == app.raw_keys.end()) return false;
                }
                return true;
            }, "client rejected commit permanently blocked English or editing keys");
            require(app.committed == "x" && app.commit_batches == previous_batches + 1,
                    "unconfirmed commit was retried or altered client text");
            app.hold_reports = app.reject_commits = false;
            app.report_surrounding(ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER);
            injector.toggle(); pump(app,injector,150); app.raw_keys.clear();
        }
        std::cout<<"PASS rejected commits and unchanged OTHER reports release keyboard without focus change\n";

        app.committed.clear();injector.type("shurufa");
        until(app,injector,[&] { return app.preedit=="shurufa"; },"composition failed before pointer selection");
        const char *capture=std::getenv("SPINEL_IME_TEST_SCREENSHOT");
        const auto screenshot=capture ? std::string(capture) : (std::filesystem::path(runtime)/"candidate.png").string();
        click_selected(app,injector,screenshot);
        until(app,injector,[&] { return app.committed=="输入法"&&app.preedit.empty(); },"pointer selection failed");
        require(app.keyboard_focus,"candidate popup stole keyboard focus");
        std::cout<<"PASS visible candidate popup and pointer selection\n";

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
        require(!app.preedit_active, "Escape left an explicit empty preedit active");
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

        injector.type("https");injector.key(KEY_LEFTSHIFT,true);injector.tap(KEY_SEMICOLON);injector.key(KEY_LEFTSHIFT,false);
        until(app,injector,[&] { return app.committed=="https:"&&app.raw_keys.size()==2; },"raw English punctuation was converted");
        app.committed.clear();app.raw_keys.clear();
        injector.tap(KEY_3);injector.tap(KEY_DOT);injector.tap(KEY_1);injector.tap(KEY_4);
        until(app,injector,[&] { return app.committed=="3.14"; },"numeric decimal point was converted");
        require(app.raw_keys.empty(),"numeric text mixed with raw keyboard events");
        app.committed.clear();app.raw_keys.clear();
        std::cout<<"PASS raw English punctuation and numeric decimal point\n";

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
        zwp_text_input_v3_set_surrounding_text(app.input,"",0,0);
        zwp_text_input_v3_set_text_change_cause(app.input,ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER);
        app.input_commit();pump(app,injector,30);
        require(app.preedit=="shu","unchanged editor state interrupted composition");
        zwp_text_input_v3_set_surrounding_text(app.input,"ab",1,1);
        zwp_text_input_v3_set_text_change_cause(app.input,ZWP_TEXT_INPUT_V3_CHANGE_CAUSE_OTHER);
        app.input_commit();until(app,injector,[&] { return app.preedit.empty(); },"external cursor reset did not clear composition");
        injector.type("shurufa");injector.tap(KEY_SPACE);
        until(app,injector,[&] { return app.committed=="输入法"; },"input failed after external reset");
        app.committed.clear();
        std::cout<<"PASS external reset and subsequent input\n";

        {
            const char *home_env = std::getenv("HOME");
            const char *xdg_state = std::getenv("XDG_STATE_HOME");
            const auto clip_dir = xdg_state && *xdg_state
                ? (std::filesystem::path(xdg_state) / "spinelos")
                : (std::filesystem::path(home_env ? home_env : runtime) / ".local" / "state" / "spinelos");
            std::filesystem::create_directories(clip_dir);
            std::string huge_clip;
            while (huge_clip.size() < 5400) huge_clip += "超长剪贴板UTF8分包验证Alpha123";
            {
                std::ofstream clip_out(clip_dir / "clipboard_history.tsv", std::ios::trunc);
                clip_out << "1700000000\t" << huge_clip << "\n";
            }
            injector.tap(KEY_SLASH);
            injector.type("clip");
            until(app,injector,[&] { return app.preedit=="✦ /clip"; },"magic /clip preedit did not appear");
            injector.tap(KEY_ENTER);
            until(app,injector,[&] { return app.committed==huge_clip; },">4000-byte commit wedged Wayland output queue");
            app.committed.clear();
            injector.type("shurufa");injector.tap(KEY_SPACE);
            until(app,injector,[&] { return app.committed=="输入法"; },"keyboard froze after >4000-byte commit");
            app.committed.clear();
            std::cout<<"PASS >4000-byte UTF-8 chunked commit without queue freeze\n";
        }

        service.stop(SIGKILL);pump(app,injector,50);app.raw_keys.clear();injector.type("abc");
        until(app,injector,[&] { return app.raw_keys.size()==6; },"service exit left keyboard grabbed");
        app.committed.clear();app.raw_keys.clear();
        service.start(argv[1],argv[2],personal);
        until(app,injector,[&] { return app.text_focus; },"service did not recover after restart");
        pump(app,injector,50);injector.type("shurufa");injector.tap(KEY_SPACE);
        until(app,injector,[&] { return app.committed=="输入法"; },"Chinese input failed after service restart");
        const auto service_status = service.stop();
        require(WIFEXITED(service_status) && WEXITSTATUS(service_status) == 0, "input service did not exit cleanly");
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
