#pragma once

#include "ai/surface_spec.hpp"

#include <functional>
#include <string>
#include <vector>

namespace spinel::ai {

struct AiEngineConfig {
    bool enabled = false;
    std::string preset = "deepseek";        // "deepseek" | "deepseek-reasoner" | "custom"
    std::string api_base = "https://api.deepseek.com";
    std::string model = "deepseek-chat";
    std::string api_key;                    // Stored exclusively in ai_secret.conf (mode 0600)
    int timeout_ms = 25000;
};

struct IntentSkillSpec {
    std::string id;
    std::string name;
    std::string description;
    std::vector<std::string> keywords;
    std::vector<std::string> context_collectors;  // "desktop" | "doctor" | "home_finder" | "files_meta"
    bool allow_batch_plan = false;
    std::string handoff_recommended_for;
    std::string system_prompt;
    std::string source_path;                // "builtin" or filesystem path
};

struct BatchFileOp {
    std::string op;   // "rename" | "move" | "mkdir"
    std::string src;
    std::string dst;
};

struct IntentStreamEvent {
    std::string stage;                 // "context" | "delta" | "done" | "error"
    std::string status_text;
    std::string skill_id;
    std::string model;
    std::string reasoning_tail;
    std::string partial_surface_json;  // Validated partial Surface JSON as blocks stream in
    size_t bytes_received = 0;
    size_t blocks_ready = 0;
};

using IntentStreamCallback = std::function<void(const IntentStreamEvent &)>;
using ChatDeltaCallback = std::function<void(const std::string &reasoning_chunk, const std::string &content_chunk)>;

std::string ai_engine_conf_path();
std::string ai_secret_conf_path();
std::string batch_undo_dir();

AiEngineConfig load_ai_engine_config();
bool save_ai_engine_config(const AiEngineConfig &cfg, bool update_api_key, std::string &err_out);
std::string mask_api_key(const std::string &key);
std::string serialize_ai_engine_state_json(const AiEngineConfig &cfg, const std::vector<IntentSkillSpec> &skills);

/// Load declarative skills from user, system, workspace directories plus built-in defaults.
std::vector<IntentSkillSpec> load_intent_skills();
IntentSkillSpec select_skill_for_intent(const std::string &query,
                                        const std::vector<std::string> &paths,
                                        const std::vector<IntentSkillSpec> &skills);

/// Safe read-only context collectors (home recent/large files, selected paths metadata).
std::string collect_home_finder_json(size_t max_items = 32);
std::string collect_paths_meta_json(const std::vector<std::string> &paths);

/// Extract pure JSON object substring from LLM output (handles ```json fences or surrounding text).
std::string extract_json_object_text(const std::string &raw_text);

/// Extract partial JSON object prefix while output is still streaming over SSE.
std::string extract_partial_json_object_text(const std::string &raw_text);

/// Parse one SSE `data: {...}` payload line from OpenAI-compatible streaming completions.
bool parse_sse_data_line(const std::string &data_payload,
                         std::string &reasoning_delta_out,
                         std::string &content_delta_out,
                         bool &is_done_out);

/// Call OpenAI-compatible /v1/chat/completions endpoint via libcurl (respecting active proxy settings).
bool call_ai_chat_completion(const AiEngineConfig &cfg,
                             const std::string &system_prompt,
                             const std::string &user_prompt,
                             std::string &content_out,
                             std::string &err_out);

/// Call OpenAI-compatible /v1/chat/completions with SSE (`stream:true`) and invoke `on_delta` per chunk.
bool call_ai_chat_completion_stream(const AiEngineConfig &cfg,
                                    const std::string &system_prompt,
                                    const std::string &user_prompt,
                                    const ChatDeltaCallback &on_delta,
                                    std::string &content_out,
                                    std::string &err_out);

/// Lightweight connectivity probe using the configured endpoint & key.
bool test_ai_engine_connection(const AiEngineConfig &cfg, std::string &detail_out);

/// Build a demonstration Ephemeral Surface card (for Settings preview & UI verification).
SurfaceSpec build_demo_surface_spec();

/// Build a handoff/escalation Surface when user asks to delegate to Task Inbox / DeepSeekHarness.
SurfaceSpec build_handoff_surface_spec(const std::string &query, const std::string &reason);

/// Compile natural-language intent (+ optional file paths) into a validated Ephemeral Surface with live SSE progress.
bool dispatch_intent_to_surface_stream(const std::string &query,
                                       const std::vector<std::string> &paths,
                                       const IntentStreamCallback &on_event,
                                       SurfaceSpec &out_spec,
                                       std::string &err_out);

/// Compile natural-language intent (+ optional file paths) into a validated Ephemeral Surface.
/// Falls back cleanly to a guided config / Task Inbox handoff Surface if API key is missing or endpoint fails.
bool dispatch_intent_to_surface(const std::string &query,
                                const std::vector<std::string> &paths,
                                SurfaceSpec &out_spec,
                                std::string &err_out);

/// Parse & strictly validate a `batch_plan` JSON array; paths must stay within $HOME or /mnt without `..`.
bool parse_and_validate_batch_plan(const std::string &batch_plan_json,
                                   std::vector<BatchFileOp> &ops_out,
                                   std::string &err_out);

/// Execute a validated batch plan atomically per item and persist an undo manifest under batch_undo_dir().
bool execute_file_batch_plan(const std::string &batch_plan_json,
                             std::string &undo_id_out,
                             std::string &summary_out,
                             std::string &err_out);

/// Reverse the specified (or latest if empty) batch execution using its undo manifest.
bool undo_last_file_batch(const std::string &undo_id,
                          std::string &summary_out,
                          std::string &err_out);

}  // namespace spinel::ai
