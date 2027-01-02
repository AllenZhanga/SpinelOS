#include "ai/agent_tracker.hpp"
#include "ai/json_util.hpp"
#include "common.hpp"

#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>

namespace fs = std::filesystem;

namespace spinel::ai {

namespace {

std::mutex g_tracker_mu;
std::map<std::string, AgentSessionInfo> g_sessions;
std::map<std::string, long long> g_codex_seen_done_mtime;
AgentTransitionFn g_transition_cb;

std::string to_lower_ascii(std::string s) {
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool pid_is_alive(pid_t pid) {
    if (pid <= 1) return false;
    if (::kill(pid, 0) == 0) return true;
    return errno == EPERM;
}

std::string read_proc_cmdline(const fs::path &pid_dir) {
    std::string raw;
    if (!read_file_noexcept(pid_dir / "cmdline", raw, 64 * 1024) || raw.empty()) return "";
    for (char &ch : raw) {
        if (ch == '\0') ch = ' ';
    }
    return trim_copy(raw);
}

bool proc_has_sandbox_env(const fs::path &pid_dir) {
    std::string raw;
    if (!read_file_noexcept(pid_dir / "environ", raw, 256 * 1024)) return false;
    return raw.find("SPINEL_SANDBOX_SHELL=1") != std::string::npos ||
           raw.find("SPINEL_IN_SANDBOX=1") != std::string::npos;
}

bool parse_session_json(const std::string &raw, AgentSessionInfo &out) {
    AgentSessionInfo info;
    bool parsed = json_parse_object_str(raw, [&](const std::string &k, const std::string &v, const std::string &) {
        if (k == "id") info.id = sanitize_agent_session_id(v);
        else if (k == "agent") info.agent = v;
        else if (k == "title") info.title = v;
        else if (k == "repo" || k == "repo_path") info.repo_path = v;
        else if (k == "pid") info.pid = static_cast<pid_t>(json_scalar_i64(v, 0));
        else if (k == "status") info.status = parse_agent_status(v);
        else if (k == "summary") info.summary = v;
        else if (k == "win_id") info.win_id = static_cast<uint64_t>(std::max(0LL, json_scalar_i64(v, 0)));
        else if (k == "workspace_idx") info.workspace_idx = static_cast<int>(json_scalar_i64(v, -1));
        else if (k == "in_sandbox") info.in_sandbox = json_scalar_bool(v, false);
        else if (k == "task_id") info.task_id = v;
        else if (k == "approval_id") info.approval_id = v;
        else if (k == "source") info.source = v;
        else if (k == "updated_at") info.updated_at = json_scalar_i64(v, 0);
    });
    if (!parsed || (info.id.empty() && info.agent.empty())) return false;
    if (info.id.empty()) {
        info.id = sanitize_agent_session_id(info.agent + "-" + std::to_string(info.pid));
    }
    out = std::move(info);
    return true;
}

std::vector<AgentSessionInfo> scan_proc_agents_unlocked(long long now_sec,
                                                      pid_t *codex_desktop_pid_out = nullptr,
                                                      bool *any_codex_proc_out = nullptr) {
    if (codex_desktop_pid_out) *codex_desktop_pid_out = 0;
    if (any_codex_proc_out) *any_codex_proc_out = false;
    std::vector<AgentSessionInfo> discovered;
    std::error_code ec;
    if (!fs::is_directory("/proc", ec)) return discovered;

    const uid_t my_uid = ::getuid();
    struct RawProcMatch {
        pid_t pid = 0;
        pid_t ppid = 0;
        std::string agent;
        std::string cwd;
        bool in_sandbox = false;
    };
    std::vector<RawProcMatch> candidates;
    std::map<pid_t, size_t> pid_to_idx;

    auto read_proc_ppid = [](const fs::path &pid_dir) -> pid_t {
        std::string line;
        if (!read_file_noexcept(pid_dir / "stat", line, 4096) || line.empty()) return 0;
        auto rparen = line.rfind(')');
        if (rparen == std::string::npos || rparen + 2 >= line.size()) return 0;
        std::istringstream iss(line.substr(rparen + 2));
        char state_ch = '?';
        pid_t ppid = 0;
        if (iss >> state_ch >> ppid) return ppid;
        return 0;
    };

    auto is_electron_gui_binary = [](const fs::path &pid_dir, const std::string &cmdline) -> bool {
        if (cmdline.find("--ozone-platform") != std::string::npos ||
            cmdline.find("--app-path=") != std::string::npos) {
            return true;
        }
        std::error_code exe_ec;
        fs::path exe = fs::read_symlink(pid_dir / "exe", exe_ec);
        if (!exe_ec && !exe.empty()) {
            fs::path app_asar = exe.parent_path() / "resources" / "app.asar";
            if (fs::exists(app_asar, exe_ec)) return true;
            fs::path sibling_asar = exe.parent_path() / "app.asar";
            if (fs::exists(sibling_asar, exe_ec)) return true;
        }
        return false;
    };

    for (const auto &entry : fs::directory_iterator("/proc", fs::directory_options::skip_permission_denied, ec)) {
        std::string pname = entry.path().filename().string();
        if (pname.empty() || !std::all_of(pname.begin(), pname.end(), [](unsigned char c) { return std::isdigit(c); })) {
            continue;
        }
        pid_t pid = static_cast<pid_t>(std::strtol(pname.c_str(), nullptr, 10));
        if (pid <= 1 || pid == ::getpid()) continue;

        // Only inspect processes belonging to current user when statable.
        struct stat st{};
        if (::stat(entry.path().c_str(), &st) != 0 || st.st_uid != my_uid) continue;

        std::string cmdline = read_proc_cmdline(entry.path());
        std::string low_cmd = to_lower_ascii(cmdline);
        if (low_cmd.find("app-server") != std::string::npos &&
            low_cmd.find("codex") != std::string::npos) {
            if (codex_desktop_pid_out && *codex_desktop_pid_out == 0) *codex_desktop_pid_out = pid;
            if (any_codex_proc_out) *any_codex_proc_out = true;
        } else if (low_cmd.find("/chatgpt/chatgpt") != std::string::npos &&
                   low_cmd.find("--type=") == std::string::npos) {
            if (codex_desktop_pid_out && *codex_desktop_pid_out == 0) *codex_desktop_pid_out = pid;
            if (any_codex_proc_out) *any_codex_proc_out = true;
        } else if (low_cmd.find("/chatgpt/resources/codex") != std::string::npos) {
            if (any_codex_proc_out) *any_codex_proc_out = true;
        }

        std::string agent_name;
        if (!match_known_agent_cmdline(cmdline, agent_name)) continue;

        if (agent_name == "Codex" && any_codex_proc_out) *any_codex_proc_out = true;

        // An open Electron GUI IDE window (without any CLI/reported agent task) is not an active AI session.
        if (is_electron_gui_binary(entry.path(), cmdline)) continue;

        std::error_code cwd_ec;
        std::string cwd = fs::read_symlink(entry.path() / "cwd", cwd_ec).string();
        if (cwd_ec || cwd.rfind("/proc/", 0) == 0) cwd.clear();

        pid_to_idx[pid] = candidates.size();
        candidates.push_back({pid, read_proc_ppid(entry.path()), agent_name, std::move(cwd), proc_has_sandbox_env(entry.path())});
    }

    // Collapse child workers whose ancestor is also a matched CLI agent process.
    for (const auto &c : candidates) {
        bool has_matched_ancestor = false;
        pid_t cur = c.ppid;
        for (int depth = 0; depth < 6 && cur > 1; ++depth) {
            auto it = pid_to_idx.find(cur);
            if (it != pid_to_idx.end()) {
                has_matched_ancestor = true;
                break;
            }
            cur = read_proc_ppid(fs::path("/proc") / std::to_string(cur));
        }
        if (has_matched_ancestor) continue;

        AgentSessionInfo info;
        info.id = "proc-" + std::to_string(c.pid);
        info.agent = c.agent;
        info.title = !c.cwd.empty() ? (c.agent + " · " + fs::path(c.cwd).filename().string()) : c.agent;
        info.repo_path = c.cwd;
        info.pid = c.pid;
        info.status = AgentSessionStatus::Running;
        info.in_sandbox = c.in_sandbox;
        info.source = "proc";
        info.updated_at = now_sec;
        discovered.push_back(std::move(info));
    }
    return discovered;
}

int status_priority(AgentSessionStatus s) {
    switch (s) {
        case AgentSessionStatus::WaitingUser: return 0;
        case AgentSessionStatus::Running: return 1;
        case AgentSessionStatus::Error: return 2;
        case AgentSessionStatus::Done: return 3;
    }
    return 4;
}

std::string antigravity_daemon_dir() {
    if (const char *ov = std::getenv("SPINEL_ANTIGRAVITY_DAEMON_DIR"); ov && *ov) {
        return ov;
    }
    return (fs::path(home_dir()) / ".gemini/antigravity/daemon").string();
}

bool http_post_loopback_json(int port,
                             const std::string &path,
                             const std::string &csrf_token,
                             const std::string &req_body,
                             std::string &body_out) {
    body_out.clear();
    if (port <= 0 || port > 65535) return false;

    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    int crc = ::connect(fd, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr));
    if (crc < 0) {
        if (errno != EINPROGRESS) {
            ::close(fd);
            return false;
        }
        pollfd pfd{fd, POLLOUT, 0};
        if (::poll(&pfd, 1, 150) <= 0 || !(pfd.revents & POLLOUT)) {
            ::close(fd);
            return false;
        }
        int so_err = 0;
        socklen_t len = sizeof(so_err);
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len) != 0 || so_err != 0) {
            ::close(fd);
            return false;
        }
    }

