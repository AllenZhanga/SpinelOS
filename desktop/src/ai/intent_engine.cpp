#include "ai/intent_engine.hpp"
#include "ai/json_util.hpp"
#include "ai/llm_http.hpp"
#include "ai/os_atomics.hpp"
#include "common.hpp"

#include <curl/curl.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>

namespace fs = std::filesystem;

namespace spinel::ai {

namespace {

std::once_flag g_curl_init_once;

void ensure_curl_init() {
    std::call_once(g_curl_init_once, []() { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

size_t curl_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    auto *buf = static_cast<std::string *>(userdata);
    size_t total = size * nmemb;
    if (buf->size() + total > 2 * 1024 * 1024) {
        return 0;  // Hard cap 2 MiB response buffer.
    }
    buf->append(ptr, total);
    return total;
}

std::string to_lower_copy(const std::string &s) {
    std::string out = s;
    for (char &c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

bool write_secure_file(const std::string &path, const std::string &content, mode_t mode) {
    std::error_code ec;
    fs::path p(path);
    fs::create_directories(p.parent_path(), ec);
    if (ec) return false;

    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0) return false;
    (void)::fchmod(fd, mode);

    size_t off = 0;
    while (off < content.size()) {
        ssize_t n = ::write(fd, content.data() + off, content.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            return false;
        }
        off += static_cast<size_t>(n);
    }
    ::close(fd);
    return true;
}

std::string read_whole_file(const std::string &path, size_t max_bytes = 256 * 1024) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return {};
    std::ostringstream oss;
    oss << in.rdbuf();
    std::string s = oss.str();
    if (s.size() > max_bytes) s.resize(max_bytes);
    return s;
}

std::string build_completions_url(const std::string &api_base) {
    return build_openai_completions_url(api_base);
}

bool is_valid_http_url(const std::string &url) {
    std::string u = trim_copy(url);
    for (unsigned char c : u) {
        if (c <= 0x20 || c >= 0x7f) return false;
    }
    if (u.rfind("https://", 0) == 0) {
        return u.size() > 8 && u[8] != '/';
    }
    if (u.rfind("http://", 0) == 0) {
        std::string rest = u.substr(7);
        std::size_t slash = rest.find('/');
        std::string host = (slash == std::string::npos) ? rest : rest.substr(0, slash);
        if (!host.empty() && host.front() == '[') {
            std::size_t rb = host.find(']');
            if (rb != std::string::npos) host = host.substr(0, rb + 1);
        } else {
            std::size_t col = host.find(':');
            if (col != std::string::npos) host = host.substr(0, col);
        }
        if (host == "localhost" || host == "[::1]" || host == "::1") return true;
        if (host.size() > 6 && host.substr(host.size() - 6) == ".local") return true;
        if (host.rfind("127.", 0) == 0 || host.rfind("10.", 0) == 0 || host.rfind("192.168.", 0) == 0) {
            return true;
        }
        if (host.rfind("172.", 0) == 0) {
            std::size_t dot2 = host.find('.', 4);
            if (dot2 != std::string::npos) {
                int second = std::atoi(host.substr(4, dot2 - 4).c_str());
                if (second >= 16 && second <= 31) return true;
            }
        }
    }
    return false;
}

std::vector<std::string> parse_string_array_json(const std::string &arr_raw) {
    std::vector<std::string> items;
    if (arr_raw.empty() || arr_raw.front() != '[') return items;
    json_parse_array_str(arr_raw, [&](const std::string &elem) {
        std::string s = trim_copy(elem);
        if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
            size_t pos = 0;
            std::string unescaped;
            if (json_parse_string(s, pos, unescaped)) {
                s = trim_copy(unescaped);
            }
        }
        if (!s.empty()) items.push_back(s);
    });
    return items;
}

bool parse_skill_json(const std::string &raw, const std::string &src_path, IntentSkillSpec &out) {
    IntentSkillSpec sk;
    sk.source_path = src_path;
    bool ok = json_parse_object_str(raw, [&](const std::string &k, const std::string &v, const std::string &r) {
        if (k == "id") sk.id = trim_copy(v);
        else if (k == "name") sk.name = trim_copy(v);
        else if (k == "description") sk.description = trim_copy(v);
        else if (k == "keywords" && !r.empty() && r.front() == '[') sk.keywords = parse_string_array_json(r);
        else if (k == "context_collectors" && !r.empty() && r.front() == '[') {
            sk.context_collectors = parse_string_array_json(r);
        }
        else if (k == "allow_batch_plan") sk.allow_batch_plan = json_scalar_bool(v, false);
        else if (k == "handoff_recommended_for") sk.handoff_recommended_for = trim_copy(v);
        else if (k == "system_prompt") sk.system_prompt = v;
    });
    if (!ok || sk.id.empty() || sk.system_prompt.empty()) return false;
    if (sk.name.empty()) sk.name = sk.id;
    out = std::move(sk);
    return true;
}

std::vector<IntentSkillSpec> builtin_default_skills() {
    std::vector<IntentSkillSpec> out;

    {
        IntentSkillSpec sk;
        sk.id = "system-diagnose";
        sk.name = "系统与游戏诊断卡片";
        sk.description = "结合当前桌面上下文、CPU/内存负载与近期诊断信号，动态生成排障与安全调优瞬态卡片。";
        sk.keywords = {"卡顿", "掉帧", "发热", "风扇", "慢", "报错", "诊断", "为什么", "fps", "lag", "slow", "error", "doctor", "memory", "内存", "磁盘", "cpu", "性能", "电源", "省电", "硬件", "显卡", "驱动", "gpu", "nvidia", "mesa", "概览", "温度"};
        sk.context_collectors = {"desktop", "doctor"};
        sk.allow_batch_plan = false;
        sk.handoff_recommended_for = "需要连续排查内核/服务日志、编辑系统配置或编写自动化修复脚本的深层问题。";
        sk.system_prompt =
            "你是 SpinelOS 系统诊断与硬件可视化面板生成器。严禁输出 Markdown 或解释废话，只能输出一个合法 Ephemeral Surface JSON。\n"
            "【视觉排版铁律】绝对禁止只输出单个 summary 文本框！blocks 必须按“先可视化卡片、再结论与调优”组织 2~4 个模块：\n"
            "1) 首块必须是 {\"type\":\"kv_metrics\",\"items\":[...]}（3~4个关键卡片：显卡/驱动、内存占用含pct、电源策略、内核/更新），字段支持 label、value、sub、pct(0-100)、tone(\"info\"|\"ok\"|\"warn\"|\"danger\")；\n"
            "2) 次块用 {\"type\":\"status_list\",\"title\":\"检查与诊断项\",\"items\":[{\"title\":\"...\",\"detail\":\"...\",\"status\":\"ok\"|\"warn\"|\"danger\"|\"info\",\"badge\":\"...\"}]} 列出系统体检、驱动或异常亮点；\n"
            "3) 再用简洁 {\"type\":\"summary\",\"text\":\"1-2句总结\"}（不要把上面指标再纯文字抄一遍），需要调优时可加 {\"type\":\"controls\",\"items\":[...]}；\n"
            "4) actions 必须给出真正可点直达的 OS 白名单动作（不要只给无用确认），如 doctor:open、monitor:open:procs、monitor:open:logs、monitor:memory-clean、settings:open:perf、settings:open:system、perf:toggle-gamemode、system:power-profile:balanced|performance|power-saver、handoff。\n"
            "示例结构：{\"title\":\"硬件与驱动概览\",\"subtitle\":\"GA106 RTX 3060 · 实时体检\",\"tone\":\"warn\",\"blocks\":[{\"type\":\"kv_metrics\",\"items\":[{\"label\":\"GPU 驱动\",\"value\":\"NVIDIA 620.73\",\"sub\":\"RTX 3060 LHR\",\"tone\":\"ok\"},{\"label\":\"内存占用\",\"value\":\"22%\",\"sub\":\"5.1 / 23.8 GiB\",\"pct\":22,\"tone\":\"info\"}]},{\"type\":\"status_list\",\"title\":\"运行与更新核查\",\"items\":[{\"title\":\"Wayland / Vulkan 32位\",\"detail\":\"硬件渲染已就绪\",\"status\":\"ok\",\"badge\":\"就绪\"},{\"title\":\"系统软件包更新\",\"detail\":\"15 个可升级（含内核与驱动）\",\"status\":\"warn\",\"badge\":\"15 项\"}]}],\"actions\":[{\"id\":\"doc\",\"label\":\"打开 Spinel Doctor\",\"tone\":\"primary\",\"cmd\":\"doctor:open\"},{\"id\":\"mon\",\"label\":\"系统监视器\",\"tone\":\"default\",\"cmd\":\"monitor:open:procs\"}]}";
        sk.source_path = "builtin";
        out.push_back(std::move(sk));
    }

    {
        IntentSkillSpec sk;
        sk.id = "desktop-finder";
        sk.name = "语义查找与桌面定位";
        sk.description = "检索用户主目录近期修改文件、大体积文件及系统入口，生成一键直达定位卡片。";
        sk.keywords = {"找", "查找", "文件", "截图", "pdf", "在哪", "大文件", "空间", "清理", "下载", "find", "where", "search", "disk", "screenshot", "文档", "视频"};
        sk.context_collectors = {"desktop", "home_finder"};
        sk.allow_batch_plan = false;
        sk.handoff_recommended_for = "需要全盘正则检索、二进制/文档全文深度分析或复杂多步脚本归纳的任务。";
        sk.system_prompt =
            "你是 SpinelOS 语义查找与文件桌面定位面板生成器。只输出唯一合法 Ephemeral Surface JSON（禁止 Markdown 包裹）。\n"
            "【排版要求】不要只给文字段落！请先给 {\"type\":\"kv_metrics\",\"items\":[...]} 统计命中数量、最新修改或总体积，"
            "再用 {\"type\":\"table_preview\",\"caption\":\"匹配文件列表\",\"columns\":[\"文件名\",\"路径\",\"大小\"],\"rows\":[[...]]} 列出真实文件，"
            "并在 actions 中提供直达白名单按钮：files:open:<真实绝对路径>、monitor:open:procs、handoff。严禁编造上下文中不存在的路径。";
        sk.source_path = "builtin";
        out.push_back(std::move(sk));
    }

    {
        IntentSkillSpec sk;
        sk.id = "files-batch-plan";
        sk.name = "安全批量文件重命名与整理";
        sk.description = "生成结构化文件重命名/移动/建目录计划，经 diff 预览后原子执行，并在运行时目录保留可撤销日志。";
        sk.keywords = {"重命名", "批量", "整理", "分类", "改名", "编号", "归档", "rename", "batch", "organize", "sort"};
        sk.context_collectors = {"files_meta", "home_finder"};
        sk.allow_batch_plan = true;
        sk.handoff_recommended_for = "需要解析文件内容（OCR/EXIF/AST）后再重写跨仓库目录结构的复杂批处理任务。";
        sk.system_prompt =
            "你是 SpinelOS 文件批量整理计划编译器。禁止生成任何 shell 命令！仅输出唯一合法 Ephemeral Surface JSON"
            "（禁止 Markdown 包裹），必须包含：\n"
            "1) blocks: 先给 kv_metrics 统计待改数量/目标目录，再用 table_preview 或 diff 展示 旧路径 -> 新路径 变更对照；\n"
            "2) batch_plan: 数组，每项格式为 {\"op\":\"rename\"|\"move\"|\"mkdir\",\"src\":\"原绝对路径\",\"dst\":\"新绝对路径\"}"
            "（目标路径必须位于用户主目录或 /mnt 下且不得包含 ..）；\n"
            "3) actions: 包含 {\"id\":\"apply\",\"label\":\"执行计划（可撤销）\",\"tone\":\"primary\",\"cmd\":\"batch:apply\"} "
            "与 {\"id\":\"cancel\",\"label\":\"取消\",\"tone\":\"default\"}，必要时附加 cmd=\"handoff\"。";
        sk.source_path = "builtin";
        out.push_back(std::move(sk));
    }

    return out;
}

bool contains_dotdot_component(const std::string &path_str) {
    if (path_str.empty() || path_str.find('\0') != std::string::npos ||
        path_str.find('\n') != std::string::npos || path_str.find('\r') != std::string::npos) {
        return true;
    }
    fs::path p(path_str);
    for (const auto &part : p) {
        if (part == "..") return true;
    }
    return false;
}

bool is_under_allowed_root(const std::string &abs_path) {
    if (abs_path.empty() || abs_path.front() != '/' || contains_dotdot_component(abs_path)) {
        return false;
    }
    std::error_code ec;
    fs::path canon = fs::weakly_canonical(fs::path(abs_path), ec);
    std::string norm = (ec || canon.empty()) ? fs::path(abs_path).lexically_normal().string() : canon.string();
    std::string home = home_dir();
    if (!home.empty() && home != "/") {
        fs::path hcanon = fs::weakly_canonical(fs::path(home), ec);
        std::string home_norm = (ec || hcanon.empty()) ? fs::path(home).lexically_normal().string() : hcanon.string();
        if (norm == home_norm || norm.rfind(home_norm + "/", 0) == 0) {
            return true;
        }
    }
    if (norm == "/mnt" || norm.rfind("/mnt/", 0) == 0) {
        return true;
    }
    return false;
}

std::string build_openai_error_message(const std::string &resp_body, long http_code) {
    std::string msg;
    json_parse_object_str(resp_body, [&](const std::string &k, const std::string &, const std::string &raw) {
        if (k == "error" && !raw.empty() && raw.front() == '{') {
            json_parse_object_str(raw, [&](const std::string &ek, const std::string &ev, const std::string &) {
                if (ek == "message" && msg.empty()) msg = trim_copy(ev);
            });
        } else if (k == "message" && msg.empty()) {
            msg = trim_copy(raw);
        }
    });
    if (!msg.empty()) {
        return "HTTP " + std::to_string(http_code) + ": " + msg;
    }
    return "HTTP " + std::to_string(http_code) + " 请求失败";
}

std::string extract_completion_content(const std::string &resp_body) {
    std::string choices_raw;
    json_parse_object_str(resp_body, [&](const std::string &k, const std::string &, const std::string &raw) {
        if (k == "choices" && !raw.empty() && raw.front() == '[') {
            choices_raw = raw;
        }
    });
    if (choices_raw.empty()) return {};

    std::string content;
    bool got_first = false;
    json_parse_array_str(choices_raw, [&](const std::string &elem) {
        if (got_first) return;
        std::string msg_raw;
        json_parse_object_str(elem, [&](const std::string &k, const std::string &, const std::string &raw) {
            if (k == "message" && !raw.empty() && raw.front() == '{') {
                msg_raw = raw;
            }
        });
        if (!msg_raw.empty()) {
            json_parse_object_str(msg_raw, [&](const std::string &mk, const std::string &mv, const std::string &) {
                if (mk == "content") {
                    content = mv;
                    got_first = true;
                }
            });
        }
    });
    return content;
}

}  // namespace

std::string ai_engine_conf_path() {
    if (const char *ov = std::getenv("SPINEL_AI_CONF_PATH"); ov && *ov) {
        return ov;
    }
    return spinel_ai_config_dir() + "/ai_engine.conf";
}

std::string ai_secret_conf_path() {
    if (const char *ov = std::getenv("SPINEL_AI_SECRET_PATH"); ov && *ov) {
        return ov;
    }
    return spinel_ai_config_dir() + "/ai_secret.conf";
}

std::string batch_undo_dir() {
    if (const char *ov = std::getenv("SPINEL_UNDO_DIR"); ov && *ov) {
        return ov;
    }
    const char *rt = std::getenv("XDG_RUNTIME_DIR");
    if (rt && *rt) {
        return (fs::path(rt) / "spinelos/undo").string();
    }
    return "/tmp/spinelos-" + std::to_string(static_cast<long long>(::getuid())) + "/undo";
}

std::string mask_api_key(const std::string &key) {
    std::string k = trim_copy(key);
    if (k.empty()) return "";
    if (k.size() <= 8) return std::string(k.size(), '*');
    return k.substr(0, 4) + "..." + k.substr(k.size() - 4);
}

AiEngineConfig load_ai_engine_config() {
    AiEngineConfig cfg;
    std::ifstream in(ai_engine_conf_path());
    std::string line;
    while (std::getline(in, line)) {
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim_copy(line.substr(0, eq));
        std::string v = trim_copy(line.substr(eq + 1));
        if (k == "enabled") cfg.enabled = (v == "true" || v == "1");
        else if (k == "preset" && !v.empty()) cfg.preset = v;
        else if (k == "api_base" && !v.empty()) cfg.api_base = v;
        else if (k == "model" && !v.empty()) cfg.model = v;
        else if (k == "timeout_ms") {
            long long t = std::strtoll(v.c_str(), nullptr, 10);
            if (t >= 3000 && t <= 120000) cfg.timeout_ms = static_cast<int>(t);
        }
    }

    std::ifstream sin(ai_secret_conf_path());
    while (std::getline(sin, line)) {
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim_copy(line.substr(0, eq));
        std::string v = trim_copy(line.substr(eq + 1));
        if (k == "api_key") cfg.api_key = v;
    }

    if (const char *env_k = std::getenv("DEEPSEEK_API_KEY"); cfg.api_key.empty() && env_k && *env_k) {
        cfg.api_key = trim_copy(env_k);
    }
    return cfg;
}

bool save_ai_engine_config(const AiEngineConfig &cfg, bool update_api_key, std::string &err_out) {
    err_out.clear();
    if (!is_valid_http_url(cfg.api_base)) {
        err_out = "API Base 必须为有效的 http(s) URL";
        return false;
    }
    std::string model = trim_copy(cfg.model);
    if (model.empty() || model.find('\n') != std::string::npos || model.find('\r') != std::string::npos) {
        err_out = "Model 名称不能为空或包含换行";
        return false;
    }
    std::string preset = trim_copy(cfg.preset);
    if (preset != "deepseek" && preset != "deepseek-reasoner" && preset != "custom") {
        preset = "custom";
    }
    int tms = std::clamp(cfg.timeout_ms, 3000, 120000);

    std::ostringstream conf;
    conf << "enabled=" << (cfg.enabled ? "true" : "false") << "\n"
         << "preset=" << preset << "\n"
         << "api_base=" << trim_copy(cfg.api_base) << "\n"
         << "model=" << model << "\n"
         << "timeout_ms=" << tms << "\n";
    if (!write_secure_file(ai_engine_conf_path(), conf.str(), 0600)) {
        err_out = "写入 AI 引擎配置文件失败";
        return false;
    }

    if (update_api_key) {
        std::string trimmed_key = trim_copy(cfg.api_key);
        if (trimmed_key.find('\n') != std::string::npos || trimmed_key.find('\r') != std::string::npos) {
            err_out = "API Key 包含非法换行字符";
            return false;
        }
        std::string sec_content = "api_key=" + trimmed_key + "\n";
        if (!write_secure_file(ai_secret_conf_path(), sec_content, 0600)) {
            err_out = "写入 API Key 凭证文件失败";
            return false;
        }
    }
    return true;
}

std::string serialize_ai_engine_state_json(const AiEngineConfig &cfg,
                                           const std::vector<IntentSkillSpec> &skills) {
    std::ostringstream oss;
    oss << "{"
        << "\"enabled\":" << (cfg.enabled ? "true" : "false") << ","
        << "\"preset\":\"" << json_escape(cfg.preset) << "\","
        << "\"api_base\":\"" << json_escape(cfg.api_base) << "\","
        << "\"model\":\"" << json_escape(cfg.model) << "\","
        << "\"timeout_ms\":" << cfg.timeout_ms << ","
        << "\"has_key\":" << (!trim_copy(cfg.api_key).empty() ? "true" : "false") << ","
        << "\"key_masked\":\"" << json_escape(mask_api_key(cfg.api_key)) << "\","
        << "\"skills\":[";
    for (size_t i = 0; i < skills.size(); ++i) {
        if (i > 0) oss << ",";
        oss << "{\"id\":\"" << json_escape(skills[i].id) << "\","
            << "\"name\":\"" << json_escape(skills[i].name) << "\","
            << "\"description\":\"" << json_escape(skills[i].description) << "\","
            << "\"allow_batch_plan\":" << (skills[i].allow_batch_plan ? "true" : "false") << ","
            << "\"source\":\"" << json_escape(skills[i].source_path) << "\"}";
    }
    oss << "]}";
    return oss.str();
}

std::vector<IntentSkillSpec> load_intent_skills() {
    std::vector<IntentSkillSpec> result = builtin_default_skills();
    auto upsert = [&](IntentSkillSpec &&sk) {
        for (auto &existing : result) {
            if (existing.id == sk.id) {
                existing = std::move(sk);
                return;
            }
        }
        result.push_back(std::move(sk));
    };

    std::vector<std::string> dirs;
    if (const char *ov = std::getenv("SPINEL_SKILLS_DIR"); ov && *ov) {
        dirs.emplace_back(ov);
    } else {
        dirs.emplace_back("/usr/share/spinel-shell/skills");
        dirs.emplace_back("desktop/skills");
        dirs.emplace_back(home_dir() + "/.config/spinelos/skills");
    }

    std::error_code ec;
    for (const auto &d : dirs) {
        fs::path dp(d);
        if (!fs::exists(dp, ec) || !fs::is_directory(dp, ec)) continue;
        std::vector<fs::path> files;
        for (const auto &entry : fs::directory_iterator(dp, ec)) {
            if (entry.is_regular_file(ec) && entry.path().extension() == ".json") {
                files.push_back(entry.path());
            }
        }
        std::sort(files.begin(), files.end());
        for (const auto &fp : files) {
            std::string raw = read_whole_file(fp.string(), 64 * 1024);
            IntentSkillSpec sk;
            if (parse_skill_json(raw, fp.string(), sk)) {
                upsert(std::move(sk));
            }
        }
    }
    return result;
}

IntentSkillSpec select_skill_for_intent(const std::string &query,
                                        const std::vector<std::string> &paths,
                                        const std::vector<IntentSkillSpec> &skills) {
    std::vector<IntentSkillSpec> pool = skills.empty() ? builtin_default_skills() : skills;
    std::string q_low = to_lower_copy(query);

    int best_score = -1;
    size_t best_idx = 0;
    for (size_t i = 0; i < pool.size(); ++i) {
        int score = 0;
        for (const auto &kw : pool[i].keywords) {
            std::string kw_low = to_lower_copy(kw);
            if (!kw_low.empty() && q_low.find(kw_low) != std::string::npos) {
                score += 10;
            }
        }
        if (!paths.empty() && pool[i].allow_batch_plan) {
            score += 5;
        }
        if (score > best_score) {
            best_score = score;
            best_idx = i;
        }
    }
    return pool[best_idx];
}

std::string collect_home_finder_json(size_t max_items) {
    struct FileRec {
        std::string path;
        uintmax_t size = 0;
        long long mtime = 0;
    };
    std::vector<FileRec> recs;
    std::string home = home_dir();
    static const char *kSubdirs[] = {"Desktop", "Documents", "Downloads", "Pictures", "Videos"};
    std::error_code ec;
    for (const char *sub : kSubdirs) {
        fs::path dir = fs::path(home) / sub;
        if (!fs::exists(dir, ec) || !fs::is_directory(dir, ec)) continue;
        fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec);
        for (; it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (ec) {
                ec.clear();
                continue;
            }
            if (it.depth() > 3) {
                it.disable_recursion_pending();
                continue;
            }
            if (!it->is_regular_file(ec)) continue;
            FileRec r;
            r.path = it->path().string();
            r.size = it->file_size(ec);
            auto ftime = it->last_write_time(ec);
            auto sctp = std::chrono::time_point_cast<std::chrono::seconds>(
                ftime - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
            r.mtime = static_cast<long long>(std::chrono::system_clock::to_time_t(sctp));
            recs.push_back(std::move(r));
            if (recs.size() >= 400) break;
        }
        if (recs.size() >= 400) break;
    }

    std::sort(recs.begin(), recs.end(), [](const FileRec &a, const FileRec &b) {
        return a.mtime > b.mtime;
    });
    if (recs.size() > max_items) recs.resize(max_items);

    std::ostringstream oss;
    oss << "[";
    for (size_t i = 0; i < recs.size(); ++i) {
        if (i > 0) oss << ",";
        oss << "{\"path\":\"" << json_escape(recs[i].path) << "\","
            << "\"bytes\":" << recs[i].size << ","
            << "\"mtime\":" << recs[i].mtime << "}";
    }
    oss << "]";
    return oss.str();
}

std::string collect_paths_meta_json(const std::vector<std::string> &paths) {
    std::ostringstream oss;
    oss << "[";
    std::error_code ec;
    size_t count = 0;
    for (const auto &raw_p : paths) {
        if (count >= 40) break;
        std::string p_str = trim_copy(raw_p);
        if (p_str.empty() || !fs::exists(p_str, ec)) continue;
        fs::path fp(p_str);
        if (count > 0) oss << ",";
        bool is_dir = fs::is_directory(fp, ec);
        uintmax_t sz = is_dir ? 0 : fs::file_size(fp, ec);
        oss << "{\"path\":\"" << json_escape(fp.string()) << "\","
            << "\"name\":\"" << json_escape(fp.filename().string()) << "\","
            << "\"is_dir\":" << (is_dir ? "true" : "false") << ","
            << "\"bytes\":" << sz;
        if (is_dir) {
            oss << ",\"children\":[";
            size_t ch = 0;
            for (const auto &entry : fs::directory_iterator(fp, fs::directory_options::skip_permission_denied, ec)) {
                if (ch >= 25) break;
                if (ch > 0) oss << ",";
                oss << "\"" << json_escape(entry.path().filename().string()) << "\"";
                ++ch;
            }
            oss << "]";
        }
        oss << "}";
        ++count;
    }
    oss << "]";
    return oss.str();
}

std::string extract_json_object_text(const std::string &raw_text) {
    std::string t = trim_copy(raw_text);
    if (t.empty()) return {};

    // Strip optional ```json ... ``` markdown fence.
    size_t fence = t.find("```");
    if (fence != std::string::npos) {
        size_t nl = t.find('\n', fence);
        if (nl != std::string::npos) {
            size_t end_fence = t.find("```", nl + 1);
            if (end_fence != std::string::npos && end_fence > nl + 1) {
                t = trim_copy(t.substr(nl + 1, end_fence - nl - 1));
            }
        }
    }

    size_t first = t.find('{');
    if (first == std::string::npos) return {};

    int depth = 0;
    bool in_str = false;
    for (size_t i = first; i < t.size(); ++i) {
        char ch = t[i];
        if (in_str) {
            if (ch == '\\' && i + 1 < t.size()) ++i;
            else if (ch == '"') in_str = false;
        } else {
            if (ch == '"') in_str = true;
            else if (ch == '{') ++depth;
            else if (ch == '}') {
                --depth;
                if (depth == 0) {
                    return t.substr(first, i - first + 1);
                }
            }
        }
    }
    return {};
}

std::string extract_partial_json_object_text(const std::string &raw_text) {
    std::string t = trim_copy(raw_text);
    if (t.empty()) return {};
    size_t fence = t.find("```");
    if (fence != std::string::npos) {
        size_t nl = t.find('\n', fence);
        if (nl != std::string::npos) {
            t = trim_copy(t.substr(nl + 1));
            size_t end_fence = t.find("```");
            if (end_fence != std::string::npos) {
                t = trim_copy(t.substr(0, end_fence));
            }
        }
    }
    size_t first = t.find('{');
    if (first == std::string::npos) return {};
    return t.substr(first);
}

bool parse_sse_data_line(const std::string &data_payload,
                         std::string &reasoning_delta_out,
                         std::string &content_delta_out,
                         bool &is_done_out) {
    reasoning_delta_out.clear();
    content_delta_out.clear();
    is_done_out = false;
    std::string p = trim_copy(data_payload);
    if (p.empty()) return false;
    if (p == "[DONE]") {
        is_done_out = true;
        return true;
    }
    if (p.front() != '{') return false;

    std::string choices_raw;
    json_parse_object_str(p, [&](const std::string &k, const std::string &, const std::string &raw) {
        if (k == "choices" && !raw.empty() && raw.front() == '[') choices_raw = raw;
    });
    if (choices_raw.empty()) return false;

    bool handled = false;
    json_parse_array_str(choices_raw, [&](const std::string &elem) {
        if (handled) return;
        std::string delta_raw;
        json_parse_object_str(elem, [&](const std::string &k, const std::string &, const std::string &raw) {
            if (k == "delta" && !raw.empty() && raw.front() == '{') delta_raw = raw;
        });
        if (!delta_raw.empty()) {
            handled = true;
            json_parse_object_str(delta_raw, [&](const std::string &dk, const std::string &dv, const std::string &) {
                if (dk == "content") content_delta_out = dv;
                else if (dk == "reasoning_content") reasoning_delta_out = dv;
            });
        }
    });
    return handled;
}

namespace {

struct CurlStreamCtx {
    std::string raw_response;
    std::string line_buf;
    std::string content_acc;
    bool is_sse = false;
    const ChatDeltaCallback *on_delta = nullptr;
};

size_t curl_stream_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    auto *ctx = static_cast<CurlStreamCtx *>(userdata);
    size_t total = size * nmemb;
    if (ctx->raw_response.size() + total <= 2 * 1024 * 1024) {
        ctx->raw_response.append(ptr, total);
    }
    ctx->line_buf.append(ptr, total);

