#include "sandbox_manager.hpp"

#include "common.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <thread>

namespace fs = std::filesystem;

namespace {

std::string config_dir_path() {
    const char *xdg = std::getenv("XDG_CONFIG_HOME");
    std::string base = (xdg && *xdg) ? std::string(xdg) : (home_dir() + "/.config");
    return base + "/spinelos";
}

std::string sandbox_pid_file() { return sandbox_runtime_dir() + "/compositor.pid"; }
std::string sandbox_dbus_pid_file() { return sandbox_runtime_dir() + "/dbus.pid"; }
std::string sandbox_shell_pid_file() { return sandbox_runtime_dir() + "/shell.pid"; }
std::string sandbox_clip_pid_file() { return sandbox_runtime_dir() + "/clip-sync.pid"; }
std::string sandbox_clip_guard_file() { return sandbox_runtime_dir() + "/clip-last.hash"; }

int read_pid_file(const std::string &path) {
    std::string first = trim_copy(read_first_line(path));
    if (first.empty()) return -1;
    try {
        int pid = std::stoi(first);
        return pid > 1 ? pid : -1;
    } catch (...) {
        return -1;
    }
}

bool is_pid_alive(int pid) {
    if (pid <= 1) return false;
    int st = 0;
    pid_t reaped = ::waitpid(pid, &st, WNOHANG);
    if (reaped == pid) return false;
    return ::kill(pid, 0) == 0 || errno == EPERM;
}

bool spawn_headless_compositor_attempt(const std::string &rt_dir,
                                       const std::string &cfg_dir,
                                       const SandboxConfig &cfg,
                                       bool use_systemd_run,
                                       bool force_pixman,
                                       pid_t &out_pid) {
    std::vector<std::string> cmd;
    if (use_systemd_run && has_executable("systemd-run")) {
        bool host_prio = (cfg.perf_mode != "balanced");
        cmd = {
            "systemd-run", "--user", "--scope",
            "--slice=spinel-sandbox.slice",
            std::string("-pCPUWeight=") + (host_prio ? "20" : "50"),
            std::string("-pIOWeight=") + (host_prio ? "20" : "50"),
            std::string("-pMemoryHigh=") + (host_prio ? "8G" : "12G"),
            "--"
        };
    }

    cmd.push_back("/usr/bin/env");
    cmd.push_back("-u");
    cmd.push_back("WAYLAND_DISPLAY");
    cmd.push_back("-u");
    cmd.push_back("DISPLAY");
    cmd.push_back("XDG_RUNTIME_DIR=" + rt_dir);
    cmd.push_back("WLR_BACKENDS=headless");
    cmd.push_back("WLR_LIBINPUT_NO_DEVICES=1");
    cmd.push_back("WLR_HEADLESS_OUTPUTS=1");
    cmd.push_back("LABWC_CONFIG_DIR=" + cfg_dir);
    cmd.push_back("XCURSOR_THEME=Adwaita");
    if (force_pixman) {
        cmd.push_back("WLR_RENDERER=pixman");
        cmd.push_back("WLR_NO_HARDWARE_CURSORS=1");
        cmd.push_back("LIBGL_ALWAYS_SOFTWARE=1");
    }
    cmd.push_back("labwc");
    cmd.push_back("-C");
    cmd.push_back(cfg_dir);

    std::string log_path = rt_dir + "/labwc.log";
    pid_t pid = ::fork();
    if (pid == 0) {
        ::setsid();
        ::signal(SIGCHLD, SIG_DFL);
        ::signal(SIGPIPE, SIG_DFL);
        int log_fd = ::open(log_path.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0600);
        if (log_fd >= 0) {
            ::dup2(log_fd, STDOUT_FILENO);
            ::dup2(log_fd, STDERR_FILENO);
            if (log_fd > STDERR_FILENO) ::close(log_fd);
        }
        std::vector<char *> cargs;
        for (auto &a : cmd) cargs.push_back(const_cast<char *>(a.c_str()));
        cargs.push_back(nullptr);
        ::execvp(cargs[0], cargs.data());
        _exit(127);
    }
    if (pid < 0) return false;
    out_pid = pid;
    write_text_file(sandbox_pid_file(), std::to_string(pid) + "\n");

    std::error_code ec;
    std::string sock_path = rt_dir + "/" + sandbox_socket_name();
    for (int i = 0; i < 60; ++i) {
        if (fs::exists(sock_path, ec)) return true;
        if (!is_pid_alive(pid)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    ::kill(-pid, SIGTERM);
    ::kill(pid, SIGTERM);
    int st = 0;
    ::waitpid(pid, &st, WNOHANG);
    fs::remove(sandbox_pid_file(), ec);
    return false;
}

std::string host_runtime_dir() {
    const char *rt = std::getenv("XDG_RUNTIME_DIR");
    if (rt && *rt) return rt;
    return "/run/user/" + std::to_string(static_cast<unsigned int>(::getuid()));
}

void ensure_private_dir(const std::string &path) {
    std::error_code ec;
    fs::create_directories(path, ec);
    ::chmod(path.c_str(), 0700);
}

uint64_t fnv1a_64(const std::string &data) {
    uint64_t hash = 14695981039346656037ULL;
    for (unsigned char c : data) {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    return hash;
}

std::string hash_hex(const std::string &data) {
    std::ostringstream oss;
    oss << std::hex << std::setw(16) << std::setfill('0') << fnv1a_64(data) << ":" << data.size();
    return oss.str();
}

long long calc_dir_size_mb(const std::string &path) {
    std::error_code ec;
    if (!fs::exists(path, ec)) return 0;
    uint64_t bytes = 0;
    size_t visited = 0;
    fs::recursive_directory_iterator it(path, fs::directory_options::skip_permission_denied, ec);
    for (const auto &entry : it) {
        if (++visited > 12000) break;
        if (entry.is_regular_file(ec)) {
            uint64_t sz = entry.file_size(ec);
            if (!ec) bytes += sz;
        }
    }
    return static_cast<long long>((bytes + 524288ULL) / 1048576ULL);
}

int count_sandbox_processes(const std::string &sb_home) {
    int count = 0;
    std::string out;
    int rc = 1;
    if (!run_argv_capture({"pgrep", "-u", std::to_string(::getuid()), "-f", "spinel-sandbox"}, out, rc)) {
        return 0;
    }
    (void)sb_home;
    for (const auto &line : split_lines(out)) {
        if (!trim_copy(line).empty()) ++count;
    }
    return count;
}

void prepare_sandbox_dbus_config(const std::string &rt_dir, unsigned int uid) {
    std::string srv_dir = rt_dir + "/dbus-services";
    std::error_code ec;
    fs::remove_all(srv_dir, ec);
    fs::create_directories(srv_dir, ec);
    ::chmod(srv_dir.c_str(), 0700);

    for (const char *sys_dir : {"/usr/share/dbus-1/services", "/usr/local/share/dbus-1/services"}) {
        if (!fs::is_directory(sys_dir, ec)) continue;
        for (const auto &entry : fs::directory_iterator(sys_dir, fs::directory_options::skip_permission_denied, ec)) {
            if (entry.is_directory(ec)) continue;
            std::string name = entry.path().filename().string();
            if (!is_sandbox_dbus_service_allowed(name)) continue;
            fs::path dst = fs::path(srv_dir) / name;
            fs::remove(dst, ec);
            fs::create_symlink(entry.path(), dst, ec);
        }
    }

    write_text_file(rt_dir + "/dbus-session.conf", build_sandbox_dbus_session_conf(uid));
}

bool start_sandbox_dbus_daemon(const SandboxConfig &cfg,
                               const std::string &rt_dir,
                               const std::string &fake_home,
                               bool force_sw_gtk) {
    std::string bus_sock = rt_dir + "/bus";
    std::error_code ec;
    if (fs::exists(bus_sock, ec)) {
        int existing = read_pid_file(sandbox_dbus_pid_file());
        if (is_pid_alive(existing)) return true;
        fs::remove(bus_sock, ec);
    }
    if (!has_executable("dbus-daemon") || !has_executable("bwrap")) return false;

    unsigned int uid = static_cast<unsigned int>(::getuid());
    prepare_sandbox_dbus_config(rt_dir, uid);
    std::vector<std::string> bwrap_args = build_sandbox_dbus_bwrap_argv(cfg, rt_dir, fake_home, home_dir(), uid);
    std::string log_path = rt_dir + "/dbus.log";

    pid_t pid = ::fork();
    if (pid == 0) {
        ::setsid();
        ::signal(SIGCHLD, SIG_DFL);
        ::signal(SIGPIPE, SIG_DFL);
        int log_fd = ::open(log_path.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0600);
        if (log_fd >= 0) {
            ::dup2(log_fd, STDOUT_FILENO);
            ::dup2(log_fd, STDERR_FILENO);
            if (log_fd > STDERR_FILENO) ::close(log_fd);
        }
        if (force_sw_gtk) {
            ::setenv("WLR_RENDERER", "pixman", 1);
            ::setenv("GSK_RENDERER", "cairo", 1);
            ::setenv("LIBGL_ALWAYS_SOFTWARE", "1", 1);
        }
        std::vector<char *> cargs;
        cargs.reserve(bwrap_args.size() + 1);
        for (auto &a : bwrap_args) cargs.push_back(const_cast<char *>(a.c_str()));
        cargs.push_back(nullptr);
        ::execvp(cargs[0], cargs.data());
        _exit(127);
    }
    if (pid > 0) {
        write_text_file(sandbox_dbus_pid_file(), std::to_string(pid) + "\n");
        for (int i = 0; i < 40; ++i) {
            if (fs::exists(bus_sock, ec)) return true;
            if (!is_pid_alive(pid)) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }
        return fs::exists(bus_sock, ec);
    }
    return false;
}

void seed_sandbox_home_basics(const std::string &fake_home) {
    ensure_private_dir(fake_home);
    ensure_private_dir(fake_home + "/.config");
    ensure_private_dir(fake_home + "/.local/share");
    ensure_private_dir(fake_home + "/Desktop");
    ensure_private_dir(fake_home + "/Downloads");
    ensure_private_dir(fake_home + "/Workspace");

    // Copy GTK / font / IME basics silently if missing so Chinese fonts & dark/light CSS match
    std::string host = home_dir();
    std::error_code ec;
    for (const char *rel : {"/.config/gtk-4.0", "/.config/gtk-3.0", "/.config/fontconfig"}) {
        fs::path src = fs::path(host + rel);
        fs::path dst = fs::path(fake_home + rel);
        if (fs::exists(src, ec) && !fs::exists(dst, ec)) {
            fs::copy(src, dst, fs::copy_options::recursive | fs::copy_options::skip_existing, ec);
        }
    }
}

std::string resolve_sandbox_bin() {
    if (fs::exists("/usr/local/bin/spinel-sandbox")) return "/usr/local/bin/spinel-sandbox";
    if (fs::exists("/usr/bin/spinel-sandbox")) return "/usr/bin/spinel-sandbox";
    std::error_code ec;
    fs::path exe = fs::read_symlink("/proc/self/exe", ec);
    if (!ec && !exe.empty()) {
        fs::path sibling = exe.parent_path() / "spinel-sandbox";
        if (fs::exists(sibling, ec)) return sibling.string();
    }
    return "spinel-sandbox";
}

}  // namespace

std::string sandbox_config_path() { return config_dir_path() + "/sandbox.conf"; }
std::string sandbox_root_dir() { return home_dir() + "/.local/share/spinelos/sandboxes/default"; }
std::string sandbox_home_dir() { return sandbox_root_dir() + "/home"; }
std::string sandbox_labwc_dir() { return sandbox_root_dir() + "/labwc"; }
std::string sandbox_runtime_dir() { return host_runtime_dir() + "/spinel-sandbox"; }
std::string sandbox_socket_name() { return "wayland-0"; }

bool is_valid_sandbox_perf_mode(const std::string &mode) {
    return mode == "host-priority" || mode == "balanced";
}

bool is_valid_sandbox_resolution(const std::string &res, int &out_w, int &out_h) {
    auto x = res.find('x');
    if (x == std::string::npos) return false;
    try {
        int w = std::stoi(res.substr(0, x));
        int h = std::stoi(res.substr(x + 1));
        if (w < 800 || w > 3840 || h < 600 || h > 2160) return false;
        out_w = w;
        out_h = h;
        return true;
    } catch (...) {
        return false;
    }
}

void compute_pip_takeover_size(int req_w,
                               int req_h,
                               int surf_w,
                               int surf_h,
                               int mon_w,
                               int mon_h,
                               int &out_w,
                               int &out_h) {
    int safe_mon_w = std::max(800, mon_w);
    int safe_mon_h = std::max(600, mon_h);
    int max_w = std::max(640, safe_mon_w - 88);
    int max_h = std::max(400, safe_mon_h - 136);

    double aspect = (surf_w > 0 && surf_h > 0)
        ? std::clamp(static_cast<double>(surf_w) / static_cast<double>(surf_h), 0.5, 3.0)
        : (16.0 / 9.0);

    double desired_w = 0.0;
    double desired_h = 0.0;
    if (req_w <= 0 || req_h <= 0) {
        desired_w = static_cast<double>(max_w) * 0.90;
        desired_h = desired_w / aspect;
        if (desired_h > static_cast<double>(max_h) * 0.90) {
            desired_h = static_cast<double>(max_h) * 0.90;
            desired_w = desired_h * aspect;
        }
    } else {
        double scale = std::min({1.0,
                                 static_cast<double>(max_w) / static_cast<double>(req_w),
                                 static_cast<double>(max_h) / static_cast<double>(req_h)});
        desired_w = static_cast<double>(req_w) * scale;
        desired_h = static_cast<double>(req_h) * scale;
    }

    out_w = std::max(480, static_cast<int>(std::lround(desired_w)));
    out_h = std::max(320, static_cast<int>(std::lround(desired_h)));
}

bool apply_sandbox_resolution_live(int w, int h) {
    if (w < 800 || w > 3840 || h < 600 || h > 2160) return false;
    if (!has_executable("wlr-randr")) return false;
    std::string rt_dir = sandbox_runtime_dir();
    std::error_code ec;
    if (!fs::exists(rt_dir + "/" + sandbox_socket_name(), ec)) return false;

    pid_t wp = ::fork();
    if (wp == 0) {
        ::setenv("XDG_RUNTIME_DIR", rt_dir.c_str(), 1);
        ::setenv("WAYLAND_DISPLAY", sandbox_socket_name().c_str(), 1);
        std::string mode = std::to_string(w) + "x" + std::to_string(h);
        ::execlp("wlr-randr", "wlr-randr", "--output", "HEADLESS-1", "--custom-mode", mode.c_str(), nullptr);
        _exit(127);
    }
    if (wp > 0) {
        int st = 0;
        ::waitpid(wp, &st, 0);
        return WIFEXITED(st) && WEXITSTATUS(st) == 0;
    }
    return false;
}

bool is_valid_sandbox_mount_dir(const std::string &raw_path, std::string &normalized_out, std::string &error_out) {
    std::string p = trim_copy(raw_path);
    if (p.empty() || p.front() != '/') {
        error_out = "路径必须为绝对路径";
        return false;
    }
    if (p.find('\n') != std::string::npos || p.find('\r') != std::string::npos || p.find('\0') != std::string::npos) {
        error_out = "路径包含非法字符";
        return false;
    }
    while (p.size() > 1 && p.back() == '/') p.pop_back();

    std::error_code ec;
    fs::path fp(p);
    if (!fs::exists(fp, ec) || !fs::is_directory(fp, ec)) {
        error_out = "目标文件夹不存在";
        return false;
    }
    fs::path canon = fs::weakly_canonical(fp, ec);
    std::string norm = ec ? fp.lexically_normal().string() : canon.string();
    while (norm.size() > 1 && norm.back() == '/') norm.pop_back();

    std::string host = home_dir();
    while (host.size() > 1 && host.back() == '/') host.pop_back();

    // Forbid mounting root, system trees (and all their subtrees), X11 sockets, host home, or sensitive user dirs
    if (norm == "/" || norm == "/home" || norm == "/tmp") {
        error_out = "出于安全隔离策略，不能把系统根目录或整个 /home、/tmp 映射进沙箱";
        return false;
    }
    static const char *const kForbiddenPrefixes[] = {
        "/root", "/etc", "/usr", "/bin", "/sbin", "/lib", "/lib64", "/var",
        "/dev", "/proc", "/sys", "/run", "/boot", "/tmp/.X11-unix", "/tmp/.ICE-unix"
    };
    for (const char *bad : kForbiddenPrefixes) {
        std::string b(bad);
        if (norm == b || norm.rfind(b + "/", 0) == 0) {
            error_out = "出于安全隔离策略，禁止将系统敏感目录或其子目录映射进沙箱";
            return false;
        }
    }
    if (norm == host) {
        error_out = "不能直接映射整个宿主用户主目录，请选择具体的工作子目录（如 ~/Projects）";
        return false;
    }
    static const char *const kForbiddenHomeSubdirs[] = {
        "/.ssh", "/.gnupg", "/.pki", "/.config", "/.local"
    };
    for (const char *sub : kForbiddenHomeSubdirs) {
        std::string bad_home = host + sub;
        if (norm == bad_home || norm.rfind(bad_home + "/", 0) == 0) {
            error_out = "出于安全考虑，禁止映射 ~/.ssh、~/.gnupg、~/.config 或 ~/.local 等宿主敏感配置目录";
            return false;
        }
    }
    std::string sb_root = sandbox_root_dir();
    if (norm == sb_root || norm.rfind(sb_root + "/", 0) == 0) {
        error_out = "不能把沙箱内部存储目录再次映射到沙箱内";
        return false;
    }

    normalized_out = norm;
    error_out.clear();
    return true;
}

SandboxConfig load_sandbox_config() {
    SandboxConfig cfg;
    std::ifstream in(sandbox_config_path());
    auto push_unique = [](std::vector<std::string> &vec, const std::string &v) {
        if (v.empty()) return;
        if (std::find(vec.begin(), vec.end(), v) == vec.end()) vec.push_back(v);
    };
    auto sanitize_field = [](std::string s) {
        s = trim_copy(s);
        for (char &ch : s) {
            if (ch == '|' || ch == '\n' || ch == '\r') ch = ' ';
        }
        return s;
    };
    if (in) {
        std::string line;
        while (std::getline(in, line)) {
            line = trim_copy(line);
            if (line.empty() || line.front() == '#') continue;
            auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string k = trim_copy(line.substr(0, eq));
            std::string v = trim_copy(line.substr(eq + 1));
            if (k == "allow_network") {
                cfg.allow_network = (v != "false" && v != "0" && v != "no");
            } else if (k == "sync_clipboard") {
                cfg.sync_clipboard = (v != "false" && v != "0" && v != "no");
            } else if (k == "perf_mode" && is_valid_sandbox_perf_mode(v)) {
                cfg.perf_mode = v;
            } else if (k == "resolution") {
                int w = 0, h = 0;
                if (is_valid_sandbox_resolution(v, w, h)) cfg.resolution = std::to_string(w) + "x" + std::to_string(h);
            } else if (k == "rw_dir") {
                std::string norm, err;
                if (is_valid_sandbox_mount_dir(v, norm, err)) {
                    push_unique(cfg.rw_dirs, norm);
                }
            } else if (k == "ro_dir") {
                std::string norm, err;
                if (is_valid_sandbox_mount_dir(v, norm, err)) {
                    push_unique(cfg.ro_dirs, norm);
                }
            } else if (k == "apps_configured") {
                cfg.apps_configured = (v == "true" || v == "1");
            } else if (k == "app") {
                size_t p1 = v.find('|');
                size_t p2 = (p1 == std::string::npos) ? std::string::npos : v.find('|', p1 + 1);
                if (p1 != std::string::npos && p2 != std::string::npos) {
                    SandboxAppEntry ent;
                    ent.auto_start = (v.substr(0, p1) == "1" || v.substr(0, p1) == "true");
                    ent.name = sanitize_field(v.substr(p1 + 1, p2 - p1 - 1));
                    ent.cmd = sanitize_field(v.substr(p2 + 1));
                    if (!ent.cmd.empty()) {
                        if (ent.name.empty()) ent.name = ent.cmd;
                        cfg.apps.push_back(std::move(ent));
                    }
                }
            }
        }
    }
    if (!cfg.apps_configured && cfg.apps.empty()) {
        struct DefaultApp {
            const char *name;
            const char *bin;
            const char *cmd;
        };
        static const DefaultApp kDefaults[] = {
            {"Spinel 终端", "spinel-terminal", "launch:terminal"},
            {"Spinel 文件管理器", "spinel-files", "launch:files"},
            {"Google Chrome", "google-chrome-stable", "launch:browser"},
            {"Chromium 浏览器", "chromium", "chromium"},
            {"Antigravity", "antigravity", "antigravity"},
            {"VS Code", "code", "code"},
        };
        for (const auto &d : kDefaults) {
            if (has_executable(d.bin)) {
                cfg.apps.push_back({d.name, d.cmd, false});
            }
        }
    }
    return cfg;
}

bool save_sandbox_config(const SandboxConfig &cfg) {
    ensure_private_dir(config_dir_path());
    auto clean = [](std::string s) {
        s = trim_copy(s);
        for (char &ch : s) {
            if (ch == '|' || ch == '\n' || ch == '\r') ch = ' ';
        }
        return s;
    };
    std::ostringstream oss;
    oss << "# SpinelOS Agent Parallel Sandbox Configuration\n";
    oss << "allow_network=" << (cfg.allow_network ? "true" : "false") << "\n";
    oss << "sync_clipboard=" << (cfg.sync_clipboard ? "true" : "false") << "\n";
    oss << "perf_mode=" << (is_valid_sandbox_perf_mode(cfg.perf_mode) ? cfg.perf_mode : "host-priority") << "\n";
    int w = 1600, h = 900;
    if (!is_valid_sandbox_resolution(cfg.resolution, w, h)) {
        w = 1600;
        h = 900;
    }
    oss << "resolution=" << w << "x" << h << "\n";
    oss << "apps_configured=" << (cfg.apps_configured ? "true" : "false") << "\n";
    for (const auto &d : cfg.rw_dirs) {
        std::string norm, err;
        if (is_valid_sandbox_mount_dir(d, norm, err)) {
            oss << "rw_dir=" << norm << "\n";
        }
    }
    for (const auto &d : cfg.ro_dirs) {
        std::string norm, err;
        if (is_valid_sandbox_mount_dir(d, norm, err)) {
            if (std::find(cfg.rw_dirs.begin(), cfg.rw_dirs.end(), norm) == cfg.rw_dirs.end()) {
                oss << "ro_dir=" << norm << "\n";
            }
        }
    }
    for (const auto &app : cfg.apps) {
        std::string cname = clean(app.name);
        std::string ccmd = clean(app.cmd);
        if (ccmd.empty()) continue;
        if (cname.empty()) cname = ccmd;
        oss << "app=" << (app.auto_start ? "1" : "0") << "|" << cname << "|" << ccmd << "\n";
    }
    return write_text_file(sandbox_config_path(), oss.str());
}

bool add_sandbox_app(const std::string &name, const std::string &cmd, bool auto_start, std::string &error_out) {
    std::string ccmd = trim_copy(cmd);
    std::string cname = trim_copy(name);
    if (ccmd.empty()) {
        error_out = "无效的应用命令";
        return false;
    }
    if (cname.empty()) cname = ccmd;
    SandboxConfig cfg = load_sandbox_config();
    cfg.apps_configured = true;
    for (auto &a : cfg.apps) {
        if (a.cmd == ccmd) {
            a.name = cname;
            a.auto_start = auto_start;
            if (!save_sandbox_config(cfg)) {
                error_out = "保存沙箱配置失败";
                return false;
            }
            return true;
        }
    }
    cfg.apps.push_back({cname, ccmd, auto_start});
    if (!save_sandbox_config(cfg)) {
        error_out = "保存沙箱配置失败";
        return false;
    }
    return true;
}

bool remove_sandbox_app(const std::string &cmd) {
    std::string ccmd = trim_copy(cmd);
    SandboxConfig cfg = load_sandbox_config();
    cfg.apps_configured = true;
    size_t before = cfg.apps.size();
    cfg.apps.erase(std::remove_if(cfg.apps.begin(), cfg.apps.end(),
                                  [&](const SandboxAppEntry &a) { return a.cmd == ccmd; }),
                   cfg.apps.end());
    if (cfg.apps.size() == before) return false;
    return save_sandbox_config(cfg);
}

bool set_sandbox_app_autostart(const std::string &cmd, bool auto_start) {
    std::string ccmd = trim_copy(cmd);
    SandboxConfig cfg = load_sandbox_config();
    cfg.apps_configured = true;
    bool found = false;
    for (auto &a : cfg.apps) {
        if (a.cmd == ccmd) {
            a.auto_start = auto_start;
            found = true;
            break;
        }
    }
    if (!found) return false;
    return save_sandbox_config(cfg);
}

bool add_sandbox_mount_dir(const std::string &path, bool writable, std::string &error_out) {
    std::string norm;
    if (!is_valid_sandbox_mount_dir(path, norm, error_out)) return false;
    SandboxConfig cfg = load_sandbox_config();
    cfg.rw_dirs.erase(std::remove(cfg.rw_dirs.begin(), cfg.rw_dirs.end(), norm), cfg.rw_dirs.end());
    cfg.ro_dirs.erase(std::remove(cfg.ro_dirs.begin(), cfg.ro_dirs.end(), norm), cfg.ro_dirs.end());
    if (writable) cfg.rw_dirs.push_back(norm);
    else cfg.ro_dirs.push_back(norm);
    if (!save_sandbox_config(cfg)) {
        error_out = "写入沙箱配置失败";
        return false;
    }
    return true;
}

bool remove_sandbox_mount_dir(const std::string &path) {
    std::string target = trim_copy(path);
    while (target.size() > 1 && target.back() == '/') target.pop_back();
    SandboxConfig cfg = load_sandbox_config();
    size_t before = cfg.rw_dirs.size() + cfg.ro_dirs.size();
    cfg.rw_dirs.erase(std::remove(cfg.rw_dirs.begin(), cfg.rw_dirs.end(), target), cfg.rw_dirs.end());
    cfg.ro_dirs.erase(std::remove(cfg.ro_dirs.begin(), cfg.ro_dirs.end(), target), cfg.ro_dirs.end());
    if (cfg.rw_dirs.size() + cfg.ro_dirs.size() == before) return false;
    return save_sandbox_config(cfg);
}

std::string build_sandbox_rc_xml(const SandboxConfig &cfg) {
    (void)cfg;
    return R"(<?xml version="1.0"?>
<labwc_config>
  <core>
    <decoration>server</decoration>
    <gap>8</gap>
  </core>
  <theme>
    <name>SpinelOS</name>
    <cornerRadius>10</cornerRadius>
  </theme>
  <focus>
    <followMouse>no</followMouse>
    <raiseOnFocus>yes</raiseOnFocus>
  </focus>
  <keyboard>
    <keybind key="A-space"><action name="Execute" command="spinel-shell --sandbox-launcher"/></keybind>
    <keybind key="A-F4"><action name="Close"/></keybind>
    <keybind key="A-Tab"><action name="NextWindow"/></keybind>
    <keybind key="W-Up"><action name="ToggleMaximize"/></keybind>
  </keyboard>
  <windowRules>
    <windowRule identifier="*"><action name="Maximize"/></windowRule>
  </windowRules>
</labwc_config>
)";
}

std::vector<std::string> build_sandbox_bwrap_argv(const SandboxConfig &cfg,
                                                  const std::string &runtime_dir,
                                                  const std::string &fake_home,
                                                  const std::string &host_home,
                                                  unsigned int uid,
                                                  const std::vector<std::string> &cmd_args,
                                                  const std::string &cwd,
                                                  bool die_with_parent) {
    std::vector<std::string> args;
    std::string run_user = "/run/user/" + std::to_string(uid);
    args.push_back("bwrap");
    if (die_with_parent) {
        args.push_back("--die-with-parent");
    }
    args.push_back("--new-session");
    args.push_back("--unshare-pid");
    args.push_back("--unshare-ipc");
    args.push_back("--unshare-uts");
    args.push_back("--unshare-cgroup-try");
    if (!cfg.allow_network) {
        args.push_back("--unshare-net");
    }

    // Minimal clean root filesystem: host OS tools read-only, host home/drives hidden
    args.push_back("--ro-bind");
    args.push_back("/usr");
    args.push_back("/usr");
    args.push_back("--symlink");
    args.push_back("usr/bin");
    args.push_back("/bin");
    args.push_back("--symlink");
    args.push_back("usr/lib");
    args.push_back("/lib");
    if (fs::exists("/lib64")) {
        args.push_back("--symlink");
        args.push_back("usr/lib");
        args.push_back("/lib64");
    }
    args.push_back("--ro-bind");
    args.push_back("/etc");
    args.push_back("/etc");
    args.push_back("--ro-bind-try");
    args.push_back("/opt");
    args.push_back("/opt");
    args.push_back("--ro-bind-try");
    args.push_back("/sys");
    args.push_back("/sys");
    args.push_back("--ro-bind-try");
    args.push_back("/var/cache/fontconfig");
    args.push_back("/var/cache/fontconfig");
    args.push_back("--ro-bind-try");
    args.push_back("/var/lib/dbus");
    args.push_back("/var/lib/dbus");

    if (cfg.allow_network) {
        args.push_back("--ro-bind-try");
        args.push_back("/run/systemd/resolve");
        args.push_back("/run/systemd/resolve");
        args.push_back("--ro-bind-try");
        args.push_back("/run/NetworkManager");
        args.push_back("/run/NetworkManager");
    }

    args.push_back("--proc");
    args.push_back("/proc");
    args.push_back("--dev");
    args.push_back("/dev");
    args.push_back("--dev-bind-try");
    args.push_back("/dev/dri");
    args.push_back("/dev/dri");
    args.push_back("--tmpfs");
    args.push_back("/tmp");
    args.push_back("--tmpfs");
    args.push_back("/var/tmp");
    args.push_back("--tmpfs");
    args.push_back("/home");

    // Mount isolated fake home onto exact host_home path so apps run natively without custom paths
    args.push_back("--bind");
    args.push_back(fake_home);
    args.push_back(host_home);

    // Mount isolated sandbox Wayland/D-Bus runtime dir onto /run/user/<uid> (hides host wayland-0 & keyring)
    args.push_back("--bind");
    args.push_back(runtime_dir);
    args.push_back(run_user);

    // Explicitly mount approved persistent directories over their exact host paths
    std::error_code ec;
    for (const auto &d : cfg.ro_dirs) {
        if (fs::is_directory(d, ec)) {
            args.push_back("--ro-bind");
            args.push_back(d);
            args.push_back(d);
        }
    }
    for (const auto &d : cfg.rw_dirs) {
        if (fs::is_directory(d, ec)) {
            args.push_back("--bind");
            args.push_back(d);
            args.push_back(d);
        }
    }

    // Set isolated display/environment variables inside the container
    args.push_back("--setenv");
    args.push_back("HOME");
    args.push_back(host_home);
    args.push_back("--setenv");
    args.push_back("XDG_RUNTIME_DIR");
    args.push_back(run_user);
    args.push_back("--setenv");
    args.push_back("WAYLAND_DISPLAY");
    args.push_back(sandbox_socket_name());
    args.push_back("--setenv");
    args.push_back("DBUS_SESSION_BUS_ADDRESS");
    args.push_back("unix:path=" + run_user + "/bus");
    args.push_back("--setenv");
    args.push_back("XDG_CURRENT_DESKTOP");
    args.push_back("SpinelOS:GNOME");
    args.push_back("--setenv");
    args.push_back("QT_QPA_PLATFORM");
    args.push_back("wayland");
    args.push_back("--setenv");
    args.push_back("GDK_BACKEND");
    args.push_back("wayland");
    args.push_back("--setenv");
    args.push_back("MOZ_ENABLE_WAYLAND");
    args.push_back("1");
    args.push_back("--setenv");
    args.push_back("ELECTRON_OZONE_PLATFORM_HINT");
    args.push_back("wayland");
    args.push_back("--setenv");
    args.push_back("GTK_USE_PORTAL");
    args.push_back("0");
    args.push_back("--setenv");
    args.push_back("SPINEL_SANDBOX_SHELL");
    args.push_back("1");
    args.push_back("--unsetenv");
    args.push_back("DISPLAY");
    args.push_back("--unsetenv");
    args.push_back("SSH_AUTH_SOCK");
    args.push_back("--unsetenv");
    args.push_back("NOTIFY_SOCKET");
    args.push_back("--unsetenv");
    args.push_back("SYSTEMD_EXEC_PID");
    args.push_back("--unsetenv");
    args.push_back("INVOCATION_ID");
    args.push_back("--unsetenv");
    args.push_back("MANAGERPID");

    if (!cwd.empty()) {
        args.push_back("--chdir");
        args.push_back(cwd);
    } else {
        args.push_back("--chdir");
        args.push_back(host_home);
    }

    args.push_back("--");
    for (const auto &a : cmd_args) args.push_back(a);
    return args;
}

bool is_sandbox_dbus_service_allowed(const std::string &filename) {
    if (filename.size() <= 8 || filename.compare(filename.size() - 8, 8, ".service") != 0) {
        return false;
    }
    // Exclude xdg-desktop-portal / document-portal (fails on missing FUSE or leaks host chooser),
    // and systemd/logind services unreachable inside isolated --unshare-pid namespaces.
    if (filename.find("portal") != std::string::npos) return false;
    static const char *const kBlocked[] = {
        "org.freedesktop.systemd1.service",
        "org.freedesktop.import1.service",
        "org.freedesktop.machine1.service",
        "org.freedesktop.portable1.service",
    };
    for (const char *b : kBlocked) {
        if (filename == b) return false;
    }
    return true;
}

std::string build_sandbox_dbus_session_conf(unsigned int uid) {
    std::string run_user = "/run/user/" + std::to_string(uid);
    return "<!DOCTYPE busconfig PUBLIC \"-//freedesktop//DTD D-BUS Bus Configuration 1.0//EN\"\n"
           " \"http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd\">\n"
           "<busconfig>\n"
           "  <type>session</type>\n"
           "  <listen>unix:path=" + run_user + "/bus</listen>\n"
           "  <servicedir>" + run_user + "/dbus-services</servicedir>\n"
           "  <policy context=\"default\">\n"
           "    <allow send_destination=\"*\" eavesdrop=\"true\"/>\n"
           "    <allow eavesdrop=\"true\"/>\n"
           "    <allow own=\"*\"/>\n"
           "    <allow user=\"*\"/>\n"
           "  </policy>\n"
           "</busconfig>\n";
}

std::vector<std::string> build_sandbox_dbus_bwrap_argv(const SandboxConfig &cfg,
                                                       const std::string &runtime_dir,
                                                       const std::string &fake_home,
                                                       const std::string &host_home,
                                                       unsigned int uid) {
    std::string run_user = "/run/user/" + std::to_string(uid);
    return build_sandbox_bwrap_argv(
        cfg,
        runtime_dir,
        fake_home,
        host_home,
        uid,
        {"dbus-daemon", "--config-file=" + run_user + "/dbus-session.conf", "--nofork", "--nopidfile"},
        "",
        false);
}

SandboxStatus query_sandbox_status(bool include_disk_size) {
    SandboxStatus st;
    st.bwrap_installed = has_executable("bwrap");
    st.labwc_installed = has_executable("labwc");
    st.runtime_dir = sandbox_runtime_dir();
    st.home_path = sandbox_home_dir();
    st.home_size_mb = include_disk_size ? calc_dir_size_mb(st.home_path) : 0;

    int pid = read_pid_file(sandbox_pid_file());
    std::error_code ec;
    bool sock = fs::exists(st.runtime_dir + "/" + sandbox_socket_name(), ec);
    st.socket_ready = sock;
    st.running = is_pid_alive(pid) && sock;
    st.compositor_pid = st.running ? pid : -1;

    int cpid = read_pid_file(sandbox_clip_pid_file());
    st.clip_sync_running = is_pid_alive(cpid);
    if (st.running) {
        st.app_count = std::max(0, count_sandbox_processes(st.home_path) - 1);
    }
    return st;
}

std::string sandbox_state_json() {
    SandboxConfig cfg = load_sandbox_config();
    SandboxStatus st = query_sandbox_status();
    std::ostringstream oss;
    oss << "{";
    oss << "\"bwrap_installed\":" << (st.bwrap_installed ? "true" : "false") << ",";
    oss << "\"labwc_installed\":" << (st.labwc_installed ? "true" : "false") << ",";
    oss << "\"running\":" << (st.running ? "true" : "false") << ",";
    oss << "\"compositor_pid\":" << st.compositor_pid << ",";
    oss << "\"socket_ready\":" << (st.socket_ready ? "true" : "false") << ",";
    oss << "\"clip_sync_running\":" << (st.clip_sync_running ? "true" : "false") << ",";
    oss << "\"home_size_mb\":" << st.home_size_mb << ",";
    oss << "\"home_path\":\"" << json_escape(st.home_path) << "\",";
    oss << "\"runtime_dir\":\"" << json_escape(st.runtime_dir) << "\",";
    oss << "\"allow_network\":" << (cfg.allow_network ? "true" : "false") << ",";
    oss << "\"sync_clipboard\":" << (cfg.sync_clipboard ? "true" : "false") << ",";
    oss << "\"perf_mode\":\"" << json_escape(cfg.perf_mode) << "\",";
    oss << "\"resolution\":\"" << json_escape(cfg.resolution) << "\",";
    oss << "\"rw_dirs\":[";
    for (size_t i = 0; i < cfg.rw_dirs.size(); ++i) {
        if (i) oss << ",";
        oss << "\"" << json_escape(cfg.rw_dirs[i]) << "\"";
    }
    oss << "],\"ro_dirs\":[";
    for (size_t i = 0; i < cfg.ro_dirs.size(); ++i) {
        if (i) oss << ",";
        oss << "\"" << json_escape(cfg.ro_dirs[i]) << "\"";
    }
    oss << "],\"apps\":[";
    for (size_t i = 0; i < cfg.apps.size(); ++i) {
        if (i) oss << ",";
        oss << "{"
            << "\"name\":\"" << json_escape(cfg.apps[i].name) << "\","
            << "\"cmd\":\"" << json_escape(cfg.apps[i].cmd) << "\","
            << "\"auto_start\":" << (cfg.apps[i].auto_start ? "true" : "false")
            << "}";
    }
    oss << "]}";
    return oss.str();
}

void stop_sandbox_clipboard_sync() {
    int pid = read_pid_file(sandbox_clip_pid_file());
    if (is_pid_alive(pid)) {
        ::kill(-pid, SIGTERM);
        ::kill(pid, SIGTERM);
    }
    std::error_code ec;
    fs::remove(sandbox_clip_pid_file(), ec);
}

void ensure_sandbox_clipboard_sync(bool enabled) {
    if (!enabled) {
        stop_sandbox_clipboard_sync();
        return;
    }
    SandboxStatus st = query_sandbox_status();
    if (!st.running || !has_executable("wl-paste") || !has_executable("wl-copy")) return;
    if (st.clip_sync_running) return;

    std::string bin = resolve_sandbox_bin();
    pid_t pid = ::fork();
    if (pid == 0) {
        ::setsid();
        ::signal(SIGCHLD, SIG_DFL);
        ::signal(SIGPIPE, SIG_DFL);
        ::execl(bin.c_str(), bin.c_str(), "--clip-sync", nullptr);
        ::execlp("spinel-sandbox", "spinel-sandbox", "--clip-sync", nullptr);
        _exit(127);
    }
    if (pid > 0) {
        write_text_file(sandbox_clip_pid_file(), std::to_string(pid) + "\n");
    }
}

void ensure_sandbox_shell_running(const SandboxConfig &cfg,
                                  const std::string &rt_dir,
                                  const std::string &fake_home) {
    int existing = read_pid_file(sandbox_shell_pid_file());
    if (is_pid_alive(existing)) return;
    if (!has_executable("bwrap")) return;

    std::string shell_bin = fs::exists("/usr/local/bin/spinel-shell")
        ? "/usr/local/bin/spinel-shell"
        : (has_executable("spinel-shell") ? "spinel-shell" : "");
    if (shell_bin.empty()) return;

    std::vector<std::string> bwrap_args = build_sandbox_bwrap_argv(
        cfg, rt_dir, fake_home, home_dir(), static_cast<unsigned int>(::getuid()),
        {shell_bin, "--sandbox"}, "", false);

    if (has_executable("systemd-run")) {
        bool host_prio = (cfg.perf_mode != "balanced");
        std::vector<std::string> wrapped = {
            "systemd-run", "--user", "--scope",
            "--slice=spinel-sandbox.slice",
            std::string("-pCPUWeight=") + (host_prio ? "20" : "50"),
            std::string("-pIOWeight=") + (host_prio ? "20" : "50"),
            "--"
        };
        wrapped.insert(wrapped.end(), bwrap_args.begin(), bwrap_args.end());
        bwrap_args.swap(wrapped);
    }

    std::string log_path = rt_dir + "/shell.log";
    pid_t pid = ::fork();
    if (pid == 0) {
        ::setsid();
        ::signal(SIGCHLD, SIG_DFL);
        ::signal(SIGPIPE, SIG_DFL);
        ::setenv("GSK_RENDERER", "cairo", 1);
        ::unsetenv("GBM_BACKEND");
        int log_fd = ::open(log_path.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0600);
        if (log_fd >= 0) {
            ::dup2(log_fd, STDOUT_FILENO);
            ::dup2(log_fd, STDERR_FILENO);
            if (log_fd > STDERR_FILENO) ::close(log_fd);
        }
        std::vector<char *> cargs;
        for (auto &a : bwrap_args) cargs.push_back(const_cast<char *>(a.c_str()));
        cargs.push_back(nullptr);
        ::execvp(cargs[0], cargs.data());
        _exit(127);
    }
    if (pid > 0) {
        write_text_file(sandbox_shell_pid_file(), std::to_string(pid) + "\n");
    }
}

bool start_sandbox_session(std::string &error_out) {
    if (!has_executable("bwrap")) {
        error_out = "未安装 bubblewrap (bwrap)，请执行 ./scripts/dev-deploy.sh --full 安装。";
        return false;
    }
    if (!has_executable("labwc")) {
        error_out = "未安装 labwc 合成器，无法启动平行桌面。";
        return false;
    }

    SandboxStatus cur = query_sandbox_status(false);
    SandboxConfig cfg = load_sandbox_config();
    if (cur.running) {
        ensure_sandbox_clipboard_sync(cfg.sync_clipboard);
        ensure_sandbox_shell_running(cfg, sandbox_runtime_dir(), sandbox_home_dir());
        return true;
    }

    std::string rt_dir = sandbox_runtime_dir();
    std::string fake_home = sandbox_home_dir();
    std::string cfg_dir = sandbox_labwc_dir();
    ensure_private_dir(rt_dir);
    seed_sandbox_home_basics(fake_home);
    ensure_private_dir(cfg_dir);

    // Clear stale sockets/lockfiles left over after crashes
    std::error_code ec;
    for (const char *stale : {"wayland-0", "wayland-0.lock", "wayland-1", "wayland-1.lock"}) {
        fs::remove(rt_dir + "/" + stale, ec);
    }
    write_text_file(cfg_dir + "/rc.xml", build_sandbox_rc_xml(cfg));

    int res_w = 1600, res_h = 900;
    is_valid_sandbox_resolution(cfg.resolution, res_w, res_h);

    const char *host_renderer = std::getenv("WLR_RENDERER");
    bool host_pixman = (host_renderer && std::string(host_renderer) == "pixman");
    bool used_pixman = host_pixman;
    bool has_systemd = has_executable("systemd-run");
    pid_t pid = -1;
    bool ready = false;

    if (has_systemd) {
        ready = spawn_headless_compositor_attempt(rt_dir, cfg_dir, cfg, true, host_pixman, pid);
        if (!ready && !host_pixman) {
            used_pixman = true;
            ready = spawn_headless_compositor_attempt(rt_dir, cfg_dir, cfg, true, true, pid);
        }
    }
    if (!ready) {
        used_pixman = host_pixman;
        ready = spawn_headless_compositor_attempt(rt_dir, cfg_dir, cfg, false, host_pixman, pid);
        if (!ready && !host_pixman) {
            used_pixman = true;
            ready = spawn_headless_compositor_attempt(rt_dir, cfg_dir, cfg, false, true, pid);
        }
    }
    if (!ready) {
        std::string err_line = trim_copy(read_first_line(rt_dir + "/labwc.log"));
        error_out = err_line.empty() ? "平行桌面 headless 合成器启动超时" : ("平行桌面启动失败: " + err_line);
        return false;
    }

    // Apply requested headless resolution and start isolated session D-Bus inside bwrap
    // so portals/file choosers render inside the sandbox Wayland display instead of leaking to host.
    apply_sandbox_resolution_live(res_w, res_h);
    start_sandbox_dbus_daemon(cfg, rt_dir, fake_home, used_pixman);

    ensure_sandbox_clipboard_sync(cfg.sync_clipboard);
    ensure_sandbox_shell_running(cfg, rt_dir, fake_home);
    append_app_log("Started SpinelOS parallel sandbox compositor");
    return true;
}

bool stop_sandbox_session(std::string &error_out) {
    (void)error_out;
    stop_sandbox_clipboard_sync();

    int spid = read_pid_file(sandbox_shell_pid_file());
    if (is_pid_alive(spid)) {
        ::kill(-spid, SIGTERM);
        ::kill(spid, SIGTERM);
    }

    int pid = read_pid_file(sandbox_pid_file());
    if (is_pid_alive(pid)) {
        ::kill(-pid, SIGTERM);
        ::kill(pid, SIGTERM);
        for (int i = 0; i < 20; ++i) {
            if (!is_pid_alive(pid)) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (is_pid_alive(pid)) {
            ::kill(-pid, SIGKILL);
            ::kill(pid, SIGKILL);
        }
    }

    int dpid = read_pid_file(sandbox_dbus_pid_file());
    if (is_pid_alive(dpid)) {
        ::kill(-dpid, SIGTERM);
        ::kill(dpid, SIGTERM);
        for (int i = 0; i < 10; ++i) {
            if (!is_pid_alive(dpid)) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }
        if (is_pid_alive(dpid)) {
            ::kill(-dpid, SIGKILL);
            ::kill(dpid, SIGKILL);
        }
    }

    std::error_code ec;
    fs::remove(sandbox_shell_pid_file(), ec);
    fs::remove(sandbox_pid_file(), ec);
    fs::remove(sandbox_dbus_pid_file(), ec);
    fs::remove(sandbox_runtime_dir() + "/" + sandbox_socket_name(), ec);
    fs::remove(sandbox_runtime_dir() + "/" + sandbox_socket_name() + ".lock", ec);
    fs::remove(sandbox_runtime_dir() + "/bus", ec);
    fs::remove(sandbox_clip_guard_file(), ec);
    return true;
}

bool reset_sandbox_home(std::string &error_out) {
    stop_sandbox_session(error_out);
    std::error_code ec;
    fs::remove_all(sandbox_home_dir(), ec);
    if (ec) {
        error_out = "清理沙箱临时主目录失败: " + ec.message();
        return false;
    }
    seed_sandbox_home_basics(sandbox_home_dir());
    append_app_log("Reset SpinelOS parallel sandbox temporary home");
    return true;
}

bool launch_in_sandbox(const std::vector<std::string> &cmd_args,
                       const std::string &workspace_dir,
                       std::string &error_out) {
    if (cmd_args.empty()) {
        error_out = "未指定要启动的命令";
        return false;
    }

    std::string cwd;
    if (!workspace_dir.empty()) {
        std::string norm;
        if (!is_valid_sandbox_mount_dir(workspace_dir, norm, error_out)) return false;
        SandboxConfig cur = load_sandbox_config();
        bool in_rw = std::find(cur.rw_dirs.begin(), cur.rw_dirs.end(), norm) != cur.rw_dirs.end();
        bool in_ro = std::find(cur.ro_dirs.begin(), cur.ro_dirs.end(), norm) != cur.ro_dirs.end();
        if (!in_rw && !in_ro) {
            if (!add_sandbox_mount_dir(norm, true, error_out)) return false;
        }
        cwd = norm;
    }

    if (!start_sandbox_session(error_out)) return false;

    SandboxConfig cfg = load_sandbox_config();
    std::string rt_dir = sandbox_runtime_dir();
    std::string fake_home = sandbox_home_dir();
    std::string host = home_dir();
    unsigned int uid = static_cast<unsigned int>(::getuid());
    std::vector<std::string> bwrap_args = build_sandbox_bwrap_argv(cfg, rt_dir, fake_home, host, uid, cmd_args, cwd);

    if (has_executable("systemd-run")) {
        bool host_prio = (cfg.perf_mode != "balanced");
        std::vector<std::string> wrapped = {
            "systemd-run", "--user", "--scope",
            "--slice=spinel-sandbox.slice",
            std::string("-pCPUWeight=") + (host_prio ? "20" : "50"),
            std::string("-pIOWeight=") + (host_prio ? "20" : "50"),
            "--"
        };
        wrapped.insert(wrapped.end(), bwrap_args.begin(), bwrap_args.end());
        bwrap_args.swap(wrapped);
    }

    spawn_argv_detached(bwrap_args);
    return true;
}

int handle_sandbox_clipboard_push(const std::string &side) {
    if (side != "host" && side != "sandbox") return 1;
    SandboxConfig cfg = load_sandbox_config();
    if (!cfg.sync_clipboard) return 0;

    std::ostringstream oss;
    oss << std::cin.rdbuf();
    std::string text = oss.str();
    if (text.empty()) return 0;
    if (text.size() > 1024 * 1024) return 0;  // 1MB safety cap

    std::string digest = hash_hex(text);
    std::string guard_path = sandbox_clip_guard_file();
    int lock_fd = ::open((guard_path + ".lock").c_str(), O_CREAT | O_RDWR, 0600);
    if (lock_fd >= 0) ::flock(lock_fd, LOCK_EX);

    std::string prev = trim_copy(read_first_line(guard_path));
    if (prev == digest) {
        if (lock_fd >= 0) {
            ::flock(lock_fd, LOCK_UN);
            ::close(lock_fd);
        }
        return 0;
    }
    write_text_file(guard_path, digest + "\n");
    if (lock_fd >= 0) {
        ::flock(lock_fd, LOCK_UN);
        ::close(lock_fd);
    }

    // side == "host" means host clipboard changed -> push to sandbox
    // side == "sandbox" means sandbox clipboard changed -> push to host
    const char *host_wd = std::getenv("WAYLAND_DISPLAY");
    std::string target_rt = (side == "host") ? sandbox_runtime_dir() : host_runtime_dir();
    std::string target_wd = (side == "host") ? sandbox_socket_name() : ((host_wd && *host_wd) ? host_wd : "wayland-1");

    int pipefd[2]{-1, -1};
    if (::pipe(pipefd) != 0) return 1;
    pid_t pid = ::fork();
    if (pid == 0) {
        ::close(pipefd[1]);
        ::dup2(pipefd[0], STDIN_FILENO);
        ::close(pipefd[0]);
        ::setenv("XDG_RUNTIME_DIR", target_rt.c_str(), 1);
        ::setenv("WAYLAND_DISPLAY", target_wd.c_str(), 1);
        ::execlp("wl-copy", "wl-copy", "--type", "text/plain;charset=utf-8", nullptr);
        _exit(127);
    }
    ::close(pipefd[0]);
    if (pid > 0) {
        size_t off = 0;
        while (off < text.size()) {
            ssize_t w = ::write(pipefd[1], text.data() + off, text.size() - off);
            if (w <= 0) break;
            off += static_cast<size_t>(w);
        }
        ::close(pipefd[1]);
        int st = 0;
        ::waitpid(pid, &st, 0);
        return 0;
    }
    ::close(pipefd[1]);
    return 1;
}

int run_sandbox_clipboard_daemon() {
    ensure_private_dir(sandbox_runtime_dir());
    std::string bin = resolve_sandbox_bin();
    const char *host_wd_env = std::getenv("WAYLAND_DISPLAY");
    std::string host_wd = (host_wd_env && *host_wd_env) ? host_wd_env : "wayland-1";
    std::string host_rt = host_runtime_dir();
    std::string sb_rt = sandbox_runtime_dir();
    std::string sb_wd = sandbox_socket_name();

    auto spawn_watcher = [&](const std::string &rt, const std::string &wd, const char *side) -> pid_t {
        pid_t p = ::fork();
        if (p == 0) {
            ::setenv("XDG_RUNTIME_DIR", rt.c_str(), 1);
            ::setenv("WAYLAND_DISPLAY", wd.c_str(), 1);
            ::setenv("SPINEL_HOST_RUNTIME_DIR", host_rt.c_str(), 1);
            ::setenv("SPINEL_HOST_WAYLAND_DISPLAY", host_wd.c_str(), 1);
            ::execlp("wl-paste", "wl-paste", "--no-newline", "--type", "text",
                     "--watch", bin.c_str(), "--clip-push", side, nullptr);
            _exit(127);
        }
        return p;
    };

    pid_t h2s = spawn_watcher(host_rt, host_wd, "host");
    pid_t s2h = spawn_watcher(sb_rt, sb_wd, "sandbox");

    signal(SIGTERM, +[](int) { _exit(0); });
    signal(SIGINT, +[](int) { _exit(0); });

    while (true) {
        int st = 0;
        pid_t done = ::wait(&st);
        if (done < 0 && errno == EINTR) continue;
        SandboxConfig cfg = load_sandbox_config();
        SandboxStatus sb = query_sandbox_status();
        if (!cfg.sync_clipboard || !sb.running) break;
        if (done == h2s) h2s = spawn_watcher(host_rt, host_wd, "host");
        else if (done == s2h) s2h = spawn_watcher(sb_rt, sb_wd, "sandbox");
        else std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }

    if (h2s > 1) ::kill(h2s, SIGTERM);
    if (s2h > 1) ::kill(s2h, SIGTERM);
    return 0;
}

namespace {

bool is_sandbox_diff_noise(const std::string &rel) {
    static const char *kPrefixNoise[] = {
        ".cache/",
        ".dbus/",
        ".local/share/Trash/",
        ".local/share/gvfs-metadata/",
        ".config/gtk-3.0/",
        ".config/gtk-4.0/",
        ".config/fontconfig/",
        ".config/pulse/",
        ".config/dconf/",
        ".config/ibus/",
    };
    for (const char *pfx : kPrefixNoise) {
        size_t len = std::strlen(pfx);
        if (rel == std::string(pfx, len - 1) || rel.compare(0, len, pfx) == 0) {
            return true;
        }
    }
    if (rel == ".Xauthority" || rel == ".ICEauthority" ||
        rel == ".local/share/recently-used.xbel" ||
        rel == ".bash_history" || rel == ".zsh_history") {
        return true;
    }
    if (rel.size() > 5 && rel.compare(rel.size() - 5, 5, ".lock") == 0) return true;
    if (rel.find(".tmp.") != std::string::npos) return true;
    return false;
}

bool read_bytes_for_diff(const fs::path &p, std::string &out, size_t max_bytes = 65536) {
    out.clear();
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs.is_open()) return false;
    std::ostringstream oss;
    char buf[4096];
    size_t got_total = 0;
    while (ifs.good() && got_total < max_bytes) {
        ifs.read(buf, std::min(sizeof(buf), max_bytes - got_total));
        std::streamsize n = ifs.gcount();
        if (n <= 0) break;
        oss.write(buf, n);
        got_total += static_cast<size_t>(n);
    }
    out = oss.str();
    return true;
}

bool files_identical_bytes(const fs::path &a, const fs::path &b, uint64_t known_size) {
    std::error_code ec;
    uint64_t sb = fs::file_size(b, ec);
    if (ec || sb != known_size) return false;
    if (known_size == 0) return true;

    std::ifstream fa(a, std::ios::binary);
    std::ifstream fb(b, std::ios::binary);
    if (!fa.is_open() || !fb.is_open()) return false;
    char ba[8192];
    char bb[8192];
    while (fa.good() && fb.good()) {
        fa.read(ba, sizeof(ba));
        fb.read(bb, sizeof(bb));
        std::streamsize na = fa.gcount();
        std::streamsize nb = fb.gcount();
        if (na != nb) return false;
        if (na <= 0) break;
        if (std::memcmp(ba, bb, static_cast<size_t>(na)) != 0) return false;
    }
    return fa.eof() && fb.eof();
}

bool looks_like_text(const std::string &s) {
    size_t non_print = 0;
    size_t sample = std::min<size_t>(s.size(), 4096);
    for (size_t i = 0; i < sample; ++i) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == 0) return false;
        if (c < 0x09 || (c > 0x0d && c < 0x20)) ++non_print;
    }
    return sample == 0 || (non_print * 20 <= sample);
}

std::string build_compact_diff_preview(const std::string &rel,
                                       const std::string &host_txt,
                                       const std::string &sb_txt,
                                       bool is_added) {
    std::vector<std::string> b_lines = split_lines(sb_txt);
    std::ostringstream diff;
    diff << "--- a/" << rel << "\n"
         << "+++ b/" << rel << "\n";
    if (is_added) {
        size_t limit = std::min<size_t>(b_lines.size(), 18);
        diff << "@@ -0,0 +1," << b_lines.size() << " @@\n";
        for (size_t i = 0; i < limit; ++i) {
            diff << "+" << b_lines[i] << "\n";
        }
        if (b_lines.size() > limit) {
            diff << "... (+" << (b_lines.size() - limit) << " 行)\n";
        }
        return redact_sensitive_text_ex(diff.str(), false);
    }

    std::vector<std::string> a_lines = split_lines(host_txt);
    size_t prefix = 0;
    while (prefix < a_lines.size() && prefix < b_lines.size() && a_lines[prefix] == b_lines[prefix]) {
        ++prefix;
    }
    size_t suffix = 0;
    while (prefix + suffix < a_lines.size() &&
           prefix + suffix < b_lines.size() &&
           a_lines[a_lines.size() - 1 - suffix] == b_lines[b_lines.size() - 1 - suffix]) {
        ++suffix;
    }

    size_t ctx_start = prefix > 2 ? prefix - 2 : 0;
    size_t a_end = a_lines.size() - suffix;
    size_t b_end = b_lines.size() - suffix;
    diff << "@@ -" << (ctx_start + 1) << "," << (a_end - ctx_start)
         << " +" << (ctx_start + 1) << "," << (b_end - ctx_start) << " @@\n";
    for (size_t i = ctx_start; i < prefix; ++i) {
        diff << " " << a_lines[i] << "\n";
    }
    size_t emitted = 0;
    for (size_t i = prefix; i < a_end && emitted < 12; ++i, ++emitted) {
        diff << "-" << a_lines[i] << "\n";
    }
    if (a_end - prefix > 12) {
        diff << "... (-" << (a_end - prefix - 12) << " 行)\n";
    }
    emitted = 0;
    for (size_t i = prefix; i < b_end && emitted < 16; ++i, ++emitted) {
        diff << "+" << b_lines[i] << "\n";
    }
    if (b_end - prefix > 16) {
        diff << "... (+" << (b_end - prefix - 16) << " 行)\n";
    }
    for (size_t i = 0; i < std::min<size_t>(suffix, 2); ++i) {
        diff << " " << b_lines[b_end + i] << "\n";
    }
    return redact_sensitive_text_ex(diff.str(), false);
}

std::string sandbox_merge_store_dir() {
    const char *env = std::getenv("SPINEL_SANDBOX_MERGE_DIR");
    if (env && *env) return std::string(env);
    const char *xdg = std::getenv("XDG_DATA_HOME");
    std::string base = (xdg && *xdg) ? std::string(xdg) : (home_dir() + "/.local/share");
    return base + "/spinelos/sandbox-merges";
}

bool is_safe_merge_id(const std::string &id) {
    if (id.rfind("sbmerge-", 0) != 0 || id.size() > 72) return false;
    for (unsigned char c : id) {
        if (!std::isalnum(c) && c != '-' && c != '_') return false;
    }
    return true;
}

bool is_path_within(const fs::path &child, const fs::path &root) {
    std::error_code ec;
    fs::path cr = fs::weakly_canonical(root, ec);
    if (ec) return false;
    fs::path cc = fs::weakly_canonical(child, ec);
    if (ec) return false;
    auto it_r = cr.begin();
    auto it_c = cc.begin();
    for (; it_r != cr.end(); ++it_r, ++it_c) {
        if (it_c == cc.end() || *it_r != *it_c) return false;
    }
    return true;
}

std::string generate_sandbox_merge_id() {
    static std::atomic<unsigned long long> seq{0};
    long long ts = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                       .count();
    return "sbmerge-" + std::to_string(ts) + "-" + std::to_string(seq.fetch_add(1) + 1);
}

}  // namespace

