#include "environment.hpp"
#include <wayland-client.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <ostream>
#include <poll.h>
#include <cerrno>
#include <cstdint>

namespace spinel::ime {
namespace {
struct Probe {
    std::array<bool, 5> available{};
    bool done = false;
};
constexpr std::array<const char *, 5> names{
    "zwp_input_method_manager_v2", "zwp_virtual_keyboard_manager_v1", "wl_compositor", "wl_shm", "wl_seat"
};
constexpr std::array<std::uint32_t, 5> minimum_versions{1, 1, 1, 1, 5};
}

int check_environment(std::ostream &output) {
    auto *display = wl_display_connect(nullptr);
    if (!display) { output << "Wayland: unavailable (check WAYLAND_DISPLAY and XDG_RUNTIME_DIR)\n"; return 3; }
    Probe probe;
    auto *registry = wl_display_get_registry(display);
    static const wl_registry_listener listener{
        +[](void *data, wl_registry *, std::uint32_t, const char *name, std::uint32_t version) {
            auto &probe = *static_cast<Probe *>(data);
            for (std::size_t i = 0; i < names.size(); ++i)
                if (std::strcmp(name, names[i]) == 0 && version >= minimum_versions[i]) probe.available[i] = true;
        }, +[](void *, wl_registry *, std::uint32_t) {}
    };
    wl_registry_add_listener(registry, &listener, &probe);
    auto *sync = wl_display_sync(display);
    static const wl_callback_listener completed{+[](void *data, wl_callback *, std::uint32_t) { static_cast<Probe *>(data)->done = true; }};
    wl_callback_add_listener(sync, &completed, &probe);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    bool healthy = true;
    while (healthy && !probe.done && std::chrono::steady_clock::now() < deadline) {
        if (wl_display_dispatch_pending(display) < 0) break;
        if (probe.done) break;
        if (wl_display_prepare_read(display) != 0) continue;
        const auto flushed = wl_display_flush(display);
        const bool writing = flushed < 0 && errno == EAGAIN;
        if (flushed < 0 && !writing) { wl_display_cancel_read(display); healthy = false; break; }
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        pollfd fd{wl_display_get_fd(display), static_cast<short>(POLLIN | (writing ? POLLOUT : 0)), 0};
        const auto ready = poll(&fd, 1, static_cast<int>(std::max<std::int64_t>(0, remaining)));
        if (ready > 0 && (fd.revents & POLLIN)) healthy = wl_display_read_events(display) >= 0;
        else { wl_display_cancel_read(display); healthy = ready >= 0 || errno == EINTR; }
        if (fd.revents & (POLLERR | POLLHUP | POLLNVAL)) healthy = false;
    }
    wl_callback_destroy(sync); wl_registry_destroy(registry); wl_display_disconnect(display);
    if (!healthy || !probe.done) { output << "Wayland registry: unavailable or timed out\n"; return 3; }
    output << "Wayland: connected\n";
    for (std::size_t i = 0; i < names.size(); ++i)
        output << names[i] << " (version >= " << minimum_versions[i] << "): " << (probe.available[i] ? "available" : "missing") << '\n';
    const bool supported = std::all_of(probe.available.begin(), probe.available.end(), [](bool value) { return value; });
    output << (supported ? "Required registry interfaces are visible.\n" : "This session lacks required interfaces; the current backend cannot run.\n");
    output << "This check does not test protocol authorization, another IME's ownership, or application compatibility.\n";
    return supported ? 0 : 3;
}
}
