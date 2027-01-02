#include "installer.hpp"
#include "common.hpp"
#include "process_task.hpp"
#include "widget_task.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

struct InstallConfig {
    std::string mode = "disk";
    std::string disk;
    std::string root_part;
    std::string efi_part;
    std::string fs = "ext4";
    std::string username;
    std::string hostname;
    std::string timezone;
    std::string autologin = "false";
    std::string os_prober = "false";
    std::string password;
};

struct InstallerEnvSnapshot {
    bool is_live = false;
    bool is_uefi = false;
    std::string boot_disk;
    std::string lsblk_json = "null";
};

void emit_installer_line(AppState *state, const std::string &raw_line) {
    if (!state || state->shutting_down.load() || !state->installer_view) return;
    std::string line = raw_line;
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
        line.pop_back();
    }
    if (line.empty()) return;

    constexpr const char *kProgressPrefix = "@@PROGRESS:";
    if (line.rfind(kProgressPrefix, 0) == 0) {
        std::string rest = line.substr(std::strlen(kProgressPrefix));
        auto colon = rest.find(':');
        if (colon != std::string::npos) {
            int pct = std::atoi(rest.substr(0, colon).c_str());
            std::string label = rest.substr(colon + 1);
            std::ostringstream js;
            js << "window.__spinelInstallerProgress && window.__spinelInstallerProgress("
               << pct << ",\"" << json_escape(label) << "\");";
            eval_js(state->installer_view, js.str());
            return;
        }
    }

    std::ostringstream js;
    js << "window.__spinelInstallerLog && window.__spinelInstallerLog(\"" << json_escape(line) << "\");";
    eval_js(state->installer_view, js.str());
}

void emit_installer_done(AppState *state, int exit_code) {
    if (!state) return;
    state->install_running.store(false);
    if (state->shutting_down.load() || !state->installer_view) return;
    std::ostringstream js;
    js << "window.__spinelInstallerDone && window.__spinelInstallerDone(" << exit_code << ");";
    eval_js(state->installer_view, js.str());
}

void fail_installer_start(AppState *state, const std::string &err) {
    emit_installer_line(state, "[ERROR] " + err);
    emit_installer_done(state, 1);
}

bool is_valid_disk(const std::string &s) {
    if (s.rfind("/dev/", 0) != 0 || s.size() <= 5 || s.find("..") != std::string::npos) return false;
    for (size_t i = 5; i < s.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (!std::isalnum(c) && c != '_' && c != '-' && c != '/') return false;
    }
    return true;
}

bool is_valid_username(const std::string &s) {
    if (s.empty() || s.size() > 31) return false;
    unsigned char first = static_cast<unsigned char>(s[0]);
    if (!(std::islower(first) || first == '_')) return false;
    for (char ch : s) {
        unsigned char c = static_cast<unsigned char>(ch);
        if (!std::islower(c) && !std::isdigit(c) && c != '_' && c != '-') return false;
    }
    static const char *const kReserved[] = {
        "root", "daemon", "bin", "sys", "sync", "games", "man", "lp", "mail", "news",
        "uucp", "proxy", "www-data", "backup", "list", "irc", "nobody", "dbus", "http",
        "ftp", "polkitd", "greeter", "avahi", "colord", "geoclue", "gdm", "lightdm",
        "sddm", "sshd", "tss", "rtkit", "pipewire", "flatpak", "nm-openvpn", "spinel-relay"
    };
    for (const char *r : kReserved) {
        if (s == r) return false;
    }
    if (s.rfind("systemd-", 0) == 0) return false;
    return true;
}

bool is_valid_hostname(const std::string &s) {
    if (s.empty() || s.size() > 63) return false;
    if (!std::isalnum(static_cast<unsigned char>(s[0]))) return false;
    for (char ch : s) {
        unsigned char c = static_cast<unsigned char>(ch);
        if (!std::isalnum(c) && c != '-') return false;
    }
    return true;
}

bool is_valid_timezone(const std::string &s) {
    if (s.empty() || s.size() > 64 || s.find("..") != std::string::npos) return false;
    for (char ch : s) {
        unsigned char c = static_cast<unsigned char>(ch);
        if (!std::isalnum(c) && c != '/' && c != '_' && c != '-' && c != '+') return false;
    }
    return true;
}

