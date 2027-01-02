#include "ai/llm_http.hpp"
#include "ai/json_util.hpp"
#include "common.hpp"

#include <curl/curl.h>
#include <sys/stat.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>

namespace spinel::ai {

namespace {

std::once_flag g_llm_curl_init_once;

void ensure_curl_global_init() {
    std::call_once(g_llm_curl_init_once, []() { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

size_t llm_curl_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    auto *buf = static_cast<std::string *>(userdata);
    size_t total = size * nmemb;
    if (buf->size() + total > 512 * 1024) return 0;
    buf->append(ptr, total);
    return total;
}

bool is_private_or_loopback_http_host(const std::string &host) {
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
    return false;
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
        std::string hostport = (slash == std::string::npos) ? rest : rest.substr(0, slash);
        std::string host = hostport;
        if (!host.empty() && host.front() == '[') {
            std::size_t rb = host.find(']');
            if (rb != std::string::npos) host = host.substr(0, rb + 1);
        } else {
            std::size_t col = host.find(':');
            if (col != std::string::npos) host = host.substr(0, col);
        }
        return !host.empty() && is_private_or_loopback_http_host(host);
    }
    return false;
}

std::string resolve_conf_file(const char *env_var, const char *filename) {
    if (const char *ov = std::getenv(env_var); ov && *ov) {
        return ov;
    }
    return spinel_ai_config_dir() + "/" + filename;
}

std::string extract_completion_content(const std::string &resp_str) {
    std::string choices_raw;
    json_parse_object_str(resp_str, [&](const std::string &k, const std::string &, const std::string &raw) {
        if (k == "choices" && !raw.empty() && raw.front() == '[') choices_raw = raw;
    });
    std::string content;
    bool got = false;
    if (!choices_raw.empty()) {
        json_parse_array_str(choices_raw, [&](const std::string &el) {
            if (got) return;
            std::string msg_raw;
            json_parse_object_str(el, [&](const std::string &k, const std::string &, const std::string &raw) {
                if (k == "message" && !raw.empty() && raw.front() == '{') msg_raw = raw;
            });
            if (!msg_raw.empty()) {
                json_parse_object_str(msg_raw, [&](const std::string &mk, const std::string &mv, const std::string &) {
                    if (mk == "content") {
                        content = mv;
                        got = true;
                    }
                });
            }
        });
    }
    return content;
}

}  // namespace

std::string spinel_ai_config_dir() {
    const char *xdg = std::getenv("XDG_CONFIG_HOME");
    std::string base = (xdg && *xdg) ? std::string(xdg) : (home_dir() + "/.config");
    return base + "/spinelos";
}

std::string build_openai_completions_url(const std::string &api_base) {
    std::string base = trim_copy(api_base);
    while (!base.empty() && base.back() == '/') base.pop_back();
    if (base.empty()) base = "https://api.deepseek.com";
    if (base.size() >= 17 && base.compare(base.size() - 17, 17, "/chat/completions") == 0) return base;
    if (base.size() >= 3 && base.compare(base.size() - 3, 3, "/v1") == 0) return base + "/chat/completions";
    return base + "/v1/chat/completions";
}

LlmClientConfig load_llm_client_config() {
    LlmClientConfig cfg;
    auto read_kv = [](const std::string &p, auto cb) {
        std::ifstream ifs(p);
        std::string line;
        while (std::getline(ifs, line)) {
            auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            cb(trim_copy(line.substr(0, eq)), trim_copy(line.substr(eq + 1)));
        }
    };
    read_kv(resolve_conf_file("SPINEL_AI_CONF_PATH", "ai_engine.conf"),
            [&](const std::string &k, const std::string &v) {
                if (k == "api_base" && !v.empty()) cfg.api_base = v;
                else if (k == "model" && !v.empty()) cfg.model = v;
                else if (k == "timeout_ms") {
                    long long t = std::strtoll(v.c_str(), nullptr, 10);
                    if (t >= 3000 && t <= 120000) cfg.timeout_ms = static_cast<int>(t);
                }
            });
    read_kv(resolve_conf_file("SPINEL_AI_SECRET_PATH", "ai_secret.conf"),
            [&](const std::string &k, const std::string &v) {
                if (k == "api_key" && !v.empty()) cfg.api_key = v;
            });
    if (cfg.api_key.empty()) {
        if (const char *ek = std::getenv("DEEPSEEK_API_KEY"); ek && *ek) {
            cfg.api_key = trim_copy(ek);
        }
    }
    return cfg;
}

AiEngineConfig load_ai_engine_config() {
    AiEngineConfig cfg;
    auto read_kv = [](const std::string &p, auto cb) {
        std::ifstream ifs(p);
        std::string line;
        while (std::getline(ifs, line)) {
            auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            cb(trim_copy(line.substr(0, eq)), trim_copy(line.substr(eq + 1)));
        }
    };
    read_kv(resolve_conf_file("SPINEL_AI_CONF_PATH", "ai_engine.conf"),
            [&](const std::string &k, const std::string &v) {
                if (k == "enabled") cfg.enabled = (v == "true" || v == "1");
                else if (k == "preset" && !v.empty()) cfg.preset = v;
                else if (k == "api_base" && !v.empty()) cfg.api_base = v;
                else if (k == "model" && !v.empty()) cfg.model = v;
                else if (k == "timeout_ms") {
                    long long t = std::strtoll(v.c_str(), nullptr, 10);
                    if (t >= 3000 && t <= 120000) cfg.timeout_ms = static_cast<int>(t);
                }
            });
    read_kv(resolve_conf_file("SPINEL_AI_SECRET_PATH", "ai_secret.conf"),
            [&](const std::string &k, const std::string &v) {
                if (k == "api_key" && !v.empty()) cfg.api_key = v;
            });
    if (cfg.api_key.empty()) {
        if (const char *ek = std::getenv("DEEPSEEK_API_KEY"); ek && *ek) {
            cfg.api_key = trim_copy(ek);
        }
    }
    return cfg;
}

bool save_ai_engine_config(const AiEngineConfig &cfg, bool write_api_key, std::string &error_out) {
    if (!is_valid_http_url(cfg.api_base)) {
        error_out = "API Base URL 无效（公网须使用 https://，本地服务允许 http://localhost 或局域网地址）";
        return false;
    }
    std::string conf_path = resolve_conf_file("SPINEL_AI_CONF_PATH", "ai_engine.conf");
    std::string secret_path = resolve_conf_file("SPINEL_AI_SECRET_PATH", "ai_secret.conf");
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(conf_path).parent_path(), ec);

