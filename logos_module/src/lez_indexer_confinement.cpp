#include "lez_indexer_confinement.hpp"

#include <nlohmann/json.hpp>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace lez_indexer_confinement {

namespace {

std::atomic<std::uint64_t> g_tmp_counter{0};

bool has_control_or_nul(std::string_view s) noexcept {
    for (const unsigned char c : s) {
        if (c == '\0' || c == '\r' || c == '\n') return true;
    }
    return false;
}

std::string errno_text(const char* op, int err) {
    return std::string(op) + ": " + std::strerror(err);
}

bool write_all(int fd, const char* data, std::size_t len, int& err_out) noexcept {
    std::size_t off = 0;
    while (off < len) {
        const ssize_t n = ::write(fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            err_out = errno;
            return false;
        }
        off += static_cast<std::size_t>(n);
    }
    return true;
}

// Recursively deletes directory `name` inside already-validated directory fd `parent_fd`,
// never following symlinks (inner symlinks are unlinked directly, never descended into).
bool remove_dir_at_nofollow(int parent_fd,
                            const std::string& name,
                            std::uint64_t& removed_entries_out,
                            ConfinementError& err_out) {
    const int dir_fd = ::openat(parent_fd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir_fd < 0) {
        const int e = errno;
        err_out = {e == ELOOP || e == ENOTDIR ? ConfinementErrorKind::InvalidArgument : ConfinementErrorKind::IoError,
                   errno_text("openat", e)};
        return false;
    }

    DIR* dir = ::fdopendir(dir_fd);
    if (dir == nullptr) {
        const int e = errno;
        ::close(dir_fd);
        err_out = {ConfinementErrorKind::IoError, errno_text("fdopendir", e)};
        return false;
    }

    // Collect entry names first so readdir never races with unlinkat mutations.
    std::vector<std::string> entries;
    for (;;) {
        errno = 0;
        struct dirent* ent = ::readdir(dir);
        if (ent == nullptr) {
            if (errno != 0) {
                const int e = errno;
                ::closedir(dir);
                err_out = {ConfinementErrorKind::IoError, errno_text("readdir", e)};
                return false;
            }
            break;
        }
        const std::string_view entry_name(ent->d_name);
        if (entry_name == "." || entry_name == "..") continue;
        entries.emplace_back(entry_name);
    }

    for (const std::string& entry : entries) {
        struct stat st{};
        if (::fstatat(dir_fd, entry.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
            const int e = errno;
            if (e == ENOENT) continue;
            ::closedir(dir);
            err_out = {ConfinementErrorKind::IoError, errno_text("fstatat", e)};
            return false;
        }

        if (S_ISDIR(st.st_mode)) {
            if (!remove_dir_at_nofollow(dir_fd, entry, removed_entries_out, err_out)) {
                ::closedir(dir);
                return false;
            }
        } else {
            if (::unlinkat(dir_fd, entry.c_str(), 0) != 0) {
                const int e = errno;
                if (e != ENOENT) {
                    ::closedir(dir);
                    err_out = {ConfinementErrorKind::IoError, errno_text("unlinkat", e)};
                    return false;
                }
            } else {
                ++removed_entries_out;
            }
        }
    }

    ::closedir(dir);  // also closes dir_fd

    if (::unlinkat(parent_fd, name.c_str(), AT_REMOVEDIR) != 0) {
        const int e = errno;
        if (e != ENOENT) {
            err_out = {ConfinementErrorKind::IoError, errno_text("unlinkat(AT_REMOVEDIR)", e)};
            return false;
        }
        return true;
    }
    ++removed_entries_out;
    return true;
}

}  // namespace

bool is_valid_channel_id(std::string_view channel_id) noexcept {
    if (channel_id.empty() || channel_id.size() > 64u) {
        return false;
    }
    for (const unsigned char c : channel_id) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
                        c == '-';
        if (!ok) return false;
    }
    return true;
}