    std::ostringstream req;
    req << "POST " << path << " HTTP/1.1\r\n"
        << "Host: 127.0.0.1:" << port << "\r\n"
        << "Content-Type: application/json\r\n"
        << "Connect-Protocol-Version: 1\r\n"
        << "x-antigravity-csrf-token: " << csrf_token << "\r\n"
        << "Content-Length: " << req_body.size() << "\r\n"
        << "Connection: close\r\n\r\n"
        << req_body;
    const std::string wire = req.str();
    size_t sent = 0;
    while (sent < wire.size()) {
        ssize_t n = ::send(fd, wire.data() + sent, wire.size() - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += static_cast<size_t>(n);
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            pollfd pfd{fd, POLLOUT, 0};
            if (::poll(&pfd, 1, 150) <= 0) {
                ::close(fd);
                return false;
            }
        } else {
            ::close(fd);
            return false;
        }
    }

    std::string raw;
    char buf[4096];
    size_t header_end = std::string::npos;
    long long content_len = -1;
    bool chunked = false;
    while (raw.size() < 512 * 1024) {
        pollfd pfd{fd, POLLIN, 0};
        int pr = ::poll(&pfd, 1, 200);
        if (pr <= 0) break;
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n == 0) break;
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
            break;
        }
        raw.append(buf, static_cast<size_t>(n));
        if (header_end == std::string::npos) {
            header_end = raw.find("\r\n\r\n");
            if (header_end != std::string::npos) {
                std::string hdrs = to_lower_ascii(raw.substr(0, header_end));
                if (hdrs.find("transfer-encoding: chunked") != std::string::npos) {
                    chunked = true;
                } else {
                    auto cl_pos = hdrs.find("content-length:");
                    if (cl_pos != std::string::npos) {
                        content_len = std::strtoll(hdrs.c_str() + cl_pos + 15, nullptr, 10);
                    }
                }
            }
        }
        if (header_end != std::string::npos && !chunked && content_len >= 0 &&
            raw.size() >= header_end + 4 + static_cast<size_t>(content_len)) {
            break;
        }
        if (chunked && raw.find("\r\n0\r\n\r\n", header_end + 4) != std::string::npos) {
            break;
        }
    }
    ::close(fd);

    if (header_end == std::string::npos) return false;
    std::string status_line = raw.substr(0, raw.find("\r\n"));
    if (status_line.find(" 200 ") == std::string::npos) return false;

    std::string body = raw.substr(header_end + 4);
    body_out = chunked ? decode_chunked_http_body(body) : body;
    return !body_out.empty();
}

