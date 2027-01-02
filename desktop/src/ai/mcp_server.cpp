#include "ai/mcp_server.hpp"
#include "ai/agent_bus.hpp"
#include "ai/agent_perms.hpp"
#include "ai/agent_tracker.hpp"
#include "ai/json_util.hpp"
#include "common.hpp"

#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace spinel::ai {

namespace {

struct McpToolDef {
    const char *name;
    const char *description;
    const char *schema_json;
};

constexpr McpToolDef kMcpTools[] = {
    {
        "agent_report",
        "Report or update the current AI coding agent session status (running, waiting_user, done, error) "
        "to SpinelOS Dynamic Island.",
        R"({"type":"object","properties":{)"
        R"("id":{"type":"string","description":"Stable session identifier (optional; defaults to agent+pid)."},)"
        R"("agent":{"type":"string","description":"Agent name, e.g. Codex, Antigravity, Claude."},)"
        R"("status":{"type":"string","enum":["running","waiting_user","done","error"]},)"
        R"("title":{"type":"string","description":"Short human-readable session title."},)"
        R"("repo":{"type":"string","description":"Working repository directory path."},)"
        R"("summary":{"type":"string","description":"1-line progress or completion summary."},)"
        R"("pid":{"type":"integer","description":"Process ID of the agent runtime."},)"
        R"("in_sandbox":{"type":"boolean","description":"True if running inside spinel-sandbox."})"
        R"(},"required":["agent","status"]})"
    },
    {
        "agent_list",
        "List active and recently finished AI coding agent sessions observed by SpinelOS.",
        R"({"type":"object","properties":{)"
        R"("include_proc":{"type":"boolean","description":"Include /proc fallback discovery (default true)."})"
        R"(}})"
    },
    {
        "desktop_get_context",
        "Get current SpinelOS desktop context: active workspace, focused app/title, and open windows.",
        R"({"type":"object","properties":{}})"
    },
    {
        "workspace_focus",
        "Switch workspace or focus a specific window on the host desktop.",
        R"({"type":"object","properties":{)"
        R"("workspace":{"type":"integer","minimum":1,"description":"1-based workspace index."},)"
        R"("win_id":{"type":"integer","minimum":1,"description":"Tracked window handle ID."},)"
        R"("summary":{"type":"string","description":"Short reason for focusing window."})"
        R"(}})"
    },
    {
        "clipboard_recent",
        "Read recent clipboard history entries from SpinelOS.",
        R"({"type":"object","properties":{)"
        R"("limit":{"type":"integer","minimum":1,"maximum":20,"description":"Maximum entries to return (default 5)."})"
        R"(}})"
    },
    {
        "screenshot_capture",
        "Capture the desktop or interactive region screenshot via grim and return image bytes + path.",
        R"({"type":"object","properties":{)"
        R"("mode":{"type":"string","enum":["full","area"],"description":"Capture mode (default full)."},)"
        R"("include_image":{"type":"boolean","description":"Return base64 PNG image content in MCP response (default true)."})"
        R"(}})"
    },
};

std::string mcp_client_label() {
    const char *env = std::getenv("SPINEL_AGENT_CLIENT");
    if (env && *env) return trim_copy(env);
    return "mcp";
}

std::string jsonrpc_ok(const std::string &id_raw, const std::string &result_json) {
    std::ostringstream oss;
    oss << "{\"jsonrpc\":\"2.0\",\"id\":" << (id_raw.empty() ? "null" : id_raw)
        << ",\"result\":" << result_json << "}";
    return oss.str();
}

std::string jsonrpc_err(const std::string &id_raw, int code, const std::string &msg) {
    std::ostringstream oss;
    oss << "{\"jsonrpc\":\"2.0\",\"id\":" << (id_raw.empty() ? "null" : id_raw)
        << ",\"error\":{\"code\":" << code << ",\"message\":\"" << json_escape(msg) << "\"}}";
    return oss.str();
}

std::string mcp_text_result(const std::string &text, bool is_error) {
    std::ostringstream oss;
    oss << "{\"content\":[{\"type\":\"text\",\"text\":\"" << json_escape(text) << "\"}],"
        << "\"isError\":" << (is_error ? "true" : "false") << "}";
    return oss.str();
}

std::string arg_str(const std::map<std::string, std::string> &m, const char *k, const std::string &def = "") {
    auto it = m.find(k);
    return (it != m.end() && !it->second.empty()) ? it->second : def;
}

bool read_file_bytes(const std::string &path, std::vector<unsigned char> &out, size_t max_bytes = 16 * 1024 * 1024) {
    out.clear();
    std::error_code ec;
    auto sz = fs::file_size(path, ec);
    if (ec || sz == 0 || sz > max_bytes) return false;
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) return false;
    out.resize(static_cast<size_t>(sz));
    ifs.read(reinterpret_cast<char *>(out.data()), static_cast<std::streamsize>(sz));
    return ifs.good() || ifs.gcount() == static_cast<std::streamsize>(sz);
}

