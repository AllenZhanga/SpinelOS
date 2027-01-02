#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace spinel::ime {

struct LearnedWord { std::string text; std::uint32_t count; std::uint64_t sequence; };
struct UserDictionaryLoad { bool ok = false; bool recovered_tail = false; std::string error; };

// One service owns the lock and publishes learning updates on its event thread.
// Without open(), the same API provides an in-memory dictionary for tests.
class UserDictionary {
public:
    UserDictionary() = default;
    ~UserDictionary();
    UserDictionary(const UserDictionary &) = delete;
    UserDictionary &operator=(const UserDictionary &) = delete;
    UserDictionaryLoad open(const std::filesystem::path &path);
    bool record(std::string_view query, std::string_view text, std::string &error);
    bool record_many(std::string_view query, std::string_view text, std::uint32_t count, std::string &error);
    bool undo(std::string_view query, std::string_view text, std::string &error);
    bool compact(std::string &error);
    bool clear(std::string &error);
    std::vector<LearnedWord> lookup(std::string_view query) const;
    std::size_t size() const { return entries_; }

private:
    struct Usage { std::uint32_t count; std::uint64_t sequence; };
    using Words = std::unordered_map<std::string, Usage>;
    using Entries = std::unordered_map<std::string, Words>;
    bool change(std::string_view query, std::string_view text, bool remove, std::uint32_t count, std::string &error);
    void apply(const std::string &query, const std::string &text, Usage usage);
    void swap(UserDictionary &other);
    bool identify_file(std::string &error);
    Entries words_;
    std::filesystem::path path_;
    std::size_t entries_ = 0, bytes_ = 0, compact_after_ = 4 * 1024 * 1024;
    std::uint64_t sequence_ = 0;
    std::uint64_t device_ = 0, inode_ = 0;
    int lock_fd_ = -1;
    std::chrono::steady_clock::time_point last_sync_{};
    bool pending_sync_ = false;
};

}  // namespace spinel::ime