bool validate_state_dir(std::string_view raw_state_dir,
                        std::filesystem::path& canonical_out,
                        ConfinementError& err_out) {
    err_out = {};
    if (raw_state_dir.empty()) {
        err_out = {ConfinementErrorKind::InvalidArgument, "state_dir is required and must be non-empty"};
        return false;
    }
    if (raw_state_dir.find('\0') != std::string_view::npos) {
        err_out = {ConfinementErrorKind::InvalidArgument, "state_dir must not contain NUL bytes"};
        return false;
    }

    const std::string raw_str(raw_state_dir);
    const std::filesystem::path raw_path(raw_str);
    if (!raw_path.is_absolute()) {
        err_out = {ConfinementErrorKind::InvalidArgument, "state_dir must be an absolute path"};
        return false;
    }

    struct stat st{};
    if (::lstat(raw_str.c_str(), &st) != 0) {
        err_out = {ConfinementErrorKind::InvalidArgument, errno_text("lstat(state_dir)", errno)};
        return false;
    }
    if (S_ISLNK(st.st_mode)) {
        err_out = {ConfinementErrorKind::InvalidArgument, "state_dir must not be a symlink"};
        return false;
    }
    if (!S_ISDIR(st.st_mode)) {
        err_out = {ConfinementErrorKind::InvalidArgument, "state_dir must be an existing directory"};
        return false;
    }

    std::error_code ec;
    std::filesystem::path canon = std::filesystem::canonical(raw_path, ec);
    if (ec || canon.empty()) {
        err_out = {ConfinementErrorKind::InvalidArgument, "failed to canonicalize state_dir: " + ec.message()};
        return false;
    }

    struct stat cst{};
    if (::lstat(canon.c_str(), &cst) != 0 || !S_ISDIR(cst.st_mode)) {
        err_out = {ConfinementErrorKind::InvalidArgument, "canonicalized state_dir is not a directory"};
        return false;
    }

    canonical_out = std::move(canon);
    return true;
}

bool build_structured_config_json(std::string_view channel_id,
                                  std::string_view bedrock_url,
                                  std::optional<std::string_view> polling_interval,
                                  std::optional<bool> allow_chain_reset,
                                  std::string& json_out,
                                  ConfinementError& err_out) {
    err_out = {};
    if (!is_valid_channel_id(channel_id)) {
        err_out = {ConfinementErrorKind::InvalidArgument,
                   "channel_id must match ^[A-Za-z0-9_-]{1,64}$"};
        return false;
    }
    if (bedrock_url.empty() || bedrock_url.size() > 512u || has_control_or_nul(bedrock_url) ||
        !(bedrock_url.starts_with("http://") || bedrock_url.starts_with("https://"))) {
        err_out = {ConfinementErrorKind::InvalidArgument,
                   "bedrock_url must be a valid http:// or https:// URL"};
        return false;
    }

    const std::string_view interval = polling_interval.value_or("1s");
    if (interval.empty() || interval.size() > 64u || has_control_or_nul(interval)) {
        err_out = {ConfinementErrorKind::InvalidArgument,
                   "consensus_info_polling_interval must be a non-empty duration string"};
        return false;
    }

    nlohmann::json cfg = nlohmann::json::object();
    cfg["consensus_info_polling_interval"] = std::string(interval);
    cfg["bedrock_config"] = nlohmann::json{{"addr", std::string(bedrock_url)}};
    cfg["channel_id"] = std::string(channel_id);
    cfg["allow_chain_reset"] = allow_chain_reset.value_or(false);

    json_out = cfg.dump();
    return true;
}