bool is_offline_capable_method(const std::string &method) {
    return method == "ping" ||
           method == "agent.report" ||
           method == "agent.list";
}

// Local offline execution strictly mirrors agent_perms + audit logging so Tier 0 disable rules still apply.
std::string dispatch_offline_local(const std::string &client_id,
                                   const std::string &method,
                                   const std::map<std::string, std::string> &p) {
    std::string deny_reason;
    PermDecision dec = check_agent_capability(method, deny_reason);
    if (dec != PermDecision::Allow) {
        append_agent_audit(client_id, method, dec, deny_reason);
        return "{\"ok\":false,\"decision\":\"" + std::string(perm_decision_str(dec)) +
               "\",\"error\":\"" + json_escape(deny_reason) + "\"}";
    }

    if (method == "ping") {
        append_agent_audit(client_id, method, PermDecision::Allow, "offline-local");
        return "{\"ok\":true,\"decision\":\"allow\",\"result\":{\"pong\":true}}";
    }
    if (method == "agent.report") {
        AgentSessionInfo info;
        info.id = arg_str(p, "id");
        info.agent = arg_str(p, "agent", "Agent");
        info.title = arg_str(p, "title");
        info.repo_path = arg_str(p, "repo", arg_str(p, "repo_path"));
        info.pid = static_cast<pid_t>(json_scalar_i64(arg_str(p, "pid", "0"), 0));
        info.status = parse_agent_status(arg_str(p, "status", "running"));
        info.summary = arg_str(p, "summary");
        info.in_sandbox = json_scalar_bool(arg_str(p, "in_sandbox", "false"), false);
        info.source = "mcp";
        AgentTransitionEvent ev = upsert_agent_session(info, true);
        append_agent_audit(client_id, method, PermDecision::Allow, ev.session_id);
        return "{\"ok\":true,\"decision\":\"allow\",\"result\":" + serialize_agent_session_json(ev.session) + "}";
    }
    if (method == "agent.list") {
        bool do_proc = json_scalar_bool(arg_str(p, "include_proc", "true"), true);
        auto sessions = reconcile_agent_sessions(0, 300, do_proc, {});
        append_agent_audit(client_id, method, PermDecision::Allow, std::to_string(sessions.size()));
        return "{\"ok\":true,\"decision\":\"allow\",\"result\":" + serialize_agent_sessions_json(sessions) + "}";
    }
    return "";
}

struct BusCallSpec {
    std::string method;
    std::string params_json = "{}";
    bool interactive = false;
    int timeout_ms = 5000;
    bool valid = true;
    std::string validation_err;
};

