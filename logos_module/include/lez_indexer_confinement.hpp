#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace lez_indexer_confinement {

enum class ConfinementErrorKind {
    None,
    InvalidArgument,
    IoError,
};

struct ConfinementError {
    ConfinementErrorKind kind = ConfinementErrorKind::None;
    std::string detail;
};

// Strict `^[A-Za-z0-9_-]{1,64}$` validation (LZ-C4): rejects `/`, `\`, `.`, `..`,
// NUL bytes, whitespace, empty strings, and strings longer than 64 bytes.
bool is_valid_channel_id(std::string_view channel_id) noexcept;

// Validates and canonicalizes the host-provided `init.state_dir` (must be non-empty,
// absolute, contain no NUL bytes, exist as a real directory, and NOT be a symlink).
bool validate_state_dir(std::string_view raw_state_dir,
                        std::filesystem::path& canonical_out,
                        ConfinementError& err_out);

// Builds a normalized LEZ v0.3.1 `IndexerConfig` JSON object from structured fields.
bool build_structured_config_json(std::string_view channel_id,
                                  std::string_view bedrock_url,
                                  std::optional<std::string_view> polling_interval,
                                  std::optional<bool> allow_chain_reset,
                                  std::string& json_out,
                                  ConfinementError& err_out);

// Validates a caller-supplied JSON string representing a LEZ v0.3.1 `IndexerConfig`,
// extracting and validating `channel_id` against `^[A-Za-z0-9_-]{1,64}$`.
bool validate_raw_config_json(std::string_view config_json,
                              std::string& channel_id_out,
                              std::string& normalized_json_out,
                              ConfinementError& err_out);

// Atomically writes `<state_dir>/indexer_config.json` with mode 0600, refusing symlinks.
bool write_confined_config_file(const std::filesystem::path& state_dir,
                                std::string_view json_content,
                                std::filesystem::path& config_path_out,
                                ConfinementError& err_out);

// Resolves `<state_dir>/rocksdb-<channel_id>` after validating `channel_id`.
bool resolve_confined_rocksdb_dir(const std::filesystem::path& state_dir,
                                  std::string_view channel_id,
                                  std::filesystem::path& target_out,
                                  ConfinementError& err_out);

// Confines deletion strictly to `<state_dir>/rocksdb-<channel_id>` using `openat`/
// `fstatat(AT_SYMLINK_NOFOLLOW)`/`unlinkat` so symlinks are never followed and
// sibling files/directories inside `<state_dir>` or outside it are never touched.
bool remove_confined_rocksdb_dir(const std::filesystem::path& state_dir,
                                 std::string_view channel_id,
                                 std::uint64_t& removed_entries_out,
                                 ConfinementError& err_out);

}  // namespace lez_indexer_confinement