    size_t nl = std::string::npos;
    while ((nl = ctx->line_buf.find('\n')) != std::string::npos) {
        std::string line = ctx->line_buf.substr(0, nl);
        ctx->line_buf.erase(0, nl + 1);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("data:", 0) == 0) {
            ctx->is_sse = true;
            std::string r_delta, c_delta;
            bool done = false;
            if (parse_sse_data_line(line.substr(5), r_delta, c_delta, done) && !done) {
                if (!c_delta.empty()) ctx->content_acc += c_delta;
                if (ctx->on_delta && *ctx->on_delta && (!r_delta.empty() || !c_delta.empty())) {
                    (*ctx->on_delta)(r_delta, c_delta);
                }
            }
        }
    }
    return total;
}

bool perform_chat_curl(const AiEngineConfig &cfg,
                       const std::string &system_prompt,
                       const std::string &user_prompt,
                       bool streaming,
                       const ChatDeltaCallback &on_delta,
                       std::string &content_out,
                       std::string &err_out) {
    content_out.clear();
    err_out.clear();
    std::string key = trim_copy(cfg.api_key);
    if (key.empty()) {
        err_out = "未配置 API Key";
        return false;
    }
    if (!is_valid_http_url(cfg.api_base)) {
        err_out = "API Base 地址无效";
        return false;
    }

    ensure_curl_init();
    CURL *curl = curl_easy_init();
    if (!curl) {
        err_out = "libcurl 初始化失败";
        return false;
    }

    std::string url = build_completions_url(cfg.api_base);
    std::ostringstream payload;
    payload << "{"
            << "\"model\":\"" << json_escape(cfg.model) << "\","
            << "\"stream\":" << (streaming ? "true" : "false") << ","
            << "\"messages\":["
            << "{\"role\":\"system\",\"content\":\"" << json_escape(system_prompt) << "\"},"
            << "{\"role\":\"user\",\"content\":\"" << json_escape(user_prompt) << "\"}"
            << "]";
    if (cfg.model != "deepseek-reasoner") {
        payload << ",\"temperature\":0.2";
    }
    payload << ",\"max_tokens\":1800}";
    std::string body_str = payload.str();

    struct curl_slist *headers = nullptr;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    if (streaming) {
        headers = curl_slist_append(headers, "Accept: text/event-stream");
    }
    std::string auth_hdr = "Authorization: Bearer " + key;
    headers = curl_slist_append(headers, auth_hdr.c_str());

    CurlStreamCtx ctx;
    ctx.on_delta = streaming ? &on_delta : nullptr;

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body_str.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body_str.size()));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, streaming ? curl_stream_write_cb : curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, streaming ? static_cast<void *>(&ctx) : static_cast<void *>(&ctx.raw_response));
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, static_cast<long>(std::clamp(cfg.timeout_ms, 3000, 120000)));
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 8000L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "SpinelOS-IntentEngine/1.1");

    // Respect SpinelOS / GSettings active proxy when configured.
    std::string http_p, socks_p, no_p;
    if (resolve_active_proxy_fields(http_p, socks_p, no_p)) {
        std::string proxy = !http_p.empty() ? http_p : socks_p;
        if (!proxy.empty()) curl_easy_setopt(curl, CURLOPT_PROXY, proxy.c_str());
        if (!no_p.empty()) curl_easy_setopt(curl, CURLOPT_NOPROXY, no_p.c_str());
    }

    CURLcode rc = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (rc != CURLE_OK) {
        err_out = std::string("网络请求失败: ") + curl_easy_strerror(rc);
        return false;
    }
    if (http_code < 200 || http_code >= 300) {
        err_out = build_openai_error_message(ctx.raw_response, http_code);
        return false;
    }

    if (streaming && ctx.is_sse) {
        // Flush any trailing unterminated SSE line.
        if (!ctx.line_buf.empty() && ctx.line_buf.rfind("data:", 0) == 0) {
            std::string r_delta, c_delta;
            bool done = false;
            if (parse_sse_data_line(ctx.line_buf.substr(5), r_delta, c_delta, done) && !done) {
                ctx.content_acc += c_delta;
            }
        }
        content_out = std::move(ctx.content_acc);
    } else {
        content_out = extract_completion_content(ctx.raw_response);
    }

    if (trim_copy(content_out).empty()) {
        err_out = "模型返回内容为空";
        return false;
    }
    return true;
}

}  // namespace

