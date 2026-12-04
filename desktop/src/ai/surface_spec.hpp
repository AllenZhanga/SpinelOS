#pragma once

#include <string>
#include <utility>
#include <vector>

namespace spinel::ai {

struct SurfaceActionSpec {
    std::string id;
    std::string label;
    std::string tone = "default";  // "primary" | "default" | "danger"
    std::string cmd;               // Optional whitelisted host IPC or internal op (e.g. "handoff")
};

struct SurfaceSpec {
    std::string id;
    std::string title;
    std::string subtitle;
    std::string source = "SpinelOS";
    std::string badge;
    std::string tone = "info";     // "info" | "ok" | "warn" | "danger"
    std::string blocks_json = "[]";
    std::vector<SurfaceActionSpec> actions;
    std::string handoff_title;
    std::string handoff_notes;
    std::string batch_plan_json;   // Optional structured batch file operations plan
    std::string sandbox_merge_json;  // Optional JSON array of sandbox rel_paths for merge-back
    int timeout_ms = 120000;
    bool async = false;
};

struct SurfaceResolveResult {
    std::string id;
    std::string state = "pending";  // "pending" | "submitted" | "cancelled" | "timeout"
    std::string action_id;
    std::string values_json = "{}";
};

/// Resolve runtime directory for ephemeral surface payloads ($XDG_RUNTIME_DIR/spinelos/surfaces).
std::string surface_dir();

/// Validate surface identifier (`[A-Za-z0-9_-]{1,64}`).
bool is_valid_surface_id(const std::string &id);

/// Generate a fresh unique surface ID.
std::string generate_surface_id();

/// Allow only curated, safe host actions triggered directly from an Ephemeral Surface button.
bool is_safe_surface_ipc_cmd(const std::string &cmd);

/// Parse and strictly validate a declarative Ephemeral Surface JSON payload.
bool parse_and_validate_surface_json(const std::string &raw_json,
                                     SurfaceSpec &out_spec,
                                     std::string &err_out);

/// Progressively parse a partial / still-streaming Ephemeral Surface JSON prefix.
/// Extracts already-complete metadata and any complete `blocks` / `actions` items.
bool parse_partial_surface_json(const std::string &partial_json,
                                SurfaceSpec &out_partial,
                                size_t &blocks_count_out);

/// Serialize validated SurfaceSpec back into canonical JSON for UI rendering and persistence.
std::string serialize_surface_json(const SurfaceSpec &spec);

/// Persist surface JSON under `surface_dir()` with mode 0600.
bool write_surface_file(const SurfaceSpec &spec, std::string &path_out);

/// Read persisted surface JSON for `surface_id`.
bool read_surface_file(const std::string &surface_id, std::string &raw_json_out);

/// Remove persisted surface file.
void remove_surface_file(const std::string &surface_id);

}  // namespace spinel::ai