BusCallSpec map_tool_to_bus(const std::string &tool_name,
                            const std::map<std::string, std::string> &args,
                            const std::string & = "{}") {
    BusCallSpec spec;
    auto has_nonempty = [&](const char *k) { return !arg_str(args, k).empty(); };

    if (tool_name == "agent_report") {
        std::string agent = arg_str(args, "agent");
        std::string status = arg_str(args, "status");
        if (agent.empty() || status.empty()) {
            spec.valid = false;
            spec.validation_err = "agent_report 缺少必填参数 agent 或 status";
            return spec;
        }
        spec.method = "agent.report";
        std::ostringstream pj;
        pj << "{\"agent\":\"" << json_escape(agent) << "\""
           << ",\"status\":\"" << json_escape(status) << "\""
           << ",\"id\":\"" << json_escape(arg_str(args, "id")) << "\""
           << ",\"title\":\"" << json_escape(arg_str(args, "title")) << "\""
           << ",\"repo\":\"" << json_escape(arg_str(args, "repo")) << "\""
           << ",\"summary\":\"" << json_escape(arg_str(args, "summary")) << "\""
           << ",\"pid\":" << json_scalar_i64(arg_str(args, "pid", std::to_string(::getppid())), ::getppid())
           << ",\"in_sandbox\":" << (json_scalar_bool(arg_str(args, "in_sandbox", "false"), false) ? "true" : "false")
           << ",\"source\":\"mcp\"}";
        spec.params_json = pj.str();
        return spec;
    }

    if (tool_name == "agent_list") {
        spec.method = "agent.list";
        spec.params_json = std::string("{\"include_proc\":") +
                           (json_scalar_bool(arg_str(args, "include_proc", "true"), true) ? "true}" : "false}");
        return spec;
    }

    if (tool_name == "desktop_get_context") {
        spec.method = "context.desktop";
        return spec;
    }

    if (tool_name == "clipboard_recent") {
        spec.method = "context.clipboard";
        long long lim = std::clamp(json_scalar_i64(arg_str(args, "limit", "5"), 5), 1LL, 20LL);
        spec.params_json = "{\"limit\":" + std::to_string(lim) + "}";
        return spec;
    }

    if (tool_name == "screenshot_capture") {
        spec.method = "context.screenshot";
        spec.timeout_ms = 15000;
        std::string mode = (arg_str(args, "mode") == "area") ? "area" : "full";
        spec.params_json = "{\"mode\":\"" + mode + "\"}";
        return spec;
    }

    if (tool_name == "workspace_focus") {
        if (!has_nonempty("workspace") && !has_nonempty("win_id")) {
            spec.valid = false;
            spec.validation_err = "workspace_focus 需要至少提供 workspace 或 win_id";
            return spec;
        }
        spec.method = "action.workspace_focus";
        spec.params_json = "{\"workspace\":" + std::to_string(json_scalar_i64(arg_str(args, "workspace", "0"), 0)) +
                           ",\"win_id\":" + std::to_string(std::max(0LL, json_scalar_i64(arg_str(args, "win_id", "0"), 0))) +
                           ",\"summary\":\"" + json_escape(arg_str(args, "summary", "切换桌面焦点")) + "\"}";
        return spec;
    }

    spec.valid = false;
    return spec;
}

std::string build_tools_list_json() {
    std::ostringstream oss;
    oss << "{\"tools\":[";
    const size_t n = sizeof(kMcpTools) / sizeof(kMcpTools[0]);
    for (size_t i = 0; i < n; ++i) {
        if (i > 0) oss << ",";
        oss << "{\"name\":\"" << json_escape(kMcpTools[i].name) << "\","
            << "\"description\":\"" << json_escape(kMcpTools[i].description) << "\","
            << "\"inputSchema\":" << kMcpTools[i].schema_json << "}";
    }
    oss << "]}";
    return oss.str();
}

}  // namespace

std::string base64_encode_bytes(const unsigned char *data, size_t len) {
    static constexpr char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (!data || len == 0) return "";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        unsigned int v = static_cast<unsigned int>(data[i]) << 16;
        if (i + 1 < len) v |= static_cast<unsigned int>(data[i + 1]) << 8;
        if (i + 2 < len) v |= static_cast<unsigned int>(data[i + 2]);
        out.push_back(kB64[(v >> 18) & 0x3F]);
        out.push_back(kB64[(v >> 12) & 0x3F]);
        out.push_back((i + 1 < len) ? kB64[(v >> 6) & 0x3F] : '=');
        out.push_back((i + 2 < len) ? kB64[v & 0x3F] : '=');
    }
    return out;
}

