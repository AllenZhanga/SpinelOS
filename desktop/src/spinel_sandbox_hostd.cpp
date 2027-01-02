#include "common.hpp"
#include "ai/agent_bus.hpp"
#include "relay_client.hpp"
#include "sandbox_manager.hpp"
#include "sandbox_stream_codec.hpp"

extern "C" {
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include "wlr-screencopy-unstable-v1-client-protocol.h"
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"
#include "virtual-keyboard-unstable-v1-client-protocol.h"
}

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

std::atomic<bool> g_stop_hostd{false};
std::atomic<uint64_t> g_session_epoch{0};

uint32_t now_msec() {
    return static_cast<uint32_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

uint16_t be16(const uint8_t *p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t be32(const uint8_t *p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

struct HostOutput {
    uint32_t global_name = 0;
    struct wl_output *output = nullptr;
    std::string name;
    int w = 0;
    int h = 0;
};

struct HostWayland {
    struct wl_display *dpy = nullptr;
    struct wl_registry *reg = nullptr;
    struct wl_shm *shm = nullptr;
    std::vector<std::unique_ptr<HostOutput>> outputs;
    size_t active_output_idx = 0;
    struct wl_seat *seat = nullptr;
    struct zwlr_screencopy_manager_v1 *sc_mgr = nullptr;
    struct zwlr_virtual_pointer_manager_v1 *vp_mgr = nullptr;
    uint32_t vp_version = 1;
    struct zwlr_virtual_pointer_v1 *vptr = nullptr;
    struct zwp_virtual_keyboard_manager_v1 *vk_mgr = nullptr;
    struct zwp_virtual_keyboard_v1 *vkbd = nullptr;

    struct zwlr_screencopy_frame_v1 *cur_frame = nullptr;
    bool frame_done = false;
    bool frame_ok = false;
    uint32_t fmt = 0, w = 0, h = 0, stride = 0, flags = 0;

    int shm_fd = -1;
    void *shm_map = nullptr;
    size_t shm_sz = 0;
    struct wl_shm_pool *pool = nullptr;
    struct wl_buffer *buf = nullptr;
    uint32_t sw = 0, sh = 0, sstride = 0, sfmt = 0;

    std::vector<uint8_t> bgra;

    ~HostWayland() { cleanup(); }

    struct wl_output *active_output() {
        if (outputs.empty()) return nullptr;
        if (active_output_idx >= outputs.size()) active_output_idx = 0;
        return outputs[active_output_idx]->output;
    }

    void rebind_virtual_pointer() {
        if (vptr) {
            zwlr_virtual_pointer_v1_destroy(vptr);
            vptr = nullptr;
        }
        if (!vp_mgr) return;
        struct wl_output *ao = active_output();
        if (vp_version >= 2 && ao) {
            vptr = zwlr_virtual_pointer_manager_v1_create_virtual_pointer_with_output(vp_mgr, seat, ao);
        } else {
            vptr = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(vp_mgr, seat);
        }
    }

    std::string displays_json() {
        if (outputs.empty()) return "[]";
        if (active_output_idx >= outputs.size()) active_output_idx = 0;
        std::ostringstream oss;
        oss << "[";
        for (size_t i = 0; i < outputs.size(); ++i) {
            if (i > 0) oss << ",";
            const auto &o = outputs[i];
            std::string label = o->name.empty() ? ("显示器 " + std::to_string(i + 1)) : o->name;
            oss << "{\"index\":" << i
                << ",\"name\":\"" << json_escape(label) << "\""
                << ",\"w\":" << o->w
                << ",\"h\":" << o->h
                << ",\"active\":" << (i == active_output_idx ? "true" : "false")
                << "}";
        }
        oss << "]";
        return oss.str();
    }

    void release_shm() {
        if (buf) { wl_buffer_destroy(buf); buf = nullptr; }
        if (pool) { wl_shm_pool_destroy(pool); pool = nullptr; }
        if (shm_map && shm_map != MAP_FAILED) { ::munmap(shm_map, shm_sz); shm_map = nullptr; }
        if (shm_fd >= 0) { ::close(shm_fd); shm_fd = -1; }
        shm_sz = sw = sh = sstride = sfmt = 0;
    }

    bool ensure_shm(uint32_t nw, uint32_t nh, uint32_t nstride, uint32_t nfmt) {
        if (!shm || nw == 0 || nh == 0 || nstride == 0) return false;
        if (static_cast<size_t>(nh) > (128u * 1024u * 1024u) / std::max<uint32_t>(1, nstride)) {
            return false;
        }
        if (buf && sw == nw && sh == nh && sstride == nstride && sfmt == nfmt) return true;
        release_shm();
        size_t sz = static_cast<size_t>(nstride) * nh;
        int fd = ::memfd_create("spinel-hostd-frame", MFD_CLOEXEC);
        if (fd < 0 || ::ftruncate(fd, static_cast<off_t>(sz)) != 0) {
            if (fd >= 0) ::close(fd);
            return false;
        }
        void *map = ::mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (map == MAP_FAILED) { ::close(fd); return false; }
        struct wl_shm_pool *pl = wl_shm_create_pool(shm, fd, static_cast<int32_t>(sz));
        struct wl_buffer *bf = pl ? wl_shm_pool_create_buffer(pl, 0, static_cast<int32_t>(nw),
                                                              static_cast<int32_t>(nh),
                                                              static_cast<int32_t>(nstride), nfmt)
                                  : nullptr;
        if (!pl || !bf) {
            if (pl) wl_shm_pool_destroy(pl);
            ::munmap(map, sz);
            ::close(fd);
            return false;
        }
        shm_fd = fd; shm_map = map; shm_sz = sz; pool = pl; buf = bf;
        sw = nw; sh = nh; sstride = nstride; sfmt = nfmt;
        return true;
    }

    void cleanup() {
        if (cur_frame) { zwlr_screencopy_frame_v1_destroy(cur_frame); cur_frame = nullptr; }
        release_shm();
        if (vptr) { zwlr_virtual_pointer_v1_destroy(vptr); vptr = nullptr; }
        if (vp_mgr) { zwlr_virtual_pointer_manager_v1_destroy(vp_mgr); vp_mgr = nullptr; }
        if (vkbd) { zwp_virtual_keyboard_v1_destroy(vkbd); vkbd = nullptr; }
        if (vk_mgr) { zwp_virtual_keyboard_manager_v1_destroy(vk_mgr); vk_mgr = nullptr; }
        if (sc_mgr) { zwlr_screencopy_manager_v1_destroy(sc_mgr); sc_mgr = nullptr; }
        for (auto &o : outputs) {
            if (o && o->output) wl_output_destroy(o->output);
        }
        outputs.clear();
        active_output_idx = 0;
        if (seat) { wl_seat_destroy(seat); seat = nullptr; }
        if (shm) { wl_shm_destroy(shm); shm = nullptr; }
        if (reg) { wl_registry_destroy(reg); reg = nullptr; }
        if (dpy) { wl_display_disconnect(dpy); dpy = nullptr; }
    }
};

void on_host_frame_buffer(void *d, struct zwlr_screencopy_frame_v1 *f,
                          uint32_t fmt, uint32_t w, uint32_t h, uint32_t stride) {
    auto *hw = static_cast<HostWayland *>(d);
    if (!hw || f != hw->cur_frame) return;
    hw->fmt = fmt; hw->w = w; hw->h = h; hw->stride = stride; hw->flags = 0;
    if (hw->ensure_shm(w, h, stride, fmt)) {
        zwlr_screencopy_frame_v1_copy(f, hw->buf);
    } else {
        hw->frame_done = true;
        hw->frame_ok = false;
    }
}

void on_host_frame_flags(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t flags) {
    auto *hw = static_cast<HostWayland *>(d);
    if (hw && f == hw->cur_frame) hw->flags = flags;
}

void on_host_frame_ready(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t, uint32_t, uint32_t) {
    auto *hw = static_cast<HostWayland *>(d);
    if (!hw || f != hw->cur_frame) return;
    if (!hw->shm_map || hw->w == 0 || hw->h == 0) {
        hw->frame_ok = false;
        hw->frame_done = true;
        return;
    }
    hw->bgra.resize(static_cast<size_t>(hw->w) * hw->h * 4);
    const bool y_inv = (hw->flags & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT) != 0;
    const uint32_t dst_stride = hw->w * 4;
    if (!sandbox_stream::convert_wl_shm_to_bgra(
            static_cast<const uint8_t *>(hw->shm_map),
            hw->shm_sz,
            hw->fmt,
            hw->w,
            hw->h,
            hw->stride,
            y_inv,
            hw->bgra.data(),
            dst_stride)) {
        static uint32_t last_bad_fmt = 0;
        if (last_bad_fmt != hw->fmt) {
            last_bad_fmt = hw->fmt;
            append_app_log("[RelayHostd] unsupported or truncated screencopy SHM frame fmt=" +
                           std::to_string(hw->fmt) + " " + std::to_string(hw->w) + "x" +
                           std::to_string(hw->h) + " stride=" + std::to_string(hw->stride) +
                           " shm_sz=" + std::to_string(hw->shm_sz));
        }
        hw->frame_ok = false;
        hw->frame_done = true;
        return;
    }
    hw->frame_ok = true;
    hw->frame_done = true;
}

void on_host_frame_failed(void *d, struct zwlr_screencopy_frame_v1 *f) {
    auto *hw = static_cast<HostWayland *>(d);
    if (hw && f == hw->cur_frame) { hw->frame_ok = false; hw->frame_done = true; }
}

const struct zwlr_screencopy_frame_v1_listener kHostFrameListener = {
    on_host_frame_buffer, on_host_frame_flags, on_host_frame_ready, on_host_frame_failed, nullptr, nullptr, nullptr
};

void on_out_geometry(void *, struct wl_output *, int32_t, int32_t, int32_t, int32_t, int32_t,
                     const char *, const char *, int32_t) {}
void on_out_mode(void *d, struct wl_output *, uint32_t flags, int32_t w, int32_t h, int32_t) {
    auto *o = static_cast<HostOutput *>(d);
    if (o && (flags & WL_OUTPUT_MODE_CURRENT)) {
        o->w = w;
        o->h = h;
    }
}
void on_out_done(void *, struct wl_output *) {}
void on_out_scale(void *, struct wl_output *, int32_t) {}
void on_out_name(void *d, struct wl_output *, const char *name) {
    auto *o = static_cast<HostOutput *>(d);
    if (o && name && *name) o->name = name;
}
void on_out_description(void *, struct wl_output *, const char *) {}

const struct wl_output_listener kHostOutputListener = {
    on_out_geometry, on_out_mode, on_out_done, on_out_scale, on_out_name, on_out_description
};

void on_host_global(void *d, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t version) {
    auto *hw = static_cast<HostWayland *>(d);
    if (!hw || !iface) return;
    if (std::strcmp(iface, wl_shm_interface.name) == 0 && !hw->shm) {
        hw->shm = static_cast<struct wl_shm *>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
    } else if (std::strcmp(iface, wl_output_interface.name) == 0) {
        auto ho = std::make_unique<HostOutput>();
        ho->global_name = name;
        ho->output = static_cast<struct wl_output *>(
            wl_registry_bind(reg, name, &wl_output_interface, std::min(version, 4u)));
        if (ho->output) {
            wl_output_add_listener(ho->output, &kHostOutputListener, ho.get());
            hw->outputs.push_back(std::move(ho));
        }
    } else if (std::strcmp(iface, wl_seat_interface.name) == 0 && !hw->seat) {
        hw->seat = static_cast<struct wl_seat *>(wl_registry_bind(reg, name, &wl_seat_interface, 1));
    } else if (std::strcmp(iface, zwlr_screencopy_manager_v1_interface.name) == 0 && !hw->sc_mgr) {
        hw->sc_mgr = static_cast<struct zwlr_screencopy_manager_v1 *>(
            wl_registry_bind(reg, name, &zwlr_screencopy_manager_v1_interface, 1));
    } else if (std::strcmp(iface, zwlr_virtual_pointer_manager_v1_interface.name) == 0 && !hw->vp_mgr) {
        hw->vp_version = std::min(version, 2u);
        hw->vp_mgr = static_cast<struct zwlr_virtual_pointer_manager_v1 *>(
            wl_registry_bind(reg, name, &zwlr_virtual_pointer_manager_v1_interface, hw->vp_version));
    } else if (std::strcmp(iface, zwp_virtual_keyboard_manager_v1_interface.name) == 0 && !hw->vk_mgr) {
        hw->vk_mgr = static_cast<struct zwp_virtual_keyboard_manager_v1 *>(
            wl_registry_bind(reg, name, &zwp_virtual_keyboard_manager_v1_interface, 1));
    }
}

void on_host_remove(void *d, struct wl_registry *, uint32_t name) {
    auto *hw = static_cast<HostWayland *>(d);
    if (!hw) return;
    for (size_t i = 0; i < hw->outputs.size(); ++i) {
        if (hw->outputs[i] && hw->outputs[i]->global_name == name) {
            if (hw->outputs[i]->output) wl_output_destroy(hw->outputs[i]->output);
            hw->outputs.erase(hw->outputs.begin() + static_cast<std::ptrdiff_t>(i));
            if (hw->active_output_idx >= hw->outputs.size()) hw->active_output_idx = 0;
            break;
        }
    }
}
const struct wl_registry_listener kHostRegListener = {on_host_global, on_host_remove};

void init_host_keymap(HostWayland &hw) {
    if (!hw.vkbd) return;
    struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!ctx) return;
    struct xkb_rule_names names{};
    names.layout = "us";
    struct xkb_keymap *km = xkb_keymap_new_from_names(ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (km) {
        if (char *str = xkb_keymap_get_as_string(km, XKB_KEYMAP_FORMAT_TEXT_V1)) {
            size_t len = std::strlen(str) + 1;
            int fd = ::memfd_create("spinel-hostd-km", MFD_CLOEXEC);
            if (fd >= 0) {
                if (::ftruncate(fd, static_cast<off_t>(len)) == 0 &&
                    ::write(fd, str, len) == static_cast<ssize_t>(len)) {
                    ::lseek(fd, 0, SEEK_SET);
                    zwp_virtual_keyboard_v1_keymap(hw.vkbd, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, static_cast<uint32_t>(len));
                }
                ::close(fd);
            }
            std::free(str);
        }
        xkb_keymap_unref(km);
    }
    xkb_context_unref(ctx);
}

struct WaylandSocketProbe {
    bool has_screencopy = false;
    int output_count = 0;
};

void on_probe_global(void *d, struct wl_registry *, uint32_t, const char *iface, uint32_t) {
    auto *p = static_cast<WaylandSocketProbe *>(d);
    if (!p || !iface) return;
    if (std::strcmp(iface, zwlr_screencopy_manager_v1_interface.name) == 0) {
        p->has_screencopy = true;
    } else if (std::strcmp(iface, wl_output_interface.name) == 0) {
        ++p->output_count;
    }
}
void on_probe_remove(void *, struct wl_registry *, uint32_t) {}
const struct wl_registry_listener kProbeRegListener = {on_probe_global, on_probe_remove};

bool run_wlr_randr_on_socket(const std::string &wl_rt,
                             const std::string &wl_sock,
                             const std::vector<std::string> &args,
                             std::string &out_stdout,
                             int timeout_ms = 2500) {
    out_stdout.clear();
    if (wl_rt.empty() || wl_sock.empty() || !has_executable("wlr-randr")) return false;

    int pipefd[2]{-1, -1};
    if (::pipe2(pipefd, O_CLOEXEC) != 0) return false;

    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        return false;
    }
    if (pid == 0) {
        ::signal(SIGCHLD, SIG_DFL);
        ::signal(SIGPIPE, SIG_DFL);
        ::close(pipefd[0]);
        ::dup2(pipefd[1], STDOUT_FILENO);
        ::close(pipefd[1]);
        int devnull = ::open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            ::dup2(devnull, STDERR_FILENO);
            ::close(devnull);
        }
        ::setenv("XDG_RUNTIME_DIR", wl_rt.c_str(), 1);
        ::setenv("WAYLAND_DISPLAY", wl_sock.c_str(), 1);
        std::vector<char *> argv;
        std::string bin = "wlr-randr";
        argv.push_back(bin.data());
        for (const auto &a : args) argv.push_back(const_cast<char *>(a.c_str()));
        argv.push_back(nullptr);
        ::execvp("wlr-randr", argv.data());
        _exit(127);
    }
    ::close(pipefd[1]);

    constexpr size_t kMaxBytes = 256 * 1024;
    char buf[4096];
    bool eof = false;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline && out_stdout.size() < kMaxBytes) {
        struct pollfd pfd{pipefd[0], POLLIN, 0};
        int rc = ::poll(&pfd, 1, 50);
        if (rc > 0 && (pfd.revents & (POLLIN | POLLHUP))) {
            ssize_t n = ::read(pipefd[0], buf, sizeof(buf));
            if (n <= 0) {
                eof = true;
                break;
            }
            size_t take = std::min(static_cast<size_t>(n), kMaxBytes - out_stdout.size());
            out_stdout.append(buf, take);
        } else if (rc < 0 && errno != EINTR) {
            break;
        }
    }
    ::close(pipefd[0]);
    if (!eof) ::kill(pid, SIGKILL);
    int st = 0;
    ::waitpid(pid, &st, 0);
    return eof && WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

bool try_wake_host_outputs(const std::string &wl_rt, const std::string &wl_sock) {
    if (!has_executable("wlr-randr")) return false;
    std::string json_out;
    if (!run_wlr_randr_on_socket(wl_rt, wl_sock, {"--json"}, json_out, 2000)) return false;
    auto parsed = sandbox_stream::parse_wlr_randr_outputs_json(json_out);
    auto to_wake = sandbox_stream::select_disabled_outputs_to_wake(parsed);
    if (to_wake.empty()) return false;
    bool any_ok = false;
    for (const auto &out_name : to_wake) {
        std::string tmp;
        bool ok = run_wlr_randr_on_socket(wl_rt, wl_sock, {"--output", out_name, "--on"}, tmp, 2500);
        append_app_log("[RelayHostd] waking disabled host output: " + out_name +
                       " ok=" + std::string(ok ? "yes" : "no"));
        if (ok) any_ok = true;
    }
    return any_ok;
}

void ensure_virtual_fallback_mode(const std::string &wl_rt, const std::string &wl_sock, HostWayland &hw) {
    if (!hw.dpy || hw.outputs.empty() || !has_executable("wlr-randr")) return;
    if (hw.active_output_idx >= hw.outputs.size()) hw.active_output_idx = 0;
    const HostOutput *o = hw.outputs[hw.active_output_idx].get();
    if (!o || !sandbox_stream::is_virtual_fallback_output_name(o->name)) return;
    if (o->w >= 1280 && o->h >= 720) return;

    std::string dummy;
    bool ok = run_wlr_randr_on_socket(wl_rt, wl_sock, {"--output", o->name, "--custom-mode", "1920x1080@60Hz"}, dummy, 2500);
    if (!ok) {
        ok = run_wlr_randr_on_socket(wl_rt, wl_sock, {"--output", o->name, "--mode", "1920x1080"}, dummy, 2500);
    }
    append_app_log("[RelayHostd] configured virtual fallback output " + o->name +
                   " to 1920x1080 ok=" + std::string(ok ? "yes" : "no"));
    if (ok) {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        wl_display_roundtrip(hw.dpy);
        wl_display_roundtrip(hw.dpy);
    }
}

bool probe_host_wayland_socket(const std::string &rt_dir,
                               const std::string &sock_name,
                               WaylandSocketProbe &out_caps) {
    out_caps = WaylandSocketProbe{};
    if (rt_dir.empty() || sock_name.empty()) return false;
    std::error_code ec;
    fs::path cand = fs::weakly_canonical(fs::path(rt_dir) / sock_name, ec);
    fs::path sb_sock = fs::weakly_canonical(fs::path(sandbox_runtime_dir()) / sandbox_socket_name(), ec);
    if (!cand.empty() && cand == sb_sock) return false;
    struct stat st{};
    std::string full = rt_dir + "/" + sock_name;
    if (::stat(full.c_str(), &st) != 0 || !S_ISSOCK(st.st_mode)) return false;
    wl_display *dpy = wl_display_connect(full.c_str());
    if (!dpy) return false;
    wl_registry *reg = wl_display_get_registry(dpy);
    bool ok = false;
    if (reg) {
        wl_registry_add_listener(reg, &kProbeRegListener, &out_caps);
        ok = (wl_display_roundtrip(dpy) >= 0);
        wl_registry_destroy(reg);
    }
    wl_display_disconnect(dpy);
    return ok;
}

bool resolve_host_wayland_socket(std::string &out_rt_dir,
                                 std::string &out_sock_name,
                                 std::string &out_diag) {
    out_diag.clear();
    ensure_display_env();
    const std::string default_rt = "/run/user/" + std::to_string(static_cast<unsigned long>(::getuid()));
    const char *rt = std::getenv("XDG_RUNTIME_DIR");
    out_rt_dir = (rt && *rt) ? std::string(rt) : default_rt;
    std::error_code ec;
    if (fs::weakly_canonical(out_rt_dir, ec) == fs::weakly_canonical(sandbox_runtime_dir(), ec)) {
        out_rt_dir = default_rt;
    }

    std::vector<std::string> candidates;
    if (const char *wd = std::getenv("WAYLAND_DISPLAY"); wd && *wd) {
        candidates.emplace_back(wd);
    }
    std::vector<std::string> scanned;
    for (const auto &entry : fs::directory_iterator(out_rt_dir, ec)) {
        std::string nm = entry.path().filename().string();
        if (nm.rfind("wayland-", 0) != 0) continue;
        if (nm.size() > 5 && nm.rfind(".lock") == nm.size() - 5) continue;
        scanned.push_back(nm);
    }
    std::sort(scanned.begin(), scanned.end());
    for (const auto &nm : scanned) {
        if (std::find(candidates.begin(), candidates.end(), nm) == candidates.end()) {
            candidates.push_back(nm);
        }
    }

    std::string no_output_sock;
    std::string no_sc_sock;
    for (const auto &nm : candidates) {
        WaylandSocketProbe caps{};
        if (!probe_host_wayland_socket(out_rt_dir, nm, caps)) continue;
        append_app_log("[RelayHostd] probed host socket " + out_rt_dir + "/" + nm +
                       " screencopy=" + std::string(caps.has_screencopy ? "yes" : "no") +
                       " outputs=" + std::to_string(caps.output_count));
        if (caps.has_screencopy && caps.output_count > 0) {
            out_sock_name = nm;
            return true;
        }
        if (caps.has_screencopy && no_output_sock.empty()) {
            no_output_sock = nm;
        } else if (!caps.has_screencopy && no_sc_sock.empty()) {
            no_sc_sock = nm;
        }
    }

    if (!no_output_sock.empty()) {
        if (try_wake_host_outputs(out_rt_dir, no_output_sock)) {
            for (int attempt = 0; attempt < 3; ++attempt) {
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
                WaylandSocketProbe retry_caps{};
                if (probe_host_wayland_socket(out_rt_dir, no_output_sock, retry_caps) &&
                    retry_caps.has_screencopy && retry_caps.output_count > 0) {
                    out_sock_name = no_output_sock;
                    append_app_log("[RelayHostd] recovered host socket " + out_rt_dir + "/" +
                                   no_output_sock + " outputs=" + std::to_string(retry_caps.output_count));
                    return true;
                }
            }
        }
        out_diag = "宿主机 Wayland 桌面 (" + no_output_sock +
                   ") 当前无活跃显示器输出（未接显示器、合盖或屏幕已关闭；更新并重新登录后将自动启用虚拟屏兜底）";
    } else if (!no_sc_sock.empty()) {
        out_diag = "宿主机 Wayland 桌面 (" + no_sc_sock + ") 缺少 wlroots 抓屏协议支持";
    } else {
        out_diag = "宿主机 Wayland 显示服务不可用";
    }
    return false;
}

bool is_safe_host_launch_bin(const std::string &bin) {
    if (bin.empty() || bin.size() > 128 || bin.front() == '-') return false;
    for (unsigned char c : bin) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.') continue;
        return false;
    }
    return true;
}

