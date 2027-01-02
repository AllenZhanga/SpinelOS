#include "test_harness.hpp"
#include "ai/agent_tracker.hpp"
#include "ai/llm_http.hpp"
#include "files_appimage.hpp"
#include "files_network.hpp"
#include "ime/control.hpp"
#include "net_traffic.hpp"
#include "phone_drop.hpp"
#include "shell/dock_geometry.hpp"
#include "shell/launcher_tools.hpp"
#include "sys/ime_dict_manager.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace spinel_test {

namespace {

void test_ime_preferences() {
    EXPECT(query_ime_status().native);
    EXPECT(!query_ime_status().running);
    EXPECT(!set_ime_preferences(nullptr, "ime:preferences-set\npage_size=5"));
    ensure_input_defaults(true);
    EXPECT(!fs::exists(fs::path(home_dir()) / ".config/fcitx5"));
    EXPECT(!fs::exists(fs::path(home_dir()) / ".local/share/fcitx5"));
}

void test_system_control_configs() {
    // Shortcuts config + invalid injection rejection
    fs::path sc_path = fs::path(home_dir()) / ".config/spinelos/shortcuts.conf";
    EXPECT(write_text_file(sc_path.string(),
                           "screenshot_area=C-S-a\n"
                           "screenshot_full=bad;rm -rf /\n"
                           "lock_screen=W-Escape\n"
                           "open_terminal=W-t\n"));
    ShortcutConfig sc = load_shortcuts_config();
    EXPECT(sc.screenshot_area == "C-S-a");
    EXPECT(sc.screenshot_full == "Print");  // invalid value rejected, keeps default
    EXPECT(sc.lock_screen == "W-Escape");
    EXPECT(sc.open_terminal == "W-t");

    // Idle lock & DND config persistence
    EXPECT(get_idle_lock_enabled() == false);
    set_idle_lock_enabled(nullptr, true);
    EXPECT(get_idle_lock_enabled() == true);
    set_idle_lock_enabled(nullptr, false);
    EXPECT(get_idle_lock_enabled() == false);

    EXPECT(get_dnd_enabled() == false);
    toggle_dnd_mode(nullptr);
    EXPECT(get_dnd_enabled() == true);
    toggle_dnd_mode(nullptr);
    EXPECT(get_dnd_enabled() == false);

    // Mako config sync includes DND rule
    sync_notification_theme(true);
    std::ifstream mako_ifs(fs::path(home_dir()) / ".config/mako/config");
    std::ostringstream mako_buf;
    mako_buf << mako_ifs.rdbuf();
    EXPECT(mako_buf.str().find("[mode=do-not-disturb]") != std::string::npos);

    // Clipboard clear removes history cleanly
    EXPECT(write_text_file((fs::path(spinel_state_dir()) / "clipboard_history.tsv").string(),
                           "1000\thello\\nworld\n"));
    auto clips = load_clipboard_history();
    EXPECT(clips.size() == 1);
    if (!clips.empty()) {
        EXPECT(clips[0].text == "hello\nworld");
    }
    clear_clipboard_history();
    EXPECT(load_clipboard_history().empty());

    // labwc config generation (workspaces + snapping + media OSD keys)
    EXPECT(write_labwc_rc(true, sc));
    std::ifstream rc_ifs(fs::path(home_dir()) / ".config/labwc/rc.xml");
    std::ostringstream rc_buf;
    rc_buf << rc_ifs.rdbuf();
    std::string rc_xml = rc_buf.str();
    EXPECT(rc_xml.find("<desktops number=\"4\">") != std::string::npos);
    EXPECT(rc_xml.find("SnapToEdge") != std::string::npos);
    EXPECT(rc_xml.find("GoToDesktop") != std::string::npos);
    EXPECT(rc_xml.find("XF86AudioRaiseVolume") != std::string::npos);

    // OOBE welcome state persistence
    EXPECT(is_welcome_completed() == false);
    mark_welcome_completed();
    EXPECT(is_welcome_completed() == true);

    ensure_input_defaults(true);
    EXPECT(fs::exists(fs::path(home_dir()) / ".config/electron-flags.conf"));
    EXPECT(fs::exists(fs::path(home_dir()) / ".config/code-flags.conf"));

    // Spinel Doctor checks + log/credential redaction
    std::string raw_secret =
        "Proxy=http://alice:TopSecret99@127.0.0.1:7890\n"
        "Home=/home/alice/.config/spinelos/apps.log\n"
        "Uri=file:///home/alice/Desktop/shot.png\n"
        "wifi-sec.psk:MyWifiPass42 password=hunter2 token=abc123xyz\n"
        "BSSID=12:34:56:78:9A:BC\n";
    std::string redacted = redact_sensitive_text(raw_secret);
    EXPECT(redacted.find("TopSecret99") == std::string::npos);
    EXPECT(redacted.find("MyWifiPass42") == std::string::npos);
    EXPECT(redacted.find("hunter2") == std::string::npos);
    EXPECT(redacted.find("abc123xyz") == std::string::npos);
    EXPECT(redacted.find("alice") == std::string::npos);
    EXPECT(redacted.find("78:9A:BC") == std::string::npos);
    EXPECT(redacted.find("http://***@127.0.0.1:7890") != std::string::npos);
    EXPECT(redacted.find("/home/<REDACTED>/.config") != std::string::npos);
    EXPECT(redacted.find("12:34:56:**:**:**") != std::string::npos);

    auto doc_checks = run_system_health_checks();
    EXPECT(doc_checks.size() == 10);
    bool has_drv_check = false, has_upd_check = false;
    for (const auto &c : doc_checks) {
        if (c.id == "gpu_driver_ver") has_drv_check = true;
        if (c.id == "sys_updates") has_upd_check = true;
    }
    EXPECT(has_drv_check && has_upd_check);
    std::string doc_report = build_redacted_diagnostic_report();
    EXPECT(doc_report.find("Spinel OS Doctor Diagnostic Report") != std::string::npos);
    EXPECT(doc_report.find("[Health Checks]") != std::string::npos);
}

void test_ipc_router() {
    // Legacy key=value payload parsing
    IpcRequest leg;
    EXPECT(parse_ipc_request("perf:set\nmangohud=full\nfps_limit=120\n", leg));
    EXPECT(!leg.is_json);
    EXPECT(!leg.has_id);
    EXPECT(leg.method == "perf:set");
    EXPECT(leg.param("mangohud") == "full");
    EXPECT(leg.param("fps_limit") == "120");

    // Structured JSON-RPC request parsing (dotted method + escaped chars)
    IpcRequest jr;
    EXPECT(parse_ipc_request(R"({"id":42,"method":"settings.proxy-save","params":{"http_proxy":"http://127.0.0.1:7890","enabled":true}})", jr));
    EXPECT(jr.is_json);
    EXPECT(jr.has_id);
    EXPECT(jr.id_json == "42");
    EXPECT(jr.method == "settings:proxy-save");
    EXPECT(jr.param("http_proxy") == "http://127.0.0.1:7890");
    EXPECT(jr.param("enabled") == "true");
    EXPECT(jr.legacy_raw.find("settings:proxy-save\n") == 0);

    // Malformed / empty JSON rejection
    IpcRequest bad;
    EXPECT(!parse_ipc_request("", bad));
    EXPECT(!parse_ipc_request("{bad json", bad));
    EXPECT(!parse_ipc_request(R"({"id":1})", bad));

    // Mock dispatch verification (legacy + JSON + unknown method)
    static std::string last_tab;
    static std::string last_store_focus;
    static bool cancel_called;
    static uint64_t last_max_wid;
    static uint64_t last_min_wid;
    static int last_ws_switch;
    static int last_ws_step;
    last_tab.clear();
    last_store_focus.clear();
    cancel_called = false;
    last_max_wid = 0;
    last_min_wid = 0;
    last_ws_switch = 0;
    last_ws_step = 0;

    IpcHostActions mock_actions;
    mock_actions.open_settings = +[](AppState *, const std::string &tab) { last_tab = tab; };
    mock_actions.open_store = +[](AppState *, const std::string &focus) { last_store_focus = focus; };
    mock_actions.store_cancel = +[](AppState *) { cancel_called = true; };
    mock_actions.window_maximize = +[](uint64_t wid) { last_max_wid = wid; };
    mock_actions.window_minimize = +[](uint64_t wid) { last_min_wid = wid; };
    mock_actions.workspace_switch = +[](int idx1) { last_ws_switch = idx1; };
    mock_actions.workspace_step = +[](int delta) { last_ws_step = delta; };

    AppState dummy;
    std::string reply;
    EXPECT(dispatch_ipc_command(&dummy, "monitor:temp-clean", mock_actions, &reply));
    EXPECT(dispatch_ipc_command(&dummy, R"({"id":"mem","method":"monitor.memory-clean"})", mock_actions, &reply));
    EXPECT(reply.find("\"id\":\"mem\"") != std::string::npos && reply.find("\"ok\":true") != std::string::npos);
    EXPECT(dispatch_ipc_command(&dummy, R"({"id":"r1","method":"settings.open","params":{"tab":"appearance"}})", mock_actions, &reply));
    EXPECT(last_tab == "appearance");
    EXPECT(reply.find("\"id\":\"r1\"") != std::string::npos);
    EXPECT(reply.find("\"ok\":true") != std::string::npos);

    reply.clear();
    EXPECT(dispatch_ipc_command(&dummy, "store:open:steam", mock_actions, &reply));
    EXPECT(last_store_focus == "steam");
    EXPECT(reply.empty());  // Legacy string without id produces no reply envelope

    EXPECT(dispatch_ipc_command(&dummy, R"({"id":7,"method":"app.open-location","params":{"id":"Mono Cloud"}})", mock_actions, &reply));
    EXPECT(reply.find("\"id\":7") != std::string::npos && reply.find("\"ok\":true") != std::string::npos);
    EXPECT(dispatch_ipc_command(&dummy, R"({"id":8,"method":"app.remove-shortcut","params":{"id":"Mono Cloud"}})", mock_actions, &reply));
    EXPECT(reply.find("\"id\":8") != std::string::npos && reply.find("\"ok\":true") != std::string::npos);

    reply.clear();
    EXPECT(!dispatch_ipc_command(&dummy, R"({"id":9,"method":"nonexistent.op"})", mock_actions, &reply));
    EXPECT(reply.find("\"id\":9") != std::string::npos);
    EXPECT(reply.find("\"ok\":false") != std::string::npos);
    EXPECT(reply.find("\"error\":\"unknown_method\"") != std::string::npos);

    // Structured JSON perf.set end-to-end config persistence
    reply.clear();
    EXPECT(dispatch_ipc_command(&dummy, R"({"id":10,"method":"perf.set","params":{"mangohud":"off","fps_limit":144,"fsr":true,"gamemode":false,"render_res":"900p"}})", mock_actions, &reply));
    EXPECT(reply.find("\"ok\":true") != std::string::npos);
    PerfConfig saved_perf = load_perf_config();
    EXPECT(saved_perf.mangohud == "off");
    EXPECT(saved_perf.fps_limit == 144);
    EXPECT(saved_perf.fsr == true);
    EXPECT(saved_perf.gamemode == false);
    EXPECT(saved_perf.render_res == "900p");

    // MangoHud config sync ('off' -> no_display; 'full' -> frametime=1) & GPU/driver info query
    auto slurp_file = [](const fs::path &p) -> std::string {
        std::ifstream ifs(p);
        std::ostringstream oss;
        oss << ifs.rdbuf();
        return oss.str();
    };
    sync_mangohud_config(saved_perf);
    std::string mh_off = slurp_file(fs::path(home_dir()) / ".config/MangoHud/MangoHud.conf");
    EXPECT(mh_off.find("no_display") != std::string::npos);
    EXPECT(mh_off.find("toggle_hud=Shift_R+F12") != std::string::npos);
    PerfConfig full_perf;
    full_perf.mangohud = "full";
    sync_mangohud_config(full_perf);
    std::string mh_full = slurp_file(fs::path(home_dir()) / ".config/MangoHud/MangoHud.conf");
    EXPECT(mh_full.find("frametime=1") != std::string::npos);
    EXPECT(mh_full.find("no_display") == std::string::npos);

    GpuDriverUpdateInfo gpu_info = collect_gpu_driver_update_info();
    EXPECT(!gpu_info.driver_summary.empty());
    EXPECT(!gpu_info.kernel_running.empty());

    reply.clear();
    EXPECT(dispatch_ipc_command(&dummy, "store:cancel", mock_actions, &reply));
    EXPECT(cancel_called);

    EXPECT(dispatch_ipc_command(&dummy, "window:maximize:42", mock_actions, &reply));
    EXPECT(last_max_wid == 42);
    EXPECT(dispatch_ipc_command(&dummy, "window:minimize:43", mock_actions, &reply));
    EXPECT(last_min_wid == 43);
    EXPECT(dispatch_ipc_command(&dummy, "workspace:switch:3", mock_actions, &reply));
    EXPECT(last_ws_switch == 3);
    EXPECT(dispatch_ipc_command(&dummy, "workspace:next", mock_actions, &reply));
    EXPECT(last_ws_step == 1);
    EXPECT(dispatch_ipc_command(&dummy, "workspace:prev", mock_actions, &reply));
    EXPECT(last_ws_step == -1);

    // Device manager path validation & IPC dispatch
    EXPECT(is_valid_block_dev_path("/dev/sda1"));
    EXPECT(is_valid_block_dev_path("/dev/nvme0n1p2"));
    EXPECT(!is_valid_block_dev_path("/dev/../etc/passwd"));
    EXPECT(!is_valid_block_dev_path("/dev/sda1;rm -rf /"));
    EXPECT(!is_valid_block_dev_path("/tmp/sda1"));
    EXPECT(is_valid_audio_node_name("alsa_output.pci-0000_01_00.1.hdmi-stereo"));
    EXPECT(!is_valid_audio_node_name("alsa_output bad\nnode"));
    EXPECT(is_valid_audio_test_channel("left"));
    EXPECT(is_valid_audio_test_channel("right"));
    EXPECT(is_valid_audio_test_channel("stereo"));
    EXPECT(is_valid_audio_test_channel("stop"));
    EXPECT(!is_valid_audio_test_channel("left;rm -rf /"));
    {
        auto left_wav = build_speaker_test_wav("left", 48000);
        auto right_wav = build_speaker_test_wav("right", 48000);
        auto stereo_wav = build_speaker_test_wav("stereo", 48000);
        EXPECT(left_wav.size() > 44 && left_wav[0] == 'R' && left_wav[1] == 'I' && left_wav[8] == 'W');
        EXPECT(right_wav.size() > 44 && stereo_wav.size() > left_wav.size());
        long long l_energy = 0, r_energy = 0;
        for (size_t off = 44; off + 3 < left_wav.size(); off += 4) {
            int16_t ls = static_cast<int16_t>(left_wav[off] | (left_wav[off + 1] << 8));
            int16_t rs = static_cast<int16_t>(left_wav[off + 2] | (left_wav[off + 3] << 8));
            l_energy += std::abs(static_cast<int>(ls));
            r_energy += std::abs(static_cast<int>(rs));
        }
        EXPECT(l_energy > 0 && r_energy == 0);
        long long rl_energy = 0, rr_energy = 0;
        for (size_t off = 44; off + 3 < right_wav.size(); off += 4) {
            int16_t ls = static_cast<int16_t>(right_wav[off] | (right_wav[off + 1] << 8));
            int16_t rs = static_cast<int16_t>(right_wav[off + 2] | (right_wav[off + 3] << 8));
            rl_energy += std::abs(static_cast<int>(ls));
            rr_energy += std::abs(static_cast<int>(rs));
        }
        EXPECT(rl_energy == 0 && rr_energy > 0);
    }
    EXPECT(is_valid_mnt_leaf("jd_ssd3000"));
    EXPECT(is_valid_mnt_leaf("nvme1n1p2"));
    EXPECT(!is_valid_mnt_leaf("../etc"));
    EXPECT(!is_valid_mnt_leaf("bad name"));
    EXPECT(unescape_lsblk_value("\\xe4\\xba\\xac\\xe4\\xb8\\x9cSSD3000") == "京东SSD3000");
    EXPECT(unescape_lsblk_value("SSD360GB\\xef\\xbc\\x88\\xe4\\xb8\\x8d\\xe5\\x86\\x8d\\xe4\\xbd\\xbf\\xe7\\x94\\xa8\\xef\\xbc\\x89") == "SSD360GB（不再使用）");
    EXPECT(unescape_lsblk_value("My\\x20Disk") == "My Disk");
    EXPECT(dispatch_ipc_command(&dummy, "devices:mount-ro:/dev/bad", mock_actions, &reply));
    EXPECT(dispatch_ipc_command(&dummy, "devices:fstab-set\ndev=/dev/bad\nname=x\nro=1", mock_actions, &reply));
    EXPECT(dispatch_ipc_command(&dummy, "devices:fstab-remove\ndev=/dev/bad", mock_actions, &reply));
    last_tab.clear();
    EXPECT(dispatch_ipc_command(&dummy, "settings:open:system", mock_actions, &reply));
    EXPECT(last_tab == "system");
    last_tab.clear();
    EXPECT(dispatch_ipc_command(&dummy, "settings:open:devices", mock_actions, &reply));
    EXPECT(last_tab == "devices");
    {
        const TelemetrySnapshot snap = collect_telemetry();
        EXPECT(!snap.cpu.empty());
        EXPECT(!snap.kernel.empty());
        EXPECT(!snap.mem_total.empty());
        EXPECT(!snap.root_fs.empty());
    }
    // Rich CPU & Memory Monitor Telemetry + Validation + Clock Format Config
    {
        EXPECT(parse_cpu_cache_kib("48K") == 48ULL);
        EXPECT(parse_cpu_cache_kib("1280KiB") == 1280ULL);
        EXPECT(parse_cpu_cache_kib("20M") == 20480ULL);
        EXPECT(parse_cpu_cache_kib("invalid") == 0ULL);
        EXPECT(format_cpu_cache_label(416, 10) == "416 KiB (10×)");
        EXPECT(format_cpu_cache_label(9728, 7) == "9.5 MiB (7×)");
        EXPECT(format_cpu_cache_label(20480, 1) == "20 MiB (1×)");

        CpuDetailSnapshot cpu_det = collect_cpu_detail_snapshot();
        EXPECT(!cpu_det.model.empty());
        EXPECT(cpu_det.logical_cores >= 1);
        EXPECT(cpu_det.physical_cores >= 1);
        EXPECT(!cpu_det.cores.empty());

        MemoryDetailSnapshot mem_det = collect_memory_detail_snapshot();
        EXPECT(mem_det.total_mb > 0);
        EXPECT(mem_det.available_mb > 0);
        EXPECT(mem_det.used_mb >= 0);

        EXPECT(is_valid_timezone_name("Asia/Shanghai"));
        EXPECT(is_valid_timezone_name("America/Argentina/Buenos_Aires"));
        EXPECT(is_valid_timezone_name("Etc/GMT+8"));
        EXPECT(!is_valid_timezone_name(""));
        EXPECT(!is_valid_timezone_name("../etc/passwd"));
        EXPECT(!is_valid_timezone_name("Asia/Shanghai;rm -rf /"));

        EXPECT(is_valid_locale_name("zh_CN.UTF-8"));
        EXPECT(is_valid_locale_name("en_US.utf8"));
        EXPECT(!is_valid_locale_name(""));
        EXPECT(!is_valid_locale_name("-rf"));
        EXPECT(!is_valid_locale_name("zh_CN;id"));

        EXPECT(is_valid_datetime_string("2026-12-01 22:30:05"));
        EXPECT(!is_valid_datetime_string("2026-13-01 22:30:05"));
        EXPECT(!is_valid_datetime_string("2026-12-01 25:00:00"));
        EXPECT(!is_valid_datetime_string("bad-datetime"));

        // NTP server validation, drop-in parsing/formatting & timesync-status parsing
        EXPECT(is_valid_ntp_server("ntp.aliyun.com"));
        EXPECT(is_valid_ntp_server("203.107.6.88"));
        EXPECT(is_valid_ntp_server("2001:da8:205:1001::1"));
        EXPECT(is_valid_ntp_server("router.lan"));
        EXPECT(!is_valid_ntp_server(""));
        EXPECT(!is_valid_ntp_server("ntp.aliyun.com;id"));
        EXPECT(!is_valid_ntp_server("bad host"));
        EXPECT(!is_valid_ntp_server("999.1.2.3"));
        EXPECT(!is_valid_ntp_server("-bad.example.com"));
        EXPECT(!is_valid_ntp_server("a..b.com"));

        const std::string sample_conf =
            "# comment\n"
            "[Other]\n"
            "NTP=ignored.example.com\n"
            "[Time]\n"
            "NTP=old.example.com\n"
            "; override\n"
            "NTP=ntp.aliyun.com ntp.tencent.com ntp.aliyun.com 203.107.6.88 bad;host\n";
        auto parsed_ntp = parse_timesyncd_ntp_servers(sample_conf);
        EXPECT(parsed_ntp.size() == 3);
        EXPECT(parsed_ntp[0] == "ntp.aliyun.com");
        EXPECT(parsed_ntp[1] == "ntp.tencent.com");
        EXPECT(parsed_ntp[2] == "203.107.6.88");

        std::string dropin = format_timesyncd_dropin({"ntp.aliyun.com", "203.107.6.88", "ntp.aliyun.com", "bad host"});
        auto roundtrip = parse_timesyncd_ntp_servers(dropin);
        EXPECT(roundtrip.size() == 2 && roundtrip[0] == "ntp.aliyun.com" && roundtrip[1] == "203.107.6.88");
        auto fallback_rt = parse_timesyncd_ntp_servers(format_timesyncd_dropin({}));
        EXPECT(fallback_rt.size() == 4 && fallback_rt[0] == "ntp.aliyun.com" && fallback_rt[3] == "203.107.6.88");

        const std::string sample_status =
            "       Server: 198.18.0.6 (3.arch.pool.ntp.org)\n"
            "Poll interval: 1min 4s\n"
            " Packet count: 0\n";
        TimesyncStatusInfo ts_info = parse_timesync_status_output(sample_status);
        EXPECT(ts_info.has_status);
        EXPECT(ts_info.server == "198.18.0.6 (3.arch.pool.ntp.org)");
        EXPECT(ts_info.packet_count == 0);

        ClockFormatConfig ccfg;
        ccfg.use_24h = false;
        ccfg.show_seconds = true;
        EXPECT(save_clock_format_config(ccfg));
        ClockFormatConfig loaded = load_clock_format_config();
        EXPECT(!loaded.use_24h && loaded.show_seconds);
    }
    EXPECT(dispatch_ipc_command(&dummy, "system:record:area", mock_actions, &reply));
    EXPECT(dispatch_ipc_command(&dummy, "system:record:gif", mock_actions, &reply));
    EXPECT(dispatch_ipc_command(&dummy, "system:record:stop", mock_actions, &reply));
    static bool quick_ai_opened = false;
    mock_actions.open_quick_ai = +[](AppState *) { quick_ai_opened = true; };
    EXPECT(dispatch_ipc_command(&dummy, "ai:quick-action", mock_actions, &reply));
    EXPECT(quick_ai_opened);
    EXPECT(dispatch_ipc_command(&dummy, "settings:open:locale", mock_actions, &reply));
    EXPECT(last_tab == "locale");
    EXPECT(dispatch_ipc_command(&dummy, "settings:locale-get", mock_actions, &reply));
    EXPECT(dispatch_ipc_command(&dummy, "settings:locale-set-ntp-servers\nservers=bad host!", mock_actions, &reply));
    EXPECT(dispatch_ipc_command(&dummy, "monitor:memory-clean\nmode=quick", mock_actions, &reply));
    static bool doctor_opened = false;
    mock_actions.open_doctor = +[](AppState *) { doctor_opened = true; };
    EXPECT(dispatch_ipc_command(&dummy, "doctor:open", mock_actions, &reply));
    EXPECT(doctor_opened);
    static std::string monitor_tab;
    mock_actions.open_monitor = +[](AppState *, const std::string &t) { monitor_tab = t; };
    EXPECT(dispatch_ipc_command(&dummy, "monitor:open", mock_actions, &reply));
    EXPECT(monitor_tab == "procs");
    EXPECT(dispatch_ipc_command(&dummy, "monitor:open:logs", mock_actions, &reply));
    EXPECT(monitor_tab == "logs");
    EXPECT(dispatch_ipc_command(&dummy, "settings:open:procs", mock_actions, &reply));
    EXPECT(monitor_tab == "procs");

    // Network IPv4 & Netmask validation + safe IPC dispatch
    EXPECT(is_valid_ipv4_addr("192.168.31.189"));
    EXPECT(!is_valid_ipv4_addr("999.168.31.1"));
    int pfx = 0;
    EXPECT(parse_ipv4_mask_prefix("255.255.255.0", pfx) && pfx == 24);
    EXPECT(parse_ipv4_mask_prefix("/16", pfx) && pfx == 16);
    EXPECT(!parse_ipv4_mask_prefix("255.0.255.0", pfx));
    dummy.shutting_down.store(true);
    EXPECT(dispatch_ipc_command(&dummy, "settings:locale-sync-ntp", mock_actions, &reply));
    EXPECT(dispatch_ipc_command(&dummy, "settings:locale-set-ntp-servers\nservers=ntp.aliyun.com,203.107.6.88", mock_actions, &reply));
    EXPECT(dispatch_ipc_command(&dummy, "settings:devices-get", mock_actions, &reply));
    EXPECT(dispatch_ipc_command(&dummy, "settings:audio-test-speaker:stop", mock_actions, &reply));
    EXPECT(dispatch_ipc_command(&dummy, "settings:audio-test-mic:stop", mock_actions, &reply));
    EXPECT(dispatch_ipc_command(&dummy, "ime:toggle", mock_actions, &reply));
    EXPECT(dispatch_ipc_command(&dummy, "ime:mode:en", mock_actions, &reply));
    EXPECT(dispatch_ipc_command(&dummy, "ime:mode:zh", mock_actions, &reply));
    EXPECT(!dispatch_ipc_command(&dummy, "ime:trad:trad", mock_actions, &reply));
    EXPECT(!dispatch_ipc_command(&dummy, "ime:trad:simp", mock_actions, &reply));
    EXPECT(!dispatch_ipc_command(&dummy, "ime:toggle-trad", mock_actions, &reply));
    EXPECT(dispatch_ipc_command(&dummy, "desktop:new-folder", mock_actions, &reply));
    EXPECT(fs::exists(fs::path(home_dir()) / "Desktop" / "新建文件夹"));
    EXPECT(dispatch_ipc_command(&dummy, "settings:net-ip-apply\ndevice=eth0\nmethod=auto", mock_actions, &reply));

    // Workspace IPC dispatch (legacy string & structured JSON-RPC)
    static int ws_switched = 0;
    static int ws_step_total = 0;
    mock_actions.workspace_switch = +[](int idx1) { ws_switched = idx1; };
    mock_actions.workspace_step = +[](int delta) { ws_step_total += delta; };
    EXPECT(dispatch_ipc_command(&dummy, "workspace:switch:3", mock_actions, &reply));
    EXPECT(ws_switched == 3);
    reply.clear();
    EXPECT(dispatch_ipc_command(&dummy, R"({"id":21,"method":"workspace:switch","params":{"index":2}})", mock_actions, &reply));
    EXPECT(ws_switched == 2 && reply.find("\"ok\":true") != std::string::npos);
    EXPECT(dispatch_ipc_command(&dummy, "workspace:next", mock_actions, &reply));
    EXPECT(dispatch_ipc_command(&dummy, "workspace:prev", mock_actions, &reply));
    EXPECT(dispatch_ipc_command(&dummy, "workspace:next", mock_actions, &reply));
    EXPECT(ws_step_total == 1);

    // SNI StatusNotifierItem service parsing, DBusMenu label cleanup, and ARGB conversion
    std::string bus_n, obj_p, skey;
    EXPECT(parse_sni_service_id("/org/ayatana/NotificationItem/wechat/Menu", ":1.42", bus_n, obj_p, skey));
    EXPECT(bus_n == ":1.42" && obj_p == "/org/ayatana/NotificationItem/wechat/Menu");
    EXPECT(parse_sni_service_id("org.kde.StatusNotifierItem-99-1", ":1.99", bus_n, obj_p, skey));
    EXPECT(bus_n == "org.kde.StatusNotifierItem-99-1" && obj_p == "/StatusNotifierItem");
    EXPECT(parse_sni_service_id(":1.55/StatusNotifierItem", "", bus_n, obj_p, skey));
    EXPECT(bus_n == ":1.55" && obj_p == "/StatusNotifierItem" && skey == ":1.55/StatusNotifierItem");
    EXPECT(!parse_sni_service_id("/StatusNotifierItem", "", bus_n, obj_p, skey));
    EXPECT(!parse_sni_service_id("", ":1.1", bus_n, obj_p, skey));

    EXPECT(sanitize_sni_menu_label("_File") == "File");
    EXPECT(sanitize_sni_menu_label("__Help") == "_Help");
    EXPECT(sanitize_sni_menu_label("退出(_Q)") == "退出(Q)");

    const uint8_t be_px[8] = {128, 255, 0, 64, 255, 10, 20, 30};
    uint32_t out_px[2]{};
    EXPECT(convert_argb32_be_to_cairo_argb32(be_px, 2, 1, 8, reinterpret_cast<uint8_t *>(out_px)));
    EXPECT(out_px[0] == ((128u << 24) | (128u << 16) | (0u << 8) | 32u));
    EXPECT(out_px[1] == ((255u << 24) | (10u << 16) | (20u << 8) | 30u));

    // Dock full app quit IPC & Store service/AI helpers
    static uint64_t quit_wid = 0;
    mock_actions.window_quit = +[](uint64_t wid) { quit_wid = wid; };
    EXPECT(dispatch_ipc_command(&dummy, "window:quit:42", mock_actions, &reply));
    EXPECT(quit_wid == 42);

    static std::string last_store_action;
    static std::string last_store_payload;
    mock_actions.store_action = +[](AppState *, const std::string &act, const std::string &pl) {
        last_store_action = act;
        last_store_payload = pl;
    };
    EXPECT(dispatch_ipc_command(&dummy, "store:svc-start\nid=ollama\npkg=ollama", mock_actions, &reply));
    EXPECT(last_store_action == "svc-start" && last_store_payload.find("id=ollama") != std::string::npos);
    EXPECT(dispatch_ipc_command(&dummy, "store:webapp-pin\nid=chatgpt", mock_actions, &reply));
    EXPECT(last_store_action == "webapp-pin");
}

void test_dock_quit_and_store_helpers() {
    EXPECT(is_protected_system_process("spinel-shell"));
    EXPECT(is_protected_system_process("labwc"));
    EXPECT(is_protected_system_process("Xwayland"));
    EXPECT(is_protected_system_process("pipewire"));
    EXPECT(is_protected_system_process("python3"));
    EXPECT(is_protected_system_process("python3.13"));
    EXPECT(is_protected_system_process("electron"));
    EXPECT(is_protected_system_process("electron33"));
    EXPECT(is_protected_system_process("node"));
    EXPECT(is_protected_system_process("java"));
    EXPECT(is_protected_system_process("distrobox-enter"));
    EXPECT(is_protected_system_process("flatpak"));
    EXPECT(is_protected_system_process("bwrap"));
    EXPECT(is_protected_system_process("umu-run"));
    EXPECT(is_protected_system_process("spinel-app-launch"));
    EXPECT(is_protected_system_process("spinel-webui"));
    EXPECT(!is_protected_system_process("steam"));
    EXPECT(!is_protected_system_process("steamwebhelper"));

    const auto steam_names = derive_app_quit_process_names("steam", "Steam", "");
    EXPECT(!steam_names.empty());
    bool has_steam = false, has_webhelper = false;
    for (const auto &n : steam_names) {
        if (n == "steam") has_steam = true;
        if (n == "steamwebhelper") has_webhelper = true;
    }
    EXPECT(has_steam && has_webhelper);

    const auto chrome_names = derive_app_quit_process_names("google-chrome", "Google Chrome", "");
    EXPECT(!chrome_names.empty());

    auto has_name = [](const std::vector<std::string> &list, const std::string &target) {
        return std::find(list.begin(), list.end(), target) != list.end();
    };
    // Document titles containing "Code" or "steam" must not trigger cross-app process kills.
    const auto onetext_names = derive_app_quit_process_names(
        "dev.onetext.OneText", "untitled-2.md — Code 等 2 个项目 — OneText", "");
    EXPECT(!has_name(onetext_names, "code") && !has_name(onetext_names, "code-oss"));
    const auto agy_names = derive_app_quit_process_names(
        "Antigravity", "steam-compat - Antigravity", "");
    EXPECT(!has_name(agy_names, "steam") && !has_name(agy_names, "steamwebhelper"));
    const auto codereader_names = derive_app_quit_process_names("dev.example.CodeReader", "doc", "");
    EXPECT(!has_name(codereader_names, "code") && !has_name(codereader_names, "code-oss"));
    const auto vscode_names = derive_app_quit_process_names("code", "README.md - Visual Studio Code", "");
    EXPECT(has_name(vscode_names, "code") && has_name(vscode_names, "code-oss"));
    const auto vscode_rdns = derive_app_quit_process_names("com.visualstudio.code", "project", "");
    EXPECT(has_name(vscode_rdns, "code") && has_name(vscode_rdns, "code-oss"));
    const auto py_tool = derive_app_quit_process_names("org.example.PyTool", "PyTool", "python3 /opt/pytool/app.py");
    EXPECT(!has_name(py_tool, "python3") && !has_name(py_tool, "python"));
    const auto obsidian_names = derive_app_quit_process_names("md.obsidian.Obsidian", "Obsidian", "");
    EXPECT(has_name(obsidian_names, "obsidian") && !has_name(obsidian_names, "obs"));

    EXPECT(select_ollama_pacman_pkg(true, false) == "ollama-cuda");
    EXPECT(select_ollama_pacman_pkg(false, true) == "ollama-rocm");
    EXPECT(select_ollama_pacman_pkg(false, false) == "ollama");

    EXPECT(is_valid_store_service_unit("ollama"));
    EXPECT(is_valid_store_service_unit("vllm"));
    EXPECT(is_valid_store_service_unit("docker"));
    EXPECT(is_valid_store_service_unit("cups"));
    EXPECT(!is_valid_store_service_unit("systemd-journald"));
    EXPECT(is_user_systemd_service_unit("vllm"));
    EXPECT(!is_user_systemd_service_unit("ollama"));

    EXPECT(is_valid_https_url("https://chatgpt.com"));
    EXPECT(is_valid_https_url("https://antigravity.google"));
    EXPECT(!is_valid_https_url("http://example.com"));
    EXPECT(!is_valid_https_url("https://evil.com/\"rm -rf\""));
    EXPECT(is_supported_native_app_id("github-desktop"));
    EXPECT(is_supported_native_app_id("vscode"));
    EXPECT(is_supported_native_app_id("clash-verge"));
    EXPECT(!is_supported_native_app_id("unknown-native-app"));

    // Dock mode config & Btrfs Snapper parsing / validation
    EXPECT(is_valid_dock_mode("magnify"));
    EXPECT(is_valid_dock_mode("fixed"));
    EXPECT(is_valid_dock_mode("autohide"));
    EXPECT(!is_valid_dock_mode("invalid-mode"));

    DockConfig dcfg;
    dcfg.mode = "autohide";
    EXPECT(save_dock_config(dcfg));
    EXPECT(load_dock_config().mode == "autohide");

    int parsed_id = 0;
    EXPECT(!is_valid_snapshot_id("0", parsed_id));
    EXPECT(!is_valid_snapshot_id("-1", parsed_id));
    EXPECT(!is_valid_snapshot_id("12;rm", parsed_id));
    EXPECT(is_valid_snapshot_id("15", parsed_id) && parsed_id == 15);
    EXPECT(is_valid_snapper_desc("Before kernel upgrade"));

    const std::string csv =
        "number,type,date,user,cleanup,description\n"
        "0,single,,, ,current\n"
        "12,single,2026-11-26 10:00:00,root,number,Initial install\n"
        "15*,single,2026-11-26 11:30:00,root,number,\"Before GPU driver, v2\"\n";
    auto snaps = parse_snapper_csv(csv);
    EXPECT(snaps.size() == 2);
    EXPECT(snaps[0].id == 15 && snaps[0].is_current && snaps[0].description == "Before GPU driver, v2");
    EXPECT(snaps[1].id == 12 && !snaps[1].is_current && snaps[1].description == "Initial install");
}

void test_temp_memory_cleanup() {
    char path[] = "/dev/shm/spinel-temp-memory-test.XXXXXX";
    EXPECT(g_mkdtemp(path) != nullptr);
    if (!tmpfs_used_bytes(path)) {
        rmdir(path);
        return;
    }
    const fs::path root(path);

    auto make_directory = [&](const char *name) {
        const fs::path dir = root / name;
        fs::create_directory(dir);
        fs::permissions(dir, fs::perms::owner_all);
        std::ofstream(dir / "data") << std::string(2 * 1024 * 1024, 'x');
        return dir;
    };
    const auto stale = make_directory("spinel-stale");
    const auto busy = make_directory("spinel-in-use");
    const auto unrelated = make_directory("spinel-unmarked");
    fs::create_directory_symlink(unrelated, root / "spinel-link");
    fs::create_directory_symlink(unrelated, stale / "external-link");

    const int stale_lock = register_temp_directory(stale);
    EXPECT(stale_lock >= 0);
    if (stale_lock >= 0) close(stale_lock);
    const int busy_lock = register_temp_directory(busy);
    EXPECT(busy_lock >= 0);

    EXPECT(fs::file_size(stale / "data") == 2 * 1024 * 1024);
    const auto allocated = tmpfs_used_bytes(root);
    EXPECT(allocated && *allocated >= 6 * 1024 * 1024);
    const auto result = clean_temp_memory(root);
    EXPECT(result.directories_removed == 1);
    EXPECT(result.released_bytes && allocated && *result.released_bytes <= *allocated);
    // The returned byte count is an immediate mount-wide sample. tmpfs can
    // reclaim unlinked pages later, so verify the fixture's eventual release.
    bool released = false;
    for (int attempt = 0; attempt < 100; ++attempt) {
        const auto after = tmpfs_used_bytes(root);
        if (allocated && after && *allocated >= *after && *allocated - *after >= 2 * 1024 * 1024) {
            released = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT(released);
    EXPECT(!result.incomplete);
    EXPECT(!fs::exists(stale));
    EXPECT(fs::exists(busy / "data"));
    EXPECT(fs::exists(unrelated / "data"));
    EXPECT(fs::is_symlink(root / "spinel-link"));

    if (busy_lock >= 0) close(busy_lock);
    // Cleanup is best effort per call. Require eventual reclamation after
    // unlocking, while retaining all unrelated directories and symlinks.
    std::size_t removed = 0;
    for (int attempt = 0; attempt < 100 && removed == 0; ++attempt) {
        const auto retry = clean_temp_memory(root);
        EXPECT(!retry.incomplete);
        removed += retry.directories_removed;
        if (!removed) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT(removed == 1);
    EXPECT(!fs::exists(busy));
    EXPECT(fs::exists(unrelated / "data"));
    EXPECT(fs::is_symlink(root / "spinel-link"));
    EXPECT(clean_temp_memory(root).directories_removed == 0);
    fs::remove_all(root);
}


void test_login_and_ssh_validators() {
    EXPECT(is_valid_login_username("alice"));
    EXPECT(is_valid_login_username("gamer_01"));
    EXPECT(is_valid_login_username("dev-user"));
    EXPECT(!is_valid_login_username(""));
    EXPECT(!is_valid_login_username("root"));
    EXPECT(!is_valid_login_username("Alice"));
    EXPECT(!is_valid_login_username("../etc"));
    EXPECT(!is_valid_login_username("a;id"));

    std::string mode;
    EXPECT(parse_login_mode_value("autologin", mode) && mode == "autologin");
    EXPECT(parse_login_mode_value(" password ", mode) && mode == "password");
    EXPECT(!parse_login_mode_value("tty", mode));
    EXPECT(!parse_login_mode_value("", mode));

    AppState dummy;
    IpcHostActions mock_actions;
    EXPECT(dispatch_ipc_command(&dummy, "settings:login-mode-set\nmode=invalid", mock_actions));
    EXPECT(dispatch_ipc_command(&dummy, "settings:ssh-set\nenable=true", mock_actions));
}

void test_llm_config_and_island_mood() {
    // Shared proxy-aware LLM HTTP helper config, save/load & URL normalization
    EXPECT(spinel::ai::build_openai_completions_url("https://api.deepseek.com") ==
           "https://api.deepseek.com/v1/chat/completions");
    EXPECT(spinel::ai::build_openai_completions_url("https://api.example.com/v1/") ==
           "https://api.example.com/v1/chat/completions");
    EXPECT(spinel::ai::build_openai_completions_url("https://api.example.com/v1/chat/completions") ==
           "https://api.example.com/v1/chat/completions");
    {
        fs::path llm_dir = fs::temp_directory_path() / ("spinel-llm-test-" + std::to_string(getpid()));
        std::error_code lec;
        fs::create_directories(llm_dir, lec);
        fs::path conf_f = llm_dir / "ai_engine.conf";
        fs::path sec_f = llm_dir / "ai_secret.conf";
        setenv("SPINEL_AI_CONF_PATH", conf_f.c_str(), 1);
        setenv("SPINEL_AI_SECRET_PATH", sec_f.c_str(), 1);

        spinel::ai::AiEngineConfig save_cfg;
        save_cfg.enabled = true;
        save_cfg.preset = "deepseek";
        save_cfg.api_base = "https://custom.local/v1";
        save_cfg.model = "custom-m";
        save_cfg.api_key = "sk-test-1234567890";
        save_cfg.timeout_ms = 9000;
        std::string save_err;
        EXPECT(spinel::ai::save_ai_engine_config(save_cfg, true, save_err));

        auto loaded = spinel::ai::load_ai_engine_config();
        EXPECT(loaded.api_base == "https://custom.local/v1");
        EXPECT(loaded.model == "custom-m");
        EXPECT(loaded.timeout_ms == 9000);
        EXPECT(loaded.api_key == "sk-test-1234567890");
        std::string state_js = spinel::ai::serialize_ai_engine_state_json(loaded);
        EXPECT(state_js.find("\"has_api_key\":true") != std::string::npos);
        EXPECT(state_js.find("sk-test-1234567890") == std::string::npos);

        auto cfg = spinel::ai::load_llm_client_config();
        EXPECT(cfg.api_base == "https://custom.local/v1");
        EXPECT(cfg.model == "custom-m");
        EXPECT(cfg.timeout_ms == 9000);
        EXPECT(cfg.api_key == "sk-test-1234567890");
        unsetenv("SPINEL_AI_CONF_PATH");
        unsetenv("SPINEL_AI_SECRET_PATH");
        fs::remove_all(llm_dir, lec);
    }

    // Dynamic Island mood classification
    EXPECT(spinel::ai::determine_island_companion_mood("alert", "code", "", false, false, false) == "alert");
    EXPECT(spinel::ai::determine_island_companion_mood("idle", "code", "", false, true, false) == "alert");
    EXPECT(spinel::ai::determine_island_companion_mood("idle", "code", "", false, false, true) == "celebrate");
    EXPECT(spinel::ai::determine_island_companion_mood("running", "firefox", "", false, false, false) == "working");
    EXPECT(spinel::ai::determine_island_companion_mood("idle", "firefox", "", true, false, false) == "gaming");
    EXPECT(spinel::ai::determine_island_companion_mood("idle", "gamescope", "", false, false, false) == "gaming");
    EXPECT(spinel::ai::determine_island_companion_mood("idle", "code", "", false, false, false) == "coding");
    EXPECT(spinel::ai::determine_island_companion_mood("idle", "spinel-files", "", false, false, false) == "idle");
}

void test_display_persistence_and_restore() {
    std::error_code ec;
    const fs::path tmp_dir = fs::temp_directory_path() / ("spinel-display-test-" + std::to_string(::getpid()));
    fs::remove_all(tmp_dir, ec);
    fs::create_directories(tmp_dir, ec);

    // 1. Legacy display.sh fallback when display.conf does not exist yet
    const fs::path legacy_sh = tmp_dir / "display.sh";
    EXPECT(write_text_file(
        legacy_sh.string(),
        "#!/usr/bin/env bash\nwlr-randr --output \"DP-1\" --mode \"2560x1440@180.001Hz\" --scale \"1\"\n"));
    auto legacy_loaded = load_saved_display_configs(tmp_dir.string());
    EXPECT(legacy_loaded.size() == 1);
    EXPECT(legacy_loaded[0].output == "DP-1");
    EXPECT(legacy_loaded[0].mode == "2560x1440@180.001Hz");
    EXPECT(legacy_loaded[0].scale == "1");

    // 2. Multi-monitor save, merge, and validation
    EXPECT(!save_display_config({"DP-1; rm -rf", "2560x1440@180Hz", "1"}, tmp_dir.string()));
    EXPECT(!save_display_config({"DP-1", "badmode", "1"}, tmp_dir.string()));
    EXPECT(!save_display_config({"DP-1", "2560x1440@180Hz", "abc"}, tmp_dir.string()));

    EXPECT(save_display_config({"DP-1", "2560x1440@180.001Hz", "1"}, tmp_dir.string()));
    EXPECT(save_display_config({"HDMI-A-1", "1920x1080@120Hz", "1.25"}, tmp_dir.string()));
    auto multi = load_saved_display_configs(tmp_dir.string());
    EXPECT(multi.size() == 2);
    EXPECT(multi[0].output == "DP-1" && multi[0].mode == "2560x1440@180.001Hz" && multi[0].scale == "1");
    EXPECT(multi[1].output == "HDMI-A-1" && multi[1].mode == "1920x1080@120Hz" && multi[1].scale == "1.25");

    const std::string sh_text = [&]() {
        std::ifstream ifs(legacy_sh);
        return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    }();
    EXPECT(sh_text.find("--output \"DP-1\" --mode \"2560x1440@180.001Hz\" --scale \"1\"") != std::string::npos);
    EXPECT(sh_text.find("--output \"HDMI-A-1\" --mode \"1920x1080@120Hz\" --scale \"1.25\"") != std::string::npos);
    const auto perms = fs::status(legacy_sh, ec).permissions();
    EXPECT((perms & fs::perms::owner_exec) != fs::perms::none);

    EXPECT(save_display_config({"DP-1", "2560x1440@144Hz", "1.5"}, tmp_dir.string()));
    auto updated = load_saved_display_configs(tmp_dir.string());
    EXPECT(updated.size() == 2);
    EXPECT(updated[0].output == "DP-1" && updated[0].mode == "2560x1440@144Hz" && updated[0].scale == "1.5");
    EXPECT(updated[1].output == "HDMI-A-1" && updated[1].mode == "1920x1080@120Hz" && updated[1].scale == "1.25");

    // 3. plan_display_restore() scenarios
    const std::string reset_to_60_json = R"([
      {
        "name": "DP-1",
        "enabled": true,
        "modes": [
          {"width": 2560, "height": 1440, "refresh": 60.000000, "preferred": true, "current": true},
          {"width": 2560, "height": 1440, "refresh": 180.001007, "preferred": false, "current": false}
        ],
        "scale": 1.000000
      }
    ])";
    const std::vector<SavedDisplayConfig> saved_dp1 = {{"DP-1", "2560x1440@180.001Hz", "1"}};
    auto actions = plan_display_restore(reset_to_60_json, saved_dp1);
    EXPECT(actions.size() == 1);
    EXPECT(actions[0].output == "DP-1" && actions[0].mode == "2560x1440@180.001Hz");

    const std::string already_180_json = R"([
      {
        "name": "DP-1",
        "enabled": true,
        "modes": [
          {"width": 2560, "height": 1440, "refresh": 60.000000, "preferred": true, "current": false},
          {"width": 2560, "height": 1440, "refresh": 180.001007, "preferred": false, "current": true}
        ],
        "scale": 1.000000
      }
    ])";
    EXPECT(plan_display_restore(already_180_json, saved_dp1).empty());

    const std::vector<SavedDisplayConfig> saved_dp1_scaled = {{"DP-1", "2560x1440@180.001Hz", "1.25"}};
    EXPECT(plan_display_restore(already_180_json, saved_dp1_scaled).size() == 1);

    const std::string swapped_monitor_json = R"([
      {
        "name": "DP-1",
        "enabled": true,
        "modes": [
          {"width": 1920, "height": 1080, "refresh": 60.000000, "preferred": true, "current": true}
        ],
        "scale": 1.000000
      }
    ])";
    EXPECT(plan_display_restore(swapped_monitor_json, saved_dp1).empty());