std::vector<AgentSessionInfo> scan_antigravity_hub_sessions(long long now_sec, bool &queried_ok) {
    queried_ok = false;
    std::vector<AgentSessionInfo> active;
    std::error_code ec;
    fs::path ddir = antigravity_daemon_dir();
    if (!fs::is_directory(ddir, ec)) return active;

    bool any_live_hub = false;
    bool all_live_succeeded = true;

    for (const auto &de : fs::directory_iterator(ddir, fs::directory_options::skip_permission_denied, ec)) {
        if (!de.is_regular_file(ec)) continue;
        std::string fname = de.path().filename().string();
        if (fname.rfind("hub_", 0) != 0 || de.path().extension() != ".json") continue;

        std::string raw;
        if (!read_file_noexcept(de.path(), raw, 256 * 1024)) continue;

        pid_t hub_pid = 0;
        int http_port = 0;
        std::string csrf_token;
        json_parse_object_str(raw, [&](const std::string &k, const std::string &v, const std::string &) {
            if (k == "pid") hub_pid = static_cast<pid_t>(json_scalar_i64(v, 0));
            else if (k == "httpPort") http_port = static_cast<int>(json_scalar_i64(v, 0));
            else if (k == "csrfToken") csrf_token = v;
        });
        if (hub_pid <= 1 || !pid_is_alive(hub_pid) || http_port <= 0 || csrf_token.empty()) continue;

        any_live_hub = true;
        std::string resp;
        if (!http_post_loopback_json(http_port,
                                     "/product.v1.ConversationService/ListConversations",
                                     csrf_token,
                                     R"({"pageSize":20,"includeArchived":false})",
                                     resp)) {
            all_live_succeeded = false;
            continue;
        }

        std::string convs_raw;
        json_parse_object_str(resp, [&](const std::string &k, const std::string &, const std::string &r) {
            if (k == "conversations" && !r.empty() && r.front() == '[') convs_raw = r;
        });
        if (convs_raw.empty()) continue;

        json_parse_array_str(convs_raw, [&](const std::string &item_raw) {
            std::string cid;
            std::string title;
            std::string summary;
            std::string run_state;
            json_parse_object_str(item_raw, [&](const std::string &k, const std::string &v, const std::string &obj_raw) {
                if (k == "id") {
                    cid = v;
                } else if (k == "annotations" && !obj_raw.empty() && obj_raw.front() == '{') {
                    json_parse_object_str(obj_raw, [&](const std::string &ak, const std::string &av, const std::string &) {
                        if (ak == "title") title = trim_copy(av);
                    });
                } else if (k == "state" && !obj_raw.empty() && obj_raw.front() == '{') {
                    json_parse_object_str(obj_raw, [&](const std::string &sk, const std::string &sv, const std::string &) {
                        if (sk == "runState") run_state = trim_copy(sv);
                        else if (sk == "summary") summary = trim_copy(sv);
                    });
                }
            });
            if (cid.empty()) return;
            if (run_state != "RUN_STATE_RUNNING" && run_state != "RUN_STATE_CANCELLING") return;

            AgentSessionInfo info;
            info.id = sanitize_agent_session_id("agy-" + cid);
            info.agent = "Antigravity";
            info.title = !title.empty() ? title : (summary.size() > 1 ? summary : "对话中");
            info.summary = (summary.size() > 1 && summary != info.title)
                               ? summary
                               : (run_state == "RUN_STATE_CANCELLING" ? "正在中止回合..." : "AI 回合执行中");
            info.pid = hub_pid;
            info.status = AgentSessionStatus::Running;
            info.source = "antigravity_hub";
            info.updated_at = now_sec;
            active.push_back(std::move(info));
        });
    }

    queried_ok = any_live_hub && all_live_succeeded;
    return active;
}

std::string codex_sessions_dir(bool &has_env_override) {
    if (const char *ov = std::getenv("SPINEL_CODEX_SESSIONS_DIR"); ov && *ov) {
        has_env_override = true;
        return ov;
    }
    has_env_override = false;
    return (fs::path(home_dir()) / ".codex/sessions").string();
}

std::string sanitize_single_line_utf8(const std::string &raw, size_t max_bytes) {
    std::string collapsed;
    collapsed.reserve(std::min(raw.size(), max_bytes + 16));
    bool prev_space = true;
    for (char ch : raw) {
        if (ch == '\r' || ch == '\n' || ch == '\t' || ch == ' ') {
            if (!prev_space) {
                collapsed.push_back(' ');
                prev_space = true;
            }
        } else {
            collapsed.push_back(ch);
            prev_space = false;
        }
        if (collapsed.size() >= max_bytes + 8) break;
    }
    while (!collapsed.empty() && collapsed.back() == ' ') collapsed.pop_back();
    if (collapsed.size() <= max_bytes) return collapsed;

    size_t cut = max_bytes > 3 ? max_bytes - 3 : max_bytes;
    while (cut > 0 && (static_cast<unsigned char>(collapsed[cut]) & 0xC0) == 0x80) {
        --cut;
    }
    collapsed.resize(cut);
    while (!collapsed.empty() && collapsed.back() == ' ') collapsed.pop_back();
    if (!collapsed.empty()) collapsed += "...";
    return collapsed;
}

bool is_codex_prompt_wrapper(const std::string &text) {
    std::string trimmed = trim_copy(text);
    if (trimmed.empty()) return true;
    if (trimmed.front() == '<') return true;
    std::string low_prefix = to_lower_ascii(trimmed.substr(0, 32));
    if (low_prefix.rfind("# agents.md", 0) == 0) return true;
    return false;
}

struct CodexRolloutEntry {
    AgentSessionInfo session;
    long long file_mtime = 0;
};