InstallConfig parse_install_payload(const std::string &payload) {
    InstallConfig cfg;
    auto lines = split_lines(payload);
    for (size_t i = 1; i < lines.size(); ++i) {
        const auto &line = lines[i];
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        std::string val = line.substr(eq + 1);
        if (key == "mode") cfg.mode = (val == "partition" ? "partition" : "disk");
        else if (key == "disk") cfg.disk = val;
        else if (key == "root_part") cfg.root_part = val;
        else if (key == "efi_part") cfg.efi_part = val;
        else if (key == "fs") cfg.fs = (val == "btrfs" ? "btrfs" : "ext4");
        else if (key == "username") cfg.username = val;
        else if (key == "hostname") cfg.hostname = val;
        else if (key == "timezone") cfg.timezone = val;
        else if (key == "autologin") cfg.autologin = (val == "true" ? "true" : "false");
        else if (key == "os_prober") cfg.os_prober = (val == "true" ? "true" : "false");
        else if (key == "password") cfg.password = val;
    }
    return cfg;
}

}  // namespace

void push_installer_env(AppState *state) {
    if (!state || !state->installer_view) return;
    spinel::ui::widget_task<InstallerEnvSnapshot>(
        GTK_WIDGET(state->installer_view),
        [](GCancellable *cancel, GError **) -> InstallerEnvSnapshot * {
            auto *snap = new InstallerEnvSnapshot();
            snap->is_live = is_live_iso_env();
            snap->is_uefi = fs::exists("/sys/firmware/efi/efivars");

            spinel::process::Options findmnt_opts;
            findmnt_opts.argv = {"findmnt", "-n", "-o", "SOURCE", "/run/archiso/bootmnt"};
            findmnt_opts.timeout_ms = 3000;
            findmnt_opts.cancel = cancel;
            auto findmnt_res = spinel::process::run(findmnt_opts);
            std::string boot_src = findmnt_res.ok() ? trim_copy(findmnt_res.out) : "";
            if (!boot_src.empty() && !g_cancellable_is_cancelled(cancel)) {
                spinel::process::Options pk_opts;
                pk_opts.argv = {"lsblk", "-no", "PKNAME", boot_src};
                pk_opts.timeout_ms = 3000;
                pk_opts.cancel = cancel;
                auto pk_res = spinel::process::run(pk_opts);
                if (pk_res.ok()) {
                    auto lines = split_lines(pk_res.out);
                    if (!lines.empty()) snap->boot_disk = trim_copy(lines[0]);
                }
            }

            if (!g_cancellable_is_cancelled(cancel)) {
                spinel::process::Options lsblk_opts;
                lsblk_opts.argv = {
                    "lsblk", "-J", "-b", "-o",
                    "NAME,PATH,SIZE,MODEL,TRAN,RM,TYPE,FSTYPE,PARTTYPENAME,MOUNTPOINT"
                };
                lsblk_opts.timeout_ms = 5000;
                lsblk_opts.output_limit = 1024 * 1024;
                lsblk_opts.cancel = cancel;
                auto lsblk_res = spinel::process::run(lsblk_opts);
                std::string json_out = lsblk_res.ok() ? trim_copy(lsblk_res.out) : "";
                if (!json_out.empty() && json_out.front() == '{') {
                    snap->lsblk_json = std::move(json_out);
                }
            }
            return snap;
        },
        [state](GtkWidget *view, InstallerEnvSnapshot *snap, const GError *) {
            if (!snap || state->shutting_down.load() || GTK_WIDGET(state->installer_view) != view) return;
            std::ostringstream js;
            js << "window.__spinelInstallerEnv && window.__spinelInstallerEnv({"
               << "\"is_live\":" << (snap->is_live ? "true" : "false") << ","
               << "\"uefi\":" << (snap->is_uefi ? "true" : "false") << ","
               << "\"boot_disk\":\"" << json_escape(snap->boot_disk) << "\","
               << "\"installing\":" << (state->install_running.load() ? "true" : "false") << ","
               << "\"lsblk\":" << snap->lsblk_json
               << "});";
            eval_js(state->installer_view, js.str());
        });
}

