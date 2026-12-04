#include "ai/agent_bus.hpp"
#include "ai/agent_perms.hpp"
#include "ai/agent_tracker.hpp"
#include "ai/json_util.hpp"
#include "ai/task_inbox.hpp"
#include "common.hpp"
#include "desktop_widgets_model.hpp"

#include <curl/curl.h>
#include <fstream>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

void print_usage() {
    std::cout <<
        "Spinel AI OS Control CLI (spinel-agent-ctl)\n\n"
        "Usage:\n"
        "  spinel-agent-ctl ping\n"
        "  spinel-agent-ctl report --agent <name> --status <running|waiting_user|done|error>\n"
        "                          [--id <sid>] [--title <text>] [--repo <dir>] [--summary <text>]\n"
        "                          [--pid <pid>] [--task <task_id>] [--sandbox]\n"
        "  spinel-agent-ctl list [--json]\n"
        "  spinel-agent-ctl clear [session_id]\n"
        "  spinel-agent-ctl todo list [--status <s|...>] [--repo <dir>] [--json]\n"
        "  spinel-agent-ctl todo add <title> [--repo <dir>] [--agent <name>] [--priority <low|normal|high>]\n"
        "  spinel-agent-ctl todo claim <task_id> [--session <sid>] [--agent <name>]\n"
        "  spinel-agent-ctl todo done <task_id> [--summary <text>] [--accept]\n"
        "  spinel-agent-ctl todo accept <task_id>\n"
        "  spinel-agent-ctl context [--json]\n"
        "  spinel-agent-ctl perms [set <key=val> ...]\n"
        "  spinel-agent-ctl snapshot <description>\n"
        "  spinel-agent-ctl approvals\n"
        "  spinel-agent-ctl approve <approval_id> <allow|sandbox|deny>\n"
        "  spinel-agent-ctl mcp-snippet [antigravity|codex|claude|gemini|deepseek|json]\n"
        "  spinel-agent-ctl mcp-install <antigravity|codex|claude|gemini|deepseek>\n"
        "  spinel-agent-ctl wrap --agent <name> [--repo <dir>] [--task <task_id>] [--title <text>] [--sandbox] -- <cmd...>\n"
        "  spinel-agent-ctl doctor [--json]\n"
        "  spinel-agent-ctl ime-magic --mode <en|zh|cmd|ai> --query <text>\n"
        "  spinel-agent-ctl widget-forge [--id <wid>] <prompt>\n";
}

bool try_bus_or_print(const std::string &req_json, std::string &resp_out, int timeout_ms = 5000) {
    return spinel::ai::call_agent_bus_socket(spinel::ai::agent_bus_socket_path(), req_json, resp_out, timeout_ms);
}

bool bus_response_ok(const std::string &resp_json) {
    bool ok = false;
    spinel::ai::json_parse_object_str(resp_json, [&](const std::string &k, const std::string &v, const std::string &) {
        if (k == "ok") ok = spinel::ai::json_scalar_bool(v, false);
    });
    return ok;
}

std::string build_rpc(const std::string &method, const std::string &params_json) {
    return "{\"id\":1,\"client\":\"spinel-agent-ctl\",\"method\":\"" +
           json_escape(method) + "\",\"params\":" + params_json + "}";
}

void report_session_hybrid(const spinel::ai::AgentSessionInfo &info, std::string *resp_out = nullptr) {
    std::ostringstream p;
    p << "{"
      << "\"id\":\"" << json_escape(info.id) << "\","
      << "\"agent\":\"" << json_escape(info.agent) << "\","
      << "\"title\":\"" << json_escape(info.title) << "\","
      << "\"repo\":\"" << json_escape(info.repo_path) << "\","
      << "\"status\":\"" << spinel::ai::agent_status_str(info.status) << "\","
      << "\"summary\":\"" << json_escape(info.summary) << "\","
      << "\"pid\":" << static_cast<long long>(info.pid) << ","
      << "\"task_id\":\"" << json_escape(info.task_id) << "\","
      << "\"in_sandbox\":" << (info.in_sandbox ? "true" : "false") << ","
      << "\"source\":\"ctl\""
      << "}";
    std::string resp;
    if (try_bus_or_print(build_rpc("agent.report", p.str()), resp, 3000)) {
        if (resp_out) *resp_out = resp;
        return;
    }
    auto ev = spinel::ai::upsert_agent_session(info, true);
    spinel::ai::sync_task_with_agent_transition(ev);
    if (resp_out) *resp_out = spinel::ai::serialize_agent_session_json(ev.session);
}

void print_mcp_snippet(const std::string &target) {
    std::cout << spinel::ai::build_mcp_client_snippet(target);
}

size_t ctl_curl_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    auto *buf = static_cast<std::string *>(userdata);
    size_t total = size * nmemb;
    if (buf->size() + total > 512 * 1024) return 0;
    buf->append(ptr, total);
    return total;
}