void process_codex_rollout_line(const std::string &line,
                                std::string &meta_id,
                                std::string &cwd,
                                std::string &originator,
                                std::string &prompt_title,
                                bool &saw_lifecycle,
                                AgentSessionStatus &lifecycle_status,
                                std::string &running_summary,
                                std::string &done_summary) {
    if (line.empty()) return;
    std::string top_type;
    std::string payload_raw;
    if (!json_parse_object_str(line, [&](const std::string &k, const std::string &v, const std::string &r) {
            if (k == "type") top_type = v;
            else if (k == "payload" && !r.empty() && r.front() == '{') payload_raw = r;
        })) {
        return;
    }
    if (payload_raw.empty()) return;

    if (top_type == "session_meta") {
        json_parse_object_str(payload_raw, [&](const std::string &k, const std::string &v, const std::string &) {
            if (k == "id" && meta_id.empty()) meta_id = trim_copy(v);
            else if (k == "cwd" && cwd.empty()) cwd = trim_copy(v);
            else if (k == "originator" && originator.empty()) originator = trim_copy(v);
        });
        return;
    }

    if (top_type == "response_item") {
        std::string ptype;
        std::string role;
        std::string content_raw;
        json_parse_object_str(payload_raw, [&](const std::string &k, const std::string &v, const std::string &r) {
            if (k == "type") ptype = v;
            else if (k == "role") role = v;
            else if (k == "content" && !r.empty() && r.front() == '[') content_raw = r;
        });
        if (ptype == "message" && role == "user" && !content_raw.empty() && prompt_title.empty()) {
            json_parse_array_str(content_raw, [&](const std::string &elem_raw) {
                if (!prompt_title.empty()) return;
                std::string text;
                json_parse_object_str(elem_raw, [&](const std::string &ck, const std::string &cv, const std::string &) {
                    if (ck == "text") text = cv;
                });
                if (!is_codex_prompt_wrapper(text)) {
                    prompt_title = sanitize_single_line_utf8(text, 48);
                }
            });
        }
        return;
    }

    if (top_type == "event_msg") {
        std::string ev_type;
        std::string msg;
        std::string last_msg;
        json_parse_object_str(payload_raw, [&](const std::string &k, const std::string &v, const std::string &) {
            if (k == "type") ev_type = v;
            else if (k == "message") msg = v;
            else if (k == "last_agent_message") last_msg = v;
        });
        if (ev_type == "user_message" && !is_codex_prompt_wrapper(msg) && prompt_title.empty()) {
            prompt_title = sanitize_single_line_utf8(msg, 48);
        } else if (ev_type == "task_started") {
            saw_lifecycle = true;
            lifecycle_status = AgentSessionStatus::Running;
            running_summary = "AI 回合执行中";
            done_summary.clear();
        } else if (ev_type == "agent_message" && !trim_copy(msg).empty()) {
            if (saw_lifecycle && lifecycle_status == AgentSessionStatus::Running) {
                running_summary = sanitize_single_line_utf8(msg, 72);
            }
        } else if (ev_type == "exec_approval_request" ||
                   ev_type == "apply_patch_approval_request" ||
                   ev_type == "request_user_input") {
            saw_lifecycle = true;
            lifecycle_status = AgentSessionStatus::WaitingUser;
            running_summary = (ev_type == "request_user_input") ? "等待用户输入" : "等待用户确认操作";
        } else if (ev_type == "task_complete") {
            saw_lifecycle = true;
            lifecycle_status = AgentSessionStatus::Done;
            done_summary = !trim_copy(last_msg).empty() ? sanitize_single_line_utf8(last_msg, 72) : "回合已完成";
        } else if (ev_type == "turn_aborted") {
            saw_lifecycle = true;
            lifecycle_status = AgentSessionStatus::Done;
            done_summary = "回合已中止";
        }
    }
}

std::vector<CodexRolloutEntry> scan_codex_rollout_sessions(long long now_sec,
                                                           long long finished_ttl_sec,
                                                           pid_t codex_desktop_pid,
                                                           bool has_live_codex_proc,
                                                           bool &out_dir_exists) {
    std::vector<CodexRolloutEntry> entries;
    bool has_env_override = false;
    fs::path sdir = codex_sessions_dir(has_env_override);
    std::error_code ec;
    out_dir_exists = fs::is_directory(sdir, ec);
    if (!out_dir_exists) return entries;

    if (!has_env_override && !has_live_codex_proc) {
        return entries;
    }

    const long long max_age_sec = std::max<long long>(finished_ttl_sec > 0 ? finished_ttl_sec : 300, 900);
    std::vector<std::pair<fs::path, long long>> rollout_files;
    for (const auto &de : fs::recursive_directory_iterator(sdir, fs::directory_options::skip_permission_denied, ec)) {
        if (!de.is_regular_file(ec)) continue;
        std::string fname = de.path().filename().string();
        if (fname.rfind("rollout-", 0) != 0 || de.path().extension() != ".jsonl") continue;
        struct stat st{};
        if (::stat(de.path().c_str(), &st) != 0) continue;
        long long mtime = static_cast<long long>(st.st_mtime);
        if (now_sec - mtime > max_age_sec) continue;
        rollout_files.emplace_back(de.path(), mtime);
    }

    for (const auto &[rpath, mtime] : rollout_files) {
        std::ifstream ifs(rpath, std::ios::binary | std::ios::ate);
        if (!ifs.is_open()) continue;
        std::streamoff fsize = ifs.tellg();
        if (fsize <= 0) continue;

        std::string meta_id;
        std::string cwd;
        std::string originator;
        std::string prompt_title;
        bool saw_lifecycle = false;
        AgentSessionStatus lifecycle_status = AgentSessionStatus::Done;
        std::string running_summary;
        std::string done_summary;

        // Read head up to 32 KB for session_meta and initial user prompt.
        ifs.seekg(0, std::ios::beg);
        constexpr std::streamoff kHeadCap = 32 * 1024;
        std::streamoff head_len = std::min(fsize, kHeadCap);
        std::string head_buf(static_cast<size_t>(head_len), '\0');
        ifs.read(head_buf.data(), head_len);
        std::istringstream head_ss(head_buf);
        std::string line;
        int head_lines = 0;
        while (std::getline(head_ss, line)) {
            // Skip trailing truncated line only if file was larger than head_len and we hit EOF without newline.
            if (fsize > kHeadCap && head_ss.eof() && !head_buf.empty() && head_buf.back() != '\n') break;
            process_codex_rollout_line(line, meta_id, cwd, originator, prompt_title,
                                       saw_lifecycle, lifecycle_status, running_summary, done_summary);
            if (++head_lines >= 80 && !meta_id.empty() && !prompt_title.empty() && fsize > 512 * 1024) break;
        }

        // For larger files, scan up to the last 512 KB for accurate current turn lifecycle state.
        if (fsize > head_len) {
            constexpr std::streamoff kTailCap = 512 * 1024;
            std::streamoff tail_start = std::max<std::streamoff>(head_len, fsize - kTailCap);
            bool skip_first_partial = (tail_start > head_len);
            if (fsize <= kTailCap) {
                tail_start = 0;
                skip_first_partial = false;
                saw_lifecycle = false;
                running_summary.clear();
                done_summary.clear();
            }
            ifs.clear();
            ifs.seekg(tail_start, std::ios::beg);
            std::string tail_buf(static_cast<size_t>(fsize - tail_start), '\0');
            ifs.read(tail_buf.data(), fsize - tail_start);
            std::istringstream tail_ss(tail_buf);
            if (skip_first_partial) {
                std::getline(tail_ss, line);
            }
            while (std::getline(tail_ss, line)) {
                process_codex_rollout_line(line, meta_id, cwd, originator, prompt_title,
                                           saw_lifecycle, lifecycle_status, running_summary, done_summary);
            }
        }

        if (meta_id.empty() || !saw_lifecycle) continue;

        CodexRolloutEntry entry;
        entry.file_mtime = mtime;
        entry.session.id = sanitize_agent_session_id("codex-" + meta_id);
        entry.session.agent = "Codex";
        entry.session.repo_path = cwd;
        if (!prompt_title.empty()) {
            entry.session.title = prompt_title;
        } else if (!cwd.empty()) {
            entry.session.title = fs::path(cwd).filename().string();
        } else {
            entry.session.title = "Codex 对话";
        }
        entry.session.pid = codex_desktop_pid;
        entry.session.status = lifecycle_status;
        entry.session.summary = (lifecycle_status == AgentSessionStatus::Done) ? done_summary : running_summary;
        entry.session.source = "codex_rollout";
        entry.session.updated_at = std::max(now_sec, mtime);
        entries.push_back(std::move(entry));
    }
    return entries;
}

}  // namespace

