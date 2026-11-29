#pragma once
#include <gio/gio.h>
#include <string>
#include <vector>

namespace spinel::defaults {
struct Type { std::string id, label, group; std::vector<std::string> mime_types; };
struct App { std::string id, name; };
struct State { Type type; std::vector<App> apps; std::string current_id, current_name; bool mixed = false; };
const std::vector<Type> &types();
State query(const Type &type);
bool set(const std::string &type_id, const std::string &desktop_id, std::string &error);
// Transfer-full. Resolve the same URI associations read by other Linux apps.
GAppInfo *browser();
bool launch_browser(GAppLaunchContext *context, GError **error);
bool launch_uri(const std::string &uri, GAppLaunchContext *context, GError **error);
}
