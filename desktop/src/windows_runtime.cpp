#include "windows_runtime.hpp"
#include "process_task.hpp"
#include "common.hpp"

bool windows_runtime_command(const std::vector<std::string> &args, std::string &output,
                             GError **error, GCancellable *cancel, unsigned timeout_ms) {
    output.clear();
    spinel::process::Options options;
    options.argv = {"spinel-windows"};
    options.argv.insert(options.argv.end(), args.begin(), args.end());
    options.cancel = cancel; options.timeout_ms = timeout_ms;
    options.output_limit = 4 * 1024 * 1024;
    auto result = spinel::process::run(options);
    if (!result.ok()) {
        using spinel::process::Outcome;
        const auto code = result.outcome == Outcome::Cancelled ? G_IO_ERROR_CANCELLED :
            result.outcome == Outcome::TimedOut ? G_IO_ERROR_TIMED_OUT :
            result.outcome == Outcome::SpawnFailed ? result.error_code : G_IO_ERROR_FAILED;
        const auto message = result.outcome == Outcome::TimedOut ? "兼容环境查询超时，请稍后重试。" :
            result.outcome == Outcome::OutputLimit ? "兼容环境查询输出过大，已停止读取。" :
            !result.err.empty() ? result.err : !result.out.empty() ? result.out : result.message;
        g_set_error_literal(error, G_IO_ERROR, code, message.c_str());
        return false;
    }
    if (!result.err.empty()) append_app_log("[Windows Runtime] " + result.err);
    output = std::move(result.out);
    return true;
}