bool is_valid_sandbox_rel_path(const std::string &rel, std::string &norm_out) {
    norm_out.clear();
    std::string t = trim_copy(rel);
    if (t.empty() || t.front() == '/' || t.find('\0') != std::string::npos ||
        t.find('\n') != std::string::npos || t.find('\r') != std::string::npos) {
        return false;
    }
    fs::path p(t);
    if (p.is_absolute()) return false;
    std::vector<std::string> parts;
    for (const auto &comp : p) {
        std::string s = comp.string();
        if (s.empty() || s == ".") continue;
        if (s == "..") return false;
        parts.push_back(std::move(s));
    }
    if (parts.empty()) return false;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) norm_out += '/';
        norm_out += parts[i];
    }
    // Block host shell startup files, credential dirs, and autostart/systemd hooks from sandbox merge
    static const char *const kBlockedMergeExact[] = {
        ".bashrc", ".bash_profile", ".bash_login", ".profile",
        ".zshrc", ".zprofile", ".zshenv", ".xinitrc", ".xprofile"
    };
    for (const char *b : kBlockedMergeExact) {
        if (norm_out == b) return false;
    }
    static const char *const kBlockedMergePrefixes[] = {
        ".ssh/", ".gnupg/", ".pki/", ".config/systemd/", ".config/autostart/",
        ".config/spinelos/", ".local/share/applications/"
    };
    for (const char *bp : kBlockedMergePrefixes) {
        if (norm_out.rfind(bp, 0) == 0) return false;
    }
    return !is_sandbox_diff_noise(norm_out);
}