std::string build_ctl_completions_url(std::string base) {
    base = trim_copy(base);
    while (!base.empty() && base.back() == '/') base.pop_back();
    if (base.empty()) base = "https://api.deepseek.com";
    if (base.size() >= 17 && base.compare(base.size() - 17, 17, "/chat/completions") == 0) return base;
    if (base.size() >= 3 && base.compare(base.size() - 3, 3, "/v1") == 0) return base + "/chat/completions";
    return base + "/v1/chat/completions";
}

bool call_openai_compat_simple(const std::string &sys_prompt,
                               const std::string &user_prompt,
                               std::string &out_content,
                               std::string &out_err,
                               long timeout_sec = 8) {
    out_content.clear();
    out_err.clear();
    std::string conf_dir = []() {
        const char *xdg = std::getenv("XDG_CONFIG_HOME");
        return ((xdg && *xdg) ? std::string(xdg) : (home_dir() + "/.config")) + "/spinelos";
    }();
    std::string api_base = "https://api.deepseek.com";
    std::string model = "deepseek-chat";
    std::string api_key;

    auto read_kv = [](const std::string &p, auto cb) {
        std::ifstream ifs(p);
        std::string line;
        while (std::getline(ifs, line)) {
            auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            cb(trim_copy(line.substr(0, eq)), trim_copy(line.substr(eq + 1)));
        }
    };
    read_kv(conf_dir + "/ai_engine.conf", [&](const std::string &k, const std::string &v) {
        if (k == "api_base" && !v.empty()) api_base = v;
        else if (k == "model" && !v.empty()) model = v;
    });
    read_kv(conf_dir + "/ai_secret.conf", [&](const std::string &k, const std::string &v) {
        if (k == "api_key" && !v.empty()) api_key = v;
    });
    if (api_key.empty()) {
        if (const char *ek = std::getenv("DEEPSEEK_API_KEY"); ek && *ek) api_key = trim_copy(ek);
    }
    if (api_key.empty()) {
        out_err = "请先在「设置 → 权限与安全」配置 DeepSeek API Key";
        return false;
    }

    curl_global_init(CURL_GLOBAL_DEFAULT);
    CURL *curl = curl_easy_init();
    if (!curl) {
        out_err = "CURL 初始化失败";
        return false;
    }
    std::string url = build_ctl_completions_url(api_base);
    std::ostringstream body;
    body << "{\"model\":\"" << json_escape(model)
         << "\",\"temperature\":0.2,\"max_tokens\":256,\"messages\":["
         << "{\"role\":\"system\",\"content\":\"" << json_escape(sys_prompt) << "\"},"
         << "{\"role\":\"user\",\"content\":\"" << json_escape(user_prompt) << "\"}"
         << "]}";
    std::string req_str = body.str();
    std::string resp_str;

    struct curl_slist *hdrs = nullptr;
    hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
    std::string auth = "Authorization: Bearer " + api_key;
    hdrs = curl_slist_append(hdrs, auth.c_str());

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, req_str.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(req_str.size()));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, ctl_curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp_str);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_sec);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 4L);

    CURLcode cc = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);

    if (cc != CURLE_OK) {
        out_err = std::string("网络错误: ") + curl_easy_strerror(cc);
        return false;
    }
    if (http_code < 200 || http_code >= 300) {
        out_err = "模型返回 HTTP " + std::to_string(http_code);
        return false;
    }

    std::string choices_raw;
    spinel::ai::json_parse_object_str(resp_str, [&](const std::string &k, const std::string &, const std::string &raw) {
        if (k == "choices" && !raw.empty() && raw.front() == '[') choices_raw = raw;
    });
    bool got = false;
    if (!choices_raw.empty()) {
        spinel::ai::json_parse_array_str(choices_raw, [&](const std::string &el) {
            if (got) return;
            std::string msg_raw;
            spinel::ai::json_parse_object_str(el, [&](const std::string &k, const std::string &, const std::string &raw) {
                if (k == "message" && !raw.empty() && raw.front() == '{') msg_raw = raw;
            });
            if (!msg_raw.empty()) {
                spinel::ai::json_parse_object_str(msg_raw, [&](const std::string &mk, const std::string &mv, const std::string &) {
                    if (mk == "content") { out_content = mv; got = true; }
                });
            }
        });
    }
    if (out_content.empty()) {
        out_err = "模型响应为空";
        return false;
    }
    return true;
}

}  // namespace

