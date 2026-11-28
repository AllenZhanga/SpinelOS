#pragma once

#include "virtual-keyboard-unstable-v1-client-protocol.h"
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include <algorithm>
#include <chrono>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <linux/input-event-codes.h>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>
#include <utility>

extern char **environ;

namespace spinel::ime::testing {
inline void require(bool condition, const char *message) { if (!condition) throw std::runtime_error(message); }
using Clock = std::chrono::steady_clock;

struct Child {
    pid_t pid = -1;
    ~Child() { stop(); }
    void start(const char *program, const char *dictionary, const std::string &personal, bool learning = true, bool wait_ready = true, bool xim = false, bool supervise = false) {
        std::vector<std::string> values{program, "--dictionary", dictionary, "--user-dictionary", personal};
        if (!learning) values.push_back("--no-learning");
        if (xim) values.push_back("--xim");
        if (supervise) values.push_back("--supervise");
        if (!wait_ready) { start_args(std::move(values)); return; }
        int ready[2];
        require(pipe2(ready, O_CLOEXEC) == 0, "cannot make service readiness pipe");
        values.insert(values.end(), {"--ready-fd", std::to_string(ready[1])});
        try { start_args(std::move(values), ready[1]); }
        catch (...) { close(ready[0]); close(ready[1]); throw; }
        close(ready[1]);
        pollfd descriptor{ready[0], POLLIN, 0};
        int result;
        do { result = poll(&descriptor, 1, 5000); } while (result < 0 && errno == EINTR);
        char notification = 0;
        const bool started = result > 0 && read(ready[0], &notification, 1) == 1 && notification == 'R';
        close(ready[0]);
        require(started, "input service did not become ready");
    }
    void start_args(std::vector<std::string> values, int inherit_fd = -1) {
        std::vector<char *> args;
        for (auto &value : values) args.push_back(value.data());
        args.push_back(nullptr);
        posix_spawn_file_actions_t actions;
        require(posix_spawn_file_actions_init(&actions) == 0, "cannot initialize spawn actions");
        // POSIX dup2 actions clear FD_CLOEXEC even when both descriptors match.
        const int action_result = inherit_fd < 0 ? 0 : posix_spawn_file_actions_adddup2(&actions, inherit_fd, inherit_fd);
        const int result = action_result ? action_result : posix_spawn(&pid, values[0].c_str(), &actions, nullptr, args.data(), environ);
        posix_spawn_file_actions_destroy(&actions);
        require(result == 0, "cannot start test process");
    }
    int stop(int signal = SIGTERM) {
        if (pid <= 0) return 0;
        if (signal) kill(pid, signal);
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        pid = -1;
        return status;
    }
};

struct Injector {
    wl_display *display = nullptr;
    wl_registry *registry = nullptr;
    wl_seat *seat = nullptr;
    zwp_virtual_keyboard_manager_v1 *manager = nullptr;
    zwp_virtual_keyboard_v1 *keyboard = nullptr;
    zwlr_virtual_pointer_manager_v1 *pointer_manager = nullptr;
    zwlr_virtual_pointer_v1 *pointer = nullptr;
    xkb_context *context = nullptr;
    xkb_keymap *keymap = nullptr;
    xkb_state *state = nullptr;
    ~Injector() {
        if (keyboard) zwp_virtual_keyboard_v1_destroy(keyboard);
        if (pointer) zwlr_virtual_pointer_v1_destroy(pointer);
        if (pointer_manager) zwlr_virtual_pointer_manager_v1_destroy(pointer_manager);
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
                } else if (std::strcmp(name, zwlr_virtual_pointer_manager_v1_interface.name) == 0) {
                    self.pointer_manager = static_cast<zwlr_virtual_pointer_manager_v1 *>(wl_registry_bind(registry,id,&zwlr_virtual_pointer_manager_v1_interface,1));
                }
            },
            .global_remove = +[](void *, wl_registry *, std::uint32_t) {}
        };
        wl_registry_add_listener(registry, &listener, this);
        require(wl_display_roundtrip(display) >= 0 && seat && manager && pointer_manager, "injector protocols unavailable");
        pointer = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(pointer_manager,seat);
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
    void click(unsigned x,unsigned y,unsigned width,unsigned height) {
        const auto now=static_cast<std::uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count());
        zwlr_virtual_pointer_v1_motion_absolute(pointer,now,x,y,width,height);
        zwlr_virtual_pointer_v1_frame(pointer);
        zwlr_virtual_pointer_v1_button(pointer,now,BTN_LEFT,WL_POINTER_BUTTON_STATE_PRESSED);
        zwlr_virtual_pointer_v1_frame(pointer);
        zwlr_virtual_pointer_v1_button(pointer,now,BTN_LEFT,WL_POINTER_BUTTON_STATE_RELEASED);
        zwlr_virtual_pointer_v1_frame(pointer);
        wl_display_flush(display);
    }
};

}  // namespace spinel::ime::testing