bool call_ai_chat_completion(const AiEngineConfig &cfg,
                             const std::string &system_prompt,
                             const std::string &user_prompt,
                             std::string &content_out,
                             std::string &err_out) {
    return perform_chat_curl(cfg, system_prompt, user_prompt, false, nullptr, content_out, err_out);
}

bool call_ai_chat_completion_stream(const AiEngineConfig &cfg,
                                    const std::string &system_prompt,
                                    const std::string &user_prompt,
                                    const ChatDeltaCallback &on_delta,
                                    std::string &content_out,
                                    std::string &err_out) {
    return perform_chat_curl(cfg, system_prompt, user_prompt, true, on_delta, content_out, err_out);
}

bool test_ai_engine_connection(const AiEngineConfig &cfg, std::string &detail_out) {
    std::string content;
    std::string err;
    AiEngineConfig probe = cfg;
    probe.timeout_ms = std::min(probe.timeout_ms, 15000);
    bool ok = call_ai_chat_completion(
        probe,
        "Reply ONLY with {\"ok\":true}.",
        "ping",
        content,
        err);
    if (!ok) {
        detail_out = err;
        return false;
    }
    detail_out = "连接成功 · 模型 " + cfg.model + " 响应正常";
    return true;
}

SurfaceSpec build_demo_surface_spec() {
    SurfaceSpec spec;
    spec.id = generate_surface_id();
    spec.title = "系统性能与硬件实时诊断卡片";
    spec.subtitle = "Ephemeral Surface · Bento 可视化积木 + 实时控件，操作完成即销毁";
    spec.source = "SpinelOS Surface Host";
    spec.badge = "DEMO";
    spec.tone = "info";
    spec.blocks_json = R"SURF([
      {"type":"kv_metrics","items":[
        {"label":"渲染引擎","value":"WebKitGTK 6.0","sub":"关闭即释放内存","tone":"info"},
        {"label":"壳层常驻开销","value":"0 WebKit","sub":"spinel-shell 纯 GTK4","pct":12,"tone":"ok"},
        {"label":"流式响应","value":"SSE 逐块渲染","sub":"DeepSeek 实时推流","pct":88,"tone":"info"},
        {"label":"可逆事务","value":"Undo 就绪","sub":"$HOME 安全白名单","tone":"ok"}
      ]},
      {"type":"status_list","title":"核心引擎健康检查","items":[
        {"title":"Wayland + GPU 加速合成","detail":"按需实例化独立窗口，不影响桌面 120Hz 流畅度","status":"ok","badge":"就绪"},
        {"title":"动作白名单与 0600 密钥隔离","detail":"所有动作经 ipc_router 校验，API 密钥永不进遥测日志","status":"ok","badge":"受控"},
        {"title":"开放 MCP 宿主网关","detail":"19 项系统能力已向外部 Agent 暴露 ui_present_surface","status":"info","badge":"MCP ×19"}
      ]},
      {"type":"controls","items":[
        {"id":"power_profile","type":"select","label":"目标电源策略","value":"balanced","options":[
          {"value":"balanced","label":"均衡模式 (Balanced)"},
          {"value":"performance","label":"高性能模式 (Performance)"},
          {"value":"power-saver","label":"省电静音 (Power Saver)"}
        ]},
        {"id":"fps_cap","type":"slider","label":"临时帧率上限预览","min":30,"max":240,"step":15,"value":120,"unit":" FPS"},
        {"id":"auto_snap","type":"switch","label":"改动前先建 Btrfs 快照（示例控件）","value":true}
      ]},
      {"type":"summary","text":"不同于传统聊天对话框，SpinelOS 瞬态界面支持边流式生成、边渲染指标卡、状态列表、Diff 对比与微调控件，点击动作按钮即执行安全指令并销毁。"}
    ])SURF";
    spec.actions = {
        {"apply_balanced", "应用均衡模式", "primary", "system:power-profile:balanced"},
        {"open_monitor", "打开系统监视器", "default", "monitor:open:procs"},
        {"open_doctor", "系统健康体检", "default", "doctor:open"},
        {"handoff", "转交 Task Inbox", "default", "handoff"}
    };
    spec.handoff_title = "来自瞬态卡片预览的跟进任务";
    spec.handoff_notes = "演示如何将简单瞬态卡片无法覆盖的复杂目标流转至外部 Coding Agent。";
    return spec;
}

