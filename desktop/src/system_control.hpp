#pragma once

#include "app_state.hpp"

#include <cstdint>
#include <string>
#include <vector>

struct PerfConfig {
    std::string mangohud = "compact";  // off | compact | full
    int fps_limit = 0;                 // 0 | 60 | 90 | 120 | 144
    bool fsr = false;
    bool gamemode = true;
    std::string render_res = "native"; // native | 720p | 900p | 1080p
};

struct TelemetrySnapshot {
    std::string gpu;
    std::string cpu;
    std::string board;
    std::string hostname;
    std::string root_fs;
    std::string mem_total;
    std::string mem;
    std::string net;
    std::string kernel;
    std::string spinel_version;
    int mem_used_mb = 0;
    int battery_pct = -1;
    bool battery_charging = false;
    bool is_live = false;
    bool low_fx = true;
};

void check_spinelos_ota_async(AppState *state);

struct MediaSnapshot {
    int volume = 75;
    bool volume_muted = false;
    int brightness = -1;
    int battery_pct = -1;
    bool battery_charging = false;
    std::string power_profile;
};

struct ProxyConfig {
    bool enabled = false;
    std::string http_proxy;
    std::string socks_proxy;
    std::string no_proxy = "localhost,127.0.0.1,::1,192.168.0.0/16,10.0.0.0/8";
};

ProxyConfig load_proxy_config();
ProxyConfig resolve_effective_proxy();
std::vector<std::pair<std::string, std::string>> build_effective_proxy_envs();
void launch_browser_command(std::vector<std::string> args, const std::string &tag,
                            const std::string &working_dir = {}, std::size_t program_index = 0);
bool open_default_uri(const std::string &uri, const std::string &tag = "OpenDefault");
bool open_path_default(const std::string &path, const std::string &tag = "OpenPath");
bool launch_default_browser(const std::string &tag = "Browser:Default");
void push_default_apps(AppState *state);
void set_default_app(AppState *state, const std::string &type, const std::string &app);
void push_background_settings(AppState *state);
void change_background_setting(AppState *state, const std::string &kind, const std::string &scope,
                               const std::string &id, const std::string &action);
bool open_url_in_browser(const std::string &url, const std::string &tag = "OpenURL");
void sync_process_proxy_env();
void push_proxy_config(AppState *state);
void update_proxy_config(AppState *state, const std::string &payload);

PerfConfig load_perf_config();
void sync_mangohud_config(const PerfConfig &cfg);
void push_perf_config(AppState *state);
void update_perf_config(AppState *state, const std::string &payload);

TelemetrySnapshot collect_telemetry();
MediaSnapshot collect_media_state();
void push_telemetry_to_view(WebKitWebView *view);
void push_cc_media_state(AppState *state);

void push_wifi_state(AppState *state, bool rescan);
void connect_wifi(AppState *state, const std::string &payload);
void disconnect_iface(AppState *state, const std::string &iface);
bool is_valid_ipv4_addr(const std::string &ip);
bool parse_ipv4_mask_prefix(const std::string &mask_or_prefix, int &prefix_out);
void apply_iface_ip_config(AppState *state, const std::string &payload);

void push_bt_state(AppState *state, bool do_scan);
void set_bt_power(AppState *state, bool on);
void bt_device_action(AppState *state, const std::string &action, const std::string &mac);

void push_display_state(AppState *state);
void apply_display_mode(AppState *state, const std::string &payload);

struct SavedDisplayConfig {
    std::string output;
    std::string mode;
    std::string scale = "1";
};

struct DisplayRestoreResult {
    int planned = 0;
    int applied = 0;
    int failed = 0;
};

std::vector<SavedDisplayConfig> load_saved_display_configs(const std::string &config_dir_override = {});
bool save_display_config(const SavedDisplayConfig &cfg, const std::string &config_dir_override = {});
std::vector<SavedDisplayConfig> plan_display_restore(const std::string &wlr_randr_json,
                                                     const std::vector<SavedDisplayConfig> &saved);
DisplayRestoreResult restore_saved_display_modes(const std::string &config_dir_override = {});

