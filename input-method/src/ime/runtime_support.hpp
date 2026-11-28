#pragma once

#include <filesystem>
#include <streambuf>

namespace spinel::ime {

// One supervisor owns all log writes, including its worker's merged output.
// No periodic polling, helper process, or external logrotate dependency.
class SessionLog : public std::streambuf {
public:
    static constexpr std::size_t limit = 1024 * 1024;
    explicit SessionLog(const std::filesystem::path &path);
    ~SessionLog() override;
private:
    std::filesystem::path path_;
    int fd_ = -1;
    std::size_t size_ = 0;
    void open();
    void rotate();
    std::streamsize xsputn(const char *data, std::streamsize size) override;
    int_type overflow(int_type value) override;
};

// Optional standard freedesktop notification. Never starts a desktop component;
// connection, delivery and cancellation share a one-second deadline.
void notify_input_failure();

}  // namespace spinel::ime