bool read_wayland_clipboard_text(const std::string &wl_rt, const std::string &wl_sock, std::string &out_text) {
    out_text.clear();
    if (!has_executable("wl-paste")) return false;
    int pipefd[2]{-1, -1};
    if (::pipe(pipefd) != 0) return false;
    pid_t p = ::fork();
    if (p < 0) {
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        return false;
    }
    if (p == 0) {
        ::signal(SIGCHLD, SIG_DFL);
        ::signal(SIGPIPE, SIG_DFL);
        ::close(pipefd[0]);
        ::dup2(pipefd[1], STDOUT_FILENO);
        ::close(pipefd[1]);
        int devnull = ::open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            ::dup2(devnull, STDERR_FILENO);
            ::close(devnull);
        }
        ::setenv("XDG_RUNTIME_DIR", wl_rt.c_str(), 1);
        ::setenv("WAYLAND_DISPLAY", wl_sock.c_str(), 1);
        ::execlp("wl-paste", "wl-paste", "--no-newline", "--type", "text", nullptr);
        _exit(127);
    }
    ::close(pipefd[1]);
    constexpr size_t kMaxClipBytes = 256 * 1024;
    char buf[4096];
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(350);
    bool eof = false;
    while (std::chrono::steady_clock::now() < deadline && out_text.size() < kMaxClipBytes) {
        struct pollfd pfd{pipefd[0], POLLIN, 0};
        int rc = ::poll(&pfd, 1, 50);
        if (rc > 0 && (pfd.revents & (POLLIN | POLLHUP))) {
            ssize_t n = ::read(pipefd[0], buf, sizeof(buf));
            if (n <= 0) {
                eof = true;
                break;
            }
            size_t take = std::min(static_cast<size_t>(n), kMaxClipBytes - out_text.size());
            out_text.append(buf, take);
        } else if (rc < 0) {
            break;
        }
    }
    ::close(pipefd[0]);
    if (!eof) ::kill(p, SIGKILL);
    int status = 0;
    ::waitpid(p, &status, 0);
    return eof && !out_text.empty();
}