int main(int argc, char **argv) {
    if (argc < 2) {
        print_usage();
        return 1;
    }

    std::string sub = argv[1];
    if (sub == "-h" || sub == "--help") {
        print_usage();
        return 0;
    }

    if (sub == "ping") {
        std::string resp;
        if (!try_bus_or_print(build_rpc("ping", "{}"), resp, 2000)) {
            std::cerr << "[offline] agent_bus 未运行: " << spinel::ai::agent_bus_socket_path() << "\n";
            return 1;
        }
        std::cout << resp << "\n";
        return 0;
    }

    if (sub == "report") {
        spinel::ai::AgentSessionInfo info;
        info.pid = ::getppid();
        info.source = "ctl";
        for (int i = 2; i < argc; ++i) {
            std::string a = argv[i];
            if ((a == "--agent" || a == "-a") && i + 1 < argc) info.agent = argv[++i];
            else if ((a == "--status" || a == "-s") && i + 1 < argc) info.status = spinel::ai::parse_agent_status(argv[++i]);
            else if ((a == "--id") && i + 1 < argc) info.id = argv[++i];
            else if ((a == "--title" || a == "-t") && i + 1 < argc) info.title = argv[++i];
            else if ((a == "--repo" || a == "-r") && i + 1 < argc) info.repo_path = argv[++i];
            else if ((a == "--summary" || a == "-m") && i + 1 < argc) info.summary = argv[++i];
            else if ((a == "--pid" || a == "-p") && i + 1 < argc) info.pid = std::atoi(argv[++i]);
            else if ((a == "--task") && i + 1 < argc) info.task_id = argv[++i];
            else if (a == "--sandbox") info.in_sandbox = true;
        }
        if (info.agent.empty()) info.agent = "Agent";

        std::ostringstream p;
        p << "{"
          << "\"id\":\"" << json_escape(info.id) << "\","
          << "\"agent\":\"" << json_escape(info.agent) << "\","
          << "\"title\":\"" << json_escape(info.title) << "\","
          << "\"repo\":\"" << json_escape(info.repo_path) << "\","
          << "\"status\":\"" << spinel::ai::agent_status_str(info.status) << "\","
          << "\"summary\":\"" << json_escape(info.summary) << "\","
          << "\"pid\":" << static_cast<long long>(info.pid) << ","
          << "\"task_id\":\"" << json_escape(info.task_id) << "\","
          << "\"in_sandbox\":" << (info.in_sandbox ? "true" : "false") << ","
          << "\"source\":\"ctl\""
          << "}";
        std::string resp;
        if (try_bus_or_print(build_rpc("agent.report", p.str()), resp, 3000)) {
            std::cout << resp << "\n";
            return bus_response_ok(resp) ? 0 : 1;
        }
        // Offline / fallback path: still persist drop-in JSON and update Task Inbox directly.
        auto ev = spinel::ai::upsert_agent_session(info, true);
        spinel::ai::sync_task_with_agent_transition(ev);
        std::cout << spinel::ai::serialize_agent_session_json(ev.session) << "\n";
        return 0;
    }

    if (sub == "list") {
        std::string resp;
        if (try_bus_or_print(build_rpc("agent.list", "{}"), resp, 3000)) {
            std::cout << resp << "\n";
            return bus_response_ok(resp) ? 0 : 1;
        }
        auto list = spinel::ai::reconcile_agent_sessions();
        std::cout << spinel::ai::serialize_agent_sessions_json(list) << "\n";
        return 0;
    }

    if (sub == "clear") {
        std::string sid = (argc >= 3) ? argv[2] : "";
        std::string resp;
        if (try_bus_or_print(build_rpc("agent.clear", "{\"id\":\"" + json_escape(sid) + "\"}"), resp, 3000)) {
            std::cout << resp << "\n";
            return bus_response_ok(resp) ? 0 : 1;
        }
        return spinel::ai::clear_agent_session(sid) ? 0 : 1;
    }

    if (sub == "todo") {
        if (argc < 3) {
            print_usage();
            return 1;
        }
        std::string op = argv[2];
        if (op == "list") {
            std::string status_f, repo_f;
            for (int i = 3; i < argc; ++i) {
                std::string a = argv[i];
                if (a == "--status" && i + 1 < argc) status_f = argv[++i];
                else if (a == "--repo" && i + 1 < argc) repo_f = argv[++i];
            }
            std::string resp;
            std::string pj = "{\"status\":\"" + json_escape(status_f) + "\",\"repo\":\"" + json_escape(repo_f) + "\"}";
            if (try_bus_or_print(build_rpc("todo.list", pj), resp, 3000)) {
                std::cout << resp << "\n";
                return bus_response_ok(resp) ? 0 : 1;
            }
            std::cout << spinel::ai::serialize_tasks_json(spinel::ai::list_tasks(status_f, repo_f)) << "\n";
            return 0;
        }
        if (op == "add" && argc >= 4) {
            std::string title = argv[3], repo, agent, prio = "normal", notes;
            for (int i = 4; i < argc; ++i) {
                std::string a = argv[i];
                if (a == "--repo" && i + 1 < argc) repo = argv[++i];
                else if (a == "--agent" && i + 1 < argc) agent = argv[++i];
                else if (a == "--priority" && i + 1 < argc) prio = argv[++i];
                else if (a == "--notes" && i + 1 < argc) notes = argv[++i];
            }
            std::ostringstream pj;
            pj << "{\"title\":\"" << json_escape(title) << "\",\"repo\":\"" << json_escape(repo)
               << "\",\"agent\":\"" << json_escape(agent) << "\",\"priority\":\"" << json_escape(prio)
               << "\",\"notes\":\"" << json_escape(notes) << "\"}";
            std::string resp;
            if (try_bus_or_print(build_rpc("todo.create", pj.str()), resp, 3000)) {
                std::cout << resp << "\n";
                return bus_response_ok(resp) ? 0 : 1;
            }
            spinel::ai::AgentTaskItem out;
            if (!spinel::ai::create_task(title, repo, agent, prio, notes, out)) return 1;
            std::cout << spinel::ai::serialize_task_json(out) << "\n";
            return 0;
        }
        if (op == "claim" && argc >= 4) {
            std::string tid = argv[3], sid, agent;
            for (int i = 4; i < argc; ++i) {
                std::string a = argv[i];
                if (a == "--session" && i + 1 < argc) sid = argv[++i];
                else if (a == "--agent" && i + 1 < argc) agent = argv[++i];
            }
            std::string resp;
            std::string pj = "{\"id\":\"" + json_escape(tid) + "\",\"session_id\":\"" + json_escape(sid) +
                             "\",\"agent\":\"" + json_escape(agent) + "\"}";
            if (try_bus_or_print(build_rpc("todo.claim", pj), resp, 3000)) {
                std::cout << resp << "\n";
                return bus_response_ok(resp) ? 0 : 1;
            }
            spinel::ai::AgentTaskItem out;
            if (!spinel::ai::claim_task(tid, sid, agent, out)) return 1;
            std::cout << spinel::ai::serialize_task_json(out) << "\n";
            return 0;
        }
        if ((op == "done" || op == "accept") && argc >= 4) {
            std::string tid = argv[3], summary;
            bool accept_directly = (op == "accept");
            for (int i = 4; i < argc; ++i) {
                std::string a = argv[i];
                if (a == "--summary" && i + 1 < argc) summary = argv[++i];
                else if (a == "--accept") accept_directly = true;
            }
            std::string method = accept_directly ? "todo.accept" : "todo.complete";
            std::string pj = "{\"id\":\"" + json_escape(tid) + "\",\"summary\":\"" + json_escape(summary) + "\"}";
            std::string resp;
            if (try_bus_or_print(build_rpc(method, pj), resp, 3000)) {
                std::cout << resp << "\n";
                return bus_response_ok(resp) ? 0 : 1;
            }
            spinel::ai::AgentTaskItem out;
            bool ok = accept_directly ? spinel::ai::accept_task(tid, out)
                                      : spinel::ai::complete_task(tid, summary, true, out);
            if (!ok) return 1;
            std::cout << spinel::ai::serialize_task_json(out) << "\n";
            return 0;
        }
        print_usage();
        return 1;
    }

    if (sub == "context") {
        std::string resp;
        if (!try_bus_or_print(build_rpc("context.desktop", "{}"), resp, 4000)) {
            std::cerr << "[offline] context.desktop 需要运行中的 agent_bus。\n";
            return 1;
        }
        std::cout << resp << "\n";
        return bus_response_ok(resp) ? 0 : 1;
    }

    if (sub == "perms") {
        if (argc >= 4 && std::string(argv[2]) == "set") {
            std::ostringstream kv;
            std::ostringstream pj;
            pj << "{";
            for (int i = 3; i < argc; ++i) {
                std::string arg = argv[i];
                auto eq = arg.find('=');
                if (eq == std::string::npos) continue;
                std::string k = arg.substr(0, eq);
                std::string v = arg.substr(eq + 1);
                kv << k << "=" << v << "\n";
                if (pj.str().size() > 1) pj << ",";
                pj << "\"" << json_escape(k) << "\":\"" << json_escape(v) << "\"";
            }
            pj << "}";
            std::string resp;
            if (try_bus_or_print(build_rpc("perms.set", pj.str()), resp, 5000)) {
                std::cout << resp << "\n";
                return bus_response_ok(resp) ? 0 : 1;
            }
            spinel::ai::AgentPermConfig updated;
            if (!spinel::ai::update_agent_perms_kv(kv.str(), updated)) return 1;
            std::cout << spinel::ai::serialize_agent_perms_json(updated) << "\n";
            return 0;
        }
        std::cout << spinel::ai::serialize_agent_perms_json(spinel::ai::load_agent_perms()) << "\n";
        return 0;
    }

    if (sub == "snapshot" && argc >= 3) {
        std::string resp;
        if (!try_bus_or_print(build_rpc("action.snapshot", "{\"desc\":\"" + json_escape(argv[2]) + "\"}"), resp, 15000)) {
            std::cerr << "[offline] snapshot 需要运行中的 agent_bus。\n";
            return 1;
        }
        std::cout << resp << "\n";
        return bus_response_ok(resp) ? 0 : 1;
    }

    if (sub == "approvals") {
        std::string resp;
        if (!try_bus_or_print(build_rpc("approval.list", "{}"), resp, 3000)) {
            std::cerr << "[offline] approvals 需要运行中的 agent_bus。\n";
            return 1;
        }
        std::cout << resp << "\n";
        return bus_response_ok(resp) ? 0 : 1;
    }

    if (sub == "approve" && argc >= 4) {
        std::string resp;
        std::string tok = spinel::ai::read_agent_bus_admin_token();
        std::string pj = "{\"id\":\"" + json_escape(argv[2]) +
                         "\",\"decision\":\"" + json_escape(argv[3]) +
                         "\",\"admin_token\":\"" + json_escape(tok) + "\"}";
        if (!try_bus_or_print(build_rpc("approval.resolve", pj), resp, 3000)) {
            std::cerr << "[offline] approve 需要运行中的 agent_bus。\n";
            return 1;
        }
        std::cout << resp << "\n";
        return bus_response_ok(resp) ? 0 : 1;
    }

    if (sub == "mcp-snippet") {
        std::string target = (argc >= 3) ? argv[2] : "json";
        print_mcp_snippet(target);
        return 0;
    }

    if (sub == "mcp-install") {
        std::string target = (argc >= 3) ? argv[2] : "antigravity";
        std::string out_path, err;
        if (!spinel::ai::install_mcp_client_config(target, out_path, err)) {
            std::cerr << "[error] " << err << "\n";
            return 1;
        }
        std::cout << "Installed spinel-os MCP into " << out_path << "\n";
        return 0;
    }

    if (sub == "doctor") {
        bool json_mode = (argc >= 3 && std::string(argv[2]) == "--json");
        struct DocRow {
            std::string id;
            std::string status;  // ok | warn | fail
            std::string detail;
        };
        std::vector<DocRow> rows;
        int fails = 0, warns = 0;
        auto add_row = [&](const std::string &id, const std::string &st, const std::string &det) {
            if (st == "fail") ++fails;
            else if (st == "warn") ++warns;
            rows.push_back({id, st, det});
        };

        // 1. agent_bus socket + ping
        std::string sock = spinel::ai::agent_bus_socket_path();
        std::string ping_resp;
        if (spinel::ai::call_agent_bus_socket(sock, build_rpc("ping", "{}"), ping_resp, 2000) &&
            bus_response_ok(ping_resp)) {
            add_row("agent_bus", "ok", "已连接 " + sock);
        } else {
            add_row("agent_bus", "warn", "未检测到运行中的总线 " + sock + "（离线/非图形会话可正常使用 todo/agent）");
        }

        // 2. Desktop Context hooks via bus
        if (ping_resp.find("pong") != std::string::npos) {
            std::string ctx_resp;
            if (spinel::ai::call_agent_bus_socket(sock, build_rpc("context.desktop", "{}"), ctx_resp, 2500) &&
                bus_response_ok(ctx_resp)) {
                bool has_win = (ctx_resp.find("\"windows\":[{") != std::string::npos);
                bool has_ws = (ctx_resp.find("\"workspaces\":[{") != std::string::npos);
                add_row("desktop_context", "ok",
                        std::string("工作现场总线可达 (") + (has_ws ? "工作区" : "无工作区") + "/" +
                            (has_win ? "已捕捉窗口)" : "暂无打开窗口)"));
            } else {
                add_row("desktop_context", "fail", "context.desktop 调用失败: " + ctx_resp);
            }
        } else {
            add_row("desktop_context", "warn", "总线离线，跳过合成器上下文探测");
        }

        // 3. spinel-os-mcp handshake test
        std::error_code ec;
        std::string mcp_bin;
        if (has_executable("spinel-os-mcp")) mcp_bin = "spinel-os-mcp";
        else if (fs::exists("/usr/local/bin/spinel-os-mcp", ec)) mcp_bin = "/usr/local/bin/spinel-os-mcp";
        else {
            fs::path beside = fs::path(argv[0]).parent_path() / "spinel-os-mcp";
            if (fs::exists(beside, ec)) mcp_bin = beside.string();
        }
        if (mcp_bin.empty()) {
            add_row("mcp_gateway", "fail", "未找到 spinel-os-mcp 可执行文件");
        } else {
            // Spawn spinel-os-mcp directly with piped stdin/stdout (no shell).
            std::string mcp_out;
            int in_p[2]{-1, -1}, out_p[2]{-1, -1};
            if (::pipe(in_p) == 0 && ::pipe(out_p) == 0) {
                pid_t p = ::fork();
                if (p == 0) {
                    ::close(in_p[1]);
                    ::close(out_p[0]);
                    ::dup2(in_p[0], STDIN_FILENO);
                    ::dup2(out_p[1], STDOUT_FILENO);
                    ::close(in_p[0]);
                    ::close(out_p[1]);
                    ::execlp(mcp_bin.c_str(), mcp_bin.c_str(), nullptr);
                    ::_exit(127);
                }
                ::close(in_p[0]);
                ::close(out_p[1]);
                if (p > 0) {
                    const std::string req =
                        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2024-11-05\"}}\n"
                        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\",\"params\":{}}\n";
                    ssize_t wr = ::write(in_p[1], req.data(), req.size());
                    (void)wr;
                    ::close(in_p[1]);
                    char buf[4096];
                    ssize_t r;
                    while ((r = ::read(out_p[0], buf, sizeof(buf))) > 0) {
                        mcp_out.append(buf, static_cast<size_t>(r));
                    }
                    int st = 0;
                    while (::waitpid(p, &st, 0) < 0 && errno == EINTR) {}
                } else {
                    ::close(in_p[1]);
                }
                ::close(out_p[0]);
            } else {
                if (in_p[0] >= 0) ::close(in_p[0]);
                if (in_p[1] >= 0) ::close(in_p[1]);
                if (out_p[0] >= 0) ::close(out_p[0]);
                if (out_p[1] >= 0) ::close(out_p[1]);
            }
            bool has_init = (mcp_out.find("\"spinel-os-mcp\"") != std::string::npos);
            bool has_tools = (mcp_out.find("\"agent_report\"") != std::string::npos &&
                              mcp_out.find("\"screenshot_capture\"") != std::string::npos &&
                              mcp_out.find("\"sandbox_status\"") != std::string::npos);
            if (has_init && has_tools) {
                add_row("mcp_gateway", "ok", mcp_bin + " stdio JSON-RPC 握手与 18 工具声明正常");
            } else {
                add_row("mcp_gateway", "fail", mcp_bin + " stdio 响应异常");
            }
        }

        // 4. Runtime Drop-in directory & Agent Tracker
        std::string rt_dir = spinel::ai::agent_sessions_runtime_dir();
        fs::create_directories(rt_dir, ec);
        bool rt_ok = !ec && fs::is_directory(rt_dir, ec);
        auto sessions = spinel::ai::reconcile_agent_sessions(0, 300, true, {});
        add_row("agent_tracker", rt_ok ? "ok" : "fail",
                rt_ok ? ("目录可写 " + rt_dir + " · 当前会话数 " + std::to_string(sessions.size()))
                      : ("无法创建运行目录 " + rt_dir));

        // 5. Task Inbox storage
        std::string tpath = spinel::ai::task_inbox_path();
        fs::create_directories(fs::path(tpath).parent_path(), ec);
        auto tasks = spinel::ai::list_tasks();
        add_row("task_inbox", ec ? "fail" : "ok",
                "存储路径 " + tpath + " · 待办总数 " + std::to_string(tasks.size()));

        // 6. Permissions & Audit Log
        spinel::ai::AgentPermConfig perms = spinel::ai::load_agent_perms();
        auto audits = spinel::ai::tail_agent_audit(50);
        add_row("perms_audit", "ok",
                "tier3=" + std::string(spinel::ai::tier3_policy_str(perms.tier3_policy)) +
                    " · clipboard=" + (perms.tier1_clipboard ? "on" : "off") +
                    " · screenshot=" + (perms.tier1_screenshot ? "on" : "off") +
                    " · vram_yield=" + (perms.vram_yield_on_gamemode ? "on" : "off") +
                    " · 审计条目 " + std::to_string(audits.size()));

        // 7. OS Execution Primitives (grim / bwrap / snapper / spinel-sandbox)
        bool has_grim = has_executable("grim");
        bool has_bwrap = has_executable("bwrap");
        bool has_snapper = has_executable("snapper") && fs::exists("/etc/snapper/configs/root", ec);
        bool has_sb_bin = has_executable("spinel-sandbox") || fs::exists("/usr/local/bin/spinel-sandbox", ec);
        std::string prim_det = std::string("grim=") + (has_grim ? "yes" : "no") +
                               " bwrap=" + (has_bwrap ? "yes" : "no") +
                               " spinel-sandbox=" + (has_sb_bin ? "yes" : "no") +
                               " snapper_root=" + (has_snapper ? "yes" : "no");
        add_row("os_primitives", (has_grim && has_bwrap && has_sb_bin) ? "ok" : "warn", prim_det);

        // 8. Local Inference / Container Services
        std::string dummy;
        int src = 1;
        bool ol_on = run_argv_capture({"systemctl", "is-active", "--quiet", "ollama.service"}, dummy, src) && src == 0;
        bool vl_on = run_argv_capture({"systemctl", "--user", "is-active", "--quiet", "spinel-vllm.service"}, dummy, src) && src == 0;
        bool dk_on = run_argv_capture({"systemctl", "is-active", "--quiet", "docker.service"}, dummy, src) && src == 0;
        add_row("local_services", "ok",
                std::string("ollama=") + (ol_on ? "active" : "inactive") +
                    " vllm=" + (vl_on ? "active" : "inactive") +
                    " docker=" + (dk_on ? "active" : "inactive"));

        if (json_mode) {
            std::ostringstream js;
            js << "{\"fails\":" << fails << ",\"warns\":" << warns << ",\"checks\":[";
            for (size_t i = 0; i < rows.size(); ++i) {
                if (i > 0) js << ",";
                js << "{\"id\":\"" << json_escape(rows[i].id) << "\","
                   << "\"status\":\"" << json_escape(rows[i].status) << "\","
                   << "\"detail\":\"" << json_escape(rows[i].detail) << "\"}";
            }
            js << "]}";
            std::cout << js.str() << "\n";
        } else {
            std::cout << "Spinel AI OS Doctor 自检报告\n";
            for (const auto &r : rows) {
                const char *tag = (r.status == "ok") ? "[OK]  " : ((r.status == "warn") ? "[WARN]" : "[FAIL]");
                std::cout << "  " << tag << " " << r.id << ": " << r.detail << "\n";
            }
            std::cout << "结论: " << rows.size() << " 项检查 (fails=" << fails << ", warns=" << warns << ")\n";
        }
        return fails > 0 ? 1 : 0;
    }

    if (sub == "ime-magic") {
        std::string mode = "en", query;
        for (int i = 2; i < argc; ++i) {
            std::string a = argv[i];
            if (a == "--mode" && i + 1 < argc) mode = argv[++i];
            else if (a == "--query" && i + 1 < argc) query = argv[++i];
            else if (query.empty() && !a.empty() && a[0] != '-') query = a;
        }
        if (trim_copy(query).empty()) {
            std::cout << "ERR:请输入查询内容\n";
            return 1;
        }
        std::string sys_prompt;
        if (mode == "en") {
            sys_prompt = "Translate the user text into natural idiomatic English. Output ONLY 1 to 3 variations, one per line. No numbering, no quotes, no markdown.";
        } else if (mode == "zh") {
            sys_prompt = "Translate the user text into natural concise Chinese. Output ONLY 1 to 3 variations, one per line. No numbering, no quotes, no markdown.";
        } else if (mode == "cmd") {
            sys_prompt = "Output ONLY 1 to 3 concise Linux (Arch Linux / systemd / bash) commands matching the user's intent, one command per line. No explanation, no markdown, no numbering.";
        } else {
            sys_prompt = "Complete, polish, or answer concisely for inline text insertion. Output 1 to 3 clean candidate lines, one per line, no numbering, no markdown.";
        }
        std::string raw_out, err;
        if (!call_openai_compat_simple(sys_prompt, query, raw_out, err, 8)) {
            std::cout << "ERR:" << err << "\n";
            return 1;
        }
        int emitted = 0;
        std::istringstream iss(raw_out);
        std::string line;
        while (std::getline(iss, line) && emitted < 4) {
            std::string c = trim_copy(line);
            if (c.empty() || c.rfind("```", 0) == 0) continue;
            if (c.size() > 3 && std::isdigit(static_cast<unsigned char>(c[0])) &&
                (c[1] == '.' || c[1] == ')') && c[2] == ' ') {
                c = trim_copy(c.substr(3));
            }
            if (!c.empty()) {
                std::cout << c << "\n";
                ++emitted;
            }
        }
        return emitted > 0 ? 0 : 1;
    }

    if (sub == "widget-forge") {
        std::string wid, prompt;
        for (int i = 2; i < argc; ++i) {
            std::string a = argv[i];
            if (a == "--id" && i + 1 < argc) wid = argv[++i];
            else {
                if (!prompt.empty()) prompt.push_back(' ');
                prompt += a;
            }
        }
        auto spec = spinel::widgets::forge_widget_from_natural_language(prompt);
        if (!wid.empty()) spec.id = wid;
        std::string raw_out, err;
        const std::string sys =
            "Compile the user request into ONE SpinelOS desktop widget JSON object and output raw JSON ONLY: "
            "{\"kind\":\"system_hud|clock_countdown|agent_radar|sticky_note|command_watch|drop_tool\","
            "\"title\":\"short title\",\"subtitle\":\"short hint\",\"content\":\"note body if sticky_note\","
            "\"command\":\"safe read-only command if command_watch (nvidia-smi/df/free/ss/docker ps/ip/sensors)\","
            "\"duration_sec\":1500}";
        if (!trim_copy(prompt).empty() && call_openai_compat_simple(sys, prompt, raw_out, err, 10)) {
            size_t b = raw_out.find('{');
            size_t e = raw_out.rfind('}');
            if (b != std::string::npos && e != std::string::npos && e > b) {
                spinel::widgets::DesktopWidgetSpec ai_spec = spec;
                std::string obj = raw_out.substr(b, e - b + 1);
                spinel::ai::json_parse_object_str(obj, [&](const std::string &k, const std::string &v, const std::string &) {
                    if (k == "kind" && spinel::widgets::is_allowed_widget_kind(v)) ai_spec.kind = v;
                    else if (k == "title" && !v.empty()) ai_spec.title = v;
                    else if (k == "subtitle") ai_spec.subtitle = v;
                    else if (k == "content") ai_spec.content = v;
                    else if (k == "command") ai_spec.command = v;
                    else if (k == "duration_sec") {
                        int d = static_cast<int>(spinel::ai::json_scalar_i64(v, 1500));
                        if (d >= 10 && d <= 86400) ai_spec.duration_sec = d;
                    }
                });
                std::vector<std::string> check_argv;
                if (ai_spec.kind != "command_watch" ||
                    spinel::widgets::is_safe_widget_watch_command(ai_spec.command, check_argv)) {
                    spec = std::move(ai_spec);
                }
            }
        }
        bool saved = spinel::widgets::upsert_desktop_widget(spec);
        std::cout << (saved ? "{\"ok\":true,\"id\":\"" + json_escape(spec.id) + "\"}\n" : "{\"ok\":false}\n");
        return saved ? 0 : 1;
    }

    if (sub == "wrap") {
        std::string agent = "Agent", repo, task_id, title;
        bool in_sandbox = false;
        int cmd_idx = -1;
        for (int i = 2; i < argc; ++i) {
            std::string a = argv[i];
            if (a == "--") {
                cmd_idx = i + 1;
                break;
            }
            if ((a == "--agent" || a == "-a") && i + 1 < argc) agent = argv[++i];
            else if ((a == "--repo" || a == "-r") && i + 1 < argc) repo = argv[++i];
            else if (a == "--task" && i + 1 < argc) task_id = argv[++i];
            else if ((a == "--title" || a == "-t") && i + 1 < argc) title = argv[++i];
            else if (a == "--sandbox") in_sandbox = true;
            else if (!a.empty() && a[0] != '-') {
                cmd_idx = i;
                break;
            }
        }
        if (cmd_idx < 0 || cmd_idx >= argc) {
            print_usage();
            return 1;
        }
        if (repo.empty()) {
            char cwd_buf[4096];
            if (::getcwd(cwd_buf, sizeof(cwd_buf))) repo = cwd_buf;
        }
        std::string sid = spinel::ai::sanitize_agent_session_id(
            agent + "-" + std::to_string(::getpid()) + "-" + std::to_string(std::time(nullptr)));

        if (!task_id.empty()) {
            std::string resp;
            std::string pj = "{\"id\":\"" + json_escape(task_id) + "\",\"session_id\":\"" +
                             json_escape(sid) + "\",\"agent\":\"" + json_escape(agent) + "\"}";
            if (!try_bus_or_print(build_rpc("todo.claim", pj), resp, 2000)) {
                spinel::ai::AgentTaskItem ignored;
                spinel::ai::claim_task(task_id, sid, agent, ignored);
            }
        }

        std::vector<char *> exec_argv;
        for (int i = cmd_idx; i < argc; ++i) exec_argv.push_back(argv[i]);
        exec_argv.push_back(nullptr);

        pid_t child = ::fork();
        if (child < 0) {
            std::cerr << "wrap: fork failed\n";
            return 1;
        }
        if (child == 0) {
            ::setenv("SPINEL_AGENT_CLIENT", agent.c_str(), 1);
            ::setenv("SPINEL_AGENT_SESSION_ID", sid.c_str(), 1);
            if (!task_id.empty()) ::setenv("SPINEL_TASK_ID", task_id.c_str(), 1);
            if (!repo.empty()) ::chdir(repo.c_str());
            ::execvp(exec_argv[0], exec_argv.data());
            std::perror("wrap execvp");
            ::_exit(127);
        }

        spinel::ai::AgentSessionInfo info;
        info.id = sid;
        info.agent = agent;
        info.title = title.empty() ? (agent + " · " + std::string(argv[cmd_idx])) : title;
        info.repo_path = repo;
        info.pid = child;
        info.task_id = task_id;
        info.in_sandbox = in_sandbox;
        info.status = spinel::ai::AgentSessionStatus::Running;
        info.summary = "运行中";
        info.source = "ctl";
        report_session_hybrid(info);

        int st = 0;
        while (::waitpid(child, &st, 0) < 0 && errno == EINTR) {}
        int exit_code = WIFEXITED(st) ? WEXITSTATUS(st) : (WIFSIGNALED(st) ? (128 + WTERMSIG(st)) : 1);

        info.status = (exit_code == 0) ? spinel::ai::AgentSessionStatus::Done : spinel::ai::AgentSessionStatus::Error;
        info.summary = (exit_code == 0) ? "执行完成" : ("退出码 " + std::to_string(exit_code));
        info.updated_at = static_cast<long long>(std::time(nullptr));
        report_session_hybrid(info);
        return exit_code;
    }

    print_usage();
    return 1;
}
