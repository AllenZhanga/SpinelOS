#include "user_dictionary.hpp"
#include "dictionary.hpp"
#include "storage.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <limits>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace spinel::ime {
namespace {

using namespace storage;
constexpr std::size_t header_size = 24, record_header = 24, max_file_size = 64 * 1024 * 1024;
constexpr std::size_t max_entries = 50000, max_words_per_query = 64;
constexpr std::array<std::uint8_t, 8> magic = {'S', 'P', 'N', 'U', 'S', 'R', '0', '1'};

std::string normalized_query(std::string_view raw) {
    const auto input = parse_pinyin_input(raw);
    if (!input) return {};
    std::string result;
    for (std::size_t i = 0; i < input->letters.size(); ++i) {
        if (std::binary_search(input->boundaries.begin(), input->boundaries.end(), i)) result += '\'';
        result += input->letters[i];
    }
    if (!input->boundaries.empty() && input->boundaries.back() == input->letters.size()) result += '\'';
    return result;
}

Bytes file_header(std::uint64_t sequence) {
    Bytes data(header_size);
    std::copy(magic.begin(), magic.end(), data.begin());
    put32(data, 8, 1);
    put32(data, 12, header_size);
    put64(data, 16, sequence);
    return data;
}

Bytes record_bytes(std::string_view query, std::string_view text, std::uint32_t count, std::uint64_t sequence) {
    Bytes data(8 + record_header);
    put32(data, 0, static_cast<std::uint32_t>(record_header + query.size() + text.size()));
    put32(data, 8, static_cast<std::uint32_t>(query.size()));
    put32(data, 12, static_cast<std::uint32_t>(text.size()));
    put32(data, 16, count);
    put64(data, 24, sequence);
    data.insert(data.end(), query.begin(), query.end());
    data.insert(data.end(), text.begin(), text.end());
    put32(data, 4, crc32(std::span(data).subspan(8)));
    return data;
}

}  // namespace

UserDictionary::~UserDictionary() {
    if (pending_sync_ && !path_.empty()) {
        const int fd = ::open(path_.c_str(), O_WRONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd >= 0) {
            (void)::fdatasync(fd);
            ::close(fd);
        }
    }
    if (lock_fd_ >= 0) close(lock_fd_);
}

void UserDictionary::swap(UserDictionary &other) {
    words_.swap(other.words_);
    path_.swap(other.path_);
    std::swap(entries_, other.entries_);
    std::swap(bytes_, other.bytes_);
    std::swap(compact_after_, other.compact_after_);
    std::swap(sequence_, other.sequence_);
    std::swap(device_, other.device_);
    std::swap(inode_, other.inode_);
    std::swap(lock_fd_, other.lock_fd_);
    std::swap(last_sync_, other.last_sync_);
    std::swap(pending_sync_, other.pending_sync_);
}