void start_disk_install(AppState *state, const std::string &payload) {
    if (!state) return;
    if (!is_live_iso_env()) {
        fail_installer_start(state, "当前运行在已安装的硬盘系统中，仅 Live ISO 环境允许执行系统安装。");
        return;
    }
    if (state->install_running.exchange(true)) {
        emit_installer_line(state, "[WARN] 安装任务正在进行中，请勿重复启动。");
        return;
    }

    InstallConfig cfg = parse_install_payload(payload);
    if (cfg.mode == "disk") {
        if (!is_valid_disk(cfg.disk)) {
            fail_installer_start(state, "无效的目标磁盘路径: " + cfg.disk);
            return;
        }
    } else {
        if (!is_valid_disk(cfg.root_part)) {
            fail_installer_start(state, "无效的目标根分区路径: " + cfg.root_part);
            return;
        }
        if (fs::exists("/sys/firmware/efi/efivars") && !is_valid_disk(cfg.efi_part)) {
            fail_installer_start(state, "UEFI 多分区安装需要选择有效的 FAT32 EFI 分区。");
            return;
        }
    }

    if (!is_valid_username(cfg.username)) {
        fail_installer_start(state, "用户名只能包含小写字母、数字、下划线或连字符。");
        return;
    }
    if (!is_valid_hostname(cfg.hostname)) {
        fail_installer_start(state, "主机名格式无效（仅支持字母、数字和连字符）。");
        return;
    }
    if (!is_valid_timezone(cfg.timezone)) {
        fail_installer_start(state, "时区格式无效: " + cfg.timezone);
        return;
    }
    if (cfg.password.size() < 4) {
        fail_installer_start(state, "密码长度至少需要 4 位。");
        return;
    }

    spinel::process::Options options;
    options.argv = {
        "sudo", "-n", "/usr/local/bin/spinel-install",
        "--mode", cfg.mode,
        "--fs", cfg.fs,
        "--username", cfg.username,
        "--hostname", cfg.hostname,
        "--timezone", cfg.timezone,
        "--autologin", cfg.autologin,
        "--os-prober", cfg.os_prober
    };
    if (cfg.mode == "disk") {
        options.argv.push_back("--disk");
        options.argv.push_back(cfg.disk);
    } else {
        options.argv.push_back("--root-part");
        options.argv.push_back(cfg.root_part);
        if (!cfg.efi_part.empty()) {
            options.argv.push_back("--efi-part");
            options.argv.push_back(cfg.efi_part);
        }
    }
    options.input = cfg.password + "\n";
    std::fill(cfg.password.begin(), cfg.password.end(), '\0');
    cfg.password.clear();

    options.timeout_ms = 0;
    options.own_process_group = true;
    options.keep_output_tail = true;
    options.output_limit = 256 * 1024;
    options.application = state->app ? G_APPLICATION(state->app) : nullptr;

    auto line_buffer = std::make_shared<std::string>();
    GError *spawn_error = nullptr;
    bool started = spinel::process::start(
        options,
        [state, line_buffer](bool, const std::string &chunk) {
            line_buffer->append(chunk);
            size_t pos = 0;
            while ((pos = line_buffer->find('\n')) != std::string::npos) {
                std::string line = line_buffer->substr(0, pos);
                line_buffer->erase(0, pos + 1);
                emit_installer_line(state, line);
            }
        },
        [state, line_buffer](spinel::process::Result result) {
            if (!line_buffer->empty()) {
                emit_installer_line(state, *line_buffer);
                line_buffer->clear();
            }
            if (!result.ok() && result.outcome == spinel::process::Outcome::SpawnFailed && !result.message.empty()) {
                emit_installer_line(state, "[ERROR] " + result.message);
            }
            int code = result.ok() ? 0 : (result.exit_code > 0 ? result.exit_code : 1);
            emit_installer_done(state, code);
        },
        &spawn_error);
    std::fill(options.input.begin(), options.input.end(), '\0');
    options.input.clear();

    if (!started) {
        std::string err = (spawn_error && spawn_error->message) ? spawn_error->message : "无法启动安装进程。";
        g_clear_error(&spawn_error);
        fail_installer_start(state, err);
    }
}
