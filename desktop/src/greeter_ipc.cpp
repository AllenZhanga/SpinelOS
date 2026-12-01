#include "greeter_ipc.hpp"
#include "ai/json_util.hpp"
#include "common.hpp"

#include <pwd.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <map>
#include <sstream>

namespace spinel::greeter {
namespace {

std::string json_field(const std::map<std::string, std::string> &m, const char *key) {
    auto it = m.find(key);
    return it != m.end() ? it->second : std::string();
}

bool write_exact(int fd, const void *buf, size_t len) {
    const auto *p = static_cast<const uint8_t *>(buf);
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = ::send(fd, p + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool read_exact(int fd, void *buf, size_t len) {
    auto *p = static_cast<uint8_t *>(buf);
    size_t got = 0;
    while (got < len) {
        ssize_t n = ::recv(fd, p + got, len - got, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        got += static_cast<size_t>(n);
    }
    return true;
}

bool send_greetd_packet(int fd, const std::string &json_payload) {
    if (json_payload.size() > 1024u * 1024u) return false;
    uint32_t len = static_cast<uint32_t>(json_payload.size());
    return write_exact(fd, &len, sizeof(len)) &&
           write_exact(fd, json_payload.data(), json_payload.size());
}

bool recv_greetd_packet(int fd, std::string &out_json) {
    uint32_t len = 0;
    if (!read_exact(fd, &len, sizeof(len))) return false;
    if (len == 0 || len > 1024u * 1024u) return false;
    out_json.assign(len, '\0');
    return read_exact(fd, out_json.data(), len);
}

int connect_unix_socket(const std::string &socket_path) {
    if (socket_path.empty() || socket_path.size() >= sizeof(sockaddr_un::sun_path)) return -1;
    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, socket_path.c_str(), socket_path.size() + 1);
    if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

bool is_interactive_shell(const char *shell) {
    if (!shell || !*shell) return false;
    std::string s(shell);
    if (s.find("nologin") != std::string::npos) return false;
    if (s == "/bin/false" || s == "/usr/bin/false") return false;
    return true;
}

std::string build_create_session_json(const std::string &username) {
    return "{\"type\":\"create_session\",\"username\":\"" + json_escape(username) + "\"}";
}

std::string build_post_auth_json(const std::string &response) {
    return "{\"type\":\"post_auth_message_response\",\"response\":\"" + json_escape(response) + "\"}";
}

std::string build_start_session_json(const std::vector<std::string> &cmd) {
    std::ostringstream oss;
    oss << "{\"type\":\"start_session\",\"cmd\":[";
    for (size_t i = 0; i < cmd.size(); ++i) {
        if (i > 0) oss << ",";
        oss << "\"" << json_escape(cmd[i]) << "\"";
    }
    oss << "]}";
    return oss.str();
}

}  // namespace

std::vector<LoginUser> list_login_users() {
    std::vector<LoginUser> users;
    ::setpwent();
    while (struct passwd *pw = ::getpwent()) {
        if (!pw->pw_name || !*pw->pw_name) continue;
        if (pw->pw_uid < 1000 || pw->pw_uid >= 60000) continue;
        if (std::strcmp(pw->pw_name, "greeter") == 0) continue;
        if (!is_interactive_shell(pw->pw_shell)) continue;
        LoginUser u;
        u.username = pw->pw_name;
        u.uid = pw->pw_uid;
        if (pw->pw_gecos && *pw->pw_gecos) {
            std::string gecos(pw->pw_gecos);
            auto comma = gecos.find(',');
            if (comma != std::string::npos) gecos.resize(comma);
            u.display_name = trim_copy(gecos);
        }
        if (u.display_name.empty()) u.display_name = u.username;
        users.push_back(std::move(u));
    }
    ::endpwent();
    std::sort(users.begin(), users.end(), [](const LoginUser &a, const LoginUser &b) {
        return a.uid < b.uid;
    });
    return users;
}

AuthResult authenticate_and_start_session(const std::string &socket_path,
                                          const std::string &username,
                                          const std::string &password,
                                          const std::vector<std::string> &session_cmd) {
    if (username.empty()) {
        return {AuthOutcome::AuthFailed, "请输入用户名。"};
    }
    if (session_cmd.empty()) {
        return {AuthOutcome::ProtocolError, "未配置桌面启动命令。"};
    }
    int fd = connect_unix_socket(socket_path);
    if (fd < 0) {
        return {AuthOutcome::ProtocolError, "无法连接登录服务 (GREETD_SOCK)。"};
    }

    auto send_cancel = [fd]() {
        send_greetd_packet(fd, "{\"type\":\"cancel_session\"}");
        std::string ignored;
        recv_greetd_packet(fd, ignored);
    };

    if (!send_greetd_packet(fd, build_create_session_json(username))) {
        ::close(fd);
        return {AuthOutcome::ProtocolError, "发送登录请求失败。"};
    }

    bool authenticated = false;
    std::string last_info;
    for (int step = 0; step < 8; ++step) {
        std::string resp_raw;
        if (!recv_greetd_packet(fd, resp_raw)) {
            ::close(fd);
            return {AuthOutcome::ProtocolError, "登录服务连接中断。"};
        }
        std::map<std::string, std::string> resp;
        if (!spinel::ai::json_parse_flat_object(resp_raw, resp)) {
            send_cancel();
            ::close(fd);
            return {AuthOutcome::ProtocolError, "无法解析登录服务响应。"};
        }
        std::string rtype = json_field(resp, "type");
        if (rtype == "success") {
            authenticated = true;
            break;
        }
        if (rtype == "error") {
            std::string etype = json_field(resp, "error_type");
            std::string desc = json_field(resp, "description");
            send_cancel();
            ::close(fd);
            if (etype == "auth_error") {
                return {AuthOutcome::AuthFailed, desc.empty() ? "用户名或密码错误，请重试。" : "密码错误，请重试。"};
            }
            return {AuthOutcome::ProtocolError, desc.empty() ? "登录验证失败。" : desc};
        }
        if (rtype == "auth_message") {
            std::string mtype = json_field(resp, "auth_message_type");
            std::string msg = json_field(resp, "auth_message");
            std::string reply;
            if (mtype == "secret" || mtype == "visible") {
                reply = password;
            } else {
                last_info = msg;
            }
            std::string packet = build_post_auth_json(reply);
            std::fill(reply.begin(), reply.end(), '\0');
            bool sent = send_greetd_packet(fd, packet);
            std::fill(packet.begin(), packet.end(), '\0');
            if (!sent) {
                ::close(fd);
                return {AuthOutcome::ProtocolError, "发送认证响应失败。"};
            }
            continue;
        }
        send_cancel();
        ::close(fd);
        return {AuthOutcome::ProtocolError, "收到未知登录协议状态。"};
    }

    if (!authenticated) {
        send_cancel();
        ::close(fd);
        return {AuthOutcome::AuthFailed, last_info.empty() ? "认证步骤过多，请重试。" : last_info};
    }

    if (!send_greetd_packet(fd, build_start_session_json(session_cmd))) {
        send_cancel();
        ::close(fd);
        return {AuthOutcome::ProtocolError, "无法请求启动桌面会话。"};
    }
    std::string start_raw;
    if (!recv_greetd_packet(fd, start_raw)) {
        ::close(fd);
        return {AuthOutcome::ProtocolError, "启动桌面会话响应中断。"};
    }
    std::map<std::string, std::string> start_resp;
    bool parsed_start = spinel::ai::json_parse_flat_object(start_raw, start_resp);
    ::close(fd);
    if (!parsed_start || json_field(start_resp, "type") != "success") {
        std::string desc = parsed_start ? json_field(start_resp, "description") : "";
        return {AuthOutcome::ProtocolError, desc.empty() ? "启动桌面会话失败。" : desc};
    }
    return {AuthOutcome::Success, ""};
}

}  // namespace spinel::greeter