bool validate_raw_config_json(std::string_view config_json,
                              std::string& channel_id_out,
                              std::string& normalized_json_out,
                              ConfinementError& err_out) {
    err_out = {};
    if (config_json.size() < 2u || config_json.size() > 65536u ||
        config_json.find('\0') != std::string_view::npos) {
        err_out = {ConfinementErrorKind::InvalidArgument, "config_json size or NUL check failed"};
        return false;
    }

    const nlohmann::json parsed = nlohmann::json::parse(config_json.begin(), config_json.end(), nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        err_out = {ConfinementErrorKind::InvalidArgument, "config_json must be a JSON object"};
        return false;
    }

    auto ch_it = parsed.find("channel_id");
    if (ch_it == parsed.end() || !ch_it->is_string()) {
        err_out = {ConfinementErrorKind::InvalidArgument, "config_json missing string field channel_id"};
        return false;
    }
    const std::string ch = ch_it->get<std::string>();
    if (!is_valid_channel_id(ch)) {
        err_out = {ConfinementErrorKind::InvalidArgument,
                   "config_json channel_id must match ^[A-Za-z0-9_-]{1,64}$"};
        return false;
    }

    auto bc_it = parsed.find("bedrock_config");
    if (bc_it == parsed.end() || !bc_it->is_object()) {
        err_out = {ConfinementErrorKind::InvalidArgument, "config_json missing object field bedrock_config"};
        return false;
    }
    auto addr_it = bc_it->find("addr");
    if (addr_it == bc_it->end() || !addr_it->is_string()) {
        err_out = {ConfinementErrorKind::InvalidArgument, "config_json missing string field bedrock_config.addr"};
        return false;
    }
    const std::string addr = addr_it->get<std::string>();
    if (addr.empty() || has_control_or_nul(addr) ||
        !(addr.starts_with("http://") || addr.starts_with("https://"))) {
        err_out = {ConfinementErrorKind::InvalidArgument,
                   "config_json bedrock_config.addr must be an http:// or https:// URL"};
        return false;
    }
    auto auth_it = bc_it->find("auth");
    if (auth_it != bc_it->end() && !auth_it->is_null()) {
        err_out = {ConfinementErrorKind::InvalidArgument,
                   "config_json bedrock_config.auth is not permitted on non-sensitive RPC"};
        return false;
    }

    channel_id_out = ch;
    normalized_json_out = parsed.dump();
    return true;
}

