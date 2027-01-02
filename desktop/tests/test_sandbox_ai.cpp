#include "test_harness.hpp"
#include "ai/intent_engine.hpp"
#include "ai/surface_spec.hpp"

#include <sys/stat.h>
#include <cstring>
#include <thread>

namespace spinel_test {

namespace {

void test_parallel_sandbox() {
    std::string norm, err;
    EXPECT(!is_valid_sandbox_mount_dir("/", norm, err));
    EXPECT(!is_valid_sandbox_mount_dir(home_dir(), norm, err));
    EXPECT(!is_valid_sandbox_mount_dir("relative/path", norm, err));
    EXPECT(!is_valid_sandbox_mount_dir("/etc/systemd", norm, err));
    const fs::path bad_home_cfg = fs::path(home_dir()) / ".config/spinelos";
    fs::create_directories(bad_home_cfg);
    EXPECT(!is_valid_sandbox_mount_dir(bad_home_cfg.string(), norm, err));
    IpcRequest bad_id_req;
    EXPECT(parse_ipc_request(R"({"id":alert(1),"method":"ping"})", bad_id_req));
    EXPECT(bad_id_req.id_json == "null");
    IpcRequest ok_id_req;
    EXPECT(parse_ipc_request(R"({"id":42,"method":"ping"})", ok_id_req));
    EXPECT(ok_id_req.id_json == "42");

    const fs::path ws = fs::path(home_dir()) / "ai-workspace";
    fs::create_directories(ws);
    EXPECT(is_valid_sandbox_mount_dir(ws.string() + "/", norm, err));
    EXPECT(norm == fs::weakly_canonical(ws).string());

    EXPECT(add_sandbox_mount_dir(ws.string(), true, err));
    SandboxConfig loaded = load_sandbox_config();
    EXPECT(loaded.allow_network);
    EXPECT(loaded.sync_clipboard);
    EXPECT(loaded.perf_mode == "host-priority");
    EXPECT(loaded.rw_dirs.size() == 1);
    EXPECT(loaded.rw_dirs[0] == norm);

    const std::string fake_home = sandbox_home_dir();
    const std::string rt_dir = sandbox_runtime_dir();
    auto argv_shared = build_sandbox_bwrap_argv(loaded, rt_dir, fake_home, home_dir(), 1000, {"spinel-terminal"}, norm);
    auto has_arg = [&](const std::vector<std::string> &v, const std::string &a) {
        return std::find(v.begin(), v.end(), a) != v.end();
    };
    EXPECT(!has_arg(argv_shared, "--unshare-net"));
    EXPECT(has_arg(argv_shared, "/run/user/1000"));
    EXPECT(has_arg(argv_shared, fake_home));
    EXPECT(has_arg(argv_shared, norm));

    loaded.allow_network = false;
    auto argv_offline = build_sandbox_bwrap_argv(loaded, rt_dir, fake_home, home_dir(), 1000, {"chromium"});
    EXPECT(has_arg(argv_offline, "--unshare-net"));

    std::string rc = build_sandbox_rc_xml(loaded);
    EXPECT(rc.find("<labwc_config>") != std::string::npos);
    EXPECT(rc.find("spinel-shell --sandbox-launcher") != std::string::npos);
    EXPECT(has_arg(argv_shared, "SPINEL_SANDBOX_SHELL"));

    // Verify sandbox dbus-daemon also runs inside bwrap with isolated display/runtime,
    // strips portal services so Electron/GTK falls back to in-process sandbox file choosers,
    // and strips systemd env vars.
    auto argv_dbus = build_sandbox_dbus_bwrap_argv(loaded, rt_dir, fake_home, home_dir(), 1000);
    EXPECT(has_arg(argv_dbus, "bwrap"));
    EXPECT(has_arg(argv_dbus, "dbus-daemon"));
    EXPECT(has_arg(argv_dbus, "--config-file=/run/user/1000/dbus-session.conf"));
    EXPECT(has_arg(argv_dbus, "NOTIFY_SOCKET"));
    EXPECT(has_arg(argv_dbus, "GTK_USE_PORTAL"));
    EXPECT(has_arg(argv_dbus, "SPINEL_SANDBOX_SHELL"));
    auto argv_shell_detached = build_sandbox_bwrap_argv(loaded, rt_dir, fake_home, home_dir(), 1000,
                                                        {"spinel-shell", "--sandbox"}, "", false);
    EXPECT(has_arg(argv_shared, "--die-with-parent"));
    EXPECT(!has_arg(argv_shell_detached, "--die-with-parent"));
    EXPECT(!is_sandbox_dbus_service_allowed("org.freedesktop.portal.Desktop.service"));
    EXPECT(!is_sandbox_dbus_service_allowed("org.freedesktop.portal.Documents.service"));
    EXPECT(!is_sandbox_dbus_service_allowed("org.freedesktop.systemd1.service"));
    EXPECT(is_sandbox_dbus_service_allowed("org.spinelos.FileManager1.service"));
    EXPECT(is_sandbox_dbus_service_allowed("ca.desrt.dconf.service"));
    std::string dconf_xml = build_sandbox_dbus_session_conf(1000);
    EXPECT(dconf_xml.find("/run/user/1000/dbus-services") != std::string::npos);

    EXPECT(remove_sandbox_mount_dir(norm));
    EXPECT(load_sandbox_config().rw_dirs.empty());

    {
        // Default apps are seeded from host-installed executables; start from an explicit empty list for determinism.
        SandboxConfig base = load_sandbox_config();
        base.apps.clear();
        base.apps_configured = true;
        EXPECT(save_sandbox_config(base));
    }
    EXPECT(add_sandbox_app("My Terminal", "launch:terminal", true, err));
    EXPECT(add_sandbox_app("Browser", "launch:browser", false, err));
    auto apps = load_sandbox_config().apps;
    bool found_term = false, found_browser = false;
    for (const auto &a : apps) {
        if (a.cmd == "launch:terminal" && a.auto_start) found_term = true;
        if (a.cmd == "launch:browser" && !a.auto_start) found_browser = true;
    }
    EXPECT(found_term && found_browser);
    EXPECT(set_sandbox_app_autostart("launch:browser", true));
    EXPECT(remove_sandbox_app("launch:terminal"));
    EXPECT(load_sandbox_config().apps.size() == 1);
    EXPECT(load_sandbox_config().apps[0].cmd == "launch:browser" && load_sandbox_config().apps[0].auto_start);

    AppState dummy;
    std::string ipc_rep;
    EXPECT(dispatch_ipc_command(&dummy, "{\"id\":99,\"method\":\"sandbox:state-get\"}", {}, &ipc_rep));
    EXPECT(ipc_rep.find("\"ok\":true") != std::string::npos);

    AppState sb_state;
    sb_state.sandbox_shell_mode = true;
    ipc_rep.clear();
    EXPECT(!dispatch_ipc_command(&sb_state, "{\"id\":100,\"method\":\"settings:open:display\"}", {}, &ipc_rep));
    EXPECT(ipc_rep.find("sandbox_mode_restricted") != std::string::npos);
    ipc_rep.clear();
    EXPECT(!dispatch_ipc_command(&sb_state, "{\"id\":101,\"method\":\"power:shutdown\"}", {}, &ipc_rep));
    EXPECT(ipc_rep.find("sandbox_mode_restricted") != std::string::npos);
    ipc_rep.clear();
    EXPECT(!dispatch_ipc_command(&sb_state, "{\"id\":103,\"method\":\"ota:check\"}", {}, &ipc_rep));
    EXPECT(ipc_rep.find("sandbox_mode_restricted") != std::string::npos);
    ipc_rep.clear();
    EXPECT(!dispatch_ipc_command(&sb_state, "{\"id\":104,\"method\":\"store:spinel-ota-full\"}", {}, &ipc_rep));
    EXPECT(ipc_rep.find("sandbox_mode_restricted") != std::string::npos);
    ipc_rep.clear();
    EXPECT(!dispatch_ipc_command(&sb_state, "{\"id\":105,\"method\":\"ota:pick-offline\"}", {}, &ipc_rep));
    EXPECT(ipc_rep.find("sandbox_mode_restricted") != std::string::npos);
    ipc_rep.clear();
    EXPECT(!dispatch_ipc_command(&sb_state, "{\"id\":106,\"method\":\"store:spinel-ota-offline\"}", {}, &ipc_rep));
    EXPECT(ipc_rep.find("sandbox_mode_restricted") != std::string::npos);
    ipc_rep.clear();
    EXPECT(dispatch_ipc_command(&sb_state, "{\"id\":102,\"method\":\"launcher:toggle\"}", {}, &ipc_rep));
    EXPECT(ipc_rep.find("\"ok\":true") != std::string::npos);

    // Regression guard: querying sandbox status must never kill sandbox shell.pid
    {
        std::error_code ec;
        std::string sh_pid_path = sandbox_runtime_dir() + "/shell.pid";
        fs::create_directories(sandbox_runtime_dir(), ec);
        pid_t child = ::fork();
        if (child == 0) {
            for (;;) ::pause();
            _exit(0);
        }
        EXPECT(child > 1);
        std::ofstream pf(sh_pid_path);
        pf << child << "\n";
        pf.close();
        (void)query_sandbox_status();
        int wst = 0;
        EXPECT(::waitpid(child, &wst, WNOHANG) == 0);
        EXPECT(::kill(child, 0) == 0);
        ::kill(child, SIGKILL);
        ::waitpid(child, &wst, 0);
        fs::remove(sh_pid_path, ec);
    }
}

void test_relay_crypto_and_stream() {
    // 1. Ed25519 sign/verify roundtrip & tamper rejection
    std::string pub_hex, err;
    EXPECT(ensure_device_ed25519_key(pub_hex, err));
    EXPECT(pub_hex.size() == 64);
    std::string sig;
    EXPECT(sign_ed25519_hex("sess123|pubabc", sig));
    EXPECT(verify_ed25519_hex(pub_hex, "sess123|pubabc", sig));
    EXPECT(!verify_ed25519_hex(pub_hex, "sess123|tampered", sig));

    // 2. X25519 ECDH agreement & ChaCha20-Poly1305 AEAD
    std::vector<uint8_t> a_priv, b_priv, a_key, b_key;
    std::string a_pub, b_pub;
    EXPECT(generate_x25519_keypair(a_priv, a_pub));
    EXPECT(generate_x25519_keypair(b_priv, b_pub));
    EXPECT(derive_x25519_session_key(a_priv, b_pub, "sid001", a_key));
    EXPECT(derive_x25519_session_key(b_priv, a_pub, "sid001", b_key));
    EXPECT(a_key == b_key && a_key.size() == 32);

    std::vector<uint8_t> plain = {1, 2, 3, 4, 5, 6, 7}, ct, dec;
    EXPECT(aead_encrypt(a_key, 42, 1, plain, ct));
    EXPECT(aead_decrypt(b_key, 42, 1, ct, dec));
    EXPECT(dec == plain);
    ct[0] ^= 0xFF;
    EXPECT(!aead_decrypt(b_key, 42, 1, ct, dec));

    // 3. Tile-Delta zlib video codec roundtrip
    const int w = 128, h = 128;
    std::vector<uint8_t> fb(w * h * 4, 0x20);
    sandbox_stream::TileEncoderState enc;
    sandbox_stream::TileDecoderState dec_st;
    std::vector<uint8_t> pkt;
    EXPECT(sandbox_stream::encode_tile_frame(enc, fb.data(), w, h, w * 4, false, 0, pkt));
    EXPECT(sandbox_stream::decode_tile_frame(dec_st, pkt.data(), pkt.size()));
    EXPECT(dec_st.width == w && dec_st.height == h && dec_st.bgra == fb);

    // Unchanged frame produces 0 bytes
    EXPECT(!sandbox_stream::encode_tile_frame(enc, fb.data(), w, h, w * 4, false, 0, pkt));

    // Modify single pixel -> delta decodes identically
    fb[(70 * w + 70) * 4 + 1] = 0xEE;
    EXPECT(sandbox_stream::encode_tile_frame(enc, fb.data(), w, h, w * 4, false, 0, pkt));
    EXPECT(sandbox_stream::decode_tile_frame(dec_st, pkt.data(), pkt.size()));
    EXPECT(dec_st.bgra == fb);

    // 3a-budget. High-entropy 2560x1440 frame exceeds 2 MiB budget and steps down cleanly without keyframe thrashing
    {
        const int bw = 2560, bh = 1440;
        std::vector<uint8_t> noisy(static_cast<size_t>(bw) * bh * 4);
        uint32_t rng = 0x12345678u;
        for (size_t i = 0; i < noisy.size(); i += 4) {
            rng = rng * 1664525u + 1013904223u;
            noisy[i] = static_cast<uint8_t>(rng >> 24);
            noisy[i + 1] = static_cast<uint8_t>(rng >> 16);
            noisy[i + 2] = static_cast<uint8_t>(rng >> 8);
            noisy[i + 3] = 0xFF;
        }
        sandbox_stream::TileEncoderState benc;
        sandbox_stream::TileDecoderState bdec;
        std::vector<uint8_t> bpkt;
        int cap_w = 0;
        constexpr size_t kBudget = 2u * 1024u * 1024u;
        EXPECT(sandbox_stream::encode_tile_frame_with_budget(
            benc, noisy.data(), bw, bh, bw * 4, true, 2560, kBudget, cap_w, bpkt));
        EXPECT(cap_w > 0 && cap_w < 2560);
        EXPECT(bpkt.size() <= kBudget);
        EXPECT(sandbox_stream::decode_tile_frame(bdec, bpkt.data(), bpkt.size()));
        EXPECT(bdec.width == cap_w && bdec.height < bh);

        // Next unchanged frame must produce no packet (remains at cap_w, no resolution thrashing)
        EXPECT(!sandbox_stream::encode_tile_frame_with_budget(
            benc, noisy.data(), bw, bh, bw * 4, false, 2560, kBudget, cap_w, bpkt));

        // Small edit must stay at cap_w and emit a tiny delta frame
        noisy[0] ^= 0x55;
        noisy[1] ^= 0xAA;
        EXPECT(sandbox_stream::encode_tile_frame_with_budget(
            benc, noisy.data(), bw, bh, bw * 4, false, 2560, kBudget, cap_w, bpkt));
        EXPECT(bpkt.size() < 64u * 1024u);
        EXPECT(sandbox_stream::decode_tile_frame(bdec, bpkt.data(), bpkt.size()));
        EXPECT(bdec.width == cap_w);
    }

    // 3a-jpeg. Hybrid TurboJPEG + Zlib codec: legacy compatibility, keyframe & dirty-rect decoding
    {
        const int jw = 256, jh = 256;
        std::vector<uint8_t> grad(jw * jh * 4);
        for (int y = 0; y < jh; ++y) {
            for (int x = 0; x < jw; ++x) {
                size_t off = (static_cast<size_t>(y) * jw + x) * 4;
                grad[off + 0] = static_cast<uint8_t>(x);               // B
                grad[off + 1] = static_cast<uint8_t>(y);               // G
                grad[off + 2] = static_cast<uint8_t>((x + y) >> 1);    // R
                grad[off + 3] = 0xFF;                                  // A
            }
        }
        sandbox_stream::TileEncoderState jenc;
        sandbox_stream::TileDecoderState jdec;
        std::vector<uint8_t> jpkt;

        // With allow_jpeg=false (legacy client), FLAG_JPEG_RECT must never be set
        EXPECT(sandbox_stream::encode_tile_frame(jenc, grad.data(), jw, jh, jw * 4, true, 0, jpkt, false));
        EXPECT((jpkt[4] & sandbox_stream::FRAME_FLAG_JPEG_RECT) == 0);

        // With allow_jpeg=true on keyframe, emits JPEG rect significantly smaller than raw 256 KiB frame
        jenc.reset();
        EXPECT(sandbox_stream::encode_tile_frame(jenc, grad.data(), jw, jh, jw * 4, true, 0, jpkt, true, 74));
        EXPECT((jpkt[4] & sandbox_stream::FRAME_FLAG_JPEG_RECT) != 0);
        EXPECT((jpkt[4] & sandbox_stream::FRAME_FLAG_KEYFRAME) != 0);
        EXPECT(jpkt.size() < 24u * 1024u);
        EXPECT(sandbox_stream::decode_tile_frame(jdec, jpkt.data(), jpkt.size()));
        EXPECT(jdec.width == jw && jdec.height == jh);
        // Check corner pixel accuracy (bottom-right has high B and G, low R/2)
        size_t corner = (static_cast<size_t>(240) * jw + 240) * 4;
        EXPECT(jdec.bgra[corner + 0] > 210 && jdec.bgra[corner + 1] > 210);

        // Partial JPEG dirty-rect update: flip bottom-right quadrant to bright red
        for (int y = 140; y < 250; ++y) {
            for (int x = 140; x < 250; ++x) {
                size_t off = (static_cast<size_t>(y) * jw + x) * 4;
                grad[off + 0] = 0;
                grad[off + 1] = 0;
                grad[off + 2] = 250;
                grad[off + 3] = 255;
            }
        }
        EXPECT(sandbox_stream::encode_tile_frame(jenc, grad.data(), jw, jh, jw * 4, false, 0, jpkt, true, 76));
        EXPECT((jpkt[4] & sandbox_stream::FRAME_FLAG_JPEG_RECT) != 0);
        EXPECT((jpkt[4] & sandbox_stream::FRAME_FLAG_KEYFRAME) == 0);
        EXPECT(sandbox_stream::decode_tile_frame(jdec, jpkt.data(), jpkt.size()));
        size_t red_off = (static_cast<size_t>(180) * jw + 180) * 4;
        size_t old_off = (static_cast<size_t>(20) * jw + 20) * 4;
        EXPECT(jdec.bgra[red_off + 2] > 210 && jdec.bgra[red_off + 0] < 40);
        EXPECT(jdec.bgra[old_off + 0] < 50 && jdec.bgra[old_off + 1] < 50);
    }

    // 3b. Wayland screencopy SHM conversion (24-bit BGR888 / RGB888, 30-bit XRGB2101010 & bounds checks)
    {
        // WL_SHM_FORMAT_BGR888 (0x34324742): LE [23:0] B:G:R => memory [R, G, B], 3 bpp!
        const uint32_t kSw = 4, kSh = 2;
        std::vector<uint8_t> bgr24 = {
            10, 20, 30,  40, 50, 60,  70, 80, 90,  100, 110, 120,
            200, 210, 220,  11, 22, 33,  44, 55, 66,  77, 88, 99
        };
        std::vector<uint8_t> out32(kSw * kSh * 4, 0);
        EXPECT(sandbox_stream::convert_wl_shm_to_bgra(
            bgr24.data(), bgr24.size(), 0x34324742u, kSw, kSh, kSw * 3, true, out32.data(), kSw * 4));
        // Row 0 of out32 came from Row 1 of bgr24 (y_invert=true); pixel 0 is R=200, G=210, B=220 -> BGRA [220,210,200,255]
        EXPECT(out32[0] == 220 && out32[1] == 210 && out32[2] == 200 && out32[3] == 255);
        EXPECT(out32[kSw * 4 + 0] == 30 && out32[kSw * 4 + 1] == 20 && out32[kSw * 4 + 2] == 10 && out32[kSw * 4 + 3] == 255);

        // WL_SHM_FORMAT_RGB888 (0x34324752): LE [23:0] R:G:B => memory [B, G, R], 3 bpp
        EXPECT(sandbox_stream::convert_wl_shm_to_bgra(
            bgr24.data(), bgr24.size(), 0x34324752u, kSw, kSh, kSw * 3, false, out32.data(), kSw * 4));
        EXPECT(out32[0] == 10 && out32[1] == 20 && out32[2] == 30 && out32[3] == 255);

        // WL_SHM_FORMAT_XRGB2101010 (0x30335258)
        uint32_t p10 = (0x3FFu << 20) | (0x200u << 10) | 0x040u;
        std::vector<uint8_t> row10(4);
        std::memcpy(row10.data(), &p10, 4);
        std::vector<uint8_t> out10(4, 0);
        EXPECT(sandbox_stream::convert_wl_shm_to_bgra(
            row10.data(), row10.size(), 0x30335258u, 1, 1, 4, false, out10.data(), 4));
        EXPECT(out10[0] == 0x10 && out10[1] == 0x80 && out10[2] == 0xFF && out10[3] == 255);

        // Reject truncated buffer & unsupported format cleanly without OOB read
        EXPECT(!sandbox_stream::convert_wl_shm_to_bgra(
            bgr24.data(), bgr24.size() - 1, 0x34324742u, kSw, kSh, kSw * 3, false, out32.data(), kSw * 4));
        EXPECT(!sandbox_stream::convert_wl_shm_to_bgra(
            bgr24.data(), bgr24.size(), 0xDEADBEEFu, kSw, kSh, kSw * 4, false, out32.data(), kSw * 4));
    }

    // 4. Relay Config, unique device naming & IPC routing
    RelayConfig rc = load_relay_config();
    EXPECT(!rc.device_name.empty());
    std::string fallback_nm = default_device_name_for_id("a1b2c3d4e5f60000");
    EXPECT(!fallback_nm.empty() && fallback_nm != "spinelos");

    rc.server_addr = "127.0.0.1:7443";
    rc.allow_remote = true;
    rc.allow_host_remote = true;
    EXPECT(save_relay_config(rc));
    RelayConfig loaded_rc = load_relay_config();
    EXPECT(loaded_rc.server_addr == "127.0.0.1:7443" && loaded_rc.allow_remote && loaded_rc.allow_host_remote);
    EXPECT(relay_state_json().find("\"allow_host_remote\":true") != std::string::npos);

    EXPECT(sandbox_stream::MSG_SESSION_CONFIG == 13 && sandbox_stream::MSG_SESSION_ERROR == 14 &&
           sandbox_stream::MSG_DISPLAY_LIST == 15 && sandbox_stream::MSG_SELECT_DISPLAY == 16 &&
           sandbox_stream::MSG_KEEPALIVE == 17);

    rc.account.clear();
    rc.token.clear();
    save_relay_config(rc);
    std::string rename_err;
    EXPECT(relay_set_device_name("客厅测试机", rename_err));
    RelayConfig renamed = load_relay_config();
    EXPECT(renamed.device_name == "客厅测试机" && renamed.device_name_custom);

    AppState dummy;
    std::string ipc_rep;
    EXPECT(dispatch_ipc_command(&dummy, "{\"id\":101,\"method\":\"relay:state-get\"}", {}, &ipc_rep));
    EXPECT(ipc_rep.find("\"ok\":true") != std::string::npos);
    EXPECT(dispatch_ipc_command(&dummy, "{\"id\":102,\"method\":\"relay:set-allow-host-remote\",\"params\":{\"allow\":\"true\"}}", {}, &ipc_rep));
    EXPECT(ipc_rep.find("\"ok\":true") != std::string::npos && load_relay_config().allow_host_remote);
    EXPECT(dispatch_ipc_command(&dummy, "{\"id\":103,\"method\":\"relay:set-allow-host-remote\",\"params\":{\"allow\":\"false\"}}", {}, &ipc_rep));
    EXPECT(ipc_rep.find("\"ok\":true") != std::string::npos && !load_relay_config().allow_host_remote);
    EXPECT(dispatch_ipc_command(&dummy, "{\"id\":104,\"method\":\"relay:connect-host:dev-peer\"}", {}, &ipc_rep));
    EXPECT(ipc_rep.find("\"ok\":true") != std::string::npos);
}

void test_ai_os_stage1_atomics() {
    using namespace spinel::ai;
    reset_agent_tracker_for_tests();
    reset_os_atomics_for_tests();

    fs::path ai_tmp = fs::path(home_dir()) / "ai-test-run";
    std::error_code ec;
    fs::create_directories(ai_tmp, ec);
    setenv("SPINEL_AGENT_RUNTIME_DIR", (ai_tmp / "agents").c_str(), 1);
    setenv("SPINEL_TASK_INBOX_FILE", (ai_tmp / "tasks.json").c_str(), 1);
    setenv("SPINEL_AGENT_PERMS_FILE", (ai_tmp / "agent_perms.conf").c_str(), 1);
    setenv("SPINEL_AGENT_BUS_SOCK", (ai_tmp / "agent.sock").c_str(), 1);

    // 1. Permission gate & audit log
    std::string reason;
    EXPECT(check_agent_capability("agent.report", reason) == PermDecision::Allow);
    EXPECT(check_agent_capability("context.clipboard", reason) == PermDecision::Deny);
    EXPECT(check_agent_capability("action.snapshot", reason) == PermDecision::Allow);
    EXPECT(check_agent_capability("action.workspace_focus", reason) == PermDecision::RequireApproval);
    EXPECT(check_agent_capability("approval.resolve", reason) == PermDecision::Deny);
    EXPECT(check_agent_capability("unknown.evil", reason) == PermDecision::Deny);

    AgentPermConfig updated_perms;
    EXPECT(update_agent_perms_kv("tier1_clipboard=true\ntier3_policy=deny\n", updated_perms));
    EXPECT(updated_perms.tier1_clipboard == true);
    EXPECT(updated_perms.tier3_policy == Tier3Policy::Deny);
    EXPECT(check_agent_capability("context.clipboard", reason) == PermDecision::Allow);
    EXPECT(check_agent_capability("action.workspace_focus", reason) == PermDecision::Deny);
    EXPECT(update_agent_perms_kv("tier3_policy=ask\n", updated_perms));

    // 2. Agent command line matching & drop-in lifecycle + window binding
    std::string matched;
    EXPECT(match_known_agent_cmdline("/usr/bin/codex --repo /tmp/demo", matched) && matched == "Codex");
    EXPECT(match_known_agent_cmdline("npx @openai/codex", matched) && matched == "Codex");
    EXPECT(match_known_agent_cmdline("node /opt/antigravity/cli.js", matched) && matched == "Antigravity");
    EXPECT(match_known_agent_cmdline("python3 /opt/DeepSeekHarness/run.py", matched) && matched == "DeepSeekHarness");
    EXPECT(!match_known_agent_cmdline("spinel-agent-ctl report --agent codex", matched));
    EXPECT(!match_known_agent_cmdline("grep codex /tmp/foo", matched));
    // ChatGPT / Codex Desktop idle helper daemons must not register as false Codex CLI runs.
    EXPECT(!match_known_agent_cmdline("/usr/lib/chatgpt/resources/codex -c features.code_mode_host=true app-server --analytics-default-enabled", matched));
    EXPECT(!match_known_agent_cmdline("/usr/lib/chatgpt/resources/codex -c forced_login_method=chatgpt exec-server --concurrent-requests 32", matched));
    EXPECT(!match_known_agent_cmdline("/usr/lib/chatgpt/resources/codex-code-mode-host --listen grpc+stdio://", matched));
    EXPECT(!match_known_agent_cmdline("/home/tester/.config/Codex/artifact-sessions/runtime/bin/node /home/tester/.config/Codex/artifact-sessions/runtime/node_modules/@oai/artifact-tool/dist/artifact-session/host-daemon.mjs", matched));
    EXPECT(!match_known_agent_cmdline("codex -c model=gpt-5 app-server", matched));
    EXPECT(!match_known_agent_cmdline("/home/gamer/Downloads/Antigravity-x64/antigravity --type=renderer --app-path=/opt/app.asar", matched));
    EXPECT(!match_known_agent_cmdline("/home/gamer/Downloads/Antigravity-x64/antigravity --type=zygote", matched));
    EXPECT(!match_known_agent_cmdline("/home/gamer/Downloads/Antigravity-x64/antigravity --import=file:///home/gamer/.gemini/antigravity/lib/node_modules/sidecar_sdk/register_loader.js main.mjs", matched));

    // 3. Task Inbox state machine + bound session auto-transition
    AgentTaskItem created_task;
    EXPECT(create_task("修复登录超时重试", "/tmp/SpinelOS", "DeepSeekHarness", "high", "加上指数退避", created_task));
    EXPECT(created_task.status == TaskStatus::Backlog);

    AgentTaskItem claimed;
    EXPECT(claim_task(created_task.id, "ds-sess-1", "DeepSeekHarness", claimed));
    EXPECT(claimed.status == TaskStatus::InProgress);
    EXPECT(claimed.assigned_session_id == "ds-sess-1");

    // 4. Bus dispatch: report Running -> Done automatically promotes bound Task to Review
    std::string r1 = dispatch_agent_bus_json(
        R"({"id":1,"client":"deepseek","method":"agent.report","params":{"id":"ds-sess-1","agent":"DeepSeekHarness","repo":"/tmp/SpinelOS","status":"running","task_id":")" +
        created_task.id + R"("}})");
    EXPECT(r1.find("\"ok\":true") != std::string::npos);

    std::string r2 = dispatch_agent_bus_json(
        R"({"id":2,"client":"deepseek","method":"agent.report","params":{"id":"ds-sess-1","agent":"DeepSeekHarness","status":"done","summary":"单测全部通过","task_id":")" +
        created_task.id + R"("}})");
    EXPECT(r2.find("\"ok\":true") != std::string::npos);

    auto review_list = list_tasks("review");
    EXPECT(review_list.size() == 1 && review_list[0].id == created_task.id);
    EXPECT(review_list[0].result_summary == "单测全部通过");

    AgentTaskItem accepted;
    EXPECT(accept_task(created_task.id, accepted));
    EXPECT(accepted.status == TaskStatus::Done);
    AgentTaskItem reopened;
    EXPECT(reopen_task(created_task.id, reopened));
    EXPECT(reopened.status == TaskStatus::Backlog && reopened.assigned_session_id.empty());
    EXPECT(delete_task(created_task.id));

    // Stale finished session eviction + window binding
    auto list_now = reconcile_agent_sessions(
        static_cast<long long>(std::time(nullptr)), 300, false,
        {{88, "spinel-terminal", "SpinelOS - DeepSeekHarness", true}});
    EXPECT(list_now.size() == 1 && list_now[0].win_id == 88);
    auto list_expired = reconcile_agent_sessions(static_cast<long long>(std::time(nullptr)) + 600, 300, false, {});
    EXPECT(list_expired.empty());

    // Live Antigravity ConversationService discovery + Running->Done transition
    {
        fs::path hub_dir = fs::path(home_dir()) / "agy-daemon-test";
        std::error_code ec;
        fs::create_directories(hub_dir, ec);
        int srv_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        EXPECT(srv_fd >= 0);
        if (srv_fd >= 0) {
            int opt = 1;
            ::setsockopt(srv_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
            sockaddr_in sa{};
            sa.sin_family = AF_INET;
            sa.sin_port = 0;
            sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            EXPECT(::bind(srv_fd, reinterpret_cast<const sockaddr *>(&sa), sizeof(sa)) == 0);
            socklen_t slen = sizeof(sa);
            EXPECT(::getsockname(srv_fd, reinterpret_cast<sockaddr *>(&sa), &slen) == 0);
            int port = ntohs(sa.sin_port);
            EXPECT(::listen(srv_fd, 8) == 0);

            std::atomic<bool> mock_running{true};
            std::thread srv_thr([&]() {
                for (int req_i = 0; req_i < 2; ++req_i) {
                    int cfd = ::accept(srv_fd, nullptr, nullptr);
                    if (cfd < 0) break;
                    char rbuf[2048];
                    ::recv(cfd, rbuf, sizeof(rbuf), 0);
                    std::string payload = mock_running.load()
                        ? R"({"conversations":[{"id":"conv-run-1","annotations":{"title":"Debug Island"},"state":{"runState":"RUN_STATE_RUNNING","summary":"Inspecting hub"}},{"id":"conv-idle-2","annotations":{"title":"Old Chat"},"state":{"runState":"RUN_STATE_IDLE","summary":"Done"}}]})"
                        : R"({"conversations":[{"id":"conv-run-1","annotations":{"title":"Debug Island"},"state":{"runState":"RUN_STATE_IDLE","summary":"Inspecting hub"}}]})";
                    std::ostringstream resp;
                    resp << "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: "
                         << payload.size() << "\r\nConnection: close\r\n\r\n" << payload;
                    std::string wire = resp.str();
                    ::send(cfd, wire.data(), wire.size(), 0);
                    ::close(cfd);
                }
            });

            std::string hub_json = "{\"pid\":" + std::to_string(static_cast<long long>(::getpid())) +
                                   ",\"httpPort\":" + std::to_string(port) +
                                   ",\"csrfToken\":\"tok-123\"}\n";
            EXPECT(write_text_file((hub_dir / "hub_mock.json").string(), hub_json));
            setenv("SPINEL_ANTIGRAVITY_DAEMON_DIR", hub_dir.c_str(), 1);
            reset_agent_tracker_for_tests();

            long long t0 = static_cast<long long>(std::time(nullptr));
            auto active_list = reconcile_agent_sessions(t0, 300, true, {{501, "antigravity", "SpinelOS - Antigravity", true}});
            bool found_running = false;
            bool found_idle = false;
            for (const auto &s : active_list) {
                if (s.id == "agy-conv-run-1" && s.status == AgentSessionStatus::Running && s.title == "Debug Island" && s.win_id == 501) {
                    found_running = true;
                }
                if (s.id == "agy-conv-idle-2") found_idle = true;
            }
            EXPECT(found_running && !found_idle);

            mock_running.store(false);
            auto after_list = reconcile_agent_sessions(t0 + 2, 300, true, {{501, "antigravity", "SpinelOS - Antigravity", true}});
            bool transitioned_done = false;
            for (const auto &s : after_list) {
                if (s.id == "agy-conv-run-1" && s.status == AgentSessionStatus::Done) {
                    transitioned_done = true;
                }
            }
            EXPECT(transitioned_done);

            ::close(srv_fd);
            if (srv_thr.joinable()) srv_thr.join();
            unsetenv("SPINEL_ANTIGRAVITY_DAEMON_DIR");
            reset_agent_tracker_for_tests();
        }
    }

    // Live Codex Desktop / CLI rollout discovery, Running -> WaitingUser -> Done transition & ChatGPT window binding
    {
        fs::path codex_dir = fs::path(home_dir()) / "codex-sessions-test/2026/11/28";
        std::error_code ec;
        fs::create_directories(codex_dir, ec);
        fs::path rollout = codex_dir / "rollout-2026-11-28T14-00-00-thread-codex-1.jsonl";
        std::string lines =
            R"({"timestamp":"2026-11-28T06:00:00.000Z","type":"session_meta","payload":{"id":"thread-codex-1","cwd":"/tmp/SpinelOS","originator":"Codex Desktop"}})" "\n"
            R"({"timestamp":"2026-11-28T06:00:00.100Z","type":"event_msg","payload":{"type":"task_started","turn_id":"turn-1"}})" "\n"
            R"({"timestamp":"2026-11-28T06:00:00.200Z","type":"response_item","payload":{"type":"message","role":"user","content":[{"type":"input_text","text":"# AGENTS.md instructions\nignored"}]}})" "\n"
            R"({"timestamp":"2026-11-28T06:00:00.300Z","type":"response_item","payload":{"type":"message","role":"user","content":[{"type":"input_text","text":"排查 AI 灵动岛 Codex 识别"}]}})" "\n";
        EXPECT(write_text_file(rollout.string(), lines));

        setenv("SPINEL_CODEX_SESSIONS_DIR", (fs::path(home_dir()) / "codex-sessions-test").c_str(), 1);
        reset_agent_tracker_for_tests();

        long long t0 = static_cast<long long>(std::time(nullptr));
        std::vector<WindowBindingRef> wins = {
            {5, "antigravity", "Debugging - SpinelOS", false},
            {11, "Chatgpt", "ChatGPT", true},
            {13, "chromium", "ChatGPT Web - Chromium", false},
        };
        auto r_run = reconcile_agent_sessions(t0, 300, true, wins);
        bool codex_running = false;
        for (const auto &s : r_run) {
            if (s.id == "codex-thread-codex-1") {
                codex_running = (s.agent == "Codex" &&
                                 s.status == AgentSessionStatus::Running &&
                                 s.title == "排查 AI 灵动岛 Codex 识别" &&
                                 s.win_id == 11);
            }
        }
        EXPECT(codex_running);

        lines += R"({"timestamp":"2026-11-28T06:00:02.000Z","type":"event_msg","payload":{"type":"exec_approval_request","turn_id":"turn-1"}})" "\n";
        EXPECT(write_text_file(rollout.string(), lines));
        auto r_wait = reconcile_agent_sessions(t0 + 1, 300, true, wins);
        bool codex_waiting = false;
        for (const auto &s : r_wait) {
            if (s.id == "codex-thread-codex-1" && s.status == AgentSessionStatus::WaitingUser) {
                codex_waiting = true;
            }
        }
        EXPECT(codex_waiting);

        lines += R"({"timestamp":"2026-11-28T06:00:05.000Z","type":"event_msg","payload":{"type":"task_complete","last_agent_message":"已修复识别逻辑并补充测试"}})" "\n";
        EXPECT(write_text_file(rollout.string(), lines));
        auto r_done = reconcile_agent_sessions(t0 + 2, 300, true, wins);
        bool codex_done = false;
        for (const auto &s : r_done) {
            if (s.id == "codex-thread-codex-1") {
                codex_done = (s.status == AgentSessionStatus::Done &&
                              s.summary == "已修复识别逻辑并补充测试");
            }
        }
        EXPECT(codex_done);

        unsetenv("SPINEL_CODEX_SESSIONS_DIR");
        reset_agent_tracker_for_tests();
    }

    // 5. Mocked desktop context + AF_UNIX agent_bus socket + interactive approval gate
    DesktopContextHooks mock_ctx;
    mock_ctx.list_windows = []() -> std::vector<WindowBindingRef> {
        return {{77, "org.spinelos.terminal", "Spinel 终端", true}};
    };
    mock_ctx.list_workspaces = []() -> std::vector<WorkspaceBindingRef> {
        return {{0, "工作区 1", true, false}, {1, "工作区 2", false, false}};
    };
    static int focused_ws = 0;
    static uint64_t focused_wid = 0;
    mock_ctx.activate_workspace = [](int ws1) { focused_ws = ws1; return true; };
    mock_ctx.activate_window = [](uint64_t wid) { focused_wid = wid; return true; };
    set_desktop_context_hooks(std::move(mock_ctx));

    std::string bound_sock;
    EXPECT(start_agent_bus_server(&bound_sock));
    EXPECT(is_agent_bus_running());

    std::string ping_resp;
    EXPECT(call_agent_bus_socket(bound_sock, R"({"id":"p1","method":"ping","params":{}})", ping_resp, 5000));
    EXPECT(ping_resp.find("\"pong\":true") != std::string::npos);

    std::string ctx_resp;
    EXPECT(call_agent_bus_socket(bound_sock, R"({"id":"c1","method":"context.desktop","params":{}})", ctx_resp, 10000));
    EXPECT(ctx_resp.find("\"active_workspace\":1") != std::string::npos);
    EXPECT(ctx_resp.find("Spinel 终端") != std::string::npos);

    // Trigger concurrent Tier 3 interactive approval over socket and resolve from a second connection
    std::string focus_resp;
    std::thread requester([&]() {
        call_agent_bus_socket(
            bound_sock,
            R"({"id":"f1","client":"codex","interactive":true,"method":"action.workspace_focus","params":{"workspace":2,"win_id":77,"summary":"切换验证","timeout_ms":15000}})",
            focus_resp, 16000);
    });
    std::string pending_id;
    for (int i = 0; i < 250; ++i) {
        auto pend = list_pending_approvals();
        if (!pend.empty()) {
            pending_id = pend[0].id;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    EXPECT(!pending_id.empty());
    // Unprivileged agent or spoofed client=ui without admin_token must be denied
    std::string self_approve_resp;
    EXPECT(call_agent_bus_socket(
        bound_sock,
        "{\"id\":\"r0\",\"client\":\"codex\",\"method\":\"approval.resolve\",\"params\":{\"id\":\"" +
            pending_id + "\",\"decision\":\"allow\"}}",
        self_approve_resp, 5000));
    EXPECT(self_approve_resp.find("\"ok\":false") != std::string::npos);
    EXPECT(self_approve_resp.find("\"decision\":\"deny\"") != std::string::npos);

    std::string spoof_ui_resp;
    EXPECT(call_agent_bus_socket(
        bound_sock,
        "{\"id\":\"r0b\",\"client\":\"ui\",\"method\":\"approval.resolve\",\"params\":{\"id\":\"" +
            pending_id + "\",\"decision\":\"allow\",\"admin_token\":\"wrong-token\"}}",
        spoof_ui_resp, 5000));
    EXPECT(spoof_ui_resp.find("\"ok\":false") != std::string::npos);
    EXPECT(!list_pending_approvals().empty());

    std::string admin_tok = read_agent_bus_admin_token();
    EXPECT(!admin_tok.empty());
    std::string resolve_resp;
    EXPECT(call_agent_bus_socket(
        bound_sock,
        "{\"id\":\"r1\",\"client\":\"ui\",\"method\":\"approval.resolve\",\"params\":{\"id\":\"" +
            pending_id + "\",\"decision\":\"allow\",\"admin_token\":\"" + admin_tok + "\"}}",
        resolve_resp, 5000));
    EXPECT(resolve_resp.find("\"resolved\":true") != std::string::npos);
    requester.join();
    EXPECT(focus_resp.find("\"focused\":true") != std::string::npos);
    EXPECT(focused_ws == 2 && focused_wid == 77);

    // Async approvals must be removed on resolve and capped against unbounded growth
    ApprovalRequestInfo async_apr = create_pending_approval("codex", "action.service_control", "async test", "{}");
    EXPECT(!async_apr.id.empty());
    EXPECT(list_pending_approvals().size() == 1);
    EXPECT(resolve_pending_approval(async_apr.id, "deny"));
    EXPECT(list_pending_approvals().empty());
    EXPECT(!resolve_pending_approval(async_apr.id, "allow"));
    for (int k = 0; k < 140; ++k) {
        create_pending_approval("codex", "action.service_control", "flood", "{}");
    }
    EXPECT(list_pending_approvals().size() <= 128);
    cancel_all_pending_approvals();

    auto audits = tail_agent_audit(20);
    EXPECT(!audits.empty());
    // Audit denoising: internal polling & ping must NOT be written, while external actions & approvals MUST be kept.
    bool saw_ping = false;
    bool saw_settings_poll = false;
    bool saw_external_ctx = false;
    bool saw_approval = false;
    append_agent_audit("settings", "todo.list", PermDecision::Allow, "0");
    append_agent_audit("settings", "perms.get", PermDecision::Allow, "");
    append_agent_audit("settings", "agent.list", PermDecision::Allow, "1");
    audits = tail_agent_audit(30);
    for (const auto &a : audits) {
        if (a.capability == "ping") saw_ping = true;
        if (a.client_id == "settings" && (a.capability == "todo.list" || a.capability == "perms.get" || a.capability == "agent.list")) {
            saw_settings_poll = true;
        }
        if (a.capability == "context.desktop") saw_external_ctx = true;
        if (a.capability == "approval.resolve") saw_approval = true;
    }
    EXPECT(!saw_ping && !saw_settings_poll && saw_external_ctx && saw_approval);

    // MCP auto-install safely merges existing JSON & TOML configs without clobbering sibling entries
    {
        fs::path agy_cfg = fs::path(home_dir()) / ".gemini/config/mcp_config.json";
        EXPECT(write_text_file(agy_cfg.string(),
            "{\n  \"theme\": \"dark\",\n  \"mcpServers\": {\n    \"other-srv\": {\"command\": \"/bin/true\"}\n  }\n}\n"));
        std::string out_p, err;
        EXPECT(install_mcp_client_config("antigravity", out_p, err));
        EXPECT(out_p == agy_cfg.string() && is_mcp_client_installed("antigravity"));
        std::ifstream ifs(agy_cfg);
        std::string merged((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        EXPECT(merged.find("\"theme\": \"dark\"") != std::string::npos);
        EXPECT(merged.find("\"other-srv\"") != std::string::npos);
        EXPECT(merged.find("\"spinel-os\"") != std::string::npos);
        EXPECT(merged.find("\"SPINEL_AGENT_CLIENT\":\"Antigravity\"") != std::string::npos);

        fs::path codex_cfg = fs::path(home_dir()) / ".codex/config.toml";
        EXPECT(write_text_file(codex_cfg.string(), "model = \"gpt-5\"\n\n[mcp_servers.other]\ncommand = \"echo\"\n"));
        EXPECT(install_mcp_client_config("codex", out_p, err));
        EXPECT(out_p == codex_cfg.string() && is_mcp_client_installed("codex"));
        std::ifstream tfs(codex_cfg);
        std::string toml_merged((std::istreambuf_iterator<char>(tfs)), std::istreambuf_iterator<char>());
        EXPECT(toml_merged.find("model = \"gpt-5\"") != std::string::npos);
        EXPECT(toml_merged.find("[mcp_servers.other]") != std::string::npos);
        EXPECT(toml_merged.find("[mcp_servers.spinel_os]") != std::string::npos);
    }

    stop_agent_bus_server();
    EXPECT(!is_agent_bus_running());

    unsetenv("SPINEL_AGENT_RUNTIME_DIR");
    unsetenv("SPINEL_TASK_INBOX_FILE");
    unsetenv("SPINEL_AGENT_PERMS_FILE");
    unsetenv("SPINEL_AGENT_BUS_SOCK");
    reset_agent_tracker_for_tests();
    reset_os_atomics_for_tests();
}

void test_ai_os_stage2_mcp() {
    using namespace spinel::ai;
    reset_agent_tracker_for_tests();
    reset_os_atomics_for_tests();

    fs::path base = fs::path(home_dir()) / ".spinel_ai_stage2_test";
    std::error_code ec;
    fs::remove_all(base, ec);
    fs::create_directories(base, ec);

    setenv("SPINEL_AGENT_RUNTIME_DIR", (base / "rt/agents").c_str(), 1);
    setenv("SPINEL_TASK_INBOX_FILE", (base / "tasks.json").c_str(), 1);
    setenv("SPINEL_AGENT_PERMS_FILE", (base / "agent_perms.conf").c_str(), 1);
    setenv("SPINEL_AGENT_BUS_SOCK", (base / "rt/agent.sock").c_str(), 1);

    AgentPermConfig perms;
    EXPECT(update_agent_perms_kv("tier1_clipboard=false\ntier3_policy=deny\n", perms));

    // Mock desktop compositor context + start live AF_UNIX bus
    DesktopContextHooks mock_ctx;
    mock_ctx.list_windows = []() -> std::vector<WindowBindingRef> {
        return {{99, "codex", "Codex CLI - SpinelOS", true}};
    };
    mock_ctx.list_workspaces = []() -> std::vector<WorkspaceBindingRef> {
        return {{0, "工作区 1", true, false}};
    };
    set_desktop_context_hooks(std::move(mock_ctx));

    std::string bound_sock;
    EXPECT(start_agent_bus_server(&bound_sock));

    // 1. Initialize + notification + ping + tools/list
    std::string init_r = dispatch_mcp_jsonrpc(
        R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2024-11-05"}})");
    EXPECT(init_r.find("\"spinel-os-mcp\"") != std::string::npos);
    EXPECT(init_r.find("\"protocolVersion\":\"2024-11-05\"") != std::string::npos);

    std::string notif_r = dispatch_mcp_jsonrpc(
        R"({"jsonrpc":"2.0","method":"notifications/initialized","params":{}})");
    EXPECT(notif_r.empty());

    std::string ping_r = dispatch_mcp_jsonrpc(R"({"jsonrpc":"2.0","id":"p","method":"ping"})");
    EXPECT(ping_r.find("\"result\":{}") != std::string::npos);

    std::string list_r = dispatch_mcp_jsonrpc(R"({"jsonrpc":"2.0","id":2,"method":"tools/list","params":{}})");
    for (const char *tool : {
             "agent_report", "agent_list", "todo_list", "todo_create", "todo_claim", "todo_complete",
             "desktop_get_context", "clipboard_recent", "screenshot_capture", "doctor_diagnose",
             "logs_tail", "snapshot_checkpoint", "sandbox_launch", "sandbox_status",
             "workspace_focus", "service_control", "proxy_status", "request_user_approval",
             "ui_present_surface"}) {
        EXPECT(list_r.find(std::string("\"") + tool + "\"") != std::string::npos);
    }

    // 2. End-to-end live MCP -> AF_UNIX bus -> Task Inbox + Agent Tracker flow
    std::string create_r = dispatch_mcp_jsonrpc(
        R"({"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"todo_create","arguments":{"title":"通过 MCP 联调 Stage 2","repo":"/tmp/SpinelOS","preferred_agent":"Codex"}}})");
    EXPECT(create_r.find("\"isError\":false") != std::string::npos);
    EXPECT(create_r.find("通过 MCP 联调 Stage 2") != std::string::npos);

    auto backlog = list_tasks("backlog");
    EXPECT(backlog.size() == 1);
    std::string tid = backlog[0].id;

    std::string claim_r = dispatch_mcp_jsonrpc(
        "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\",\"params\":{\"name\":\"todo_claim\",\"arguments\":{\"id\":\"" +
        tid + "\",\"session_id\":\"codex-mcp-1\",\"agent\":\"Codex\"}}}");
    EXPECT(claim_r.find("\"isError\":false") != std::string::npos);

    std::string rep_r = dispatch_mcp_jsonrpc(
        "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\",\"params\":{\"name\":\"agent_report\",\"arguments\":{\"id\":\"codex-mcp-1\",\"agent\":\"Codex\",\"status\":\"done\",\"summary\":\"MCP 链路验收成功\",\"task_id\":\"" +
        tid + "\"}}}");
    EXPECT(rep_r.find("\"isError\":false") != std::string::npos);

    std::string todo_rev = dispatch_mcp_jsonrpc(
        R"({"jsonrpc":"2.0","id":6,"method":"tools/call","params":{"name":"todo_list","arguments":{"status":"review"}}})");
    EXPECT(todo_rev.find("\"isError\":false") != std::string::npos);
    EXPECT(todo_rev.find("MCP 链路验收成功") != std::string::npos);

    // 3. Context / Sandbox / Proxy / Permission gate enforcement via MCP
    std::string ctx_r = dispatch_mcp_jsonrpc(
        R"({"jsonrpc":"2.0","id":7,"method":"tools/call","params":{"name":"desktop_get_context","arguments":{}}})");
    EXPECT(ctx_r.find("\"isError\":false") != std::string::npos);
    EXPECT(ctx_r.find("Codex CLI - SpinelOS") != std::string::npos);

    std::string sb_r = dispatch_mcp_jsonrpc(
        R"({"jsonrpc":"2.0","id":8,"method":"tools/call","params":{"name":"sandbox_status","arguments":{}}})");
    EXPECT(sb_r.find("\"isError\":false") != std::string::npos);

    std::string clip_denied = dispatch_mcp_jsonrpc(
        R"({"jsonrpc":"2.0","id":9,"method":"tools/call","params":{"name":"clipboard_recent","arguments":{"limit":3}}})");
    EXPECT(clip_denied.find("\"isError\":true") != std::string::npos);

    std::string svc_denied = dispatch_mcp_jsonrpc(
        R"({"jsonrpc":"2.0","id":10,"method":"tools/call","params":{"name":"service_control","arguments":{"service":"ollama","action":"stop"}}})");
    EXPECT(svc_denied.find("\"isError\":true") != std::string::npos);

    // 4. Multimodal screenshot PNG base64 image return via mocked capture response
    fs::path fake_png = base / "cap-test.png";
    const unsigned char tiny_png[] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n', 0, 0, 0, 1};
    {
        std::ofstream pfs(fake_png, std::ios::binary);
        pfs.write(reinterpret_cast<const char *>(tiny_png), sizeof(tiny_png));
    }
    std::string shot_r = dispatch_mcp_jsonrpc(
        R"({"jsonrpc":"2.0","id":11,"method":"tools/call","params":{"name":"screenshot_capture","arguments":{"mode":"full"}}})",
        [&](const std::string &, std::string &resp_out, int) {
            resp_out = "{\"id\":\"mcp\",\"ok\":true,\"decision\":\"allow\",\"result\":{\"path\":\"" +
                       json_escape(fake_png.string()) + "\"}}";
            return true;
        });
    EXPECT(shot_r.find("\"type\":\"image\"") != std::string::npos);
    EXPECT(shot_r.find("\"mimeType\":\"image/png\"") != std::string::npos);
    EXPECT(shot_r.find("iVBORw0K") != std::string::npos);

    // 5. Stdio loop framing: both NDJSON and Content-Length framing
    std::string frame_msg = R"({"jsonrpc":"2.0","id":99,"method":"ping"})";
    std::ostringstream in_stream;
    in_stream << frame_msg << "\n";
    in_stream << "Content-Length: " << frame_msg.size() << "\r\n\r\n" << frame_msg;
    std::istringstream iss(in_stream.str());
    std::ostringstream oss;
    EXPECT(run_mcp_stdio_loop(iss, oss) == 0);
    std::string stdio_out = oss.str();
    EXPECT(stdio_out.find("\"id\":99,\"result\":{}}\nContent-Length: ") != std::string::npos);
    EXPECT(stdio_out.rfind("\"id\":99,\"result\":{}}") > stdio_out.find("Content-Length: "));

    stop_agent_bus_server();
    unsetenv("SPINEL_AGENT_RUNTIME_DIR");
    unsetenv("SPINEL_TASK_INBOX_FILE");
    unsetenv("SPINEL_AGENT_PERMS_FILE");
    unsetenv("SPINEL_AGENT_BUS_SOCK");
    reset_agent_tracker_for_tests();
    reset_os_atomics_for_tests();
}

void test_ai_os_stage3_integration() {
    using namespace spinel::ai;
    reset_agent_tracker_for_tests();
    reset_os_atomics_for_tests();

    fs::path base = fs::path(home_dir()) / ".spinel_ai_stage3_test";
    std::error_code ec;
    fs::remove_all(base, ec);
    fs::create_directories(base, ec);

    setenv("SPINEL_AGENT_RUNTIME_DIR", (base / "rt/agents").c_str(), 1);
    setenv("SPINEL_TASK_INBOX_FILE", (base / "tasks.json").c_str(), 1);
    setenv("SPINEL_AGENT_PERMS_FILE", (base / "agent_perms.conf").c_str(), 1);
    setenv("SPINEL_AGENT_BUS_SOCK", (base / "rt/agent.sock").c_str(), 1);

    // 1. Dynamic Island pill summary formatting across states
    std::string cls;
    EXPECT(format_agent_island_pill_summary({}, {}, "", cls) == "AI" && cls == "idle");
    AgentSessionInfo s1;
    s1.id = "s1";
    s1.agent = "Codex";
    s1.status = AgentSessionStatus::Running;
    EXPECT(format_agent_island_pill_summary({s1}, {}, "", cls) == "Codex · 运行中" && cls == "running");

    AgentSessionInfo s2 = s1;
    s2.id = "s2";
    s2.agent = "DeepSeekHarness";
    EXPECT(format_agent_island_pill_summary({s1, s2}, {}, "", cls) == "2 运行中" && cls == "running");

    ApprovalRequestInfo ap1;
    ap1.id = "apr_1";
    EXPECT(format_agent_island_pill_summary({s1}, {ap1}, "", cls).find("1 待确认") != std::string::npos && cls == "alert");
    EXPECT(format_agent_island_pill_summary({s1}, {ap1}, "✓ Codex · 完成", cls) == "✓ Codex · 完成" && cls == "toast");

    AgentSessionInfo s_done = s1;
    s_done.id = "s_done";
    s_done.status = AgentSessionStatus::Done;
    EXPECT(!should_show_agent_island_pill({}, {}, "", false));
    EXPECT(!should_show_agent_island_pill({s_done}, {}, "", false));
    EXPECT(should_show_agent_island_pill({s_done}, {}, "", true));
    EXPECT(should_show_agent_island_pill({s1}, {}, "", false));
    EXPECT(should_show_agent_island_pill({}, {ap1}, "", false));
    EXPECT(should_show_agent_island_pill({}, {}, "✓ Codex · 完成", false));

    // 1b. Sandbox PiP adaptive takeover sizing (auto fit + clamped explicit resolutions)
    int pw = 0, ph = 0;
    compute_pip_takeover_size(0, 0, 1920, 1080, 1920, 1080, pw, ph);
    EXPECT(pw > 1024 && pw <= 1832 && ph > 576 && ph <= 944);
    compute_pip_takeover_size(2560, 1440, 2560, 1440, 3840, 2160, pw, ph);
    EXPECT(pw == 2560 && ph == 1440);
    compute_pip_takeover_size(3840, 2160, 3840, 2160, 1920, 1080, pw, ph);
    EXPECT(pw <= 1832 && ph <= 944 && pw > 1500);

    // 2. GameMode <-> vLLM VRAM yield arbitration & persistence
    std::string vram_act;
    EXPECT(evaluate_vram_yield_for_gamemode(true, true, true, vram_act) && vram_act == "stop_vllm");
    EXPECT(!evaluate_vram_yield_for_gamemode(true, false, true, vram_act) && vram_act == "none");
    EXPECT(!evaluate_vram_yield_for_gamemode(false, true, true, vram_act) && vram_act == "none");

    // 3. Work context bundle & consolidated live snapshot JSON
    AgentTaskItem task;
    EXPECT(create_task("Stage 3 联调", "/tmp/SpinelOS", "Antigravity", "high", "检查热路径", task));
    std::string bundle = build_work_context_bundle(task.id);
    EXPECT(bundle.find("Stage 3 联调") != std::string::npos);
    EXPECT(bundle.find("\"windows\":") != std::string::npos);

    std::string snap = build_ai_os_live_snapshot_json();
    EXPECT(snap.find("\"vram_yield_on_gamemode\":true") != std::string::npos);
    EXPECT(snap.find("Stage 3 联调") != std::string::npos);

    // 4. WebUI IPC router routes for AI Settings (ai:perms-set, ai:state-get, ai:copy-snippet:)
    AppState dummy_state;
    IpcHostActions acts;
    std::string reply;
    EXPECT(dispatch_ipc_command(
        &dummy_state,
        R"({"id":701,"method":"ai:perms-set","params":{"tier1_clipboard":"true","vram_yield_on_gamemode":"false"}})",
        acts, &reply));
    EXPECT(reply.find("\"ok\":true") != std::string::npos);
    AgentPermConfig loaded = load_agent_perms();
    EXPECT(loaded.tier1_clipboard == true);
    EXPECT(loaded.vram_yield_on_gamemode == false);

    reply.clear();
    EXPECT(dispatch_ipc_command(&dummy_state, R"({"id":702,"method":"ai:state-get","params":{}})", acts, &reply));
    EXPECT(reply.find("\"ok\":true") != std::string::npos);

    reply.clear();
    EXPECT(dispatch_ipc_command(&dummy_state, R"({"id":703,"method":"guide:open","params":{}})", acts, &reply));
    EXPECT(reply.find("\"ok\":true") != std::string::npos);
    reply.clear();
    EXPECT(dispatch_ipc_command(&dummy_state, R"({"id":704,"method":"guide:dismiss","params":{}})", acts, &reply));
    EXPECT(reply.find("\"ok\":true") != std::string::npos);

    // 5. Spinel Doctor includes AI OS Bus & MCP Gateway health item & Proxy env propagation
    auto doc_checks = run_system_health_checks();
    bool has_ai_doc = std::any_of(doc_checks.begin(), doc_checks.end(), [](const DoctorCheckItem &c) {
        return c.id == "ai_os_mcp" && !c.name.empty();
    });
    EXPECT(has_ai_doc);
    fs::create_directories(fs::path(home_dir()) / ".config/spinelos", ec);
    write_text_file(fs::path(home_dir()) / ".config/spinelos/proxy.conf",
                    "enabled=true\nhttp_proxy=http://127.0.0.1:10801\nno_proxy=localhost,127.0.0.1\n");
    auto proxy_envs = collect_active_proxy_envs();
    bool has_https_p = std::any_of(proxy_envs.begin(), proxy_envs.end(), [](const auto &kv) {
        return kv.first == "HTTPS_PROXY" && kv.second == "http://127.0.0.1:10801";
    });
    EXPECT(has_https_p);
    write_text_file(fs::path(home_dir()) / ".config/spinelos/proxy.conf", "enabled=false\n");

    unsetenv("SPINEL_AGENT_RUNTIME_DIR");
    unsetenv("SPINEL_TASK_INBOX_FILE");
    unsetenv("SPINEL_AGENT_PERMS_FILE");
    unsetenv("SPINEL_AGENT_BUS_SOCK");
    reset_agent_tracker_for_tests();
    reset_os_atomics_for_tests();
}

void test_ai_os_ephemeral_surface_and_intent_engine() {
    using namespace spinel::ai;
    reset_agent_tracker_for_tests();
    reset_os_atomics_for_tests();

    fs::path base = fs::path(home_dir()) / ".spinel_ai_surface_test";
    std::error_code ec;
    fs::remove_all(base, ec);
    fs::create_directories(base, ec);

    setenv("SPINEL_SURFACE_DIR", (base / "surfaces").c_str(), 1);
    setenv("SPINEL_AI_CONF_PATH", (base / "ai_engine.conf").c_str(), 1);
    setenv("SPINEL_AI_SECRET_PATH", (base / "ai_secret.conf").c_str(), 1);
    setenv("SPINEL_UNDO_DIR", (base / "undo").c_str(), 1);
    setenv("SPINEL_AGENT_RUNTIME_DIR", (base / "rt/agents").c_str(), 1);
    setenv("SPINEL_TASK_INBOX_FILE", (base / "tasks.json").c_str(), 1);
    setenv("SPINEL_AGENT_PERMS_FILE", (base / "agent_perms.conf").c_str(), 1);
    setenv("SPINEL_AGENT_BUS_SOCK", (base / "rt/agent.sock").c_str(), 1);

    // 1. Declarative Surface schema validation, block whitelist & safe cmd filter
    SurfaceSpec spec;
    std::string verr;
    EXPECT(!parse_and_validate_surface_json(R"({"blocks":[]})", spec, verr));

    std::string mixed_surface = R"SURF({
      "title":"诊断与批处理卡片",
      "tone":"warn",
      "blocks":[
        {"type":"summary","text":"检测到高内存占用"},
        {"type":"script_eval","code":"evil()"},
        {"type":"kv_metrics","items":[{"label":"Mem","value":"92%"}]}
      ],
      "actions":[
        {"id":"tune","label":"前往设置","tone":"primary","cmd":"settings:open:perf"},
        {"id":"bad","label":"危险命令","tone":"danger","cmd":"sh -c rm"}
      ]
    })SURF";
    EXPECT(parse_and_validate_surface_json(mixed_surface, spec, verr));
    EXPECT(spec.blocks_json.find("script_eval") == std::string::npos);
    EXPECT(spec.blocks_json.find("kv_metrics") != std::string::npos);
    EXPECT(spec.actions.size() == 2);
    EXPECT(spec.actions[0].cmd == "settings:open:perf");
    EXPECT(spec.actions[1].cmd.empty());

    std::string saved_path;
    EXPECT(write_surface_file(spec, saved_path));
    struct stat st_sf {};
    EXPECT(::stat(saved_path.c_str(), &st_sf) == 0 && (st_sf.st_mode & 0777) == 0600);
    std::string read_back;
    EXPECT(read_surface_file(spec.id, read_back) && read_back.find("诊断与批处理卡片") != std::string::npos);
    remove_surface_file(spec.id);
    EXPECT(!read_surface_file(spec.id, read_back));

    // 2. Live AF_UNIX agent_bus + mcp_server ui_present_surface + surface.resolve admin_token guard
    std::string bound_sock;
    EXPECT(start_agent_bus_server(&bound_sock));

    std::atomic<bool> hook_fired{false};
    std::string hook_sid;
    std::mutex hook_mu;
    set_surface_present_hook([&](const std::string &surface_id,
                                   const std::string &,
                                   const std::string &) {
        std::lock_guard<std::mutex> lk(hook_mu);
        hook_sid = surface_id;
        hook_fired.store(true);
    });

    // Forge surface.resolve without admin_token must be denied
    std::string forged_resp;
    EXPECT(call_agent_bus_socket(
        bound_sock,
        R"({"id":"f1","client":"evil-mcp","method":"surface.resolve","params":{"id":"sf-none","action_id":"ok","cancelled":false,"admin_token":"wrong"}})",
        forged_resp, 5000));
    EXPECT(forged_resp.find("\"decision\":\"deny\"") != std::string::npos);

    std::string mcp_reply;
    std::thread mcp_thr([&]() {
        mcp_reply = dispatch_mcp_jsonrpc(
            R"({"jsonrpc":"2.0","id":99,"method":"tools/call","params":{"name":"ui_present_surface","arguments":{"title":"验收 Diff 卡","blocks":[{"type":"summary","text":"确认提交修改"}],"actions":[{"id":"approve","label":"确认应用","tone":"primary"}],"timeout_ms":15000}}})");
    });

    for (int i = 0; i < 250 && !hook_fired.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    EXPECT(hook_fired.load());
    std::string active_sid;
    {
        std::lock_guard<std::mutex> lk(hook_mu);
        active_sid = hook_sid;
    }
    std::string tok = read_agent_bus_admin_token();
    EXPECT(!tok.empty());
    std::string resolve_req = "{\"id\":\"ok1\",\"client\":\"webui\",\"method\":\"surface.resolve\","
                              "\"params\":{\"id\":\"" + active_sid + "\","
                              "\"action_id\":\"approve\",\"cancelled\":false,\"values\":{\"gamma\":80},"
                              "\"admin_token\":\"" + json_escape(tok) + "\"}}";
    std::string resolve_resp;
    EXPECT(call_agent_bus_socket(bound_sock, resolve_req, resolve_resp, 5000));
    EXPECT(resolve_resp.find("\"ok\":true") != std::string::npos);

    mcp_thr.join();
    EXPECT(mcp_reply.find("\"isError\":false") != std::string::npos);
    EXPECT(mcp_reply.find("\\\"state\\\":\\\"submitted\\\"") != std::string::npos);
    EXPECT(mcp_reply.find("\\\"gamma\\\":80") != std::string::npos);
    stop_agent_bus_server();

    // 3. DeepSeek API config + 0600 secret storage + key masking & redaction
    AiEngineConfig eng_cfg;
    eng_cfg.enabled = true;
    eng_cfg.preset = "deepseek";
    eng_cfg.api_base = "https://api.deepseek.com";
    eng_cfg.model = "deepseek-chat";
    eng_cfg.api_key = "sk-testsecret987654321";
    std::string eng_err;
    EXPECT(save_ai_engine_config(eng_cfg, true, eng_err));

    struct stat st_sec {};
    EXPECT(::stat(ai_secret_conf_path().c_str(), &st_sec) == 0 && (st_sec.st_mode & 0777) == 0600);
    struct stat st_eng {};
    EXPECT(::stat(ai_engine_conf_path().c_str(), &st_eng) == 0 && (st_eng.st_mode & 0777) == 0600);
    AiEngineConfig bad_http_cfg = eng_cfg;
    bad_http_cfg.api_base = "http://api.deepseek.com";
    std::string bad_http_err;
    EXPECT(!save_ai_engine_config(bad_http_cfg, false, bad_http_err));
    AiEngineConfig local_http_cfg = eng_cfg;
    local_http_cfg.api_base = "http://127.0.0.1:11434";
    EXPECT(save_ai_engine_config(local_http_cfg, false, bad_http_err));
    EXPECT(save_ai_engine_config(eng_cfg, false, eng_err));

    // HTTP chunked decoder overflow & normal framing regression
    EXPECT(decode_chunked_http_body("5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n") == "hello world");
    EXPECT(decode_chunked_http_body("ffffffffffffffff\r\npayload").empty());
    EXPECT(decode_chunked_http_body("fffffffffffffffe\r\npayload").empty());
    AiEngineConfig reloaded = load_ai_engine_config();
    EXPECT(reloaded.enabled && reloaded.model == "deepseek-chat" && reloaded.api_key == "sk-testsecret987654321");

    auto skills = load_intent_skills();
    EXPECT(skills.size() >= 3);
    std::string state_json = serialize_ai_engine_state_json(reloaded, skills);
    EXPECT(state_json.find("sk-testsecret987654321") == std::string::npos);
    EXPECT(state_json.find("sk-t...4321") != std::string::npos);

    std::string redacted = redact_sensitive_text("Authorization: Bearer sk-abc1234567890xyz and key sk-zz9988776655");
    EXPECT(redacted.find("sk-abc1234567890xyz") == std::string::npos);
    EXPECT(redacted.find("sk-zz9988776655") == std::string::npos);

    // 4. Declarative skill matching & fenced JSON extraction
    EXPECT(select_skill_for_intent("为什么我的游戏突然掉帧卡顿", {}, skills).id == "system-diagnose");
    EXPECT(select_skill_for_intent("把选中的截图批量重命名整理", {"/tmp/a.png"}, skills).id == "files-batch-plan");
    std::string extracted = extract_json_object_text("Thinking...\n```json\n{\"title\":\"OK\",\"blocks\":[]}\n```\ndone");
    EXPECT(extracted == "{\"title\":\"OK\",\"blocks\":[]}");

    // 4b. SSE delta parser & progressive partial Surface JSON extraction (Bento + status_list)
    std::string r_delta, c_delta;
    bool sse_done = false;
    EXPECT(parse_sse_data_line(R"({"choices":[{"delta":{"reasoning_content":"think ","content":""}}]})",
                               r_delta, c_delta, sse_done));
    EXPECT(!sse_done && r_delta == "think " && c_delta.empty());
    EXPECT(parse_sse_data_line(R"({"choices":[{"delta":{"content":"{\"title\":\"GPU\""}}]})",
                               r_delta, c_delta, sse_done));
    EXPECT(!sse_done && c_delta == "{\"title\":\"GPU\"");
    EXPECT(parse_sse_data_line(" [DONE] ", r_delta, c_delta, sse_done) && sse_done);

    std::string half_stream = R"SURF(```json
{"title":"硬件与驱动概览","tone":"warn","blocks":[{"type":"kv_metrics","items":[{"label":"内存","value":"22%","pct":22}]},{"type":"status_list","items":[{"title":"更新","status":"warn"}]},{"type":"summary","text":"half-cut)SURF";
    std::string pjson = extract_partial_json_object_text(half_stream);
    SurfaceSpec partial_spec;
    size_t blocks_ready = 0;
    EXPECT(parse_partial_surface_json(pjson, partial_spec, blocks_ready));
    EXPECT(partial_spec.title == "硬件与驱动概览");
    EXPECT(partial_spec.tone == "warn");
    EXPECT(blocks_ready == 2);
    EXPECT(partial_spec.blocks_json.find("status_list") != std::string::npos);

    // 5. Batch plan path safety + atomic execution + undo rollback
    std::vector<BatchFileOp> bad_ops;
    std::string b_err;
    EXPECT(!parse_and_validate_batch_plan(R"([{"op":"rename","src":"/etc/passwd","dst":"/etc/p2"}])", bad_ops, b_err));
    EXPECT(!parse_and_validate_batch_plan("[{\"op\":\"move\",\"src\":\"" + base.string() + "/../escape\",\"dst\":\"" + base.string() + "/x\"}]", bad_ops, b_err));

    fs::path bdir = base / "docs";
    fs::create_directories(bdir, ec);
    EXPECT(write_text_file((bdir / "a.txt").string(), "alpha"));
    EXPECT(write_text_file((bdir / "b.txt").string(), "beta"));

    std::string plan_json = "["
                            "{\"op\":\"mkdir\",\"src\":\"\",\"dst\":\"" + (bdir / "sorted").string() + "\"},"
                            "{\"op\":\"rename\",\"src\":\"" + (bdir / "a.txt").string() + "\",\"dst\":\"" + (bdir / "sorted/01_a.txt").string() + "\"},"
                            "{\"op\":\"move\",\"src\":\"" + (bdir / "b.txt").string() + "\",\"dst\":\"" + (bdir / "sorted/02_b.txt").string() + "\"}"
                            "]";
    std::string undo_id, batch_sum;
    EXPECT(execute_file_batch_plan(plan_json, undo_id, batch_sum, b_err));
    EXPECT(!undo_id.empty());
    EXPECT(!fs::exists(bdir / "a.txt") && fs::exists(bdir / "sorted/01_a.txt"));
    EXPECT(!fs::exists(bdir / "b.txt") && fs::exists(bdir / "sorted/02_b.txt"));

    std::string undo_sum;
    EXPECT(undo_last_file_batch(undo_id, undo_sum, b_err));
    EXPECT(fs::exists(bdir / "a.txt") && fs::exists(bdir / "b.txt"));
    EXPECT(!fs::exists(bdir / "sorted"));

    fs::remove_all(base, ec);
    unsetenv("SPINEL_SURFACE_DIR");
    unsetenv("SPINEL_AI_CONF_PATH");
    unsetenv("SPINEL_AI_SECRET_PATH");
    unsetenv("SPINEL_UNDO_DIR");
    unsetenv("SPINEL_AGENT_RUNTIME_DIR");
    unsetenv("SPINEL_TASK_INBOX_FILE");
    unsetenv("SPINEL_AGENT_PERMS_FILE");
    unsetenv("SPINEL_AGENT_BUS_SOCK");
    reset_agent_tracker_for_tests();
    reset_os_atomics_for_tests();
}

void test_phase2_context_and_island_inbox() {
    using namespace spinel::ai;

    reset_os_atomics_for_tests();
    reset_agent_tracker_for_tests();

    std::error_code ec;
    fs::path base = fs::temp_directory_path() / ("spinel-phase2-test-" + std::to_string(::getpid()));
    fs::remove_all(base, ec);
    fs::create_directories(base, ec);

    const char *prev_xdg_raw = std::getenv("XDG_RUNTIME_DIR");
    std::string prev_xdg = prev_xdg_raw ? prev_xdg_raw : "";
    setenv("XDG_RUNTIME_DIR", base.c_str(), 1);
    setenv("SPINEL_SURFACE_DIR", (base / "surfaces").c_str(), 1);
    setenv("SPINEL_AGENT_RUNTIME_DIR", (base / "rt").c_str(), 1);
    setenv("SPINEL_TASK_INBOX_FILE", (base / "tasks.json").c_str(), 1);
    setenv("SPINEL_AGENT_PERMS_FILE", (base / "agent_perms.conf").c_str(), 1);

    // 1. Live Files Context Snapshot (0600, real paths, clamp to 24, skip spinel://computer)
    EXPECT(!spinel::context::write_files_context_snapshot("spinel://computer", {"/tmp/x"}));
    std::vector<std::string> many_paths;
    for (int i = 0; i < 30; ++i) {
        many_paths.push_back("/home/tester/Work/file_" + std::to_string(i) + ".cpp");
    }
    EXPECT(spinel::context::write_files_context_snapshot("/home/tester/Work", many_paths));

    fs::path files_json_path = fs::path(spinel::context::runtime_context_dir()) / "files.json";
    struct stat st_f {};
    EXPECT(::stat(files_json_path.c_str(), &st_f) == 0 && (st_f.st_mode & 0777) == 0600);

    spinel::context::FilesContextSnapshot fsnap;
    EXPECT(spinel::context::read_files_context_snapshot(fsnap));
    EXPECT(fsnap.cwd == "/home/tester/Work");
    EXPECT(fsnap.selected_paths.size() == 24);
    EXPECT(fsnap.selected_paths.front() == "/home/tester/Work/file_0.cpp");

    // 2. Live Terminal Context Snapshot (0600, 80-line tail clamp, secret redaction preserving /home paths)
    std::ostringstream term_raw;
    for (int i = 0; i < 95; ++i) {
        term_raw << "line " << i << "\n";
    }
    term_raw << "cd /home/tester/Code/SpinelOS\n";
    term_raw << "export DEEPSEEK_KEY=sk-topsecret9988776655\n";
    term_raw << "curl https://alice:hunter2@example.com/api password=mysecretpass\n";
    EXPECT(spinel::context::write_terminal_context_snapshot(
        "/home/tester/Code/SpinelOS", "bash · SpinelOS", term_raw.str()));

    fs::path term_json_path = fs::path(spinel::context::runtime_context_dir()) / "terminal.json";
    struct stat st_t {};
    EXPECT(::stat(term_json_path.c_str(), &st_t) == 0 && (st_t.st_mode & 0777) == 0600);

    spinel::context::TerminalContextSnapshot tsnap;
    EXPECT(spinel::context::read_terminal_context_snapshot(tsnap));
    EXPECT(tsnap.cwd == "/home/tester/Code/SpinelOS");
    EXPECT(tsnap.title == "bash · SpinelOS");
    EXPECT(tsnap.tail.find("line 0\n") == std::string::npos);
    EXPECT(tsnap.tail.find("/home/tester/Code/SpinelOS") != std::string::npos);
    EXPECT(tsnap.tail.find("sk-topsecret9988776655") == std::string::npos);
    EXPECT(tsnap.tail.find("hunter2") == std::string::npos);
    EXPECT(tsnap.tail.find("mysecretpass") == std::string::npos);

    // 3. collect_desktop_context_json & build_work_context_bundle include files + redacted terminal
    std::string desk_ctx = collect_desktop_context_json();
    EXPECT(desk_ctx.find("\"files\":{\"cwd\":\"/home/tester/Work\"") != std::string::npos);
    EXPECT(desk_ctx.find("\"selected_count\":24") != std::string::npos);
    EXPECT(desk_ctx.find("\"terminal\":{\"cwd\":\"/home/tester/Code/SpinelOS\"") != std::string::npos);
    EXPECT(desk_ctx.find("sk-topsecret9988776655") == std::string::npos);

    std::string bundle = build_work_context_bundle("");
    EXPECT(bundle.find("活跃文件管理器现场") != std::string::npos);
    EXPECT(bundle.find("/home/tester/Work/file_0.cpp") != std::string::npos);
    EXPECT(bundle.find("活跃终端最近输出（已脱敏）") != std::string::npos);
    EXPECT(bundle.find("hunter2") == std::string::npos);

    // 4. Async Ephemeral Surface Inbox + Dynamic Island summary & dismissal
    std::atomic<int> surf_changes{0};
    set_surfaces_changed_callback([&]() { ++surf_changes; });

    SurfaceSpec async_spec;
    async_spec.id = "sf-async-1";
    async_spec.title = "代码变更验收报告";
    async_spec.subtitle = "3 个文件待审阅";
    async_spec.badge = "DIFF";
    async_spec.async = true;
    async_spec.blocks_json = R"([{"type":"summary","text":"Async surface test"}])";

    std::string sid = create_pending_surface("codex", async_spec);
    EXPECT(sid == "sf-async-1");
    EXPECT(surf_changes.load() >= 1);

    PendingSurfaceInfo info;
    EXPECT(get_pending_surface_info("sf-async-1", info));
    EXPECT(info.is_async && info.client_id == "codex" && info.title == "代码变更验收报告");

    auto plist = list_pending_surfaces();
    EXPECT(plist.size() == 1);
    EXPECT(serialize_pending_surfaces_json(plist).find("\"async\":true") != std::string::npos);

    std::string cls;
    EXPECT(format_agent_island_pill_summary({}, {}, plist, "", cls) == "1 待验收" && cls == "alert");
    EXPECT(should_show_agent_island_pill({}, {}, plist, "", false));

    ApprovalRequestInfo apr;
    apr.id = "apr-inbox";
    apr.client_id = "codex";
    EXPECT(format_agent_island_pill_summary({}, {apr}, plist, "", cls) == "2 待处理" && cls == "alert");

    EXPECT(resolve_pending_surface("sf-async-1", "dismiss", true, "{}"));
    EXPECT(list_pending_surfaces().empty());
    EXPECT(!get_pending_surface_info("sf-async-1", info));

    if (prev_xdg_raw) setenv("XDG_RUNTIME_DIR", prev_xdg.c_str(), 1);
    else unsetenv("XDG_RUNTIME_DIR");
    unsetenv("SPINEL_SURFACE_DIR");
    unsetenv("SPINEL_AGENT_RUNTIME_DIR");
    unsetenv("SPINEL_TASK_INBOX_FILE");
    unsetenv("SPINEL_AGENT_PERMS_FILE");
    reset_agent_tracker_for_tests();
    reset_os_atomics_for_tests();
    fs::remove_all(base, ec);
}

void test_phase3_sandbox_diff_and_merge_back() {
    using namespace spinel::ai;

    reset_os_atomics_for_tests();
    reset_agent_tracker_for_tests();

    std::error_code ec;
    fs::path base = fs::temp_directory_path() / ("spinel-phase3-test-" + std::to_string(::getpid()));
    fs::remove_all(base, ec);
    fs::path sb_root = base / "sb_home";
    fs::path host_root = base / "host_home";
    fs::path surf_dir = base / "surfaces";
    fs::path merge_dir = base / "merges";
    fs::create_directories(sb_root / "Workspace", ec);
    fs::create_directories(sb_root / ".cache", ec);
    fs::create_directories(sb_root / ".config/gtk-4.0", ec);
    fs::create_directories(host_root / "Workspace", ec);

    setenv("SPINEL_SURFACE_DIR", surf_dir.c_str(), 1);
    setenv("SPINEL_SANDBOX_MERGE_DIR", merge_dir.c_str(), 1);
    setenv("SPINEL_AGENT_RUNTIME_DIR", (base / "rt").c_str(), 1);
    setenv("SPINEL_TASK_INBOX_FILE", (base / "tasks.json").c_str(), 1);
    setenv("SPINEL_AGENT_PERMS_FILE", (base / "agent_perms.conf").c_str(), 1);

    // 1. Seed identical, noise, added, and modified files
    EXPECT(write_text_file((sb_root / "Workspace/same.txt").string(), "unchanged\n"));
    EXPECT(write_text_file((host_root / "Workspace/same.txt").string(), "unchanged\n"));
    EXPECT(write_text_file((sb_root / ".cache/temp.bin").string(), "noise"));
    EXPECT(write_text_file((sb_root / ".config/gtk-4.0/settings.ini").string(), "noise"));
    EXPECT(write_text_file((sb_root / "Workspace/new_tool.sh").string(),
                           "#!/bin/bash\nKEY=sk-sbsecret12345678\necho ok\n"));
    EXPECT(write_text_file((host_root / "Workspace/config.cfg").string(), "mode=old\nport=8080\n"));
    EXPECT(write_text_file((sb_root / "Workspace/config.cfg").string(), "mode=new\nport=8080\n"));

    std::string norm;
    EXPECT(!is_valid_sandbox_rel_path("../etc/passwd", norm));
    EXPECT(!is_valid_sandbox_rel_path("/etc/passwd", norm));
    EXPECT(!is_valid_sandbox_rel_path(".cache/temp.bin", norm));
    EXPECT(is_valid_sandbox_rel_path("./Workspace/new_tool.sh", norm) && norm == "Workspace/new_tool.sh");

    // 2. Collect diff & check redaction + noise filtering
    SandboxDiffReport rep = collect_sandbox_diff(sb_root.string(), host_root.string(), 64);
    EXPECT(rep.items.size() == 2);
    EXPECT(rep.added_count == 1 && rep.modified_count == 1);

    bool found_added = false;
    bool found_mod = false;
    for (const auto &it : rep.items) {
        if (it.rel_path == "Workspace/new_tool.sh") {
            found_added = true;
            EXPECT(it.change_type == "added" && it.is_text);
            EXPECT(it.unified_diff.find("sk-sbsecret12345678") == std::string::npos);
            EXPECT(it.unified_diff.find("sk-<REDACTED>") != std::string::npos);
        } else if (it.rel_path == "Workspace/config.cfg") {
            found_mod = true;
            EXPECT(it.change_type == "modified" && it.is_text);
            EXPECT(it.unified_diff.find("-mode=old") != std::string::npos);
            EXPECT(it.unified_diff.find("+mode=new") != std::string::npos);
        }
    }
    EXPECT(found_added && found_mod);

    // 3. Build Surface spec, persist, validate round-trip & queue into Dynamic Island inbox
    std::string sid;
    std::string s_err;
    EXPECT(present_sandbox_merge_surface(true, &sid, &s_err, sb_root.string(), host_root.string()));
    EXPECT(!sid.empty());

    auto pend = list_pending_surfaces();
    EXPECT(pend.size() == 1 && pend[0].id == sid && pend[0].is_async);

    std::string raw_surf, val_err;
    SurfaceSpec parsed_surf;
    EXPECT(read_surface_file(sid, raw_surf));
    EXPECT(parse_and_validate_surface_json(raw_surf, parsed_surf, val_err));
    EXPECT(parsed_surf.sandbox_merge_json.find("Workspace/new_tool.sh") != std::string::npos);
    EXPECT(parsed_surf.sandbox_merge_json.find("Workspace/config.cfg") != std::string::npos);
    bool has_merge_cmd = false;
    for (const auto &a : parsed_surf.actions) {
        if (a.cmd == "sandbox:merge") has_merge_cmd = true;
    }
    EXPECT(has_merge_cmd);

    // 4. Reject traversal, host dotfiles, & escaping symlink merges; verify atomic merge + reversible undo
    SandboxMergeResult bad_m = merge_sandbox_artifacts({"../etc/passwd"}, sb_root.string(), host_root.string());
    EXPECT(!bad_m.ok);
    EXPECT(write_text_file((sb_root / ".bashrc").string(), "echo pwned\n"));
    EXPECT(!merge_sandbox_artifacts({".bashrc"}, sb_root.string(), host_root.string()).ok);
    std::error_code sym_ec;
    fs::create_symlink("/etc/passwd", sb_root / "Workspace/escape_link", sym_ec);
    EXPECT(!merge_sandbox_artifacts({"Workspace/escape_link"}, sb_root.string(), host_root.string()).ok);
    fs::remove(sb_root / "Workspace/escape_link", sym_ec);

    SandboxMergeResult mres = merge_sandbox_artifacts(
        {"Workspace/new_tool.sh", "Workspace/config.cfg"},
        sb_root.string(), host_root.string(), true, false);
    EXPECT(mres.ok && mres.applied_count == 2 && mres.added_count == 1 && mres.overwritten_count == 1);
    EXPECT(mres.merge_id.rfind("sbmerge-", 0) == 0);
    EXPECT(fs::exists(host_root / "Workspace/new_tool.sh"));
    {
        std::ifstream ifs(host_root / "Workspace/config.cfg");
        std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        EXPECT(content.find("mode=new") != std::string::npos);
    }

    // Undo restores modified host file and removes newly added host file
    std::string undo_sum, undo_err;
    EXPECT(undo_sandbox_merge(mres.merge_id, undo_sum, undo_err));
    EXPECT(!fs::exists(host_root / "Workspace/new_tool.sh"));
    {
        std::ifstream ifs(host_root / "Workspace/config.cfg");
        std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        EXPECT(content == "mode=old\nport=8080\n");
    }

    // 5. MCP tools/list exposes sandbox_diff_surface
    std::string list_r = dispatch_mcp_jsonrpc(R"({"jsonrpc":"2.0","id":70,"method":"tools/list","params":{}})");
    EXPECT(list_r.find("\"sandbox_diff_surface\"") != std::string::npos);

    EXPECT(resolve_pending_surface(sid, "merge_apply", false, "{}"));
    unsetenv("SPINEL_SURFACE_DIR");
    unsetenv("SPINEL_SANDBOX_MERGE_DIR");
    unsetenv("SPINEL_AGENT_RUNTIME_DIR");
    unsetenv("SPINEL_TASK_INBOX_FILE");
    unsetenv("SPINEL_AGENT_PERMS_FILE");
    reset_agent_tracker_for_tests();
    reset_os_atomics_for_tests();
    fs::remove_all(base, ec);
}

void test_host_output_wake_and_virtual_fallback() {
    using namespace sandbox_stream;

    const std::string mixed_json = R"JSON([
      {
        "name": "DP-1",
        "enabled": false,
        "modes": [
          {"width": 1920, "height": 1080, "current": false},
          {"width": 2560, "height": 1440, "current": true}
        ]
      },
      {
        "name": "NOOP-fallback",
        "enabled": true,
        "modes": [{"width": 1920, "height": 1080, "current": true}]
      }
    ])JSON";
    auto parsed = parse_wlr_randr_outputs_json(mixed_json);
    EXPECT(parsed.size() == 2);
    EXPECT(parsed[0].name == "DP-1" && !parsed[0].enabled && parsed[0].current_w == 2560 && parsed[0].current_h == 1440);
    EXPECT(parsed[1].name == "NOOP-fallback" && parsed[1].enabled && parsed[1].current_w == 1920 && parsed[1].current_h == 1080);
    EXPECT(select_disabled_outputs_to_wake(parsed).empty());

    const std::string all_off_json = R"JSON([
      {"name": "eDP-1", "enabled": false, "modes": []},
      {"name": "-bad", "enabled": false, "modes": []},
      {"name": "HDMI-A-1;rm", "enabled": false, "modes": []},
      {"name": "DP-2", "enabled": false, "modes": []}
    ])JSON";
    auto disabled_only = parse_wlr_randr_outputs_json(all_off_json);
    auto wake = select_disabled_outputs_to_wake(disabled_only);
    EXPECT(wake.size() == 2 && wake[0] == "eDP-1" && wake[1] == "DP-2");

    EXPECT(is_virtual_fallback_output_name("NOOP-fallback"));
    EXPECT(is_virtual_fallback_output_name("HEADLESS-1"));
    EXPECT(!is_virtual_fallback_output_name("DP-1"));
    EXPECT(!is_virtual_fallback_output_name("HDMI-A-1"));
    EXPECT(!is_virtual_fallback_output_name("eDP-1"));
}

void test_gtk_action_param_formatting() {
    EXPECT(format_gtk_action_string_param("show") == "[<'show'>]");
    EXPECT(format_gtk_action_string_param("remote:dev1") == "[<'remote:dev1'>]");
    EXPECT(format_gtk_action_string_param("") == "[]");
    EXPECT(format_gtk_action_string_param("a'b\\c") == "[<'a\\'b\\\\c'>]");
}

}  // namespace

void run_sandbox_ai_tests() {
    test_gtk_action_param_formatting();
    test_parallel_sandbox();
    test_relay_crypto_and_stream();
    test_ai_os_stage1_atomics();
    test_ai_os_stage2_mcp();
    test_ai_os_stage3_integration();
    test_ai_os_ephemeral_surface_and_intent_engine();
    test_phase2_context_and_island_inbox();
    test_phase3_sandbox_diff_and_merge_back();
    test_host_output_wake_and_virtual_fallback();
}

}  // namespace spinel_test
