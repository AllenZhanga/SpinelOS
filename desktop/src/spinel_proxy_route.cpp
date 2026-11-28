#include "proxy_routes.hpp"

#include <gio/gio.h>
#include <csignal>
#include <iostream>
#include <sstream>
#include <thread>
#include <chrono>
#include <unistd.h>

using namespace spinel::network;

namespace {
volatile std::sig_atomic_t stopping = 0;
void stop(int) { stopping = 1; }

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

std::vector<ProxyTunnel> read_tunnels() {
    std::vector<ProxyTunnel> result;
    std::string links;
    if (!run_ip({"-d", "-o", "link", "show", "up", "type", "tun"}, links)) return result;
    std::istringstream lines(links);
    for (std::string line; std::getline(lines, line);) {
        if (line.find("tun type tun ") == std::string::npos || line.find("LOWER_UP") == std::string::npos) continue;
        std::istringstream link(line);
        std::string index, name;
        link >> index >> name;
        if (!name.empty() && name.back() == ':') name.pop_back();
        if (!valid_proxy_interface(name)) continue;
        std::string output;
        if (!run_ip({"-o", "-4", "address", "show", "dev", name}, output)) continue;
        std::istringstream fields(output);
        for (std::string key; fields >> key;) {
            if (key != "inet") continue;
            std::string address;
            fields >> address;
            address = address.substr(0, address.find('/'));
            if (!fake_ip_prefix(address).empty()) result.push_back({name, address});
        }
    }
    return result;
}

bool reconcile(bool cleanup, bool dry_run) {
    std::vector<ProxyRoute> routes;
    if (!read_routes(routes)) return false;
    bool success = true;
    for (const auto &command : plan_fake_ip_routes(cleanup ? std::vector<ProxyTunnel>{} : read_tunnels(), routes)) {
        std::cout << "spinel-proxy-route:";
        for (const auto &arg : command) std::cout << ' ' << arg;
        std::cout << std::endl;
        std::string output;
        if (!dry_run && !run_ip(command, output)) success = false;
    }
    return success;
}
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
    std::signal(SIGTERM, stop);
    std::signal(SIGINT, stop);
    bool success;
    do {
        success = reconcile(false, dry_run);
        if (watch) {
            for (int i = 0; i < 20 && !stopping; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    } while (watch && !stopping);
    if (watch) reconcile(true, false);
    return success ? 0 : 1;
}