SurfaceSpec build_handoff_surface_spec(const std::string &query, const std::string &reason) {
    SurfaceSpec spec;
    spec.id = generate_surface_id();
    spec.title = "需要升级给完整外部 Agent 接力处理";
    spec.subtitle = trim_copy(reason).empty() ? "建议交由 DeepSeekHarness / Antigravity / Codex 多步执行" : trim_copy(reason);
    spec.source = "SpinelOS Intent Router";
    spec.badge = "HANDOFF";
    spec.tone = "warn";

    spinel::context::FilesContextSnapshot fctx;
    bool has_files = spinel::context::read_files_context_snapshot(fctx);
    spinel::context::TerminalContextSnapshot tctx;
    bool has_term = spinel::context::read_terminal_context_snapshot(tctx);

    std::string ctx_summary;
    if (has_files) {
        ctx_summary += "文件管理器: " + fctx.cwd;
        if (!fctx.selected_paths.empty()) {
            ctx_summary += "（已选 " + std::to_string(fctx.selected_paths.size()) + " 项）";
        }
    }
    if (has_term) {
        if (!ctx_summary.empty()) ctx_summary += " · ";
        ctx_summary += "终端: " + (!tctx.cwd.empty() ? tctx.cwd : tctx.title);
    }

    std::ostringstream b;
    b << "["
      << "{\"type\":\"summary\",\"text\":\"" << json_escape(query) << "\"},";
    if (!ctx_summary.empty()) {
        b << "{\"type\":\"note\",\"text\":\"已自动捕获工作现场：" << json_escape(ctx_summary) << "\"},";
    }
    b << "{\"type\":\"note\",\"text\":\"SpinelOS 内建 Micro-Agent 专注于单次诊断、检索与安全批处理计划，保持零持久化状态与可回滚边界。点击“写入 Task Inbox”即可自动打包桌面上下文并交由外部 Agent 接管。\"}"
      << "]";
    spec.blocks_json = b.str();
    spec.actions = {
        {"handoff", "写入 Task Inbox 并唤起 Agent", "primary", "handoff"},
        {"open_settings", "配置 DeepSeek API", "default", "settings:open:perms"},
        {"cancel", "取消", "default", ""}
    };
    spec.handoff_title = trim_copy(query).empty() ? "AI 助手待处理任务" : trim_copy(query).substr(0, 80);
    spec.handoff_notes = query;
    if (!ctx_summary.empty()) {
        spec.handoff_notes += "\n\n[自动附带现场] " + ctx_summary;
    }
    return spec;
}