std::string decode_chunked_http_body(const std::string &raw) {
    std::string out;
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t eol = raw.find("\r\n", pos);
        if (eol == std::string::npos) break;
        std::string hex_len = trim_copy(raw.substr(pos, eol - pos));
        auto semi = hex_len.find(';');
        if (semi != std::string::npos) hex_len = hex_len.substr(0, semi);
        if (hex_len.empty()) break;
        char *endp = nullptr;
        unsigned long long parsed_sz = std::strtoull(hex_len.c_str(), &endp, 16);
        if (endp == hex_len.c_str()) break;
        pos = eol + 2;
        if (parsed_sz == 0) break;
        constexpr unsigned long long kMaxChunkedBodyBytes = 1024ULL * 1024ULL;
        if (parsed_sz > kMaxChunkedBodyBytes || out.size() >= kMaxChunkedBodyBytes) break;
        if (parsed_sz > raw.size() - pos) {
            size_t remain = std::min<size_t>(raw.size() - pos,
                                             static_cast<size_t>(kMaxChunkedBodyBytes - out.size()));
            out.append(raw, pos, remain);
            break;
        }
        size_t chunk_sz = static_cast<size_t>(parsed_sz);
        if (chunk_sz > kMaxChunkedBodyBytes - out.size()) {
            out.append(raw, pos, static_cast<size_t>(kMaxChunkedBodyBytes - out.size()));
            break;
        }
        out.append(raw, pos, chunk_sz);
        pos += chunk_sz;
        if (pos + 2 <= raw.size() && raw[pos] == '\r' && raw[pos + 1] == '\n') pos += 2;
    }
    return out;
}

const char *agent_status_str(AgentSessionStatus s) {
    switch (s) {
        case AgentSessionStatus::Running: return "running";
        case AgentSessionStatus::WaitingUser: return "waiting_user";
        case AgentSessionStatus::Done: return "done";
        case AgentSessionStatus::Error: return "error";
    }
    return "running";
}

AgentSessionStatus parse_agent_status(const std::string &s) {
    std::string l = to_lower_ascii(trim_copy(s));
    if (l == "waiting_user" || l == "waiting" || l == "approval" || l == "needs_input") {
        return AgentSessionStatus::WaitingUser;
    }
    if (l == "done" || l == "completed" || l == "finished" || l == "success") {
        return AgentSessionStatus::Done;
    }
    if (l == "error" || l == "failed" || l == "fail") {
        return AgentSessionStatus::Error;
    }
    return AgentSessionStatus::Running;
}

std::string sanitize_agent_session_id(const std::string &raw) {
    std::string out;
    out.reserve(std::min<size_t>(raw.size(), 80));
    for (char c : raw) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (std::isalnum(uc) || c == '-' || c == '_' || c == '.' || c == ':') {
            out += c;
        } else if (c == ' ' || c == '/') {
            out += '-';
        }
        if (out.size() >= 80) break;
    }
    while (!out.empty() && out.front() == '.') out.erase(out.begin());
    if (out.find("..") != std::string::npos) {
        std::replace(out.begin(), out.end(), '.', '_');
    }
    return out;
}

std::string agent_sessions_runtime_dir() {
    if (const char *ov = std::getenv("SPINEL_AGENT_RUNTIME_DIR"); ov && *ov) {
        return ov;
    }
    const char *xdg = std::getenv("XDG_RUNTIME_DIR");
    if (xdg && *xdg) {
        return (fs::path(xdg) / "spinelos/agents").string();
    }
    std::error_code ec;
    fs::path run_user = fs::path("/run/user") / std::to_string(::getuid());
    if (fs::is_directory(run_user, ec)) {
        return (run_user / "spinelos/agents").string();
    }
    return "/tmp/spinelos-" + std::to_string(::getuid()) + "/agents";
}