SandboxDiffReport collect_sandbox_diff(const std::string &sandbox_root,
                                       const std::string &host_root,
                                       size_t max_items) {
    SandboxDiffReport rep;
    rep.sandbox_root = sandbox_root.empty() ? sandbox_home_dir() : sandbox_root;
    rep.host_root = host_root.empty() ? home_dir() : host_root;
    size_t clamped_max = std::clamp<size_t>(max_items, 1, 256);

    std::error_code ec;
    if (!fs::is_directory(rep.sandbox_root, ec)) {
        return rep;
    }

    fs::path sb_base(rep.sandbox_root);
    fs::path host_base(rep.host_root);
    auto opts = fs::directory_options::skip_permission_denied;
    fs::recursive_directory_iterator it(sb_base, opts, ec);
    fs::recursive_directory_iterator end;

    for (; it != end && rep.total_scanned < 4000; it.increment(ec)) {
        if (ec) {
            ec.clear();
            continue;
        }
        ++rep.total_scanned;
        fs::path rel_p = fs::relative(it->path(), sb_base, ec);
        if (ec) continue;
        std::string rel = rel_p.generic_string();
        if (rel.empty() || rel == ".") continue;

        if (is_sandbox_diff_noise(rel)) {
            if (it->is_directory(ec)) it.disable_recursion_pending();
            continue;
        }

        fs::file_status sb_st = it->symlink_status(ec);
        if (ec) continue;
        if (fs::is_directory(sb_st)) {
            continue;
        }
        if (!fs::is_regular_file(sb_st) && !fs::is_symlink(sb_st)) {
            continue;
        }

        std::string norm_rel;
        if (!is_valid_sandbox_rel_path(rel, norm_rel)) continue;

        fs::path host_p = host_base / norm_rel;
        fs::file_status host_st = fs::symlink_status(host_p, ec);
        bool host_exists = (!ec && fs::exists(host_st));

        bool changed = false;
        bool is_sym = fs::is_symlink(sb_st);
        uint64_t sb_size = 0;
        uint64_t h_size = 0;

        if (is_sym) {
            sb_size = 0;
            fs::path sb_tgt = fs::read_symlink(it->path(), ec);
            if (!host_exists) {
                changed = true;
            } else if (!fs::is_symlink(host_st)) {
                changed = true;
            } else {
                fs::path h_tgt = fs::read_symlink(host_p, ec);
                changed = (sb_tgt != h_tgt);
            }
        } else {
            sb_size = fs::file_size(it->path(), ec);
            if (ec) sb_size = 0;
            if (!host_exists) {
                changed = true;
            } else if (!fs::is_regular_file(host_st)) {
                changed = true;
            } else {
                h_size = fs::file_size(host_p, ec);
                if (ec) h_size = 0;
                changed = !files_identical_bytes(it->path(), host_p, sb_size);
            }
        }

        if (!changed) continue;

        if (rep.items.size() >= clamped_max) {
            rep.truncated = true;
            continue;
        }

        SandboxDiffItem item;
        item.rel_path = norm_rel;
        item.sandbox_abs = it->path().string();
        item.host_abs = host_p.string();
        item.change_type = host_exists ? "modified" : "added";
        item.is_symlink = is_sym;
        item.sandbox_size = sb_size;
        item.host_size = h_size;

        if (!is_sym && sb_size <= 65536) {
            std::string sb_txt;
            if (read_bytes_for_diff(it->path(), sb_txt, 65536) && looks_like_text(sb_txt)) {
                std::string host_txt;
                bool host_text_ok = true;
                if (host_exists && fs::is_regular_file(host_st) && h_size <= 65536) {
                    if (!read_bytes_for_diff(host_p, host_txt, 65536) || !looks_like_text(host_txt)) {
                        host_text_ok = false;
                    }
                } else if (host_exists) {
                    host_text_ok = false;
                }
                if (host_text_ok) {
                    item.is_text = true;
                    item.unified_diff = build_compact_diff_preview(
                        norm_rel, host_txt, sb_txt, !host_exists);
                }
            }
        }

        if (item.change_type == "added") ++rep.added_count;
        else ++rep.modified_count;
        rep.total_bytes += item.sandbox_size;
        rep.items.push_back(std::move(item));
    }

    std::sort(rep.items.begin(), rep.items.end(), [](const SandboxDiffItem &a, const SandboxDiffItem &b) {
        if (a.change_type != b.change_type) return a.change_type < b.change_type;
        return a.rel_path < b.rel_path;
    });
    return rep;
}