    {
        std::ofstream ofs(conf_path, std::ios::trunc);
        if (!ofs.is_open()) {
            error_out = "无法写入 " + conf_path;
            return false;
        }
        ofs << "enabled=" << (cfg.enabled ? "true" : "false") << "\n"
            << "preset=" << cfg.preset << "\n"
            << "api_base=" << cfg.api_base << "\n"
            << "model=" << cfg.model << "\n"
            << "timeout_ms=" << std::clamp(cfg.timeout_ms, 3000, 120000) << "\n";
    }
    if (write_api_key) {
        std::filesystem::create_directories(std::filesystem::path(secret_path).parent_path(), ec);
        std::ofstream sofs(secret_path, std::ios::trunc);
        if (!sofs.is_open()) {
            error_out = "无法写入密钥文件 " + secret_path;
            return false;
        }
        sofs << "api_key=" << trim_copy(cfg.api_key) << "\n";
        sofs.close();
        ::chmod(secret_path.c_str(), 0600);
    }
    return true;
}

std::string serialize_ai_engine_state_json(const AiEngineConfig &cfg) {
    bool has_key = !trim_copy(cfg.api_key).empty();
    std::string masked;
    if (has_key) {
        std::string k = trim_copy(cfg.api_key);
        masked = (k.size() > 8) ? (k.substr(0, 4) + "••••" + k.substr(k.size() - 4)) : "••••";
    }
    std::ostringstream oss;
    oss << "{"
        << "\"enabled\":" << (cfg.enabled ? "true" : "false") << ","
        << "\"preset\":\"" << json_escape(cfg.preset) << "\","
        << "\"api_base\":\"" << json_escape(cfg.api_base) << "\","
        << "\"model\":\"" << json_escape(cfg.model) << "\","
        << "\"timeout_ms\":" << cfg.timeout_ms << ","
        << "\"has_api_key\":" << (has_key ? "true" : "false") << ","
        << "\"api_key_masked\":\"" << json_escape(masked) << "\","
        << "\"skills\":[]"
        << "}";
    return oss.str();
}

bool test_ai_engine_connection(const AiEngineConfig &cfg, std::string &msg_out) {
    LlmClientConfig lcfg;
    lcfg.api_base = cfg.api_base;
    lcfg.model = cfg.model;
    lcfg.api_key = cfg.api_key;
    lcfg.timeout_ms = std::clamp(cfg.timeout_ms, 5000, 30000);
    std::string content, err;
    if (!call_openai_chat_simple(lcfg, "Reply with OK.", "ping", 32, content, err)) {
        msg_out = err;
        return false;
    }
    msg_out = "模型连接测试成功 (" + cfg.model + ")";
    return true;
}

bool call_openai_chat_simple(const LlmClientConfig &cfg,
                             const std::string &system_prompt,
                             const std::string &user_prompt,
                             int max_tokens,
                             std::string &out_content,
                             std::string &out_err) {
    out_content.clear();
    out_err.clear();
    std::string key = trim_copy(cfg.api_key);
    if (key.empty()) {
        out_err = "请先在「设置 → 权限与安全」配置 DeepSeek API Key";
        return false;
    }
    if (!is_valid_http_url(cfg.api_base)) {
        out_err = "API Base 地址无效";
        return false;
    }

    ensure_curl_global_init();
    CURL *curl = curl_easy_init();
    if (!curl) {
        out_err = "CURL 初始化失败";
        return false;
    }

    std::string url = build_openai_completions_url(cfg.api_base);
    std::ostringstream body;
    body << "{\"model\":\"" << json_escape(cfg.model) << "\","
         << "\"messages\":["
         << "{\"role\":\"system\",\"content\":\"" << json_escape(system_prompt) << "\"},"
         << "{\"role\":\"user\",\"content\":\"" << json_escape(user_prompt) << "\"}"
         << "]";
    if (cfg.model != "deepseek-reasoner") {
        body << ",\"temperature\":0.2";
    }
    body << ",\"max_tokens\":" << std::clamp(max_tokens, 32, 4096) << "}";
    std::string req_str = body.str();
    std::string resp_str;

    struct curl_slist *hdrs = nullptr;
    hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
    std::string auth = "Authorization: Bearer " + key;
    hdrs = curl_slist_append(hdrs, auth.c_str());

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, req_str.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(req_str.size()));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, llm_curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp_str);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, static_cast<long>(std::clamp(cfg.timeout_ms, 3000, 120000)));
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 5000L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "SpinelOS-AgentCtl/1.0");

    // Respect active SpinelOS / GSettings proxy configuration so proxied environments work consistently.
    std::string http_p, socks_p, no_p;
    if (resolve_active_proxy_fields(http_p, socks_p, no_p)) {
        std::string proxy = !http_p.empty() ? http_p : socks_p;
        if (!proxy.empty()) curl_easy_setopt(curl, CURLOPT_PROXY, proxy.c_str());
        if (!no_p.empty()) curl_easy_setopt(curl, CURLOPT_NOPROXY, no_p.c_str());
    }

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

    out_content = extract_completion_content(resp_str);
    if (trim_copy(out_content).empty()) {
        out_err = "模型响应为空";
        return false;
    }
    return true;
}

}  // namespace spinel::ai