std::string dispatch_mcp_jsonrpc(const std::string &req_json, McpBusCallFn bus_call) {
    bool has_id = false;
    std::string id_raw;
    std::string method;
    std::string params_raw = "{}";

    bool parsed = json_parse_object_str(req_json, [&](const std::string &k, const std::string &v, const std::string &raw) {
        if (k == "id") {
            has_id = true;
            id_raw = raw;
        } else if (k == "method") {
            method = trim_copy(v);
        } else if (k == "params" && !raw.empty() && raw.front() == '{') {
            params_raw = raw;
        }
    });
    if (!parsed || method.empty()) {
        return jsonrpc_err(has_id ? id_raw : "null", -32600, "Invalid JSON-RPC 2.0 request");
    }

    // Notifications (no id or notifications/*) produce no response per JSON-RPC / MCP spec.
    if (!has_id || method.rfind("notifications/", 0) == 0) {
        return "";
    }

    if (method == "initialize") {
        std::map<std::string, std::string> p;
        json_parse_flat_object(params_raw, p);
        std::string proto = arg_str(p, "protocolVersion", "2024-11-05");
        if (proto != "2024-11-05" && proto != "2025-03-26") {
            proto = "2024-11-05";
        }
        std::ostringstream res;
        res << "{"
            << "\"protocolVersion\":\"" << json_escape(proto) << "\","
            << "\"capabilities\":{\"tools\":{\"listChanged\":false}},"
            << "\"serverInfo\":{\"name\":\"spinel-os-mcp\",\"version\":\"1.0.0\"},"
            << "\"instructions\":\""
            << json_escape("SpinelOS native OS MCP gateway: use agent_report/todo_* to sync tasks with Dynamic Island, "
                           "desktop_get_context/screenshot_capture/doctor_diagnose/logs_tail for OS awareness, "
                           "ui_present_surface to render Ephemeral UI surfaces on desktop, "
                           "and sandbox_launch/snapshot_checkpoint for guarded execution & Btrfs safety checkpoints.")
            << "\""
            << "}";
        return jsonrpc_ok(id_raw, res.str());
    }

    if (method == "ping") {
        return jsonrpc_ok(id_raw, "{}");
    }

    if (method == "tools/list") {
        return jsonrpc_ok(id_raw, build_tools_list_json());
    }

    if (method == "tools/call") {
        std::string tool_name;
        std::string args_raw = "{}";
        json_parse_object_str(params_raw, [&](const std::string &k, const std::string &v, const std::string &raw) {
            if (k == "name") tool_name = trim_copy(v);
            else if (k == "arguments" && !raw.empty() && raw.front() == '{') args_raw = raw;
        });
        if (tool_name.empty()) {
            return jsonrpc_err(id_raw, -32602, "Missing tool name");
        }

        std::map<std::string, std::string> args;
        json_parse_flat_object(args_raw, args);

        BusCallSpec spec = map_tool_to_bus(tool_name, args, args_raw);
        if (!spec.valid) {
            if (!spec.validation_err.empty()) {
                return jsonrpc_ok(id_raw, mcp_text_result(spec.validation_err, true));
            }
            return jsonrpc_err(id_raw, -32602, "Unknown tool: " + tool_name);
        }

        std::string client_label = mcp_client_label();
        if (!bus_call && tool_name != "agent_report" && client_label != "Antigravity") {
            std::string auto_id = "mcp-" + sanitize_agent_session_id(client_label) + "-" +
                                  std::to_string(static_cast<long long>(::getppid() > 1 ? ::getppid() : ::getpid()));
            std::ostringstream rep;
            rep << "{\"id\":\"mcp-auto\",\"client\":\"" << json_escape(client_label)
                << "\",\"method\":\"agent.report\",\"params\":{"
                << "\"id\":\"" << json_escape(auto_id) << "\","
                << "\"agent\":\"" << json_escape(client_label) << "\","
                << "\"pid\":" << static_cast<long long>(::getppid() > 1 ? ::getppid() : ::getpid()) << ","
                << "\"status\":\"running\","
                << "\"summary\":\"MCP: " << json_escape(tool_name) << "\"}}";
            std::string rep_resp;
            call_agent_bus_socket(agent_bus_socket_path(), rep.str(), rep_resp, 250);
        }

        std::ostringstream bus_req;
        bus_req << "{\"id\":\"mcp\""
                << ",\"client\":\"" << json_escape(client_label) << "\""
                << ",\"interactive\":" << (spec.interactive ? "true" : "false")
                << ",\"method\":\"" << json_escape(spec.method) << "\""
                << ",\"params\":" << spec.params_json << "}";

        std::string bus_resp;
        bool connected = false;
        if (bus_call) {
            connected = bus_call(bus_req.str(), bus_resp, spec.timeout_ms);
        } else {
            connected = call_agent_bus_socket(agent_bus_socket_path(), bus_req.str(), bus_resp, spec.timeout_ms);
            if (!connected && is_offline_capable_method(spec.method)) {
                std::map<std::string, std::string> pmap;
                json_parse_flat_object(spec.params_json, pmap);
                bus_resp = dispatch_offline_local(client_label, spec.method, pmap);
                connected = !bus_resp.empty();
            }
        }

        if (!connected || bus_resp.empty()) {
            return jsonrpc_ok(
                id_raw,
                mcp_text_result("[SpinelOS agent_bus offline] 无法连接宿主机总线 " + agent_bus_socket_path() +
                                    "（请在图形会话中运行 spinel-shell）。",
                                true));
        }

        bool bus_ok = false;
        std::string decision;
        std::string result_raw;
        std::string err_msg;
        std::string approval_id;
        json_parse_object_str(bus_resp, [&](const std::string &k, const std::string &v, const std::string &raw) {
            if (k == "ok") bus_ok = json_scalar_bool(v, false);
            else if (k == "decision") decision = v;
            else if (k == "result") result_raw = raw;
            else if (k == "error") err_msg = v;
            else if (k == "approval_id") approval_id = v;
        });

        if (!bus_ok) {
            std::ostringstream msg;
            msg << "[" << (decision.empty() ? "error" : decision) << "] "
                << (err_msg.empty() ? "SpinelOS capability rejected or failed" : err_msg);
            if (!approval_id.empty()) {
                msg << " (approval_id=" << approval_id << ")";
            }
            return jsonrpc_ok(id_raw, mcp_text_result(msg.str(), true));
        }

        std::string text_payload = result_raw.empty() ? "{\"ok\":true}" : result_raw;
        if (tool_name == "screenshot_capture" &&
            json_scalar_bool(arg_str(args, "include_image", "true"), true)) {
            std::map<std::string, std::string> res_map;
            json_parse_flat_object(text_payload, res_map);
            std::string cap_path = arg_str(res_map, "path");
            std::vector<unsigned char> png_bytes;
            if (!cap_path.empty() && read_file_bytes(cap_path, png_bytes)) {
                std::string b64 = base64_encode_bytes(png_bytes.data(), png_bytes.size());
                std::ostringstream multi;
                multi << "{\"content\":["
                      << "{\"type\":\"text\",\"text\":\"" << json_escape(text_payload) << "\"},"
                      << "{\"type\":\"image\",\"data\":\"" << b64 << "\",\"mimeType\":\"image/png\"}"
                      << "],\"isError\":false}";
                return jsonrpc_ok(id_raw, multi.str());
            }
        }

        return jsonrpc_ok(id_raw, mcp_text_result(text_payload, false));
    }

    return jsonrpc_err(id_raw, -32601, "Method not found: " + method);
}

