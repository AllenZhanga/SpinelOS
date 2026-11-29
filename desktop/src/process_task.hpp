#pragma once
#include <gio/gio.h>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace spinel::process {
enum class Outcome { Success, SpawnFailed, Failed, Cancelled, TimedOut, OutputLimit, IoError };
struct Result {
    Outcome outcome = Outcome::SpawnFailed;
    int exit_code = -1, signal = 0, error_code = G_IO_ERROR_FAILED;
    std::string out, err, message;
    bool ok() const { return outcome == Outcome::Success; }
};
struct Options {
    std::vector<std::string> argv;
    std::vector<std::pair<std::string, std::string>> environment;
    std::vector<std::string> unset_environment;
    std::string directory;
    std::string input; // Written asynchronously, then stdin is closed. Never logged.
    unsigned timeout_ms = 5000; // 0: protected mutation; finish at a business-defined safe boundary.
    std::size_t output_limit = 256 * 1024; // Per stream; callbacks receive bounded chunks.
    bool keep_output_tail = false; // Progress tasks keep draining rather than fail on overflow.
    bool own_process_group = false; // Also stop this task's process group on timeout/cancellation.
    GCancellable *cancel = nullptr; // Queries cancel; mutating tasks may have no cancellation.
    GApplication *application = nullptr; // Optional hold until child and output have completed.
};
using Output = std::function<void(bool stderr_stream, const std::string &chunk)>;
using Done = std::function<void(Result)>;
// Call on a thread with a running GLib context. Task owns the child and streams;
// dropping a view does not cancel it. Callbacks run on the initiating context.
bool start(const Options &options, Output output, Done done, GError **error = nullptr);
// For worker threads/CLI only. Uses the same runner with a private context.
Result run(const Options &options, Output output = {});
}