bool UserDictionary::identify_file(std::string &error) {
    struct stat info{};
    if (lstat(path_.c_str(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != getuid()) {
        error = "cannot identify personal dictionary file";
        return false;
    }
    device_ = static_cast<std::uint64_t>(info.st_dev);
    inode_ = static_cast<std::uint64_t>(info.st_ino);
    return true;
}

void UserDictionary::apply(const std::string &query, const std::string &text, Usage usage) {
    if (usage.count) {
        auto &words = words_[query];
        if (!words.contains(text)) ++entries_;
        words[text] = usage;
    } else {
        const auto words = words_.find(query);
        if (words != words_.end()) {
            entries_ -= words->second.erase(text);
            if (words->second.empty()) words_.erase(words);
        }
    }
    sequence_ = std::max(sequence_, usage.sequence);
}

UserDictionaryLoad UserDictionary::open(const std::filesystem::path &path) {
    UserDictionaryLoad result;
    UserDictionary next;
    next.path_ = path;
    const auto fail = [&](std::string error) { result.error = std::move(error); return result; };
    std::error_code ec;
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) return fail(ec.message());
    const auto lock_path = path.string() + ".lock";
    next.lock_fd_ = ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    struct stat info{};
    if (next.lock_fd_ < 0 || fstat(next.lock_fd_, &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != getuid()) {
        return fail("cannot open personal dictionary lock");
    }
    if (flock(next.lock_fd_, LOCK_EX | LOCK_NB) != 0) return fail("personal dictionary is already in use");
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0 && errno == ENOENT) {
        const auto header = file_header(0);
        if (!atomic_write(path, header, result.error)) return result;
        next.bytes_ = header.size();
    } else {
        if (fd < 0) return fail(std::strerror(errno));
        if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != getuid() ||
            info.st_size < static_cast<off_t>(header_size) || info.st_size > static_cast<off_t>(max_file_size)) {
            close(fd);
            return fail("invalid personal dictionary file type or size");
        }
        Bytes data(static_cast<std::size_t>(info.st_size));
        std::size_t received = 0;
        while (received < data.size()) {
            const auto count = read(fd, data.data() + received, data.size() - received);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) { close(fd); return fail("cannot read personal dictionary"); }
            received += static_cast<std::size_t>(count);
        }
        close(fd);
        if (!std::equal(magic.begin(), magic.end(), data.begin()) || get32(data.data() + 8) != 1 ||
            get32(data.data() + 12) != header_size) return fail("unsupported personal dictionary header");
        next.sequence_ = get64(data.data() + 16);
        std::size_t offset = header_size;
        while (offset < data.size()) {
            if (data.size() - offset < 8) break;
            const std::size_t length = get32(data.data() + offset);
            if (length < record_header || length > record_header + max_input_bytes + 256 || length > data.size() - offset - 8) break;
            const auto body = std::span(data).subspan(offset + 8, length);
            if (crc32(body) != get32(data.data() + offset + 4)) break;
            const std::size_t query_size = get32(body.data()), text_size = get32(body.data() + 4);
            if (query_size > max_input_bytes || text_size > 256 || query_size + text_size != length - record_header ||
                get32(body.data() + 12) != 0) break;
            const std::string query(reinterpret_cast<const char *>(body.data() + record_header), query_size);
            const std::string text(reinterpret_cast<const char *>(body.data() + record_header + query_size), text_size);
            if (normalized_query(query) != query || query.empty() || !valid_dictionary_text(text)) break;
            const Usage usage{get32(body.data() + 8), get64(body.data() + 16)};
            if (usage.sequence == 0) break;
            next.apply(query, text, usage);
            const auto words = next.words_.find(query);
            if (next.entries_ > max_entries || (words != next.words_.end() && words->second.size() > max_words_per_query)) {
                return fail("personal dictionary capacity exceeded");
            }
            offset += 8 + length;
        }
        if (offset != data.size()) {
            // Keep the original bytes for diagnosis before discarding an
            // incomplete/corrupt suffix. No invalid record is applied.
            if (!atomic_write(path.string() + ".recovered", data, result.error) ||
                !atomic_write(path, std::span(data).first(offset), result.error)) return result;
            result.recovered_tail = true;
        }
        next.bytes_ = offset;
        next.compact_after_ = std::max(next.compact_after_, next.bytes_ * 2);
    }
    if (!next.identify_file(result.error)) return result;
    swap(next);
    result.ok = true;
    return result;
}

std::vector<LearnedWord> UserDictionary::lookup(std::string_view query) const {
    std::vector<LearnedWord> result;
    const auto found = words_.find(normalized_query(query));
    if (found == words_.end()) return result;
    for (const auto &[text, usage] : found->second) result.push_back({text, usage.count, usage.sequence});
    std::sort(result.begin(), result.end(), [](const LearnedWord &a, const LearnedWord &b) {
        if (a.count != b.count) return a.count > b.count;
        if (a.sequence != b.sequence) return a.sequence > b.sequence;
        return a.text < b.text;
    });
    return result;
}