bool dispatch_intent_to_surface_stream(const std::string &query,
                                       const std::vector<std::string> &paths,
                                       const IntentStreamCallback &on_event,
                                       SurfaceSpec &out_spec,
                                       std::string &err_out) {
    err_out.clear();
    std::string q = trim_copy(query);
    if (q.empty()) {
        err_out = "请输入意图描述";
        return false;
    }

    auto emit = [&](const IntentStreamEvent &ev) {
        if (on_event) on_event(ev);
    };

    AiEngineConfig cfg = load_ai_engine_config();
    if (trim_copy(cfg.api_key).empty()) {
        SurfaceSpec spec;
        spec.id = generate_surface_id();
        spec.title = "尚未配置 DeepSeek / LLM API 密钥";
        spec.subtitle = "配置外部大模型 API 后，Alt+Space 与文件批处理即可即时生成瞬态界面";
        spec.source = "SpinelOS Intent Engine";
        spec.badge = "SETUP";
        spec.tone = "warn";
        spec.blocks_json = "["
                           "{\"type\":\"status_list\",\"title\":\"配置检查\",\"items\":["
                           "{\"title\":\"DeepSeek API 密钥\",\"detail\":\"尚未在 ~/.config/spinelos/ai_secret.conf 保存密钥\",\"status\":\"warn\",\"badge\":\"未配置\"},"
                           "{\"title\":\"待执行意图\",\"detail\":\"" + json_escape(q) + "\",\"status\":\"info\",\"badge\":\"待处理\"}"
                           "]},"
                           "{\"type\":\"note\",\"text\":\"SpinelOS 采用轻量云端大模型路由架构，不强制下载本地大模型。请前往「系统设置 -> 权限与 AI」填入 DeepSeek API Key，或直接转交外部已连接 MCP 的 Agent 处理。\"}"
                           "]";
        spec.actions = {
            {"open_ai_settings", "前往配置 API Key", "primary", "settings:open:perms"},
            {"handoff", "转交 Task Inbox", "default", "handoff"},
            {"cancel", "关闭", "default", ""}
        };
        spec.handoff_title = q.substr(0, 80);
        spec.handoff_notes = q;
        out_spec = std::move(spec);
        return true;
    }

    std::vector<std::string> effective_paths = paths;
    if (effective_paths.empty()) {
        spinel::context::FilesContextSnapshot fctx;
        if (spinel::context::read_files_context_snapshot(fctx) && !fctx.selected_paths.empty()) {
            effective_paths = fctx.selected_paths;
        }
    }

    auto skills = load_intent_skills();
    IntentSkillSpec skill = select_skill_for_intent(q, effective_paths, skills);

    {
        IntentStreamEvent ev;
        ev.stage = "context";
        ev.skill_id = skill.id;
        ev.model = cfg.model;
        ev.status_text = "匹配技能「" + skill.name + "」· 正在采集系统与桌面安全上下文...";
        emit(ev);
    }

    // Collect only the context explicitly declared by the matched skill.
    std::ostringstream ctx;
    ctx << "{\n  \"query\": \"" << json_escape(q) << "\",\n"
        << "  \"skill\": \"" << json_escape(skill.id) << "\"";
    for (const auto &c : skill.context_collectors) {
        if (c == "desktop") {
            ctx << ",\n  \"desktop\": " << collect_desktop_context_json();
        } else if (c == "doctor") {
            ctx << ",\n  \"doctor\": " << collect_doctor_context_json();
        } else if (c == "home_finder") {
            ctx << ",\n  \"home_files\": " << collect_home_finder_json(28);
        } else if (c == "files_meta" && !effective_paths.empty()) {
            ctx << ",\n  \"selected_paths\": " << collect_paths_meta_json(effective_paths);
        }
    }
    if (!effective_paths.empty()) {
        ctx << ",\n  \"paths_count\": " << effective_paths.size();
    }
    ctx << "\n}";

    {
        IntentStreamEvent ev;
        ev.stage = "context";
        ev.skill_id = skill.id;
        ev.model = cfg.model;
        ev.status_text = "上下文已就绪 · 正在建立 " + cfg.model + " SSE 实时流...";
        emit(ev);
    }

    std::string acc_content;
    std::string acc_reasoning;
    size_t last_blocks = 0;
    auto last_emit_tp = std::chrono::steady_clock::now() - std::chrono::milliseconds(100);

    std::string raw_reply;
    std::string api_err;
    bool api_ok = call_ai_chat_completion_stream(
        cfg,
        skill.system_prompt,
        ctx.str(),
        [&](const std::string &r_chunk, const std::string &c_chunk) {
            if (!r_chunk.empty()) acc_reasoning += r_chunk;
            if (!c_chunk.empty()) acc_content += c_chunk;

            auto now = std::chrono::steady_clock::now();
            std::string pjson = extract_partial_json_object_text(acc_content);
            SurfaceSpec partial;
            size_t blocks_now = 0;
            bool has_partial = (!pjson.empty() && parse_partial_surface_json(pjson, partial, blocks_now));
            if (has_partial) {
                if (partial.source.empty() || partial.source == "SpinelOS") {
                    partial.source = "Intent/" + skill.id + " · " + cfg.model;
                }
                if (partial.badge.empty()) partial.badge = skill.id;
            }

            if (blocks_now > last_blocks || (now - last_emit_tp) >= std::chrono::milliseconds(65)) {
                last_blocks = std::max(last_blocks, blocks_now);
                last_emit_tp = now;
                IntentStreamEvent ev;
                ev.stage = "delta";
                ev.skill_id = skill.id;
                ev.model = cfg.model;
                ev.bytes_received = acc_content.size() + acc_reasoning.size();
                ev.blocks_ready = blocks_now;
                ev.status_text = blocks_now > 0
                    ? ("SSE 流式编译中 · 已就绪 " + std::to_string(blocks_now) + " 个视觉积木")
                    : (acc_reasoning.empty() ? "SSE 实时接收卡片结构..." : "模型深度思考推理中...");
                if (acc_reasoning.size() > 180) {
                    ev.reasoning_tail = "..." + acc_reasoning.substr(acc_reasoning.size() - 180);
                } else {
                    ev.reasoning_tail = acc_reasoning;
                }
                if (has_partial) {
                    ev.partial_surface_json = serialize_surface_json(partial);
                }
                emit(ev);
            }
        },
        raw_reply,
        api_err);

    if (!api_ok) {
        err_out = api_err;
        out_spec = build_handoff_surface_spec(q, "云端大模型调用失败（" + api_err + "），已切换为可转交卡片");
        return true;
    }

    std::string json_text = extract_json_object_text(raw_reply);
    if (json_text.empty()) {
        err_out = "模型输出未包含有效的 Surface JSON";
        out_spec = build_handoff_surface_spec(q, err_out);
        return true;
    }

    SurfaceSpec compiled;
    std::string parse_err;
    if (!parse_and_validate_surface_json(json_text, compiled, parse_err)) {
        err_out = "Surface 校验未通过: " + parse_err;
        out_spec = build_handoff_surface_spec(q, err_out);
        return true;
    }

    if (!skill.allow_batch_plan) {
        compiled.batch_plan_json.clear();
    }
    if (compiled.source.empty() || compiled.source == "SpinelOS") {
        compiled.source = "Intent/" + skill.id + " · " + cfg.model;
    }
    if (compiled.badge.empty()) {
        compiled.badge = skill.id;
    }
    out_spec = std::move(compiled);
    return true;
}

