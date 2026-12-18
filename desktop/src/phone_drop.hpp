#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace spinel::drop {

struct LanAddress {
    std::string iface;
    std::string ip;
    std::string kind = "ethernet";  // "ethernet" | "wifi" | "virtual"
    bool is_physical = false;
};

struct SharedFile {
    std::string id;
    std::string path;
    std::string name;
    uint64_t size = 0;
    std::string mime;
    bool is_image = false;
};

struct ReceivedFile {
    std::string id;
    std::string path;
    std::string name;
    uint64_t size = 0;
    int64_t received_at = 0;
    bool is_image = false;
};

struct ActiveTransfer {
    std::string id;
    std::string name;
    uint64_t received_bytes = 0;
    uint64_t total_bytes = 0;
};

struct DropMessage {
    std::string id;
    std::string sender;  // "phone" | "pc"
    std::string text;
    int64_t ts = 0;
};

struct DropSnapshot {
    bool running = false;
    uint16_t port = 0;
    std::string token;
    std::string selected_ip;
    std::string url;
    std::string qr_svg;
    std::string save_dir;
    std::vector<LanAddress> lan_ips;
    std::vector<SharedFile> shared_files;
    std::vector<ReceivedFile> received_files;
    std::vector<ActiveTransfer> active_uploads;
    std::vector<DropMessage> messages;
    std::string last_error;
};

std::string sanitize_drop_filename(const std::string &raw);
std::filesystem::path resolve_unique_drop_path(const std::filesystem::path &dir,
                                               const std::string &sanitized_name);
std::string guess_mime_type(const std::string &filename, bool *is_image = nullptr);
std::string percent_decode(const std::string &in);
std::string percent_encode(const std::string &in);
std::vector<LanAddress> detect_lan_ipv4_addresses();
std::string generate_qr_svg(const std::string &text);

class PhoneDropServer {
public:
    PhoneDropServer();
    ~PhoneDropServer();

    PhoneDropServer(const PhoneDropServer &) = delete;
    PhoneDropServer &operator=(const PhoneDropServer &) = delete;

    bool start(uint16_t preferred_port = 0);
    void stop();

    void regenerate_token();
    void set_selected_ip(const std::string &ip);
    void set_save_dir(const std::string &dir);

    bool add_shared_file(const std::string &path);
    void remove_shared_file(const std::string &id);
    void clear_shared_files();

    void add_pc_text(const std::string &text);
    std::string get_message_text(const std::string &id) const;

    DropSnapshot snapshot() const;
    std::string snapshot_json() const;

    void set_on_file_received(std::function<void(const ReceivedFile &)> cb);

private:
    void accept_loop();
    void handle_client(int client_fd);
    std::string current_token_locked() const;
    bool validate_token_locked(const std::string &tok) const;
    void refresh_lan_locked();

    mutable std::mutex mu_;
    std::atomic<bool> running_{false};
    int listen_fd_ = -1;
    uint16_t port_ = 0;
    std::string token_;
    std::string selected_ip_;
    std::string save_dir_;
    std::string last_error_;
    std::vector<LanAddress> lan_ips_;
    std::vector<SharedFile> shared_files_;
    std::vector<ReceivedFile> received_files_;
    std::vector<ActiveTransfer> active_uploads_;
    std::vector<DropMessage> messages_;
    uint64_t next_seq_ = 1;
    std::thread accept_thread_;
    std::mutex clients_mu_;
    std::set<int> active_client_fds_;
    std::atomic<int> active_workers_{0};
    std::function<void(const ReceivedFile &)> on_file_received_;
};

}  // namespace spinel::drop