bool match_known_agent_cmdline(const std::string &cmdline, std::string &agent_out) {
    agent_out.clear();
    std::string low = to_lower_ascii(trim_copy(cmdline));
    if (low.empty()) return false;

    // Exclude our own helpers or shell inspection commands.
    if (low.find("spinel-agent-ctl") != std::string::npos ||
        low.find("spinel-os-mcp") != std::string::npos ||
        low.find("spinel-tests") != std::string::npos) {
        return false;
    }

    // Exclude Chromium/Electron multi-process helpers & background sidecar hosts.
    if (low.find("--type=renderer") != std::string::npos ||
        low.find("--type=zygote") != std::string::npos ||
        low.find("--type=gpu-process") != std::string::npos ||
        low.find("--type=utility") != std::string::npos ||
        low.find("--type=crashpad-handler") != std::string::npos ||
        low.find("--utility-sub-type=") != std::string::npos ||
        low.find("--renderer-client-id=") != std::string::npos ||
        low.find("--gpu-preferences=") != std::string::npos ||
        low.find("sidecar_sdk") != std::string::npos) {
        return false;
    }

    // Exclude ChatGPT / Codex Desktop background daemons & bundled hosts.
    if (low.find("codex-code-mode-host") != std::string::npos ||
        low.find("host-daemon.mjs") != std::string::npos ||
        low.find("/artifact-sessions/") != std::string::npos ||
        low.find("/.config/codex/") != std::string::npos ||
        low.find("/chatgpt/resources/codex") != std::string::npos) {
        return false;
    }

    std::istringstream iss(low);
    std::vector<std::string> tokens;
    std::string tok;
    while (iss >> tok && tokens.size() < 32) {
        tokens.push_back(tok);
    }
    if (tokens.empty()) return false;

    std::string arg0 = fs::path(tokens[0]).filename().string();
    if (arg0 == "grep" || arg0 == "rg" || arg0 == "pgrep" || arg0 == "ps" || arg0 == "pkill") {
        return false;
    }

    struct AgentRule {
        const char *needle;
        const char *canonical;
    };
    static constexpr AgentRule kRules[] = {
        {"deepseekharness", "DeepSeekHarness"},
        {"deepseek-harness", "DeepSeekHarness"},
        {"antigravity", "Antigravity"},
        {"codex", "Codex"},
        {"claude", "Claude"},
        {"opencode", "OpenCode"},
        {"aider", "Aider"},
        {"gemini", "GeminiCLI"},
    };

    const bool is_runtime_wrapper =
        (arg0 == "node" || arg0 == "nodejs" || arg0 == "python" ||
         arg0 == "python3" || arg0 == "uv" || arg0 == "npx" || arg0 == "bun");

    // Inspect binary basename first; for script runtimes inspect only the first non-flag entrypoint token.
    for (size_t i = 0; i < tokens.size(); ++i) {
        if (i > 0 && !tokens[i].empty() && tokens[i][0] == '-') continue;
        std::string hay = (i == 0) ? arg0 : tokens[i];
        for (const auto &rule : kRules) {
            if (hay == rule.needle || hay.find(rule.needle) != std::string::npos) {
                if (std::string(rule.canonical) == "Codex") {
                    for (size_t j = i + 1; j < tokens.size(); ++j) {
                        const std::string &sub = tokens[j];
                        if (sub == "app-server" || sub == "exec-server" || sub == "mcp-server" ||
                            sub == "cua_repl" || sub == "node_repl") {
                            return false;
                        }
                    }
                }
                agent_out = rule.canonical;
                return true;
            }
        }
        if (i == 0 && !is_runtime_wrapper) {
            break;
        }
        if (i > 0) {
            break;
        }
    }
    return false;
}

AgentTransitionEvent upsert_agent_session(const AgentSessionInfo &info, bool persist_file) {
    AgentSessionInfo clean = info;
    if (clean.id.empty()) {
        std::string seed = (clean.agent.empty() ? "agent" : clean.agent) + "-" +
                           std::to_string(clean.pid > 0 ? clean.pid : ::getpid());
        clean.id = sanitize_agent_session_id(seed);
    } else {
        clean.id = sanitize_agent_session_id(clean.id);
    }
    if (clean.agent.empty()) clean.agent = "Agent";
    if (clean.updated_at <= 0) clean.updated_at = static_cast<long long>(std::time(nullptr));

    AgentTransitionEvent ev;
    AgentTransitionFn cb_copy;
    {
        std::lock_guard<std::mutex> lock(g_tracker_mu);
        auto it = g_sessions.find(clean.id);
        if (it != g_sessions.end()) {
            ev.has_prev = true;
            ev.prev_status = it->second.status;
            if (clean.pid <= 0) clean.pid = it->second.pid;
            if (clean.repo_path.empty()) clean.repo_path = it->second.repo_path;
            if (clean.title.empty()) clean.title = it->second.title;
            if (clean.win_id == 0) clean.win_id = it->second.win_id;
            if (clean.task_id.empty()) clean.task_id = it->second.task_id;
            if (!clean.in_sandbox) clean.in_sandbox = it->second.in_sandbox;
        }
        g_sessions[clean.id] = clean;
        ev.session_id = clean.id;
        ev.new_status = clean.status;
        ev.session = clean;
        cb_copy = g_transition_cb;
    }

    if (persist_file) {
        std::error_code ec;
        fs::path dir = agent_sessions_runtime_dir();
        fs::create_directories(dir, ec);
        write_text_file((dir / (clean.id + ".json")).string(), serialize_agent_session_json(clean));
    }

    if (cb_copy && (!ev.has_prev || ev.prev_status != ev.new_status)) {
        cb_copy(ev);
    }
    return ev;
}

bool clear_agent_session(const std::string &session_id) {
    std::string clean_id = sanitize_agent_session_id(session_id);
    std::error_code ec;
    fs::path dir = agent_sessions_runtime_dir();

    std::lock_guard<std::mutex> lock(g_tracker_mu);
    if (clean_id.empty()) {
        std::vector<std::string> to_remove;
        for (const auto &kv : g_sessions) {
            if (kv.second.status == AgentSessionStatus::Done ||
                kv.second.status == AgentSessionStatus::Error) {
                to_remove.push_back(kv.first);
            }
        }
        for (const auto &id : to_remove) {
            g_sessions.erase(id);
            fs::remove(dir / (id + ".json"), ec);
        }
        return true;
    }

    bool removed = g_sessions.erase(clean_id) > 0;
    bool file_removed = fs::remove(dir / (clean_id + ".json"), ec);
    return removed || file_removed;
}

void set_agent_transition_callback(AgentTransitionFn cb) {
    std::lock_guard<std::mutex> lock(g_tracker_mu);
    g_transition_cb = std::move(cb);
}

void bind_sessions_to_windows(std::vector<AgentSessionInfo> &sessions,
                              const std::vector<WindowBindingRef> &windows) {
    if (windows.empty()) return;
    for (auto &s : sessions) {
        if (s.win_id != 0) {
            bool still_open = std::any_of(windows.begin(), windows.end(), [&](const WindowBindingRef &w) {
                return w.id == s.win_id;
            });
            if (still_open) continue;
            s.win_id = 0;
        }
        std::string repo_leaf = s.repo_path.empty() ? "" : to_lower_ascii(fs::path(s.repo_path).filename().string());
        std::string low_agent = to_lower_ascii(s.agent);
        int best_score = 0;
        uint64_t best_id = 0;
        for (const auto &w : windows) {
            std::string w_app = to_lower_ascii(w.app_id);
            std::string hay = to_lower_ascii(w.app_id + " " + w.title);
            int score = 0;
            if (low_agent == "codex") {
                if (hay.find("codex") != std::string::npos) score += 4;
                else if (w_app == "chatgpt") score += 5;
            } else if (!low_agent.empty() && hay.find(low_agent) != std::string::npos) {
                score += 4;
            }
            if (!repo_leaf.empty() && repo_leaf.size() >= 2 && hay.find(repo_leaf) != std::string::npos) score += 3;
            if (score > 0 && w.activated) score += 1;
            if (score > best_score) {
                best_score = score;
                best_id = w.id;
            }
        }
        if (best_id != 0) {
            s.win_id = best_id;
        }
    }
}