bool dispatch_intent_to_surface(const std::string &query,
                                const std::vector<std::string> &paths,
                                SurfaceSpec &out_spec,
                                std::string &err_out) {
    return dispatch_intent_to_surface_stream(query, paths, nullptr, out_spec, err_out);
}

bool parse_and_validate_batch_plan(const std::string &batch_plan_json,
                                   std::vector<BatchFileOp> &ops_out,
                                   std::string &err_out) {
    ops_out.clear();
    err_out.clear();
    std::string trimmed = trim_copy(batch_plan_json);
    if (trimmed.empty() || trimmed.front() != '[') {
        err_out = "batch_plan 必须是非空 JSON 数组";
        return false;
    }

    std::vector<BatchFileOp> parsed_ops;
    std::string item_err;
    bool ok = json_parse_array_str(trimmed, [&](const std::string &elem) {
        if (!item_err.empty()) return;
        if (parsed_ops.size() >= 100) {
            item_err = "单次批处理操作最多允许 100 项";
            return;
        }
        std::map<std::string, std::string> kv;
        if (!json_parse_flat_object(elem, kv)) {
            item_err = "batch_plan 元素格式无效";
            return;
        }
        BatchFileOp item;
        item.op = trim_copy(kv["op"]);
        item.src = trim_copy(kv["src"]);
        item.dst = trim_copy(kv["dst"]);

        if (item.op != "rename" && item.op != "move" && item.op != "mkdir") {
            item_err = "不支持的批处理操作类型: " + item.op;
            return;
        }
        if (!is_under_allowed_root(item.dst)) {
            item_err = "目标路径超出允许范围($HOME 或 /mnt)或包含非法路径段: " + item.dst;
            return;
        }
        if (item.op != "mkdir") {
            if (!is_under_allowed_root(item.src)) {
                item_err = "源路径超出允许范围($HOME 或 /mnt)或包含非法路径段: " + item.src;
                return;
            }
            if (item.src == item.dst) {
                item_err = "源路径与目标路径相同: " + item.src;
                return;
            }
        }
        parsed_ops.push_back(std::move(item));
    });

    if (!ok) {
        err_out = "batch_plan JSON 数组解析失败";
        return false;
    }
    if (!item_err.empty()) {
        err_out = item_err;
        return false;
    }
    if (parsed_ops.empty()) {
        err_out = "batch_plan 不包含任何可执行操作";
        return false;
    }

    ops_out = std::move(parsed_ops);
    return true;
}