void send_session_error_and_close(E2eeTunnel *tun, const std::string &msg) {
    if (!tun) return;
    append_app_log("[RelayHostd] " + msg);
    tun->send_msg(sandbox_stream::MSG_SESSION_ERROR, msg.data(), msg.size());
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    tun->close();
}

void serve_remote_session(std::unique_ptr<E2eeTunnel> tun) {
    if (!tun) return;
    const uint64_t my_epoch = g_session_epoch.fetch_add(1) + 1;

    bool target_host = false;
    bool client_supports_jpeg = false;
    bool initial_takeover = false;
    for (int i = 0; i < 20 && !g_stop_hostd.load() && tun->is_open(); ++i) {
        uint8_t mtype = 0;
        std::vector<uint8_t> data;
        if (!tun->recv_msg(mtype, data, 100)) continue;
        if (mtype == sandbox_stream::MSG_SESSION_CONFIG && !data.empty()) {
            target_host = (data[0] != 0);
            client_supports_jpeg = (data.size() >= 2 && (data[1] & sandbox_stream::SESSION_CAP_JPEG_RECT) != 0);
            initial_takeover = target_host;
            break;
        }
        if (mtype == sandbox_stream::MSG_SET_MODE && !data.empty()) {
            initial_takeover = (data[0] != 0);
            break;
        }
        if (mtype == sandbox_stream::MSG_KEYFRAME_REQ) continue;
        if (mtype == sandbox_stream::MSG_BYE) return;
    }

    RelayConfig fresh = load_relay_config();
    if (target_host && !fresh.allow_host_remote) {
        send_session_error_and_close(tun.get(), "目标设备未开启「允许远程控制主机桌面」");
        return;
    }
    if (!target_host && !fresh.allow_remote) {
        send_session_error_and_close(tun.get(), "目标设备未开启「允许远程接管平行沙箱」");
        return;
    }

    std::string wl_rt;
    std::string wl_sock;
    std::string err;
    if (target_host) {
        if (!resolve_host_wayland_socket(wl_rt, wl_sock, err)) {
            send_session_error_and_close(tun.get(), err.empty() ? "宿主机 Wayland 显示服务不可用" : err);
            return;
        }
    } else {
        if (!start_sandbox_session(err)) {
            send_session_error_and_close(tun.get(), "无法启动平行沙箱: " + err);
            return;
        }
        wl_rt = sandbox_runtime_dir();
        wl_sock = sandbox_socket_name();
    }

    HostWayland hw;
    std::string sock = wl_rt + "/" + wl_sock;
    hw.dpy = wl_display_connect(sock.c_str());
    if (!hw.dpy) {
        send_session_error_and_close(tun.get(), "连接 Wayland 显示失败: " + sock);
        return;
    }
    hw.reg = wl_display_get_registry(hw.dpy);
    wl_registry_add_listener(hw.reg, &kHostRegListener, &hw);
    if (wl_display_roundtrip(hw.dpy) < 0 || wl_display_roundtrip(hw.dpy) < 0) {
        send_session_error_and_close(tun.get(), "Wayland 协议同步失败: " + sock);
        return;
    }
    if (!hw.sc_mgr) {
        send_session_error_and_close(tun.get(), "目标桌面 (" + wl_sock + ") 缺少 wlroots 抓屏协议支持");
        return;
    }
    if (!hw.active_output()) {
        send_session_error_and_close(tun.get(), "目标桌面 (" + wl_sock + ") 当前无活跃显示器输出");
        return;
    }
    if (target_host) {
        ensure_virtual_fallback_mode(wl_rt, wl_sock, hw);
    }
    hw.rebind_virtual_pointer();
    if (hw.vk_mgr && hw.seat) {
        hw.vkbd = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(hw.vk_mgr, hw.seat);
        init_host_keymap(hw);
    }
    wl_display_flush(hw.dpy);
    {
        std::string dj = hw.displays_json();
        tun->send_msg(sandbox_stream::MSG_DISPLAY_LIST, dj.data(), dj.size());
    }
    append_app_log(std::string("[RelayHostd] ") + (target_host ? "host" : "sandbox") +
                   " session started (" + tun->transport_label() + ") sock=" + sock +
                   " outputs=" + std::to_string(hw.outputs.size()));

    std::atomic<bool> sess_done{false};
    std::atomic<bool> takeover_mode{initial_takeover};
    std::atomic<int> custom_max_w{0};
    std::atomic<int> effective_cap_w{0};
    std::atomic<bool> keyframe_req{true};
    std::atomic<bool> display_changed{false};
    std::mutex wl_mu;
    std::mutex clip_mu;
    std::string last_clip_text;
    read_wayland_clipboard_text(wl_rt, wl_sock, last_clip_text);

    // Bidirectional clipboard sync thread (remote -> client)
    std::thread clip_tx([&]() {
        while (!g_stop_hostd.load() && !sess_done.load() && g_session_epoch.load() == my_epoch && tun->is_open()) {
            for (int step = 0; step < 8 && !g_stop_hostd.load() && !sess_done.load() && g_session_epoch.load() == my_epoch; ++step) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            if (g_stop_hostd.load() || sess_done.load() || g_session_epoch.load() != my_epoch || !tun->is_open()) break;
            std::string cur;
            if (!read_wayland_clipboard_text(wl_rt, wl_sock, cur) || cur.empty()) continue;
            bool should_send = false;
            {
                std::lock_guard<std::mutex> lk(clip_mu);
                if (cur != last_clip_text) {
                    last_clip_text = cur;
                    should_send = true;
                }
            }
            if (should_send) {
                tun->send_msg(sandbox_stream::MSG_CLIP_TEXT, cur.data(), cur.size());
            }
        }
    });

    // Input & control receiver thread
    std::atomic<int64_t> last_rx_ms{now_msec()};
    std::thread rx([&]() {
        uint8_t mtype = 0;
        std::vector<uint8_t> data;
        while (!g_stop_hostd.load() && !sess_done.load() && g_session_epoch.load() == my_epoch && tun->is_open()) {
            if (!tun->recv_msg(mtype, data, 300)) {
                if (tun->is_udp()) {
                    uint32_t elapsed = now_msec() - static_cast<uint32_t>(last_rx_ms.load());
                    if (elapsed > 12000u) {
                        append_app_log("[RelayHostd] UDP peer timed out (no packets for 12s)");
                        sess_done.store(true);
                        break;
                    }
                }
                continue;
            }
            last_rx_ms.store(now_msec());
            switch (mtype) {
                case sandbox_stream::MSG_MOUSE_MOVE:
                    if (data.size() >= 4) {
                        uint16_t nx = be16(data.data());
                        uint16_t ny = be16(data.data() + 2);
                        std::lock_guard<std::mutex> lk(wl_mu);
                        if (hw.vptr && hw.dpy) {
                            zwlr_virtual_pointer_v1_motion_absolute(hw.vptr, now_msec(), nx, ny, 10000, 10000);
                            zwlr_virtual_pointer_v1_frame(hw.vptr);
                            wl_display_flush(hw.dpy);
                        }
                    }
                    break;
                case sandbox_stream::MSG_MOUSE_BTN:
                    if (data.size() >= 5) {
                        uint32_t btn = be32(data.data());
                        uint32_t state = data[4] ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED;
                        std::lock_guard<std::mutex> lk(wl_mu);
                        if (hw.vptr && hw.dpy) {
                            zwlr_virtual_pointer_v1_button(hw.vptr, now_msec(), btn, state);
                            zwlr_virtual_pointer_v1_frame(hw.vptr);
                            wl_display_flush(hw.dpy);
                        }
                    }
                    break;
                case sandbox_stream::MSG_MOUSE_AXIS:
                    if (data.size() >= 8) {
                        int32_t dx = static_cast<int32_t>(be32(data.data()));
                        int32_t dy = static_cast<int32_t>(be32(data.data() + 4));
                        std::lock_guard<std::mutex> lk(wl_mu);
                        if (hw.vptr && hw.dpy) {
                            uint32_t t = now_msec();
                            if (dy != 0) zwlr_virtual_pointer_v1_axis(hw.vptr, t, WL_POINTER_AXIS_VERTICAL_SCROLL, dy);
                            if (dx != 0) zwlr_virtual_pointer_v1_axis(hw.vptr, t, WL_POINTER_AXIS_HORIZONTAL_SCROLL, dx);
                            zwlr_virtual_pointer_v1_frame(hw.vptr);
                            wl_display_flush(hw.dpy);
                        }
                    }
                    break;
                case sandbox_stream::MSG_KEY_EVENT:
                    if (data.size() >= 9) {
                        uint32_t keycode = be32(data.data());
                        uint32_t pressed = data[4] ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED;
                        uint32_t mods = be32(data.data() + 5);
                        std::lock_guard<std::mutex> lk(wl_mu);
                        if (hw.vkbd && hw.dpy) {
                            zwp_virtual_keyboard_v1_modifiers(hw.vkbd, mods, 0, 0, 0);
                            zwp_virtual_keyboard_v1_key(hw.vkbd, now_msec(), keycode, pressed);
                            wl_display_flush(hw.dpy);
                        }
                    }
                    break;
                case sandbox_stream::MSG_SET_MODE:
                    if (!data.empty()) {
                        takeover_mode.store(data[0] != 0);
                        if (data.size() >= 3) {
                            uint16_t req_w = be16(data.data() + 1);
                            custom_max_w.store(req_w == 0 ? 0 : std::clamp<int>(req_w, 640, 3840));
                        }
                        effective_cap_w.store(0);
                        keyframe_req.store(true);
                    }
                    break;
                case sandbox_stream::MSG_SELECT_DISPLAY:
                    if (!data.empty()) {
                        size_t idx = static_cast<size_t>(data[0]);
                        std::string dj;
                        {
                            std::lock_guard<std::mutex> lk(wl_mu);
                            if (idx < hw.outputs.size()) {
                                hw.active_output_idx = idx;
                                hw.rebind_virtual_pointer();
                                wl_display_flush(hw.dpy);
                                dj = hw.displays_json();
                                effective_cap_w.store(0);
                                display_changed.store(true);
                                keyframe_req.store(true);
                            }
                        }
                        if (!dj.empty()) {
                            tun->send_msg(sandbox_stream::MSG_DISPLAY_LIST, dj.data(), dj.size());
                        }
                    }
                    break;
                case sandbox_stream::MSG_KEYFRAME_REQ:
                    keyframe_req.store(true);
                    break;
                case sandbox_stream::MSG_CLIP_TEXT:
                    if (!data.empty() && has_executable("wl-copy")) {
                        constexpr size_t kMaxClipBytes = 256 * 1024;
                        size_t clip_len = std::min(data.size(), kMaxClipBytes);
                        std::string text(data.begin(), data.begin() + static_cast<std::ptrdiff_t>(clip_len));
                        {
                            std::lock_guard<std::mutex> lk(clip_mu);
                            last_clip_text = text;
                        }
                        int pipefd[2]{-1, -1};
                        if (::pipe(pipefd) == 0) {
                            // Double-fork so wl-copy runs with default SIGCHLD/SIGPIPE (required by
                            // wl-clipboard's internal fork()+waitpid()) without leaving zombies in hostd.
                            pid_t p = ::fork();
                            if (p == 0) {
                                ::close(pipefd[1]);
                                pid_t grand = ::fork();
                                if (grand != 0) _exit(0);
                                ::setsid();
                                ::signal(SIGCHLD, SIG_DFL);
                                ::signal(SIGPIPE, SIG_DFL);
                                ::dup2(pipefd[0], STDIN_FILENO);
                                ::close(pipefd[0]);
                                int devnull = ::open("/dev/null", O_WRONLY);
                                if (devnull >= 0) {
                                    ::dup2(devnull, STDOUT_FILENO);
                                }
                                std::string err_log = wl_rt + "/remote-clip.err";
                                int errfd = ::open(err_log.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0600);
                                if (errfd >= 0) {
                                    ::dup2(errfd, STDERR_FILENO);
                                    if (errfd > STDERR_FILENO) ::close(errfd);
                                } else if (devnull >= 0) {
                                    ::dup2(devnull, STDERR_FILENO);
                                }
                                if (devnull > STDERR_FILENO) ::close(devnull);
                                ::setenv("XDG_RUNTIME_DIR", wl_rt.c_str(), 1);
                                ::setenv("WAYLAND_DISPLAY", wl_sock.c_str(), 1);
                                ::execlp("wl-copy", "wl-copy", "--type", "text/plain;charset=utf-8", nullptr);
                                _exit(127);
                            }
                            ::close(pipefd[0]);
                            if (p > 0) {
                                int fl = ::fcntl(pipefd[1], F_GETFL, 0);
                                if (fl >= 0) ::fcntl(pipefd[1], F_SETFL, fl | O_NONBLOCK);
                                size_t off = 0;
                                auto dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(350);
                                while (off < text.size() && std::chrono::steady_clock::now() < dl) {
                                    ssize_t wr = ::write(pipefd[1], text.data() + off, text.size() - off);
                                    if (wr > 0) {
                                        off += static_cast<size_t>(wr);
                                        continue;
                                    }
                                    if (wr < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                                        struct pollfd pfd{pipefd[1], POLLOUT, 0};
                                        if (::poll(&pfd, 1, 50) <= 0) continue;
                                        if (pfd.revents & (POLLERR | POLLHUP)) break;
                                        continue;
                                    }
                                    break;
                                }
                                ::close(pipefd[1]);
                                ::waitpid(p, nullptr, 0);
                            } else {
                                ::close(pipefd[1]);
                            }
                        }
                    }
                    break;
                case sandbox_stream::MSG_LAUNCH_APP:
                    if (!data.empty()) {
                        std::string bin(data.begin(), data.end());
                        if (target_host) {
                            if (is_safe_host_launch_bin(bin) && has_executable(bin)) {
                                spawn_argv_detached({bin}, {{"XDG_RUNTIME_DIR", wl_rt}, {"WAYLAND_DISPLAY", wl_sock}});
                            }
                        } else {
                            std::string lerr;
                            launch_in_sandbox({bin}, "", lerr);
                        }
                    }
                    break;
                case sandbox_stream::MSG_AI_ACTION:
                    if (target_host && !data.empty()) {
                        std::string req_json(data.begin(), data.end());
                        std::string resp;
                        spinel::ai::call_agent_bus_socket(
                            spinel::ai::agent_bus_socket_path(), req_json, resp, 4000);
                    }
                    break;
                case sandbox_stream::MSG_KEEPALIVE:
                    break;
                case sandbox_stream::MSG_BYE:
                    sess_done.store(true);
                    break;
                default:
                    break;
            }
        }
        sess_done.store(true);
    });

    // Screen capture & tile encoding loop
    sandbox_stream::TileEncoderState enc;
    std::vector<uint8_t> pkt;
    bool logged_first_frame = false;
    int adaptive_q = tun->is_udp() ? 78 : 72;
    int fast_send_streak = 0;
    auto last_ai_push = std::chrono::steady_clock::now() - std::chrono::seconds(5);
    auto last_keepalive_tx = std::chrono::steady_clock::now();
    std::string last_ai_state;
    while (!g_stop_hostd.load() && !sess_done.load() && g_session_epoch.load() == my_epoch && tun->is_open()) {
        auto frame_start = std::chrono::steady_clock::now();
        if (!target_host && !query_sandbox_status(false).running) break;

        if (tun->is_udp() &&
            std::chrono::steady_clock::now() - last_keepalive_tx >= std::chrono::seconds(3)) {
            last_keepalive_tx = std::chrono::steady_clock::now();
            if (!tun->send_msg(sandbox_stream::MSG_KEEPALIVE, nullptr, 0)) break;
        }

        if (target_host && std::chrono::steady_clock::now() - last_ai_push >= std::chrono::milliseconds(1500)) {
            last_ai_push = std::chrono::steady_clock::now();
            std::string sess_r, apr_r;
            if (spinel::ai::call_agent_bus_socket(
                    spinel::ai::agent_bus_socket_path(),
                    R"({"id":"r1","client":"relay-hostd","method":"agent.list","params":{"include_proc":false}})",
                    sess_r, 800) &&
                spinel::ai::call_agent_bus_socket(
                    spinel::ai::agent_bus_socket_path(),
                    R"({"id":"r2","client":"relay-hostd","method":"approval.list","params":{}})",
                    apr_r, 800)) {
                std::string bundle = "{\"sessions\":" + sess_r + ",\"approvals\":" + apr_r + "}";
                if (bundle != last_ai_state) {
                    last_ai_state = bundle;
                    tun->send_msg(sandbox_stream::MSG_AI_STATE, bundle.data(), bundle.size());
                }
            }
        }

        bool recovered_output = false;
        {
            std::unique_lock<std::mutex> lk(wl_mu);
            hw.frame_done = false;
            hw.frame_ok = false;
            struct wl_output *ao = hw.active_output();
            if (!ao) {
                lk.unlock();
                int fd_wait = wl_display_get_fd(hw.dpy);
                for (int step = 0; step < 10 && !g_stop_hostd.load() && !sess_done.load() &&
                                   g_session_epoch.load() == my_epoch; ++step) {
                    if (step == 4 && target_host) {
                        try_wake_host_outputs(wl_rt, wl_sock);
                    }
                    struct pollfd pfd{fd_wait, POLLIN, 0};
                    ::poll(&pfd, 1, 150);
                    std::lock_guard<std::mutex> rlk(wl_mu);
                    if (wl_display_dispatch(hw.dpy) < 0) {
                        sess_done.store(true);
                        break;
                    }
                    wl_display_flush(hw.dpy);
                    if (hw.active_output()) {
                        wl_display_roundtrip(hw.dpy);
                        if (target_host) ensure_virtual_fallback_mode(wl_rt, wl_sock, hw);
                        hw.rebind_virtual_pointer();
                        wl_display_flush(hw.dpy);
                        std::string dj = hw.displays_json();
                        tun->send_msg(sandbox_stream::MSG_DISPLAY_LIST, dj.data(), dj.size());
                        effective_cap_w.store(0);
                        display_changed.store(true);
                        keyframe_req.store(true);
                        recovered_output = true;
                        break;
                    }
                }
                if (!recovered_output) {
                    const std::string lost_msg = "目标桌面 (" + wl_sock + ") 显示器已全部断开或关闭";
                    tun->send_msg(sandbox_stream::MSG_SESSION_ERROR, lost_msg.data(), lost_msg.size());
                    break;
                }
                continue;
            }
            hw.cur_frame = zwlr_screencopy_manager_v1_capture_output(hw.sc_mgr, 1, ao);
            if (!hw.cur_frame) break;
            zwlr_screencopy_frame_v1_add_listener(hw.cur_frame, &kHostFrameListener, &hw);
            wl_display_flush(hw.dpy);
        }

        int fd = wl_display_get_fd(hw.dpy);
        auto cap_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
        while (!hw.frame_done && !g_stop_hostd.load() && !sess_done.load() && g_session_epoch.load() == my_epoch) {
            if (std::chrono::steady_clock::now() >= cap_deadline) break;
            struct pollfd pfd{fd, POLLIN, 0};
            if (::poll(&pfd, 1, 50) > 0) {
                std::lock_guard<std::mutex> lk(wl_mu);
                if (wl_display_dispatch(hw.dpy) < 0) {
                    sess_done.store(true);
                    break;
                }
                wl_display_flush(hw.dpy);
            } else {
                std::lock_guard<std::mutex> lk(wl_mu);
                wl_display_dispatch_pending(hw.dpy);
                wl_display_flush(hw.dpy);
            }
        }
        {
            std::lock_guard<std::mutex> lk(wl_mu);
            if (hw.cur_frame) {
                zwlr_screencopy_frame_v1_destroy(hw.cur_frame);
                hw.cur_frame = nullptr;
            }
            wl_display_flush(hw.dpy);
        }

        int send_ms = 0;
        if (hw.frame_ok && !hw.bgra.empty()) {
            if (display_changed.exchange(false)) {
                enc.reset();
                effective_cap_w.store(0);
            }
            bool kf = keyframe_req.exchange(false);
            int auto_w = (target_host && tun->is_udp()) ? 2560 : 1920;
            int cw = custom_max_w.load();
            int max_w = takeover_mode.load() ? (cw > 0 ? cw : auto_w) : 640;
            int cap_w = effective_cap_w.load();
            size_t soft_budget = client_supports_jpeg
                ? std::min(tun->max_frame_bytes(), static_cast<size_t>(tun->is_udp() ? 480u * 1024u : 220u * 1024u))
                : tun->max_frame_bytes();
            bool encoded = sandbox_stream::encode_tile_frame_with_budget(
                enc, hw.bgra.data(), static_cast<int>(hw.w), static_cast<int>(hw.h),
                static_cast<int>(hw.w * 4), kf, max_w, soft_budget, cap_w, pkt,
                client_supports_jpeg, adaptive_q);
            effective_cap_w.store(cap_w);
            if (encoded) {
                if (!logged_first_frame) {
                    logged_first_frame = true;
                    append_app_log("[RelayHostd] first frame " + std::to_string(hw.w) + "x" +
                                   std::to_string(hw.h) + " encoded=" + std::to_string(enc.width) + "x" +
                                   std::to_string(enc.height) + " fmt=" + std::to_string(hw.fmt) +
                                   " jpeg=" + std::string(client_supports_jpeg ? "yes" : "no") +
                                   " pkt=" + std::to_string(pkt.size()) + "B");
                }
                auto tx_t0 = std::chrono::steady_clock::now();
                if (!tun->send_msg(sandbox_stream::MSG_FRAME_TILE, pkt.data(), pkt.size())) {
                    break;
                }
                send_ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - tx_t0).count());
                if (client_supports_jpeg) {
                    if (send_ms > 90) {
                        adaptive_q = std::max(46, adaptive_q - 10);
                        fast_send_streak = 0;
                    } else if (send_ms < 25) {
                        if (++fast_send_streak >= 20) {
                            int ceil_q = tun->is_udp() ? 80 : 76;
                            adaptive_q = std::min(ceil_q, adaptive_q + 4);
                            if (effective_cap_w.load() > 0) effective_cap_w.store(0);
                            fast_send_streak = 0;
                        }
                    } else {
                        fast_send_streak = 0;
                    }
                }
            }
        }
        int target_ms = takeover_mode.load()
            ? (send_ms > 90 ? std::min(120, send_ms) : 33)
            : 100;
        int elapsed_ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - frame_start).count());
        int wait_ms = std::max(2, target_ms - elapsed_ms);
        std::this_thread::sleep_for(std::chrono::milliseconds(wait_ms));
    }

    if (g_session_epoch.load() != my_epoch && tun->is_open()) {
        const std::string superseded = "已在另一设备建立新的远程连接";
        tun->send_msg(sandbox_stream::MSG_SESSION_ERROR, superseded.data(), superseded.size());
    }
    sess_done.store(true);
    tun->close();
    if (rx.joinable()) rx.join();
    if (clip_tx.joinable()) clip_tx.join();
}

}  // namespace

int run_sandbox_host_daemon() {
    g_stop_hostd.store(false);
    // Keep default SIGCHLD so child tools (wl-copy, wl-paste, sandbox daemons) never inherit SIG_IGN.
    signal(SIGCHLD, SIG_DFL);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, +[](int) { g_stop_hostd.store(true); });
    signal(SIGINT, +[](int) { g_stop_hostd.store(true); });

    const std::string my_pid = std::to_string(::getpid());
    write_text_file(relay_hostd_pid_file(), my_pid + "\n");
    run_relay_host_signaling(g_stop_hostd, [](std::unique_ptr<E2eeTunnel> tun) {
        serve_remote_session(std::move(tun));
    });

    std::error_code ec;
    if (trim_copy(read_first_line(relay_hostd_pid_file())) == my_pid) {
        fs::remove(relay_hostd_pid_file(), ec);
    }
    return 0;
}