    const std::string disabled_monitor_json = R"([
      {
        "name": "DP-1",
        "enabled": false,
        "modes": [
          {"width": 2560, "height": 1440, "refresh": 60.000000, "preferred": true, "current": true},
          {"width": 2560, "height": 1440, "refresh": 180.001007, "preferred": false, "current": false}
        ],
        "scale": 1.000000
      }
    ])";
    EXPECT(plan_display_restore(disabled_monitor_json, saved_dp1).empty());

    fs::remove_all(tmp_dir, ec);
}

void test_net_traffic_sampler() {
    using namespace spinel::net_traffic;

    // 1. Formatters
    EXPECT(format_compact_rate(0.0) == "0B");
    EXPECT(format_compact_rate(512.0) == "512B");
    EXPECT(format_compact_rate(1536.0) == "1.5K");
    EXPECT(format_compact_rate(150.0 * 1024.0) == "150K");
    EXPECT(format_compact_rate(2.5 * 1024.0 * 1024.0) == "2.5M");
    EXPECT(format_compact_rate(250.0 * 1024.0 * 1024.0) == "250M");
    EXPECT(format_compact_rate(1.25 * 1024.0 * 1024.0 * 1024.0) == "1.25G");

    EXPECT(format_full_rate(500.0) == "500 B/s");
    EXPECT(format_full_rate(2048.0) == "2.0 KB/s");
    EXPECT(format_full_rate(3.5 * 1024.0 * 1024.0) == "3.50 MB/s");

    EXPECT(format_byte_volume(500) == "500 B");
    EXPECT(format_byte_volume(2048) == "2.0 KB");
    EXPECT(format_byte_volume(5ULL * 1024 * 1024) == "5.0 MB");
    EXPECT(format_byte_volume(2ULL * 1024 * 1024 * 1024) == "2.00 GB");

    // 2. Ignored interface names
    EXPECT(is_ignored_interface_name("lo"));
    EXPECT(is_ignored_interface_name("docker0"));
    EXPECT(is_ignored_interface_name("veth123ab"));
    EXPECT(is_ignored_interface_name("br-354eab"));
    EXPECT(!is_ignored_interface_name("enp4s0"));
    EXPECT(!is_ignored_interface_name("wlan0"));
    EXPECT(!is_ignored_interface_name("Meta"));

    // 3. Synthetic /proc/net/dev + /sys/class/net parsing (physical NIC + Wi-Fi + TUN)
    std::error_code ec;
    const fs::path tmp_sys = fs::temp_directory_path() / "spinel_test_sys_net";
    fs::remove_all(tmp_sys, ec);
    fs::create_directories(tmp_sys / "enp4s0/device", ec);
    fs::create_directories(tmp_sys / "wlan0/device", ec);
    fs::create_directories(tmp_sys / "wlan0/wireless", ec);
    fs::create_directories(tmp_sys / "Meta", ec);
    EXPECT(write_text_file((tmp_sys / "enp4s0/operstate").string(), "up\n"));
    EXPECT(write_text_file((tmp_sys / "wlan0/operstate").string(), "down\n"));
    EXPECT(write_text_file((tmp_sys / "Meta/operstate").string(), "unknown\n"));
    EXPECT(write_text_file((tmp_sys / "Meta/type").string(), "65534\n"));
    EXPECT(write_text_file((tmp_sys / "Meta/tun_flags").string(), "0x101\n"));

    const std::string proc_net_dev =
        "Inter-|   Receive                                                |  Transmit\n"
        " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed\n"
        "    lo: 100000 100 0 0 0 0 0 0 100000 100 0 0 0 0 0 0\n"
        "docker0: 200000 10 0 0 0 0 0 0 200000 10 0 0 0 0 0 0\n"
        "enp4s0: 1000000 1000 0 0 0 0 0 0 200000 500 0 0 0 0 0 0\n"
        " wlan0: 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n"
        "  Meta: 900000 900 0 0 0 0 0 0 180000 400 0 0 0 0 0 0\n";

    auto parsed = parse_proc_net_dev(proc_net_dev, tmp_sys.string());
    EXPECT(parsed.size() == 3);
    EXPECT(parsed[0].name == "enp4s0" && parsed[0].is_physical && !parsed[0].is_tunnel && parsed[0].kind == "ethernet" && parsed[0].is_up);
    EXPECT(parsed[1].name == "wlan0" && parsed[1].is_physical && parsed[1].kind == "wifi" && !parsed[1].is_up);
    EXPECT(parsed[2].name == "Meta" && !parsed[2].is_physical && parsed[2].is_tunnel && parsed[2].kind == "tunnel" && parsed[2].is_up);

    // 4. Anti-double-counting across physical NIC and Clash TUN
    NetTrafficSampler sampler;
    auto s1 = sampler.update_from_raw(parsed, 1000);
    EXPECT(s1.rx_bps == 0.0 && s1.tx_bps == 0.0);
    EXPECT(s1.primary_iface == "enp4s0");
    EXPECT(s1.has_tunnel_active);

    parsed[0].rx_bytes += 1024 * 1024;  // +1 MiB on enp4s0
    parsed[0].tx_bytes += 512 * 1024;   // +512 KiB on enp4s0
    parsed[2].rx_bytes += 1024 * 1024;  // +1 MiB on Meta (TUN) — must NOT double count!
    parsed[2].tx_bytes += 512 * 1024;   // +512 KiB on Meta
    auto s2 = sampler.update_from_raw(parsed, 2000);
    EXPECT(static_cast<uint64_t>(s2.rx_bps + 0.5) == 1024ULL * 1024ULL);
    EXPECT(static_cast<uint64_t>(s2.tx_bps + 0.5) == 512ULL * 1024ULL);
    EXPECT(s2.session_rx_bytes == 1024ULL * 1024ULL);
    EXPECT(s2.session_tx_bytes == 512ULL * 1024ULL);
    EXPECT(s2.rx_history.size() == 2);
    // Physical counted_in_total=true, TUN counted_in_total=false
    bool found_tun_uncounted = false;
    for (const auto &it : s2.interfaces) {
        if (it.name == "Meta") found_tun_uncounted = !it.counted_in_total && it.rx_bps > 0.0;
    }
    EXPECT(found_tun_uncounted);

    // 5. Session reset preserves rate delta while clearing session totals and history
    sampler.reset_session();
    parsed[0].rx_bytes += 2048;
    parsed[0].tx_bytes += 1024;
    auto s3 = sampler.update_from_raw(parsed, 3000);
    EXPECT(static_cast<uint64_t>(s3.rx_bps + 0.5) == 2048ULL);
    EXPECT(s3.session_rx_bytes == 2048ULL);
    EXPECT(s3.session_tx_bytes == 1024ULL);
    EXPECT(s3.rx_history.size() == 1);

    // 6. Counter wrap / reset safety (cur_bytes < prev_bytes must clamp rate to 0)
    parsed[0].rx_bytes = 100;
    parsed[0].tx_bytes = 50;
    auto s4 = sampler.update_from_raw(parsed, 4000);
    EXPECT(s4.rx_bps == 0.0 && s4.tx_bps == 0.0);

    // 7. Virtual-only fallback when no physical NIC exists
    NetTrafficSampler virt_sampler;
    std::vector<NetInterfaceRaw> virt_only = {
        {"tun0", 1000, 500, false, true, true, "tunnel"}
    };
    virt_sampler.update_from_raw(virt_only, 1000);
    virt_only[0].rx_bytes += 4096;
    virt_only[0].tx_bytes += 2048;
    auto sv = virt_sampler.update_from_raw(virt_only, 2000);
    EXPECT(static_cast<uint64_t>(sv.rx_bps + 0.5) == 4096ULL);
    EXPECT(static_cast<uint64_t>(sv.tx_bps + 0.5) == 2048ULL);
    EXPECT(sv.interfaces.size() == 1 && sv.interfaces[0].counted_in_total);

    fs::remove_all(tmp_sys, ec);
}