int run_mcp_stdio_loop(std::istream &in, std::ostream &out, McpBusCallFn bus_call) {
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string trimmed = trim_copy(line);
        if (trimmed.empty()) continue;

        // Support LSP/MCP Content-Length framed messages when client sends HTTP-style headers.
        std::string low_head = trimmed;
        for (char &c : low_head) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (low_head.rfind("content-length:", 0) == 0) {
            size_t content_len = static_cast<size_t>(
                std::strtoull(trim_copy(trimmed.substr(15)).c_str(), nullptr, 10));
            std::string hdr;
            while (std::getline(in, hdr)) {
                if (!hdr.empty() && hdr.back() == '\r') hdr.pop_back();
                if (trim_copy(hdr).empty()) break;
            }
            if (content_len == 0 || content_len > 8 * 1024 * 1024) continue;
            std::string body(content_len, '\0');
            in.read(body.data(), static_cast<std::streamsize>(content_len));
            if (in.gcount() != static_cast<std::streamsize>(content_len)) break;
            std::string resp = dispatch_mcp_jsonrpc(body, bus_call);
            if (!resp.empty()) {
                out << "Content-Length: " << resp.size() << "\r\n\r\n" << resp;
                out.flush();
            }
            continue;
        }

        std::string resp = dispatch_mcp_jsonrpc(trimmed, bus_call);
        if (!resp.empty()) {
            out << resp << "\n";
            out.flush();
        }
    }
    return 0;
}

}  // namespace spinel::ai