void push_system_logs(AppState *state, const std::string &source);
void clear_system_logs(AppState *state, const std::string &source);
void open_native_log_window(AppState *state, const std::string &banner = "");

struct DoctorCheckItem {
    std::string id;
    std::string name;
    std::string status;  // ok | warn | fail
    std::string detail;
    std::string fix_hint;
};

struct GpuDriverUpdateInfo {
    std::string driver_summary;
    std::string kernel_running;
    std::string kernel_installed;
    bool reboot_required = false;
    int updates_total = -1; // Unknown until a package query completes successfully.
    std::vector<std::string> gpu_updates;
};

GpuDriverUpdateInfo collect_gpu_driver_update_info(GCancellable *cancel = nullptr);
std::vector<DoctorCheckItem> run_system_health_checks();
std::string redact_sensitive_text(const std::string &raw);
std::string build_redacted_diagnostic_report();
void push_doctor_report(AppState *state);
void export_diagnostic_report(AppState *state);
std::string collect_doctor_summary_json();
std::string collect_redacted_logs_tail(const std::string &source, size_t max_lines = 80);

struct ImeStatusSnapshot {
    bool native = false;
    bool installed = false;
    bool running = false;
    bool active_zh = false;
    bool traditional = false;
    bool shift_switch = true;
    bool fuzzy_pinyin = false;
    int page_size = 7;
    std::uint64_t dictionary_entries = 0;
    std::uint64_t personal_entries = 0;
};

void ensure_input_defaults(bool is_light);
void sync_input_theme(bool is_light);
void ensure_terminal_defaults(bool is_light);
void sync_terminal_theme(bool is_light);
ImeStatusSnapshot query_ime_status();
void set_ime_active_mode(AppState *state, bool chinese);
void toggle_ime_active_mode(AppState *state);
bool set_ime_preferences(AppState *state, const std::string &payload);
void push_ime_state(AppState *state);
void restart_input_daemon(AppState *state);

void push_perms_state(AppState *state);
void apply_flatpak_perm(AppState *state, const std::string &payload);
void reset_flatpak_app_perms(AppState *state, const std::string &app_id);
void reset_portal_perm(AppState *state, const std::string &payload);
void restart_polkit_agent(AppState *state);
void reload_desktop_portals(AppState *state);
bool is_valid_login_username(const std::string &user);
bool parse_login_mode_value(const std::string &raw, std::string &out_mode);
void set_login_mode(AppState *state, const std::string &payload);
void set_ssh_service(AppState *state, const std::string &payload);

struct ShortcutConfig {
    std::string screenshot_area = "C-S-4";
    std::string screenshot_full = "Print";
    std::string lock_screen = "W-l";
    std::string open_terminal = "W-Return";
};

ShortcutConfig load_shortcuts_config();
bool write_labwc_rc(bool is_light, const ShortcutConfig &sc);
void push_shortcuts_config(AppState *state);
void update_shortcuts_config(AppState *state, const std::string &payload);
void reset_shortcuts_config(AppState *state);

struct CpuCoreUsage {
    int id = 0;
    double pct = 0.0;
    int mhz = 0;
};

struct CpuTempSensor {
    std::string label;
    double temp_c = 0.0;
};

struct CpuDetailSnapshot {
    std::string model;
    int physical_cores = 0;
    int logical_cores = 0;
    double temp_c = -1.0;
    int avg_mhz = 0;
    int max_mhz = 0;
    std::string governor;
    std::string cache_l1d;
    std::string cache_l1i;
    std::string cache_l2;
    std::string cache_l3;
    std::vector<CpuCoreUsage> cores;
    std::vector<CpuTempSensor> core_temps;
};

struct MemoryDetailSnapshot {
    int total_mb = 0;
    int available_mb = 0;
    int used_mb = 0;
    int free_mb = 0;
    int anon_mb = 0;
    int buffers_mb = 0;
    int cached_mb = 0;
    int reclaimable_mb = 0;
    int dirty_mb = 0;
    int shmem_mb = 0;
    int swap_total_mb = 0;
    int swap_used_mb = 0;
};