bool execute_file_batch_plan(const std::string &batch_plan_json,
                             std::string &undo_id_out,
                             std::string &summary_out,
                             std::string &err_out) {
    undo_id_out.clear();
    summary_out.clear();
    err_out.clear();

    std::vector<BatchFileOp> ops;
    if (!parse_and_validate_batch_plan(batch_plan_json, ops, err_out)) {
        return false;
    }

    std::vector<BatchFileOp> executed_undo;
    std::error_code ec;
    for (const auto &item : ops) {
        if (item.op == "mkdir") {
            if (fs::exists(item.dst, ec)) continue;
            if (!fs::create_directories(item.dst, ec) || ec) {
                err_out = "创建目录失败: " + item.dst + " (" + ec.message() + ")";
                break;
            }
            executed_undo.push_back({"rmdir", "", item.dst});
        } else {
            if (!fs::exists(item.src, ec)) {
                err_out = "源文件不存在: " + item.src;
                break;
            }
            if (fs::exists(item.dst, ec)) {
                err_out = "目标路径已存在，已拒绝覆盖: " + item.dst;
                break;
            }
            fs::path dst_parent = fs::path(item.dst).parent_path();
            if (!dst_parent.empty() && !fs::exists(dst_parent, ec)) {
                if (!fs::create_directories(dst_parent, ec) || ec) {
                    err_out = "创建父目录失败: " + dst_parent.string();
                    break;
                }
                executed_undo.push_back({"rmdir", "", dst_parent.string()});
            }
            fs::rename(item.src, item.dst, ec);
            if (ec) {
                err_out = "重命名/移动失败: " + item.src + " -> " + item.dst + " (" + ec.message() + ")";
                break;
            }
            executed_undo.push_back({"rename", item.dst, item.src});
        }
    }

    if (!err_out.empty()) {
        // Roll back any already-applied operations on partial failure.
        for (auto it = executed_undo.rbegin(); it != executed_undo.rend(); ++it) {
            std::error_code rec;
            if (it->op == "rmdir") {
                fs::remove(it->dst, rec);
            } else {
                fs::rename(it->src, it->dst, rec);
            }
        }
        return false;
    }

    long long ts = static_cast<long long>(std::time(nullptr));
    static std::atomic<unsigned long long> u_seq{0};
    std::string uid = "undo-" + std::to_string(ts) + "-" +
                      std::to_string(static_cast<long long>(::getpid())) + "-" +
                      std::to_string(u_seq.fetch_add(1) + 1);
    std::ostringstream manifest;
    manifest << "{\"id\":\"" << json_escape(uid) << "\",\"undo_ops\":[";
    for (size_t i = 0; i < executed_undo.size(); ++i) {
        if (i > 0) manifest << ",";
        manifest << "{\"op\":\"" << json_escape(executed_undo[i].op) << "\","
                 << "\"src\":\"" << json_escape(executed_undo[i].src) << "\","
                 << "\"dst\":\"" << json_escape(executed_undo[i].dst) << "\"}";
    }
    manifest << "]}";

    fs::path ufile = fs::path(batch_undo_dir()) / (uid + ".json");
    if (!write_secure_file(ufile.string(), manifest.str(), 0600)) {
        err_out = "文件操作已完成，但写入撤销清单失败";
        return false;
    }

    undo_id_out = uid;
    summary_out = "已完成 " + std::to_string(ops.size()) + " 项文件操作（撤销 ID: " + uid + "）";
    return true;
}