void test_phone_drop_engine() {
    using namespace spinel::drop;

    // 1. Filename sanitization & collision resolution
    EXPECT(sanitize_drop_filename("../../etc/passwd") == "passwd");
    EXPECT(sanitize_drop_filename("C:\\Users\\test\\照片 01?.png") == "照片 01_.png");
    EXPECT(sanitize_drop_filename("...hidden.jpg") == "hidden.jpg");
    EXPECT(sanitize_drop_filename("") == "phone_file");

    std::error_code ec;
    const fs::path tmp_dir = fs::temp_directory_path() / "spinel_test_phone_drop";
    fs::remove_all(tmp_dir, ec);
    fs::create_directories(tmp_dir / "recv", ec);

    EXPECT(write_text_file((tmp_dir / "recv/img.png").string(), "a"));
    fs::path p1 = resolve_unique_drop_path(tmp_dir / "recv", "img.png");
    EXPECT(p1.filename() == "img (1).png");
    EXPECT(write_text_file(p1.string(), "b"));
    fs::path p2 = resolve_unique_drop_path(tmp_dir / "recv", "img.png");
    EXPECT(p2.filename() == "img (2).png");

    // 2. QR SVG generator
    std::string qr1 = generate_qr_svg("http://192.168.31.42:53318/?t=AbC12345");
    EXPECT(qr1.find("<svg") == 0);
    EXPECT(qr1.find("viewBox=\"0 0 ") != std::string::npos);
    EXPECT(qr1.find("<path fill=\"#0f172a\" d=\"M") != std::string::npos);
    EXPECT(qr1.find("</svg>") != std::string::npos);
    std::string qr_long = generate_qr_svg("http://192.168.100.200:53318/?t=A1B2C3D4&extra=some_longer_query_parameter_12345");
    EXPECT(qr_long.find("<svg") == 0 && qr_long.find("</svg>") != std::string::npos);

    // 3. Live loopback PhoneDropServer round-trip
    const fs::path shared_file = tmp_dir / "sample_photo.jpg";
    std::string shared_bytes;
    for (int i = 0; i < 4096; ++i) shared_bytes.push_back(static_cast<char>((i * 37) & 0xff));
    EXPECT(write_text_file(shared_file.string(), shared_bytes));

    PhoneDropServer srv;
    srv.set_save_dir((tmp_dir / "recv").string());
    EXPECT(srv.start(0));
    DropSnapshot st = srv.snapshot();
    EXPECT(st.running && st.port > 0 && !st.token.empty());
    EXPECT(srv.add_shared_file(shared_file.string()));
    srv.add_pc_text("电脑发来测试链接 https://example.com");
    st = srv.snapshot();
    EXPECT(st.shared_files.size() == 1);
    EXPECT(st.shared_files[0].is_image);
    EXPECT(st.messages.size() == 1 && st.messages[0].sender == "pc");
    const std::string sid = st.shared_files[0].id;
    const std::string tok = st.token;

    auto http_call = [&](const std::string &raw_req) -> std::string {
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return "";
        sockaddr_in sin{};
        sin.sin_family = AF_INET;
        sin.sin_port = htons(st.port);
        ::inet_pton(AF_INET, "127.0.0.1", &sin.sin_addr);
        if (::connect(fd, reinterpret_cast<sockaddr *>(&sin), sizeof(sin)) != 0) {
            ::close(fd);
            return "";
        }
        size_t sent = 0;
        while (sent < raw_req.size()) {
            ssize_t n = ::send(fd, raw_req.data() + sent, raw_req.size() - sent, 0);
            if (n <= 0) break;
            sent += static_cast<size_t>(n);
        }
        std::string resp;
        char buf[4096];
        for (;;) {
            ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            resp.append(buf, static_cast<size_t>(n));
        }
        ::close(fd);
        return resp;
    };

    // Auth check: bad token rejected
    std::string unauth = http_call("GET /api/files?t=WRONG HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    EXPECT(unauth.find("401 Unauthorized") != std::string::npos);

    // Portal page + /api/files
    std::string portal = http_call("GET /?t=" + tok + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    EXPECT(portal.find("200 OK") != std::string::npos && portal.find("手机快传") != std::string::npos);

    std::string files_json = http_call("GET /api/files?t=" + tok + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    EXPECT(files_json.find("sample_photo.jpg") != std::string::npos);

    // Full download & Range 206 download
    std::string dl_full = http_call("GET /api/download/" + sid + "?t=" + tok + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    size_t hdr_end = dl_full.find("\r\n\r\n");
    EXPECT(hdr_end != std::string::npos);
    EXPECT(dl_full.substr(0, hdr_end).find("200 OK") != std::string::npos);
    EXPECT(dl_full.substr(hdr_end + 4) == shared_bytes);

    std::string dl_part = http_call("GET /api/download/" + sid + "?t=" + tok + " HTTP/1.1\r\nHost: 127.0.0.1\r\nRange: bytes=0-4\r\nConnection: close\r\n\r\n");
    size_t ph_end = dl_part.find("\r\n\r\n");
    EXPECT(ph_end != std::string::npos);
    EXPECT(dl_part.substr(0, ph_end).find("206 Partial Content") != std::string::npos);
    EXPECT(dl_part.substr(ph_end + 4) == shared_bytes.substr(0, 5));

    // Streaming binary upload
    std::string up_payload;
    for (int i = 0; i < 8192; ++i) up_payload.push_back(static_cast<char>((255 - i) & 0xff));
    std::string up_req =
        "POST /api/upload?t=" + tok + "&name=" + percent_encode("我的照片.png") + " HTTP/1.1\r\n"
        "Host: 127.0.0.1\r\n"
        "Content-Length: " + std::to_string(up_payload.size()) + "\r\n"
        "Connection: close\r\n\r\n" + up_payload;
    std::string up_resp = http_call(up_req);
    EXPECT(up_resp.find("\"ok\":true") != std::string::npos);

    st = srv.snapshot();
    EXPECT(st.received_files.size() == 1);
    EXPECT(st.received_files[0].name == "我的照片.png");
    EXPECT(st.received_files[0].size == up_payload.size());
    std::ifstream recv_ifs(st.received_files[0].path, std::ios::binary);
    std::string recv_disk((std::istreambuf_iterator<char>(recv_ifs)), std::istreambuf_iterator<char>());
    EXPECT(recv_disk == up_payload);

    // Phone -> PC text message
    std::string phone_msg = "来自手机的文本 123";
    std::string txt_resp = http_call(
        "POST /api/text?t=" + tok + " HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: " +
        std::to_string(phone_msg.size()) + "\r\nConnection: close\r\n\r\n" + phone_msg);
    EXPECT(txt_resp.find("\"ok\":true") != std::string::npos);
    st = srv.snapshot();
    EXPECT(st.messages.size() == 2 && st.messages[1].sender == "phone" && st.messages[1].text == phone_msg);

    srv.stop();
    EXPECT(!srv.snapshot().running);

    // 4. IPC dispatch routing for drop:*
    IpcHostActions acts;
    static std::string got_open_payload;
    static std::string got_act;
    got_open_payload.clear();
    got_act.clear();
    acts.open_drop = +[](AppState *, const std::string &payload) { got_open_payload = payload; };
    acts.drop_action = +[](AppState *, const std::string &action, const std::string &) { got_act = action; };
    AppState dummy_state;
    EXPECT(dispatch_ipc_command(&dummy_state, "drop:open", acts));
    EXPECT(got_open_payload.empty());
    EXPECT(dispatch_ipc_command(&dummy_state, "drop:share:/tmp/demo.png", acts));
    EXPECT(got_open_payload == "/tmp/demo.png");
    EXPECT(dispatch_ipc_command(&dummy_state, "drop:regen-token", acts));
    EXPECT(got_act == "regen-token");

    fs::remove_all(tmp_dir, ec);
}

void test_dock_input_region_geometry() {
    using namespace shell_internal;

    // 1. Visible dock (`magnify` / `fixed` / revealed `autohide`): input region wraps only the visible pill
    //    and stops strictly below the maximized window bottom (surface_h - kDockExclusiveZone == 50).
    const DockInputRect vis = compute_dock_input_rect(1110, 124, 131.0, 848.0, false);
    EXPECT((vis == DockInputRect{131, 52, 848, 72}));
    EXPECT(vis.y > static_cast<int>(kDockHeight) - kDockExclusiveZone);

    // 2. Autohide collapsed: only a 6px bottom reveal strip along the pill width.
    const DockInputRect hidden = compute_dock_input_rect(1110, 124, 131.0, 848.0, true);
    EXPECT((hidden == DockInputRect{125, 118, 860, 6}));

    // 3. Edge clamping & degenerate surface sizes.
    const DockInputRect clamped = compute_dock_input_rect(400, 124, -12.4, 500.2, false);
    EXPECT((clamped == DockInputRect{0, 52, 400, 72}));
    const DockInputRect collapsed_narrow = compute_dock_input_rect(100, 124, 10.0, 20.0, true);
    EXPECT((collapsed_narrow == DockInputRect{4, 118, 96, 6}));
    EXPECT((compute_dock_input_rect(0, 124, 10.0, 200.0, false) == DockInputRect{0, 0, 0, 0}));
    EXPECT((compute_dock_input_rect(400, 0, 10.0, 200.0, false) == DockInputRect{0, 0, 0, 0}));
}

void test_ime_dict_manager_and_ipc() {
    IpcHostActions acts;
    static bool picked = false;
    picked = false;
    acts.pick_ime_dict = +[](AppState *) { picked = true; };
    AppState dummy;
    EXPECT(dispatch_ipc_command(&dummy, "ime:dict-status", acts));
    EXPECT(dispatch_ipc_command(&dummy, "ime:dict-pick-import", acts));
    EXPECT(picked);

    std::string err;
    EXPECT(!toggle_ime_dict_pack("../escape", true, err));
    EXPECT(!remove_ime_dict_pack("../escape", err));
    EXPECT(!upsert_ime_custom_phrase("", "ce shi", 1000, err));
    EXPECT(!upsert_ime_custom_phrase("测试", "bad123!!!", 1000, err));

    // When a compiled base dictionary + query tool exist via env, verify end-to-end phrase CRUD.
    if (const char *base = std::getenv("SPINEL_IME_BASE_DICT"); base && *base) {
        EXPECT(upsert_ime_custom_phrase("自研短语", "zi yan duan yu", 500000, err));
        auto st = load_ime_dict_state();
        EXPECT(st.using_merged && st.custom_phrases.size() == 1);
        EXPECT(remove_ime_custom_phrase("自研短语", "zi yan duan yu", err));
        st = load_ime_dict_state();
        EXPECT(!st.using_merged && st.custom_phrases.empty());
    }
}

void test_files_network_and_appimage() {
    using namespace spinel::files;

    // 1. Network URI validation, normalization & label derivation
    EXPECT(is_supported_network_uri("smb://192.168.1.10/media"));
    EXPECT(is_supported_network_uri("sftp://allen@10.0.0.8:2222/home/allen"));
    EXPECT(is_supported_network_uri("ssh://dev@server.lan/srv"));
    EXPECT(!is_supported_network_uri(""));
    EXPECT(!is_supported_network_uri("http://example.com"));
    EXPECT(!is_supported_network_uri("smb://bad host/share"));
    EXPECT(!is_supported_network_uri("smb://192.168.1.10/share\nrm -rf /"));
    EXPECT(normalize_network_uri("  SSH://dev@server.lan/srv/ ") == "sftp://dev@server.lan/srv");
    EXPECT(normalize_network_uri("SMB://192.168.1.10/Media/") == "smb://192.168.1.10/Media");
    EXPECT(derive_network_label("smb://192.168.1.10/Media") == "Media @ 192.168.1.10");
    EXPECT(derive_network_label("sftp://allen@10.0.0.8/home") == "10.0.0.8 (SFTP)");

    // 2. GVFS mount folder parser & bookmark persistence
    fs::path tmp_root = fs::temp_directory_path() / ("spinel-files-net-test-" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(tmp_root, ec);
    fs::create_directories(tmp_root / "gvfs/smb-share:server=192.168.1.50,share=nas_docs", ec);
    fs::create_directories(tmp_root / "gvfs/sftp:host=10.1.2.3,user=ops,port=2222", ec);
    fs::create_directories(tmp_root / "gvfs/not-a-valid-entry", ec);

    auto mounts = scan_active_gvfs_mounts(tmp_root / "gvfs");
    EXPECT(mounts.size() == 2);
    bool found_smb = false;
    bool found_sftp = false;
    for (const auto &m : mounts) {
        if (m.protocol == "smb") {
            found_smb = (m.uri == "smb://192.168.1.50/nas_docs" && m.label == "nas_docs @ 192.168.1.50");
        } else if (m.protocol == "sftp") {
            found_sftp = (m.uri == "sftp://ops@10.1.2.3:2222" && m.label == "ops@10.1.2.3 (SFTP)");
        }
    }
    EXPECT(found_smb && found_sftp);

    fs::path bm_file = tmp_root / "network_bookmarks.tsv";
    EXPECT(upsert_network_bookmark("家庭 NAS", "smb://192.168.1.50/nas_docs", bm_file));
    EXPECT(upsert_network_bookmark("生产机", "ssh://ops@10.1.2.3/var/log", bm_file));
    auto bms = load_network_bookmarks(bm_file);
    EXPECT(bms.size() == 2);
    EXPECT(bms[0].label == "家庭 NAS" && bms[0].uri == "smb://192.168.1.50/nas_docs");
    EXPECT(bms[1].label == "生产机" && bms[1].uri == "sftp://ops@10.1.2.3/var/log");
    EXPECT(remove_network_bookmark("smb://192.168.1.50/nas_docs", bm_file));
    bms = load_network_bookmarks(bm_file);
    EXPECT(bms.size() == 1 && bms[0].uri == "sftp://ops@10.1.2.3/var/log");

    // 3. AppImage identification, desktop generation, listing & uninstall
    EXPECT(is_appimage_file("/tmp/Obsidian-1.7.7-x86_64.AppImage"));
    EXPECT(is_appimage_file("/tmp/tool.appimage"));
    EXPECT(!is_appimage_file("/tmp/app.deb"));
    EXPECT(derive_appimage_id("/tmp/Obsidian-1.7.7-x86_64.AppImage") == "obsidian");
    EXPECT(derive_appimage_display_name("/tmp/Obsidian-1.7.7-x86_64.AppImage") == "Obsidian");

    fs::path fake_apps = tmp_root / "applications";
    fs::create_directories(fake_apps, ec);
    fs::path desk = fake_apps / "spinel-appimage-obsidian.desktop";
    std::string desk_content = build_appimage_desktop_entry(
        "Obsidian", tmp_root / "obsidian.AppImage", "application-x-executable", "Office;", "obsidian");
    {
        std::ofstream ofs(desk);
        ofs << desk_content;
    }
    auto parsed = parse_appimage_desktop_file(desk);
    EXPECT(parsed.has_value());
    EXPECT(parsed->id == "obsidian" && parsed->name == "Obsidian");
    EXPECT(parsed->appimage_path == tmp_root / "obsidian.AppImage");
    auto listed = list_managed_appimages(fake_apps);
    EXPECT(listed.size() == 1 && listed[0].id == "obsidian");

    std::string rm_err;
    EXPECT(uninstall_managed_appimage(*parsed, rm_err));
    EXPECT(!fs::exists(desk, ec));

    fs::remove_all(tmp_root, ec);
}

void test_daily_upgrades_clip_launcher_nightlight_mpris() {
    // 1. Clipboard 2.0: privacy filter, v2 persistence, pin ordering, clear keeping pinned, delete
    EXPECT(is_sensitive_clipboard_text("-----BEGIN OPENSSH PRIVATE KEY-----\nabc"));
    EXPECT(is_sensitive_clipboard_text("sk-proj-1234567890abcdefghijklmnop"));
    EXPECT(is_sensitive_clipboard_text("ghp_1234567890abcdefghijklmnopqrstuvwxyz"));
    EXPECT(is_sensitive_clipboard_text("AKIAIOSFODNN7EXAMPLE"));
    EXPECT(is_sensitive_clipboard_text("Bearer eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.abcdefghijkl"));
    EXPECT(!is_sensitive_clipboard_text("https://spinelos.org/docs"));
    EXPECT(!is_sensitive_clipboard_text("普通中文剪贴板文本 12345"));

    clear_clipboard_history(false);
    EXPECT(load_clipboard_history().empty());

    // Seed v2 + legacy v1 lines into clipboard_history.tsv and test pin / delete / clear(keep_pinned)
    {
        fs::path hist = fs::path(spinel_state_dir()) / "clipboard_history.tsv";
        std::ofstream ofs(hist);
        ofs << "v2\tid_alpha\ttext\t0\t1700000001\t\tHello Spinel\n"
            << "v2\tid_beta\ttext\t0\t1700000002\t\tSecond Note\n"
            << "1700000000\tLegacy Entry\n";
    }
    auto clips = load_clipboard_history();
    EXPECT(clips.size() == 3);
    EXPECT(clips[0].id == "id_beta");
    EXPECT(toggle_pin_clipboard_item("id_alpha"));
    clips = load_clipboard_history();
    EXPECT(clips.size() == 3);
    EXPECT(clips[0].id == "id_alpha" && clips[0].pinned);

    clear_clipboard_history(true);
    clips = load_clipboard_history();
    EXPECT(clips.size() == 1 && clips[0].id == "id_alpha" && clips[0].pinned);
    EXPECT(delete_clipboard_item("id_alpha"));
    EXPECT(load_clipboard_history().empty());

    // 2. Launcher instant evaluator: math, radix, timestamp, units, HEX color
    using spinel::launcher::evaluate_instant_tool;
    auto m1 = evaluate_instant_tool("1980*0.85");
    EXPECT(m1.has_value() && m1->copy_value == "1683");
    auto m2 = evaluate_instant_tool("= (2 + 3) * 4");
    EXPECT(m2.has_value() && m2->copy_value == "20");
    auto m3 = evaluate_instant_tool("2^10");
    EXPECT(m3.has_value() && m3->copy_value == "1024");
    auto m4 = evaluate_instant_tool("sqrt(144)");
    EXPECT(m4.has_value() && m4->copy_value == "12");
    EXPECT(!evaluate_instant_tool("12345").has_value());  // bare integer should not hijack normal search

    auto r1 = evaluate_instant_tool("0xff");
    EXPECT(r1.has_value() && r1->copy_value == "255");
    auto r2 = evaluate_instant_tool("0b101010");
    EXPECT(r2.has_value() && r2->copy_value == "42");
    auto r3 = evaluate_instant_tool("hex 255");
    EXPECT(r3.has_value() && r3->copy_value == "0xFF");
    auto r4 = evaluate_instant_tool("bin 10");
    EXPECT(r4.has_value() && r4->copy_value == "0b1010");

    auto ts1 = evaluate_instant_tool("ts 1704192000");
    EXPECT(ts1.has_value() && ts1->copy_value.find("2024-") == 0);
    auto ts_now = evaluate_instant_tool("ts");
    EXPECT(ts_now.has_value() && !ts_now->copy_value.empty());

    auto u1 = evaluate_instant_tool("1024mb to gb");
    EXPECT(u1.has_value() && u1->copy_value == "1");
    auto u2 = evaluate_instant_tool("0c to f");
    EXPECT(u2.has_value() && u2->copy_value == "32 °F");
    auto u3 = evaluate_instant_tool("100c to f");
    EXPECT(u3.has_value() && u3->copy_value == "212 °F");
    auto u4 = evaluate_instant_tool("32f to c");
    EXPECT(u4.has_value() && u4->copy_value == "0 °C");

    auto col = evaluate_instant_tool("#38bdf8");
    EXPECT(col.has_value() && col->copy_value == "rgb(56, 189, 248)");

    // 3. Bounded local file search (skips .git & node_modules)
    fs::path fake_home = fs::temp_directory_path() / ("spinel-launcher-files-" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(fake_home, ec);
    fs::create_directories(fake_home / "Documents/Work", ec);
    fs::create_directories(fake_home / "Code/proj/.git", ec);
    fs::create_directories(fake_home / "Code/proj/node_modules/pkg", ec);
    std::ofstream(fake_home / "Documents/Work/quarterly_report.pdf") << "pdf";
    std::ofstream(fake_home / "Code/proj/.git/quarterly_report_ignored") << "x";
    std::ofstream(fake_home / "Code/proj/node_modules/pkg/quarterly_report_nm.js") << "x";

    auto found = spinel::launcher::search_local_files("quarterly_report", fake_home, 8);
    EXPECT(found.size() == 1);
    EXPECT(found[0].name == "quarterly_report.pdf");
    fs::remove_all(fake_home, ec);

    // 4. Night Light config persistence + clamping + IPC routes
    NightLightConfig nl;
    nl.enabled = true;
    nl.temp_k = 3600;
    EXPECT(save_night_light_config(nl));
    NightLightConfig loaded = load_night_light_config();
    EXPECT(loaded.enabled && loaded.temp_k == 3600);

    nl.temp_k = 1000;  // below min -> clamped to 2500
    EXPECT(save_night_light_config(nl));
    EXPECT(load_night_light_config().temp_k == 2500);

    AppState dummy;
    IpcHostActions mock_actions;
    EXPECT(dispatch_ipc_command(&dummy, "clip:toggle", mock_actions));
    EXPECT(dispatch_ipc_command(&dummy, "system:night-light:temp:4200", mock_actions));
    EXPECT(load_night_light_config().temp_k == 4200);
    EXPECT(dispatch_ipc_command(&dummy, "system:night-light:toggle", mock_actions));
    EXPECT(!load_night_light_config().enabled);
    EXPECT(dispatch_ipc_command(&dummy, "media:play-pause", mock_actions));
    EXPECT(dispatch_ipc_command(&dummy, "media:next", mock_actions));
    EXPECT(dispatch_ipc_command(&dummy, "media:prev", mock_actions));
    EXPECT(dispatch_ipc_command(&dummy, "launcher:copy:1683", mock_actions));
}

}  // namespace

void run_sys_tests() {
    test_system_control_configs();
    test_ime_preferences();
    test_ipc_router();
    test_dock_quit_and_store_helpers();
    test_temp_memory_cleanup();
    test_login_and_ssh_validators();
    test_llm_config_and_island_mood();
    test_display_persistence_and_restore();
    test_net_traffic_sampler();
    test_phone_drop_engine();
    test_dock_input_region_geometry();
    test_ime_dict_manager_and_ipc();
    test_files_network_and_appimage();
    test_daily_upgrades_clip_launcher_nightlight_mpris();
}

void run_native_ime_controls() {
    using namespace spinel::ime;
    const auto original = query_native_input();
    EXPECT(original.running);
    if (!original.running) return;
    auto status = query_ime_status();
    EXPECT(status.native && status.installed && status.running && status.dictionary_entries > 0);
    set_ime_active_mode(nullptr, false);
    EXPECT(!query_ime_status().active_zh);
    set_ime_active_mode(nullptr, true);
    EXPECT(query_ime_status().active_zh);
    EXPECT(set_ime_preferences(nullptr, "ime:preferences-set\npage_size=9\nshift_switch=false"));
    status = query_ime_status();
    EXPECT(status.page_size == 9 && !status.shift_switch);
    const auto before = query_native_input().preferences;
    for (const auto &payload : {"page_size=2", "shift_switch=maybe", "page_size=3\nunrecognized=true", "shift_switch=false\nshift_switch=true", ""})
        EXPECT(!set_ime_preferences(nullptr, std::string("ime:preferences-set\n") + payload));
    EXPECT(query_native_input().preferences == before);
    sync_input_theme(false);
    EXPECT(!query_native_input().preferences.light);
    ensure_input_defaults(true);
    EXPECT(query_native_input().preferences.light);
    restart_input_daemon(nullptr);
    EXPECT(!fs::exists(fs::path(home_dir()) / ".config/fcitx5"));
    EXPECT(!fs::exists(fs::path(home_dir()) / ".local/share/fcitx5"));
    EXPECT(!fs::exists(fs::path(home_dir()) / ".config/spinelos/ime.conf"));
    std::string error;
    PreferencePatch restore;
    restore.page_size = original.preferences.page_size; restore.shift_switch = original.preferences.shift_switch;
    restore.light = original.preferences.light;
    EXPECT(set_native_input_preferences(restore, error));
    EXPECT(set_native_input_mode(original.chinese, error));
}

}  // namespace spinel_test