uint64_t parse_cpu_cache_kib(const std::string &raw);
std::string format_cpu_cache_label(uint64_t total_kib, int instances);
CpuDetailSnapshot collect_cpu_detail_snapshot();
MemoryDetailSnapshot collect_memory_detail_snapshot();

void push_process_list(AppState *state);
void cleanup_monitor_memory(AppState *state, const std::string &payload = "");
void kill_process_by_pid(AppState *state, int pid, bool force);

bool is_valid_block_dev_path(const std::string &path);
bool is_valid_audio_node_name(const std::string &node);
bool is_valid_mnt_leaf(const std::string &leaf);
std::string unescape_lsblk_value(const std::string &raw);
void push_devices_state(AppState *state);
void mount_block_device(AppState *state, const std::string &dev_path, bool read_only = false);
void unmount_block_device(AppState *state, const std::string &dev_path);
void eject_block_device(AppState *state, const std::string &disk_path);
void open_mount_folder(AppState *state, const std::string &mount_path);
void set_block_fstab_mount(AppState *state, const std::string &payload);
void remove_block_fstab_mount(AppState *state, const std::string &payload);
void disable_audio_device(AppState *state, const std::string &payload);
void enable_audio_device(AppState *state, const std::string &node_name);

void sync_notification_theme(bool is_light);
bool get_dnd_enabled();
void toggle_dnd_mode(AppState *state);

struct NotificationHistoryItem {
    uint32_t id = 0;
    std::string app_name;
    std::string summary;
    std::string body;
};
std::vector<NotificationHistoryItem> fetch_notification_history();
void dismiss_all_notifications();

bool is_welcome_completed();
void mark_welcome_completed();
void push_welcome_status(AppState *state);
void push_audio_power_state(AppState *state);
void set_audio_default_node(AppState *state, int id, bool is_sink);
void set_mic_volume(AppState *state, int pct);
void toggle_mic_mute(AppState *state);
bool is_valid_audio_test_channel(const std::string &ch);
std::vector<uint8_t> build_speaker_test_wav(const std::string &ch, int sample_rate = 48000);
void test_audio_speaker(AppState *state, const std::string &ch);
void toggle_mic_test(AppState *state, const std::string &mode = "toggle");
void stop_audio_tests(AppState *state);
void set_power_profile(AppState *state, const std::string &profile);
bool get_idle_lock_enabled();
void set_idle_lock_enabled(AppState *state, bool enabled);
bool set_system_brightness_pct(int pct);
void trigger_media_osd(AppState *state, const std::string &op);
void start_gamepad_hotkey_listener(AppState *state);
void stop_gamepad_hotkey_listener();

struct ClipboardItem {
    std::string text;
    long long ts = 0;
    std::string id;
    std::string kind = "text";  // "text" | "image"
    std::string image_path;
    bool pinned = false;
};

bool is_sensitive_clipboard_text(const std::string &text);
int run_clipboard_hook_from_stdin();
int run_clipboard_image_hook_from_stdin();
std::vector<ClipboardItem> load_clipboard_history();
void clear_clipboard_history(bool keep_pinned = true);
void copy_text_to_clipboard(const std::string &text);
bool copy_image_file_to_clipboard(const std::string &image_path);
bool copy_clipboard_item_by_id(const std::string &id);
bool toggle_pin_clipboard_item(const std::string &id);
bool delete_clipboard_item(const std::string &id);
void start_clipboard_watcher();
void stop_clipboard_watcher();

// Night Light (Wayland color temperature via wlsunset)
struct NightLightConfig {
    bool enabled = false;
    int temp_k = 4000;  // 2500..6500
};
NightLightConfig load_night_light_config();
bool save_night_light_config(const NightLightConfig &cfg);
void apply_night_light_config(const NightLightConfig &cfg);
void toggle_night_light(AppState *state);
void set_night_light_temp(AppState *state, int temp_k);
void stop_night_light_daemon();

// MPRIS Media Playback Controls (D-Bus org.mpris.MediaPlayer2)
struct MprisPlayerInfo {
    std::string bus_name;
    std::string player_name;
    std::string status;  // "Playing" | "Paused" | "Stopped"
    std::string title;
    std::string artist;
    bool active = false;
};
MprisPlayerInfo query_active_mpris_player();
bool send_mpris_command(const std::string &action, const std::string &bus_name = "");