std::vector<AgentSessionInfo> reconcile_agent_sessions(long long now_sec,
                                                     long long finished_ttl_sec,
                                                     bool include_proc_scan,
                                                     const std::vector<WindowBindingRef> &windows) {
    if (now_sec <= 0) now_sec = static_cast<long long>(std::time(nullptr));

    std::vector<AgentTransitionEvent> transitions;
    std::vector<AgentSessionInfo> result;
    AgentTransitionFn cb_copy;

    bool hub_queried_ok = false;
    std::vector<AgentSessionInfo> hub_running;
    std::vector<AgentSessionInfo> procs;
    std::vector<CodexRolloutEntry> codex_rollouts;
    bool codex_dir_exists = false;
    bool has_live_codex_proc = false;
    if (include_proc_scan) {
        hub_running = scan_antigravity_hub_sessions(now_sec, hub_queried_ok);
        pid_t codex_desktop_pid = 0;
        procs = scan_proc_agents_unlocked(now_sec, &codex_desktop_pid, &has_live_codex_proc);
        codex_rollouts = scan_codex_rollout_sessions(
            now_sec, finished_ttl_sec, codex_desktop_pid, has_live_codex_proc, codex_dir_exists);
    }

    {
        std::lock_guard<std::mutex> lock(g_tracker_mu);
        cb_copy = g_transition_cb;
        std::error_code ec;
        fs::path dir = agent_sessions_runtime_dir();

        if (fs::is_directory(dir, ec)) {
            for (const auto &de : fs::directory_iterator(dir, ec)) {
                if (!de.is_regular_file(ec) || de.path().extension() != ".json") continue;
                std::string raw;
                if (!read_file_noexcept(de.path(), raw, 256 * 1024)) continue;
                AgentSessionInfo file_info;
                if (!parse_session_json(raw, file_info)) continue;

                auto existing = g_sessions.find(file_info.id);
                if (file_info.updated_at <= 0) {
                    file_info.updated_at = (existing != g_sessions.end()) ? existing->second.updated_at : now_sec;
                }
                if (existing == g_sessions.end() ||
                    existing->second.source == "proc" ||
                    file_info.updated_at > existing->second.updated_at) {
                    if (existing != g_sessions.end() && existing->second.status != file_info.status) {
                        transitions.push_back({file_info.id, true, existing->second.status, file_info.status, file_info});
                    } else if (existing == g_sessions.end()) {
                        transitions.push_back({file_info.id, false, file_info.status, file_info.status, file_info});
                    }
                    g_sessions[file_info.id] = file_info;
                }
            }
        }

        // Remove expired Done/Error items and stale proc-only entries.
        std::vector<std::string> remove_ids;
        for (auto &kv : g_sessions) {
            auto &s = kv.second;
            if (s.source == "proc") {
                if (!pid_is_alive(s.pid)) {
                    remove_ids.push_back(kv.first);
                }
                continue;
            }
            if ((s.status == AgentSessionStatus::Done || s.status == AgentSessionStatus::Error) &&
                finished_ttl_sec > 0 && s.updated_at > 0 && (now_sec - s.updated_at) > finished_ttl_sec) {
                remove_ids.push_back(kv.first);
            } else if (s.status == AgentSessionStatus::Running && s.pid > 1 && !pid_is_alive(s.pid)) {
                // Process disappeared before reporting final status: mark done.
                AgentSessionStatus prev = s.status;
                s.status = AgentSessionStatus::Done;
                if (s.summary.empty()) s.summary = "会话进程已退出";
                s.updated_at = std::max(now_sec, s.updated_at + 1);
                if (s.source != "antigravity_hub" && s.source != "codex_rollout") {
                    fs::create_directories(dir, ec);
                    write_text_file((dir / (s.id + ".json")).string(), serialize_agent_session_json(s));
                }
                transitions.push_back({s.id, true, prev, s.status, s});
            }
        }
        for (const auto &id : remove_ids) {
            g_sessions.erase(id);
            fs::remove(dir / (id + ".json"), ec);
        }

        if (include_proc_scan) {
            // 1. Live Antigravity ConversationService runs (authoritative running vs idle).
            std::map<std::string, AgentSessionInfo> hub_map;
            for (auto &hs : hub_running) hub_map[hs.id] = hs;
            if (hub_queried_ok) {
                for (auto &kv : g_sessions) {
                    if (kv.second.source == "antigravity_hub" &&
                        kv.second.status == AgentSessionStatus::Running &&
                        hub_map.find(kv.first) == hub_map.end()) {
                        AgentSessionStatus prev = kv.second.status;
                        kv.second.status = AgentSessionStatus::Done;
                        kv.second.summary = "回合已完成";
                        kv.second.updated_at = std::max(now_sec, kv.second.updated_at + 1);
                        transitions.push_back({kv.first, true, prev, kv.second.status, kv.second});
                    }
                }
            }
            for (const auto &kv : hub_map) {
                auto it = g_sessions.find(kv.first);
                if (it == g_sessions.end()) {
                    transitions.push_back({kv.first, false, kv.second.status, kv.second.status, kv.second});
                } else if (it->second.status != kv.second.status) {
                    transitions.push_back({kv.first, true, it->second.status, kv.second.status, kv.second});
                }
                g_sessions[kv.first] = kv.second;
            }

            // 2. Codex Desktop / CLI rollout sessions (~/.codex/sessions/**/rollout-*.jsonl).
            std::map<std::string, CodexRolloutEntry> codex_map;
            for (const auto &ce : codex_rollouts) {
                codex_map[ce.session.id] = ce;
            }
            for (auto &kv : g_sessions) {
                if (kv.second.source == "codex_rollout" &&
                    (kv.second.status == AgentSessionStatus::Running ||
                     kv.second.status == AgentSessionStatus::WaitingUser)) {
                    auto cm = codex_map.find(kv.first);
                    if (cm == codex_map.end() && codex_dir_exists) {
                        AgentSessionStatus prev = kv.second.status;
                        kv.second.status = AgentSessionStatus::Done;
                        kv.second.summary = has_live_codex_proc ? "回合已完成" : "Codex 已退出";
                        kv.second.updated_at = std::max(now_sec, kv.second.updated_at + 1);
                        transitions.push_back({kv.first, true, prev, kv.second.status, kv.second});
                    }
                }
            }
            for (const auto &kv : codex_map) {
                const auto &cs = kv.second.session;
                const long long file_mtime = kv.second.file_mtime;
                auto it = g_sessions.find(kv.first);
                if (cs.status == AgentSessionStatus::Done) {
                    if (it != g_sessions.end()) {
                        if (it->second.status != AgentSessionStatus::Done) {
                            AgentSessionStatus prev = it->second.status;
                            it->second = cs;
                            it->second.updated_at = std::max(now_sec, it->second.updated_at + 1);
                            g_codex_seen_done_mtime[kv.first] = file_mtime;
                            transitions.push_back({kv.first, true, prev, it->second.status, it->second});
                        }
                    } else if (now_sec - file_mtime >= 0 && now_sec - file_mtime <= 8) {
                        auto seen_it = g_codex_seen_done_mtime.find(kv.first);
                        if (seen_it == g_codex_seen_done_mtime.end() || seen_it->second < file_mtime) {
                            g_codex_seen_done_mtime[kv.first] = file_mtime;
                            g_sessions[kv.first] = cs;
                            transitions.push_back({kv.first, false, cs.status, cs.status, cs});
                        }
                    }
                    continue;
                }
                if (it == g_sessions.end()) {
                    transitions.push_back({kv.first, false, cs.status, cs.status, cs});
                } else if (it->second.status != cs.status) {
                    transitions.push_back({kv.first, true, it->second.status, cs.status, cs});
                }
                g_sessions[kv.first] = cs;
            }

            // 3. CLI Agent /proc probe (Codex CLI, Claude, GeminiCLI, OpenCode, Aider, DeepSeekHarness).
            for (auto &p : procs) {
                // Skip /proc entry if a drop-in/ctl session already owns this PID.
                bool owned = false;
                for (const auto &kv : g_sessions) {
                    if (kv.second.pid == p.pid && kv.second.source != "proc") {
                        owned = true;
                        break;
                    }
                }
                if (!owned) {
                    auto it = g_sessions.find(p.id);
                    if (it == g_sessions.end()) {
                        transitions.push_back({p.id, false, p.status, p.status, p});
                    }
                    g_sessions[p.id] = p;
                }
            }
        }

        result.reserve(g_sessions.size());
        for (const auto &kv : g_sessions) {
            result.push_back(kv.second);
        }
    }

    if (cb_copy) {
        for (const auto &ev : transitions) {
            cb_copy(ev);
        }
    }

    bind_sessions_to_windows(result, windows);
    std::stable_sort(result.begin(), result.end(), [](const AgentSessionInfo &a, const AgentSessionInfo &b) {
        int pa = status_priority(a.status);
        int pb = status_priority(b.status);
        if (pa != pb) return pa < pb;
        return a.updated_at > b.updated_at;
    });
    return result;
}

