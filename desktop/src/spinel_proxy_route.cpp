#include "proxy_routes.hpp"

#include <gio/gio.h>
#include <glib-unix.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <iostream>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <sstream>
#include <sys/socket.h>
#include <unistd.h>

using namespace spinel::network;

namespace {
bool run_ip(const std::vector<std::string> &args, std::string &output) {
    std::vector<const char *> argv{"/usr/bin/ip"};
    for (const auto &arg : args) argv.push_back(arg.c_str());
    argv.push_back(nullptr);
    g_autoptr(GError) error = nullptr;
    g_autoptr(GSubprocess) child = g_subprocess_newv(argv.data(),
        static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE), &error);
    g_autofree char *out = nullptr;
    g_autofree char *err = nullptr;
    if (!child || !g_subprocess_communicate_utf8(child, nullptr, nullptr, &out, &err, &error) ||
        !g_subprocess_get_successful(child)) {
        std::cerr << "spinel-proxy-route: " << (error ? error->message : (err ? err : "ip failed")) << '\n';
        return false;
    }
    output = out ? out : "";
    return true;
}

bool read_routes(std::vector<ProxyRoute> &routes) {
    std::string output;
    if (!run_ip({"-N", "-o", "-4", "route", "show", "table", "main"}, output)) return false;
    std::istringstream lines(output);
    for (std::string line; std::getline(lines, line);) {
        std::istringstream fields(line);
        ProxyRoute route;
        fields >> route.prefix;
        for (std::string key; fields >> key;) {
            if (key == "dev") fields >> route.interface;
            else if (key == "proto") fields >> route.protocol;
            else if (key == "metric") fields >> route.metric;
        }
        routes.push_back(std::move(route));
    }
    return true;
}

bool read_tunnels(std::vector<ProxyTunnel> &result) {
    std::string links;
    if (!run_ip({"-d", "-o", "link", "show", "up", "type", "tun"}, links)) return false;
    std::istringstream lines(links);
    for (std::string line; std::getline(lines, line);) {
        if (line.find("tun type tun ") == std::string::npos || line.find("LOWER_UP") == std::string::npos) continue;
        std::istringstream link(line);
        std::string index, name;
        link >> index >> name;
        if (!name.empty() && name.back() == ':') name.pop_back();
        if (!valid_proxy_interface(name)) continue;
        std::string output;
        if (!run_ip({"-o", "-4", "address", "show", "dev", name}, output)) return false;
        std::istringstream fields(output);
        for (std::string key; fields >> key;) {
            if (key != "inet") continue;
            std::string address;
            fields >> address;
            address = address.substr(0, address.find('/'));
            if (!fake_ip_prefix(address).empty()) result.push_back({name, address});
        }
    }
    return true;
}

bool reconcile(bool cleanup, bool dry_run) {
    std::vector<ProxyRoute> routes;
    if (!read_routes(routes)) return false;
    std::vector<ProxyTunnel> tunnels;
    if (!cleanup && !read_tunnels(tunnels)) return false;
    bool success = true;
    for (const auto &command : plan_fake_ip_routes(tunnels, routes)) {
        std::cout << "spinel-proxy-route:";
        for (const auto &arg : command) std::cout << ' ' << arg;
        std::cout << std::endl;
        std::string output;
        if (!dry_run && !run_ip(command, output)) success = false;
    }
    return success;
}

class RouteWatcher {
    int fd_ = -1;
    GMainLoop *loop_ = g_main_loop_new(nullptr, FALSE);
    guint input_ = 0, timer_ = 0, term_ = 0, interrupt_ = 0;
    gint64 timer_due_ = 0;
    unsigned retry_ms_ = 1000;
    bool failed_ = false;