SandboxMergeResult merge_sandbox_artifacts(const std::vector<std::string> &selected_rel_paths,
                                           const std::string &sandbox_root,
                                           const std::string &host_root,
                                           bool create_backup,
                                           bool prune_sandbox) {
    SandboxMergeResult res;
    if (selected_rel_paths.empty()) {
        res.error = "未选中任何需要合入宿主机的文件";
        return res;
    }

    std::string sb_root = sandbox_root.empty() ? sandbox_home_dir() : sandbox_root;
    std::string dst_root = host_root.empty() ? home_dir() : host_root;
    std::error_code ec;
    if (!fs::is_directory(sb_root, ec) || !fs::is_directory(dst_root, ec)) {
        res.error = "沙箱或宿主机目标根目录不存在";
        return res;
    }

    std::vector<std::string> clean_paths;
    clean_paths.reserve(selected_rel_paths.size());
    for (const auto &raw_rel : selected_rel_paths) {
        std::string norm;
        if (!is_valid_sandbox_rel_path(raw_rel, norm)) {
            res.error = "拒绝非法或系统受保护相对路径: " + raw_rel;
            return res;
        }
        if (std::find(clean_paths.begin(), clean_paths.end(), norm) == clean_paths.end()) {
            clean_paths.push_back(std::move(norm));
        }
    }

    res.merge_id = generate_sandbox_merge_id();
    fs::path tx_dir = fs::path(sandbox_merge_store_dir()) / res.merge_id;
    fs::path backup_dir = tx_dir / "backups";
    if (create_backup) {
        fs::create_directories(backup_dir, ec);
        if (ec) {
            res.error = "无法创建可逆备份目录: " + ec.message();
            return res;
        }
        ::chmod(tx_dir.c_str(), 0700);
        ::chmod(backup_dir.c_str(), 0700);
    }

    std::ostringstream manifest;
    manifest << "{\n"
             << "  \"merge_id\": \"" << json_escape(res.merge_id) << "\",\n"
             << "  \"sandbox_root\": \"" << json_escape(sb_root) << "\",\n"
             << "  \"host_root\": \"" << json_escape(dst_root) << "\",\n"
             << "  \"entries\": [\n";
    size_t manifest_entries = 0;

    for (const auto &norm : clean_paths) {
        fs::path src = fs::path(sb_root) / norm;
        fs::path dst = fs::path(dst_root) / norm;

        fs::file_status src_st = fs::symlink_status(src, ec);
        if (ec || (!fs::is_regular_file(src_st) && !fs::is_symlink(src_st))) {
            res.error = "沙箱源文件不存在或不可合入: " + norm;
            return res;
        }
        if (!is_path_within(src.parent_path(), sb_root)) {
            res.error = "源路径越界沙箱根目录: " + norm;
            return res;
        }
        if (fs::is_symlink(src_st)) {
            fs::path sym_target = fs::read_symlink(src, ec);
            if (ec || sym_target.empty() || sym_target.is_absolute()) {
                res.error = "拒绝合入指向绝对路径的符号链接: " + norm;
                return res;
            }
            fs::path resolved_sym = fs::weakly_canonical(src.parent_path() / sym_target, ec);
            if (ec || !is_path_within(resolved_sym, sb_root)) {
                res.error = "拒绝合入逃逸沙箱根目录的符号链接: " + norm;
                return res;
            }
        }

        fs::create_directories(dst.parent_path(), ec);
        if (ec || !is_path_within(dst.parent_path(), dst_root)) {
            res.error = "宿主机目标路径创建失败或越界: " + norm;
            return res;
        }

        fs::file_status dst_st = fs::symlink_status(dst, ec);
        bool existed = (!ec && fs::exists(dst_st));
        if (existed && fs::is_directory(dst_st)) {
            res.error = "宿主机同名路径为目录，拒绝覆盖: " + norm;
            return res;
        }

        if (existed && create_backup) {
            fs::path bak = backup_dir / norm;
            fs::create_directories(bak.parent_path(), ec);
            if (fs::is_symlink(dst_st)) {
                fs::copy_symlink(dst, bak, ec);
            } else {
                fs::copy_file(dst, bak, fs::copy_options::overwrite_existing, ec);
            }
            if (ec) {
                res.error = "备份宿主机原文件失败 (" + norm + "): " + ec.message();
                return res;
            }
        }

        fs::path tmp_dst = dst.parent_path() / (".spinel-merge-" + res.merge_id + ".tmp");
        fs::remove(tmp_dst, ec);
        if (fs::is_symlink(src_st)) {
            fs::copy_symlink(src, tmp_dst, ec);
        } else {
            fs::copy_file(src, tmp_dst, fs::copy_options::overwrite_existing, ec);
        }
        if (ec) {
            fs::remove(tmp_dst, ec);
            res.error = "复制沙箱产物失败 (" + norm + "): " + ec.message();
            return res;
        }
        fs::rename(tmp_dst, dst, ec);
        if (ec) {
            fs::remove(tmp_dst, ec);
            res.error = "原子替换目标文件失败 (" + norm + "): " + ec.message();
            return res;
        }

        if (prune_sandbox) {
            fs::remove(src, ec);
        }

        if (existed) ++res.overwritten_count;
        else ++res.added_count;
        ++res.applied_count;

        if (manifest_entries > 0) manifest << ",\n";
        manifest << "    {\"rel\": \"" << json_escape(norm)
                 << "\", \"dst\": \"" << json_escape(dst.string())
                 << "\", \"op\": \"" << (existed ? "modified" : "added")
                 << "\", \"backup\": \"" << json_escape(existed && create_backup ? (backup_dir / norm).string() : "")
                 << "\"}";
        ++manifest_entries;
    }

    manifest << "\n  ]\n}\n";
    if (create_backup) {
        write_text_file((tx_dir / "manifest.json").string(), manifest.str());
        ::chmod((tx_dir / "manifest.json").c_str(), 0600);
    }

    res.ok = true;
    std::ostringstream sum;
    sum << "已从沙箱合入 " << res.applied_count << " 项产物到宿主机";
    if (res.added_count > 0 || res.overwritten_count > 0) {
        sum << "（新增 " << res.added_count << " · 覆盖 " << res.overwritten_count << "）";
    }
    res.summary = sum.str();
    append_app_log("[SandboxMerge] " + res.merge_id + ": " + res.summary);
    return res;
}