bool write_confined_config_file(const std::filesystem::path& state_dir,
                                std::string_view json_content,
                                std::filesystem::path& config_path_out,
                                ConfinementError& err_out) {
    err_out = {};
    const int dir_fd = ::open(state_dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir_fd < 0) {
        const int e = errno;
        err_out = {ConfinementErrorKind::IoError, errno_text("open(state_dir)", e)};
        return false;
    }

    constexpr const char* kConfigName = "indexer_config.json";
    struct stat existing{};
    if (::fstatat(dir_fd, kConfigName, &existing, AT_SYMLINK_NOFOLLOW) == 0) {
        if (S_ISLNK(existing.st_mode) || !S_ISREG(existing.st_mode)) {
            ::close(dir_fd);
            err_out = {ConfinementErrorKind::InvalidArgument,
                       "refusing to overwrite non-regular file or symlink at indexer_config.json"};
            return false;
        }
    } else if (errno != ENOENT) {
        const int e = errno;
        ::close(dir_fd);
        err_out = {ConfinementErrorKind::IoError, errno_text("fstatat(indexer_config.json)", e)};
        return false;
    }

    const std::uint64_t seq = g_tmp_counter.fetch_add(1u, std::memory_order_relaxed);
    const std::string tmp_name =
        ".indexer_config.json.tmp." + std::to_string(static_cast<long long>(::getpid())) + "." + std::to_string(seq);

    const int tmp_fd = ::openat(dir_fd, tmp_name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (tmp_fd < 0) {
        const int e = errno;
        ::close(dir_fd);
        err_out = {ConfinementErrorKind::IoError, errno_text("openat(tmp config)", e)};
        return false;
    }

    if (::fchmod(tmp_fd, 0600) != 0) {
        const int e = errno;
        ::close(tmp_fd);
        ::unlinkat(dir_fd, tmp_name.c_str(), 0);
        ::close(dir_fd);
        err_out = {ConfinementErrorKind::IoError, errno_text("fchmod(0600)", e)};
        return false;
    }

    int write_err = 0;
    if (!write_all(tmp_fd, json_content.data(), json_content.size(), write_err)) {
        ::close(tmp_fd);
        ::unlinkat(dir_fd, tmp_name.c_str(), 0);
        ::close(dir_fd);
        err_out = {ConfinementErrorKind::IoError, errno_text("write(tmp config)", write_err)};
        return false;
    }

    (void)::fsync(tmp_fd);
    if (::close(tmp_fd) != 0) {
        const int e = errno;
        ::unlinkat(dir_fd, tmp_name.c_str(), 0);
        ::close(dir_fd);
        err_out = {ConfinementErrorKind::IoError, errno_text("close(tmp config)", e)};
        return false;
    }

    if (::renameat(dir_fd, tmp_name.c_str(), dir_fd, kConfigName) != 0) {
        const int e = errno;
        ::unlinkat(dir_fd, tmp_name.c_str(), 0);
        ::close(dir_fd);
        err_out = {ConfinementErrorKind::IoError, errno_text("renameat(indexer_config.json)", e)};
        return false;
    }

    ::close(dir_fd);
    config_path_out = state_dir / kConfigName;
    return true;
}

bool resolve_confined_rocksdb_dir(const std::filesystem::path& state_dir,
                                  std::string_view channel_id,
                                  std::filesystem::path& target_out,
                                  ConfinementError& err_out) {
    err_out = {};
    if (!is_valid_channel_id(channel_id)) {
        err_out = {ConfinementErrorKind::InvalidArgument,
                   "channel_id must match ^[A-Za-z0-9_-]{1,64}$"};
        return false;
    }

    const std::string dirname = "rocksdb-" + std::string(channel_id);
    const std::filesystem::path candidate = state_dir / dirname;
    if (candidate.parent_path() != state_dir || candidate.filename() != dirname) {
        err_out = {ConfinementErrorKind::InvalidArgument, "resolved storage path escapes state_dir"};
        return false;
    }

    target_out = candidate;
    return true;
}

bool remove_confined_rocksdb_dir(const std::filesystem::path& state_dir,
                                 std::string_view channel_id,
                                 std::uint64_t& removed_entries_out,
                                 ConfinementError& err_out) {
    removed_entries_out = 0u;
    err_out = {};

    std::filesystem::path target;
    if (!resolve_confined_rocksdb_dir(state_dir, channel_id, target, err_out)) {
        return false;
    }

    const int dir_fd = ::open(state_dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir_fd < 0) {
        const int e = errno;
        err_out = {ConfinementErrorKind::IoError, errno_text("open(state_dir)", e)};
        return false;
    }

    const std::string name = target.filename().string();
    struct stat st{};
    if (::fstatat(dir_fd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
        const int e = errno;
        ::close(dir_fd);
        if (e == ENOENT) {
            return true;  // nothing to wipe
        }
        err_out = {ConfinementErrorKind::IoError, errno_text("fstatat(rocksdb dir)", e)};
        return false;
    }

    if (S_ISLNK(st.st_mode)) {
        ::close(dir_fd);
        err_out = {ConfinementErrorKind::InvalidArgument, "refusing to wipe symlink at rocksdb storage path"};
        return false;
    }
    if (!S_ISDIR(st.st_mode)) {
        ::close(dir_fd);
        err_out = {ConfinementErrorKind::InvalidArgument, "refusing to wipe non-directory at rocksdb storage path"};
        return false;
    }

    const bool ok = remove_dir_at_nofollow(dir_fd, name, removed_entries_out, err_out);
    ::close(dir_fd);
    return ok;
}

}  // namespace lez_indexer_confinement