bool undo_last_file_batch(const std::string &undo_id,
                          std::string &summary_out,
                          std::string &err_out) {
    summary_out.clear();
    err_out.clear();

    std::error_code ec;
    fs::path dir(batch_undo_dir());
    fs::path target_file;

    std::string uid = trim_copy(undo_id);
    if (!uid.empty()) {
        if (!is_valid_surface_id(uid)) {
            err_out = "无效的撤销 ID";
            return false;
        }
        target_file = dir / (uid + ".json");
    } else if (fs::exists(dir, ec) && fs::is_directory(dir, ec)) {
        std::vector<fs::path> manifests;
        for (const auto &e : fs::directory_iterator(dir, ec)) {
            if (e.is_regular_file(ec) && e.path().extension() == ".json") {
                manifests.push_back(e.path());
            }
        }
        std::sort(manifests.begin(), manifests.end());
        if (!manifests.empty()) {
            target_file = manifests.back();
        }
    }

    if (target_file.empty() || !fs::exists(target_file, ec)) {
        err_out = "未找到可撤销的文件批处理记录";
        return false;
    }

    std::string raw = read_whole_file(target_file.string(), 256 * 1024);
    std::string ops_raw;
    json_parse_object_str(raw, [&](const std::string &k, const std::string &, const std::string &r) {
        if (k == "undo_ops" && !r.empty() && r.front() == '[') ops_raw = r;
    });
    if (ops_raw.empty()) {
        err_out = "撤销记录格式无效";
        return false;
    }

    std::vector<BatchFileOp> undo_ops;
    json_parse_array_str(ops_raw, [&](const std::string &elem) {
        std::map<std::string, std::string> kv;
        if (!json_parse_flat_object(elem, kv)) return;
        undo_ops.push_back({trim_copy(kv["op"]), trim_copy(kv["src"]), trim_copy(kv["dst"])});
    });

    size_t reverted = 0;
    for (auto it = undo_ops.rbegin(); it != undo_ops.rend(); ++it) {
        std::error_code rec;
        if (it->op == "rmdir") {
            if (!is_under_allowed_root(it->dst)) continue;
            fs::remove(it->dst, rec);
            ++reverted;
        } else if (it->op == "rename") {
            if (!is_under_allowed_root(it->src) || !is_under_allowed_root(it->dst)) {
                err_out = "撤销路径校验失败";
                return false;
            }
            if (fs::exists(it->src, rec)) {
                fs::rename(it->src, it->dst, rec);
                if (rec) {
                    err_out = "撤销失败: " + rec.message();
                    return false;
                }
                ++reverted;
            }
        }
    }

    fs::remove(target_file, ec);
    summary_out = "已撤销 " + std::to_string(reverted) + " 步文件变更";
    return true;
}

}  // namespace spinel::ai
