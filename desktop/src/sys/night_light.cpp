#include "system_control.hpp"
#include "common.hpp"
#include "native_shell.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace fs = std::filesystem;

namespace {

pid_t g_wlsunset_pid = -1;

fs::path night_light_conf_path() {
    return fs::path(home_dir()) / ".config/spinelos/night_light.conf";
}

void kill_wlsunset_processes() {
    if (g_wlsunset_pid > 0) {
        ::kill(g_wlsunset_pid, SIGTERM);
        ::waitpid(g_wlsunset_pid, nullptr, WNOHANG);
        g_wlsunset_pid = -1;
    }
    if (has_executable("pkill")) {
        std::string out;
        int rc = 0;
        run_argv_capture({"pkill", "-x", "wlsunset"}, out, rc);
    }
}

}  // namespace

NightLightConfig load_night_light_config() {
    NightLightConfig cfg;
    std::ifstream ifs(night_light_conf_path());
    if (!ifs.is_open()) return cfg;
    std::string line;
    while (std::getline(ifs, line)) {
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim_copy(line.substr(0, eq));
        std::string v = trim_copy(line.substr(eq + 1));
        if (k == "enabled") cfg.enabled = (v == "true" || v == "1");
        else if (k == "temp_k") cfg.temp_k = std::clamp(std::atoi(v.c_str()), 2500, 6500);
    }
    return cfg;
}

bool save_night_light_config(const NightLightConfig &cfg) {
    int temp = std::clamp(cfg.temp_k, 2500, 6500);
    std::ostringstream oss;
    oss << "enabled=" << (cfg.enabled ? "true" : "false") << "\n"
        << "temp_k=" << temp << "\n";
    return write_text_file(night_light_conf_path().string(), oss.str());
}

void apply_night_light_config(const NightLightConfig &cfg) {
    const char *isolated = std::getenv("SPINEL_TEST_ISOLATED");
    if (isolated && *isolated == '1') return;

    kill_wlsunset_processes();
    if (!cfg.enabled) return;
    if (!has_executable("wlsunset")) {
        append_app_log("[NightLight] 未找到 wlsunset，请先安装 wlsunset 软件包");
        return;
    }
    int low_k = std::clamp(cfg.temp_k, 2500, 6400);
    int high_k = low_k + 1;
    std::string low_s = std::to_string(low_k);
    std::string high_s = std::to_string(high_k);

    pid_t pid = ::fork();
    if (pid == 0) {
        ::prctl(PR_SET_PDEATHSIG, SIGTERM);
        int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            ::dup2(devnull, STDOUT_FILENO);
            ::dup2(devnull, STDERR_FILENO);
            if (devnull > 2) ::close(devnull);
        }
        ::execlp("wlsunset", "wlsunset", "-t", low_s.c_str(), "-T", high_s.c_str(), nullptr);
        _exit(127);
    }
    if (pid > 0) {
        g_wlsunset_pid = pid;
    }
}

void toggle_night_light(AppState *state) {
    NightLightConfig cfg = load_night_light_config();
    cfg.enabled = !cfg.enabled;
    save_night_light_config(cfg);
    apply_night_light_config(cfg);
    append_app_log(std::string("[NightLight] 护眼夜览已") + (cfg.enabled ? "开启" : "关闭") +
                   " (" + std::to_string(cfg.temp_k) + "K)");
    native_shell_sync_perf(state);
}

void set_night_light_temp(AppState *state, int temp_k) {
    NightLightConfig cfg = load_night_light_config();
    cfg.temp_k = std::clamp(temp_k, 2500, 6400);
    cfg.enabled = true;
    save_night_light_config(cfg);
    apply_night_light_config(cfg);
    native_shell_sync_perf(state);
}

void stop_night_light_daemon() {
    kill_wlsunset_processes();
}
