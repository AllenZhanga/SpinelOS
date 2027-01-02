#pragma once

#include <string>

namespace spinel::ai {

struct LlmClientConfig {
    std::string api_base = "https://api.deepseek.com";
    std::string model = "deepseek-chat";
    std::string api_key;
    int timeout_ms = 12000;
};

struct AiEngineConfig {
    bool enabled = true;
    std::string preset = "deepseek";
    std::string api_base = "https://api.deepseek.com";
    std::string model = "deepseek-chat";
    std::string api_key;
    int timeout_ms = 15000;
};

/// Resolve `$XDG_CONFIG_HOME/spinelos` (fallback `~/.config/spinelos`).
std::string spinel_ai_config_dir();

/// Normalize OpenAI-compatible base URL into `/.../chat/completions`.
std::string build_openai_completions_url(const std::string &api_base);

/// Load `ai_engine.conf`, `ai_secret.conf` (or `SPINEL_AI_*_PATH`), and `DEEPSEEK_API_KEY`.
LlmClientConfig load_llm_client_config();

/// Load/save/test/serialize the user-configurable AI model settings used by Voice Polish & Micro-AI tools.
AiEngineConfig load_ai_engine_config();
bool save_ai_engine_config(const AiEngineConfig &cfg, bool write_api_key, std::string &error_out);
std::string serialize_ai_engine_state_json(const AiEngineConfig &cfg);
bool test_ai_engine_connection(const AiEngineConfig &cfg, std::string &msg_out);

/// Call OpenAI-compatible `/v1/chat/completions` respecting SpinelOS/GSettings proxy configuration.
bool call_openai_chat_simple(const LlmClientConfig &cfg,
                             const std::string &system_prompt,
                             const std::string &user_prompt,
                             int max_tokens,
                             std::string &out_content,
                             std::string &out_err);

}  // namespace spinel::ai