bool UserDictionary::change(std::string_view raw, std::string_view text, bool remove, std::uint32_t count, std::string &error) {
    const auto query = normalized_query(raw);
    if (!count || query.empty() || query.size() > max_input_bytes || !valid_dictionary_text(text)) { error = "invalid learning input"; return false; }
    const std::string word(text);
    const auto found = words_.find(query);
    Usage usage{};
    if (found != words_.end()) {
        const auto previous = found->second.find(word);
        if (previous != found->second.end()) usage = previous->second;
    }
    if (remove && usage.count == 0) { error = "no learning record to undo"; return false; }
    if (!remove && usage.count == 0 && (entries_ >= max_entries ||
        (found != words_.end() && found->second.size() >= max_words_per_query))) { error = "personal dictionary is full"; return false; }
    if (sequence_ == std::numeric_limits<std::uint64_t>::max()) { error = "personal dictionary sequence exhausted"; return false; }
    if (remove) --usage.count;
    else usage.count = static_cast<std::uint32_t>(std::min<std::uint64_t>(std::numeric_limits<std::uint32_t>::max(),
        static_cast<std::uint64_t>(usage.count) + count));
    usage.sequence = sequence_ + 1;
    const auto record = record_bytes(query, text, usage.count, usage.sequence);
    if (!path_.empty()) {
        if (bytes_ + record.size() > max_file_size && !compact(error)) return false;
        if (bytes_ + record.size() > max_file_size) { error = "personal dictionary file is full"; return false; }
        const int fd = ::open(path_.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) { error = std::strerror(errno); return false; }
        struct stat info{};
        if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || static_cast<std::size_t>(info.st_size) != bytes_ ||
            static_cast<std::uint64_t>(info.st_dev) != device_ || static_cast<std::uint64_t>(info.st_ino) != inode_) {
            close(fd); error = "personal dictionary changed outside the input service"; return false;
        }
        std::size_t offset = 0;
        bool ok = true;
        while (offset < record.size()) {
            const auto count = write(fd, record.data() + offset, record.size() - offset);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) { ok = false; break; }
            offset += static_cast<std::size_t>(count);
        }
        if (ok) {
            const auto now = std::chrono::steady_clock::now();
            if (last_sync_ == std::chrono::steady_clock::time_point{} ||
                now - last_sync_ >= std::chrono::seconds(5)) {
                ok = fdatasync(fd) == 0;
                if (ok) {
                    last_sync_ = now;
                    pending_sync_ = false;
                }
            } else {
                pending_sync_ = true;
            }
        }
        if (!ok) {
            error = std::strerror(errno);
            if (ftruncate(fd, static_cast<off_t>(bytes_)) != 0) error += "; cannot truncate incomplete record";
        }
        close(fd);
        if (!ok) return false;
        bytes_ += record.size();
    }
    apply(query, word, usage);
    // Compaction failure leaves the complete append log usable.
    if (!path_.empty() && bytes_ >= compact_after_) { std::string ignored; compact(ignored); }
    return true;
}

bool UserDictionary::record(std::string_view query, std::string_view text, std::string &error) { return change(query, text, false, 1, error); }
bool UserDictionary::record_many(std::string_view query, std::string_view text, std::uint32_t count, std::string &error) { return change(query, text, false, count, error); }
bool UserDictionary::undo(std::string_view query, std::string_view text, std::string &error) { return change(query, text, true, 1, error); }

bool UserDictionary::compact(std::string &error) {
    if (path_.empty()) return true;
    auto data = file_header(sequence_);
    // Deterministic snapshots make recovery artifacts and tests inspectable.
    std::vector<std::string> queries;
    for (const auto &[query, words] : words_) if (!words.empty()) queries.push_back(query);
    std::sort(queries.begin(), queries.end());
    for (const auto &query : queries) {
        for (const auto &entry : lookup(query)) {
            const auto record = record_bytes(query, entry.text, entry.count, entry.sequence);
            data.insert(data.end(), record.begin(), record.end());
        }
    }
    if (!atomic_write(path_, data, error)) return false;
    bytes_ = data.size();
    last_sync_ = std::chrono::steady_clock::now();
    pending_sync_ = false;
    compact_after_ = std::max<std::size_t>(4 * 1024 * 1024, bytes_ * 2);
    return identify_file(error);
}

bool UserDictionary::clear(std::string &error) {
    if (!path_.empty()) {
        const auto header = file_header(sequence_);
        if (!atomic_write(path_, header, error)) return false;
        bytes_ = header.size();
        last_sync_ = std::chrono::steady_clock::now();
        pending_sync_ = false;
        if (!identify_file(error)) return false;
    }
    words_.clear();
    entries_ = 0;
    return true;
}

}  // namespace spinel::ime