    void schedule(unsigned delay) {
        // A fixed deadline merges bursts without postponing recovery forever.
        const auto due = g_get_monotonic_time() + static_cast<gint64>(delay) * 1000;
        if (timer_) {
            if (due >= timer_due_) return;
            // A real network change can accelerate a pending failure retry.
            g_source_remove(timer_);
        }
        timer_due_ = due;
        timer_ = g_timeout_add(delay, +[](void *data) -> gboolean {
            auto &self = *static_cast<RouteWatcher *>(data);
            self.timer_ = 0;
            self.refresh();
            return G_SOURCE_REMOVE;
        }, this);
    }
    void refresh() {
        if (reconcile(false, false)) retry_ms_ = 1000;
        else {
            // Only failed operations retry. A healthy idle network has no timer
            // and launches no child processes.
            schedule(retry_ms_);
            retry_ms_ = std::min(30000u, retry_ms_ * 2);
        }
    }
    gboolean monitor_failed() {
        std::cerr << "spinel-proxy-route: netlink monitor failed\n";
        failed_ = true; input_ = 0;
        g_main_loop_quit(loop_);
        return G_SOURCE_REMOVE;
    }
    gboolean receive(GIOCondition condition) {
        if (condition & (G_IO_HUP | G_IO_NVAL)) return monitor_failed();
        alignas(nlmsghdr) std::array<char, 32768> buffer;
        // Bound each dispatch so signals and the reconciliation timer run
        // even during a sustained stream of network changes.
        for (int count = 0; count < 64; ++count) {
            sockaddr_nl sender{};
            iovec vector{buffer.data(), buffer.size()};
            msghdr message{};
            message.msg_name = &sender; message.msg_namelen = sizeof(sender);
            message.msg_iov = &vector; message.msg_iovlen = 1;
            const auto size = recvmsg(fd_, &message, MSG_DONTWAIT);
            if (size < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) return G_SOURCE_CONTINUE;
                if (errno == ENOBUFS) { schedule(75); continue; }
                return monitor_failed();
            }
            if (!size) return monitor_failed();
            if (sender.nl_pid != 0) continue;
            if (message.msg_flags & MSG_TRUNC) { schedule(75); continue; }
            int remaining = static_cast<int>(size);
            for (auto *header = reinterpret_cast<nlmsghdr *>(buffer.data());
                 NLMSG_OK(header, remaining); header = NLMSG_NEXT(header, remaining)) {
                switch (header->nlmsg_type) {
                    case RTM_NEWLINK: case RTM_DELLINK:
                    case RTM_NEWADDR: case RTM_DELADDR:
                    case RTM_NEWROUTE: case RTM_DELROUTE:
                    case NLMSG_OVERRUN: case NLMSG_ERROR: schedule(75); break;
                    default: break;
                }
            }
            if (remaining) schedule(75);
        }
        // An exhausted batch is not a socket failure; unread data wakes us again.
        return G_SOURCE_CONTINUE;
    }

public:
    ~RouteWatcher() {
        for (const auto source : {input_, timer_, term_, interrupt_}) if (source) g_source_remove(source);
        if (fd_ >= 0) close(fd_);
        g_main_loop_unref(loop_);
    }
    int run() {
        fd_ = socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_ROUTE);
        sockaddr_nl address{};
        address.nl_family = AF_NETLINK;
        address.nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR | RTMGRP_IPV4_ROUTE;
        if (fd_ < 0 || bind(fd_, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) {
            std::cerr << "spinel-proxy-route: cannot subscribe to netlink: " << std::strerror(errno) << '\n';
            return 1;
        }
        input_ = g_unix_fd_add(fd_, static_cast<GIOCondition>(G_IO_IN | G_IO_ERR | G_IO_HUP | G_IO_NVAL),
            +[](int, GIOCondition condition, void *data) -> gboolean {
                return static_cast<RouteWatcher *>(data)->receive(condition);
            }, this);
        const auto stop = +[](void *data) -> gboolean {
            g_main_loop_quit(static_cast<RouteWatcher *>(data)->loop_);
            return G_SOURCE_CONTINUE;
        };
        term_ = g_unix_signal_add(SIGTERM, stop, this);
        interrupt_ = g_unix_signal_add(SIGINT, stop, this);
        // Subscribe first so changes during the initial snapshot are not lost.
        refresh();
        g_main_loop_run(loop_);
        const bool cleaned = reconcile(true, false);
        return !failed_ && cleaned ? 0 : 1;
    }
};
}  // namespace

int main(int argc, char **argv) {
    bool watch = false, dry_run = false;
    if (argc == 2 && std::string(argv[1]) == "--watch") watch = true;
    else if (argc == 2 && std::string(argv[1]) == "--dry-run") dry_run = true;
    else if (argc != 1) {
        std::cerr << "Usage: spinel-proxy-route [--watch | --dry-run]\n";
        return 2;
    }
    if (!dry_run && geteuid() != 0) {
        std::cerr << "spinel-proxy-route requires root or the system service\n";
        return 1;
    }
    if (watch) return RouteWatcher{}.run();
    return reconcile(false, dry_run) ? 0 : 1;
}