void reset_agent_tracker_for_tests() {
    std::lock_guard<std::mutex> lock(g_tracker_mu);
    g_sessions.clear();
    g_codex_seen_done_mtime.clear();
    g_transition_cb = nullptr;
}

std::string serialize_agent_session_json(const AgentSessionInfo &s) {
    std::ostringstream oss;
    oss << "{"
        << "\"id\":\"" << json_escape(s.id) << "\","
        << "\"agent\":\"" << json_escape(s.agent) << "\","
        << "\"title\":\"" << json_escape(s.title) << "\","
        << "\"repo_path\":\"" << json_escape(s.repo_path) << "\","
        << "\"pid\":" << static_cast<long long>(s.pid) << ","
        << "\"status\":\"" << agent_status_str(s.status) << "\","
        << "\"summary\":\"" << json_escape(s.summary) << "\","
        << "\"win_id\":" << s.win_id << ","
        << "\"workspace_idx\":" << s.workspace_idx << ","
        << "\"in_sandbox\":" << (s.in_sandbox ? "true" : "false") << ","
        << "\"task_id\":\"" << json_escape(s.task_id) << "\","
        << "\"approval_id\":\"" << json_escape(s.approval_id) << "\","
        << "\"source\":\"" << json_escape(s.source) << "\","
        << "\"updated_at\":" << s.updated_at
        << "}";
    return oss.str();
}

std::string serialize_agent_sessions_json(const std::vector<AgentSessionInfo> &sessions) {
    std::ostringstream oss;
    oss << "[";
    for (size_t i = 0; i < sessions.size(); ++i) {
        if (i > 0) oss << ",";
        oss << serialize_agent_session_json(sessions[i]);
    }
    oss << "]";
    return oss.str();
}

std::string determine_island_companion_mood(const std::string &state_cls,
                                            const std::string &active_app_id,
                                            const std::string &active_title,
                                            bool gamemode_active,
                                            bool has_error,
                                            bool celebrating) {
    if (state_cls == "alert" || has_error) return "alert";
    if (celebrating) return "celebrate";
    if (state_cls == "running") return "working";

    std::string app_low = to_lower_ascii(active_app_id + " " + active_title);
    if (gamemode_active || app_low.find("gamescope") != std::string::npos ||
        app_low.find("steam_app_") != std::string::npos || app_low.find("wine") != std::string::npos) {
        return "gaming";
    }
    if (app_low.find("code") != std::string::npos || app_low.find("cursor") != std::string::npos ||
        app_low.find("zed") != std::string::npos || app_low.find("spinel-terminal") != std::string::npos ||
        app_low.find("antigravity") != std::string::npos || app_low.find("nvim") != std::string::npos ||
        app_low.find("neovim") != std::string::npos || app_low.find("kitty") != std::string::npos ||
        app_low.find("alacritty") != std::string::npos) {
        return "coding";
    }
    return "idle";
}

}  // namespace spinel::ai
