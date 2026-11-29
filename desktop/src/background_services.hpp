#pragma once
#include <gio/gio.h>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace spinel::background {
struct Item {
    std::string kind = "service", scope, id, name, purpose, state, startup_state, note;
    std::optional<uint64_t> memory;
    std::string memory_kind = "服务组内存";
    bool running = false, enabled = false, protected_item = true;
    bool can_run = false, can_enable = false;
};
struct Snapshot {
    std::vector<Item> items;
    std::vector<std::string> warnings;
};
bool manageable_service(const std::string &scope, const std::string &unit);
std::string autostart_unit(const std::string &filename);
std::vector<Item> autostart_items();
bool set_autostart(const std::string &filename, bool enabled, std::string &error);
// Connection injection supports private-bus tests; no system services are changed by tests.
void collect_scope(GDBusConnection *connection, const std::string &scope, Snapshot &snapshot, GCancellable *cancel = nullptr);
bool change_service(GDBusConnection *connection, const std::string &scope, const std::string &unit,
                    const std::string &action, std::string &error, GCancellable *cancel = nullptr,
                    const std::string &autostart_filename = {});
Snapshot collect(GCancellable *cancel = nullptr);
std::string to_json(const Snapshot &snapshot, bool ok = true, const std::string &message = {});
}
