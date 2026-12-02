#pragma once

#include <string>
#include <vector>

namespace spinel::greeter {

struct LoginUser {
    std::string username;
    std::string display_name;
    unsigned int uid = 0;
};

enum class AuthOutcome {
    Success,
    AuthFailed,
    ProtocolError,
};

struct AuthResult {
    AuthOutcome outcome = AuthOutcome::ProtocolError;
    std::string message;
};

/// Enumerate interactive local desktop users from the system passwd database.
std::vector<LoginUser> list_login_users();

/// Authenticate `username` with `password` over a `greetd` UNIX socket and launch `session_cmd`.
AuthResult authenticate_and_start_session(const std::string &socket_path,
                                          const std::string &username,
                                          const std::string &password,
                                          const std::vector<std::string> &session_cmd);

}  // namespace spinel::greeter