bool undo_sandbox_merge(const std::string &merge_id,
                        std::string &summary_out,
                        std::string &error_out) {
    summary_out.clear();
    error_out.clear();
    std::string id = trim_copy(merge_id);
    if (!is_safe_merge_id(id)) {
        error_out = "无效的沙箱合入事务 ID: " + id;
        return false;
    }

    fs::path tx_dir = fs::path(sandbox_merge_store_dir()) / id;
    fs::path mf_path = tx_dir / "manifest.json";
    std::ifstream ifs(mf_path);
    if (!ifs.is_open()) {
        error_out = "未找到可撤销的合入事务记录: " + id;
        return false;
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    std::string text = oss.str();

    struct UndoEntry {
        std::string rel;
        std::string dst;
        std::string op;
        std::string backup;
    };
    std::vector<UndoEntry> entries;

    for (const auto &line : split_lines(text)) {
        if (line.find("\"dst\":") == std::string::npos) continue;
        auto extract = [&](const char *key) -> std::string {
            std::string pat = std::string("\"") + key + "\": \"";
            size_t pos = line.find(pat);
            if (pos == std::string::npos) return "";
            pos += pat.size();
            std::string val;
            while (pos < line.size()) {
                char c = line[pos++];
                if (c == '"') break;
                if (c == '\\' && pos < line.size()) {
                    char n = line[pos++];
                    if (n == 'n') val += '\n';
                    else if (n == 'r') val += '\r';
                    else if (n == 't') val += '\t';
                    else val += n;
                } else {
                    val += c;
                }
            }
            return val;
        };
        UndoEntry e;
        e.rel = extract("rel");
        e.dst = extract("dst");
        e.op = extract("op");
        e.backup = extract("backup");
        if (!e.dst.empty() && !e.rel.empty()) entries.push_back(std::move(e));
    }

    if (entries.empty()) {
        error_out = "合入事务清单为空，无法回滚";
        return false;
    }

    size_t restored = 0;
    size_t removed = 0;
    std::error_code ec;
    for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
        fs::path dst(it->dst);
        if (it->op == "added") {
            if (fs::remove(dst, ec)) ++removed;
        } else if (it->op == "modified" && !it->backup.empty()) {
            fs::path bak(it->backup);
            fs::file_status bst = fs::symlink_status(bak, ec);
            if (!ec && fs::exists(bst)) {
                fs::create_directories(dst.parent_path(), ec);
                if (fs::is_symlink(bst)) {
                    fs::remove(dst, ec);
                    fs::copy_symlink(bak, dst, ec);
                } else {
                    fs::copy_file(bak, dst, fs::copy_options::overwrite_existing, ec);
                }
                if (!ec) ++restored;
            }
        }
    }

    fs::remove_all(tx_dir, ec);
    std::ostringstream sum;
    sum << "已撤销沙箱合入（恢复 " << restored << " 项原文件 · 移除 " << removed << " 项新增文件）";
    summary_out = sum.str();
    append_app_log("[SandboxMerge] undo " + id + ": " + summary_out);
    return true;
}

std::string format_gtk_action_string_param(const std::string &arg) {
    if (arg.empty()) return "[]";
    std::string escaped;
    escaped.reserve(arg.size() + 4);
    for (char c : arg) {
        if (c == '\\' || c == '\'') escaped.push_back('\\');
        escaped.push_back(c);
    }
    return "[<'" + escaped + "'>]";
}