// Dock behavior mode ("magnify" | "fixed" | "autohide")
struct DockConfig {
    std::string mode = "magnify";
};
bool is_valid_dock_mode(const std::string &mode);
DockConfig load_dock_config();
bool save_dock_config(const DockConfig &cfg);
void push_dock_config(AppState *state);
void set_dock_mode(AppState *state, const std::string &mode);

// Btrfs Snapper system snapshots
struct SnapperSnapshotInfo {
    int id = 0;
    std::string type;
    std::string date;
    std::string user;
    std::string cleanup;
    std::string description;
    bool is_current = false;
};
bool is_valid_snapshot_id(const std::string &s, int &out_id);
bool is_valid_snapper_desc(const std::string &desc);
std::vector<SnapperSnapshotInfo> parse_snapper_csv(const std::string &csv);
void push_snapshots_state(AppState *state);
void create_system_snapshot(AppState *state, const std::string &payload);
void rollback_system_snapshot(AppState *state, const std::string &payload);
void delete_system_snapshot(AppState *state, const std::string &payload);

// Agent Parallel Sandbox desktop controls
void push_sandbox_state(AppState *state);
void set_sandbox_config(AppState *state, const std::string &payload);
void add_sandbox_dir(AppState *state, const std::string &payload);
void remove_sandbox_dir(AppState *state, const std::string &payload);
void sandbox_session_action(AppState *state, const std::string &action);
void add_sandbox_app_ipc(AppState *state, const std::string &payload);
void remove_sandbox_app_ipc(AppState *state, const std::string &payload);
void set_sandbox_app_autostart_ipc(AppState *state, const std::string &payload);
void launch_sandbox_app_ipc(AppState *state, const std::string &payload);

// Cloud Relay & Multi-device Remote Sandbox
void push_relay_state(AppState *state, bool fetch_peers = false);
void relay_auth_ipc(AppState *state, const std::string &payload, bool is_register);
void relay_pair_create_ipc(AppState *state);
void relay_pair_claim_ipc(AppState *state, const std::string &payload);
void relay_set_allow_remote_ipc(AppState *state, const std::string &payload);
void relay_set_allow_host_remote_ipc(AppState *state, const std::string &payload);
void relay_set_device_name_ipc(AppState *state, const std::string &payload);
void relay_device_remove_ipc(AppState *state, const std::string &payload);
void relay_reset_fp_ipc(AppState *state);
void relay_logout_ipc(AppState *state);
void relay_connect_remote_ipc(AppState *state, const std::string &device_id, bool host_mode = false);

// System Language, Date, Time & Timezone settings
struct ClockFormatConfig {
    bool use_24h = true;
    bool show_seconds = false;
};

struct TimesyncStatusInfo {
    std::string server;
    int packet_count = 0;
    bool has_status = false;
};

bool is_valid_timezone_name(const std::string &tz);
bool is_valid_locale_name(const std::string &loc);
bool is_valid_datetime_string(const std::string &dt);
bool is_valid_ntp_server(const std::string &host);
std::vector<std::string> parse_timesyncd_ntp_servers(const std::string &conf_text);
std::string format_timesyncd_dropin(const std::vector<std::string> &servers);
TimesyncStatusInfo parse_timesync_status_output(const std::string &output);
ClockFormatConfig load_clock_format_config();
bool save_clock_format_config(const ClockFormatConfig &cfg);
void push_locale_time_state(AppState *state);
void set_system_timezone(AppState *state, const std::string &payload);
void set_system_ntp(AppState *state, const std::string &payload);
void set_system_ntp_servers(AppState *state, const std::string &payload);
void sync_system_ntp_now(AppState *state, const std::string &payload);
void set_system_datetime(AppState *state, const std::string &payload);
void set_system_local_rtc(AppState *state, const std::string &payload);
void set_system_locale(AppState *state, const std::string &payload);
void set_clock_format(AppState *state, const std::string &payload);
