// lez_indexer_logos.cpp: Logos Core C++20 module implementation for `lez_indexer_module`.
//
// Wraps LEZ v0.3.1 (`1a003bfbfb89fcf987f62975cd08a401169e1b8c`) `indexer_ffi` and reuses
// upstream `../src/lez_ffi_marshalling.{h,cpp}` without modifying any file outside `logos_module/`.
//
// Mandatory security & lifecycle invariants (`LZ-C4`, `[G111]`):
//   - Placement: `process`; enforces one live module instance per process (`[G111]`).
//   - Requires a valid, non-symlink, absolute `init.state_dir` at `_MODULE_init`.
//   - Never accepts a caller-supplied filesystem path (`config_path`); writes validated
//     indexer JSON strictly to `<state_dir>/indexer_config.json` (mode 0600, atomic, no symlinks).
//   - Validates `channel_id` against `^[A-Za-z0-9_-]{1,64}$` and confines `reset_storage`
//     strictly to `<state_dir>/rocksdb-<channel_id>` using symlink-refusing `openat`/`unlinkat`.
//   - Cleanly stops any running `IndexerServiceFFI*` during `_MODULE_destroy` before teardown returns.

#include "lez_indexer_module.hpp"
#include "lez_indexer_confinement.hpp"

#include "lez_ffi_marshalling.h"
#include <indexer_ffi.h>

#include <atomic>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>

namespace {

using namespace logos::sdk;
using logos::module::LezIndexerModuleBase;

constexpr std::size_t kMaxAccountBytes = 1048576u;
constexpr std::size_t kMaxBlockBytes = 4194304u;
constexpr std::size_t kMaxTxBytes = 4194304u;
constexpr std::size_t kMaxStatusBytes = 65536u;
constexpr std::size_t kMaxDetailBytes = 256u;

// [G111] One live instance per process.
std::atomic<bool> g_instance_active{false};

std::string clamp_detail(std::string s) {
    if (s.size() > kMaxDetailBytes) {
        s.resize(kMaxDetailBytes);
    }
    return s;
}

::lez_indexer::Failure make_failure(::lez_indexer::Failure_code code,
                                    std::string detail = {},
                                    std::optional<std::int64_t> op_status = std::nullopt) {
    ::lez_indexer::Failure f;
    f.code = code;
    f.operation_status = op_status;
    if (!detail.empty()) {
        f.detail = clamp_detail(std::move(detail));
    }
    return f;
}

::lez_indexer::Failure from_confinement_error(const lez_indexer_confinement::ConfinementError& err) {
    const auto code = (err.kind == lez_indexer_confinement::ConfinementErrorKind::InvalidArgument)
                          ? ::lez_indexer::Failure_code::Invalid_argument
                          : ::lez_indexer::Failure_code::Io_error;
    return make_failure(code, err.detail);
}

bool parse_u64_strict(std::string_view sv, std::uint64_t& out) noexcept {
    if (sv.empty()) return false;
    for (const unsigned char c : sv) {
        if (c < '0' || c > '9') return false;
    }
    std::uint64_t val = 0;
    const char* begin = sv.data();
    const char* end = sv.data() + sv.size();
    const auto [ptr, ec] = std::from_chars(begin, end, val, 10);
    if (ec != std::errc{} || ptr != end) return false;
    out = val;
    return true;
}

template <class Resp, class FailArm>
Resp fail_resp(::lez_indexer::Failure f) {
    Resp resp;
    FailArm arm;
    arm.failure = std::move(f);
    resp.arm = std::move(arm);
    return resp;
}

class LezIndexerModule final : public LezIndexerModuleBase {
public:
    explicit LezIndexerModule(std::filesystem::path state_dir) noexcept
        : state_dir_(std::move(state_dir)), owns_slot_(true) {}

    ~LezIndexerModule() override {
        teardown_and_release_slot();
    }

    void destroy() noexcept override {
        teardown_and_release_slot();
    }

    Result<::lez_indexer::Start_indexer_response> start_indexer(
        Invocation&, const ::lez_indexer::Start_indexer_request& req) override {
        std::lock_guard<std::mutex> lock(mu_);
        if (stopping_.load(std::memory_order_acquire)) {
            return fail_resp<::lez_indexer::Start_indexer_response,
                             ::lez_indexer::Start_indexer_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Stopping, "module is shutting down"));
        }

        if (indexer_ != nullptr) {
            ::lez_indexer::Start_indexer_response resp;
            ::lez_indexer::Start_indexer_response_AR_Ok ok;
            ok.already_running = true;
            resp.arm = ok;
            return resp;
        }

        std::string config_json;
        lez_indexer_confinement::ConfinementError cerr;
        if (const auto* structured =
                std::get_if<::lez_indexer::Start_indexer_request_AR_Map_bedrock_url_channel_id>(&req.arm)) {
            std::optional<std::string_view> interval;
            if (structured->consensus_info_polling_interval.has_value()) {
                interval = std::string_view(*structured->consensus_info_polling_interval);
            }
            if (!lez_indexer_confinement::build_structured_config_json(
                    structured->channel_id,
                    structured->bedrock_url,
                    interval,
                    structured->allow_chain_reset,
                    config_json,
                    cerr)) {
                return fail_resp<::lez_indexer::Start_indexer_response,
                                 ::lez_indexer::Start_indexer_response_AR_Map_failure>(
                    from_confinement_error(cerr));
            }
        } else if (const auto* raw = std::get_if<::lez_indexer::Start_indexer_request_AR_Map_config_json>(&req.arm)) {
            std::string extracted_channel_id;
            if (!lez_indexer_confinement::validate_raw_config_json(
                    raw->config_json, extracted_channel_id, config_json, cerr)) {
                return fail_resp<::lez_indexer::Start_indexer_response,
                                 ::lez_indexer::Start_indexer_response_AR_Map_failure>(
                    from_confinement_error(cerr));
            }
        } else {
            return fail_resp<::lez_indexer::Start_indexer_response,
                             ::lez_indexer::Start_indexer_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Invalid_argument, "unknown start_indexer request variant"));
        }

        std::filesystem::path config_path;
        if (!lez_indexer_confinement::write_confined_config_file(state_dir_, config_json, config_path, cerr)) {
            return fail_resp<::lez_indexer::Start_indexer_response,
                             ::lez_indexer::Start_indexer_response_AR_Map_failure>(
                from_confinement_error(cerr));
        }

        const std::string cfg_str = config_path.string();
        const std::string dir_str = state_dir_.string();
        const InitializedIndexerServiceFFIResult res = ::start_indexer(nullptr, cfg_str.c_str(), dir_str.c_str());
        if (res.error != Ok || res.value == nullptr) {
            const auto op = static_cast<std::int64_t>(res.error);
            return fail_resp<::lez_indexer::Start_indexer_response,
                             ::lez_indexer::Start_indexer_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Ffi_error,
                             "indexer_ffi start_indexer failed",
                             op));
        }

        indexer_ = res.value;
        ::lez_indexer::Start_indexer_response resp;
        ::lez_indexer::Start_indexer_response_AR_Ok ok;
        ok.already_running = false;
        resp.arm = ok;
        return resp;
    }

    Result<::lez_indexer::Stop_indexer_response> stop_indexer(
        Invocation&, const ::lez_indexer::Stop_indexer_request&) override {
        std::lock_guard<std::mutex> lock(mu_);
        if (indexer_ == nullptr) {
            ::lez_indexer::Stop_indexer_response resp;
            ::lez_indexer::Stop_indexer_response_AR_Ok ok;
            ok.was_running = false;
            resp.arm = ok;
            return resp;
        }

        IndexerServiceFFI* h = std::exchange(indexer_, nullptr);
        const OperationStatus st = ::stop_indexer(h);
        if (st != Ok) {
            return fail_resp<::lez_indexer::Stop_indexer_response,
                             ::lez_indexer::Stop_indexer_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Ffi_error,
                             "indexer_ffi stop_indexer failed",
                             static_cast<std::int64_t>(st)));
        }

        ::lez_indexer::Stop_indexer_response resp;
        ::lez_indexer::Stop_indexer_response_AR_Ok ok;
        ok.was_running = true;
        resp.arm = ok;
        return resp;
    }

    Result<::lez_indexer::Reset_storage_response> reset_storage(
        Invocation&, const ::lez_indexer::Reset_storage_request& req) override {
        std::lock_guard<std::mutex> lock(mu_);
        if (stopping_.load(std::memory_order_acquire)) {
            return fail_resp<::lez_indexer::Reset_storage_response,
                             ::lez_indexer::Reset_storage_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Stopping, "module is shutting down"));
        }

        // Validate channel_id BEFORE stopping a running indexer so an invalid request
        // cannot disrupt a live service.
        if (!lez_indexer_confinement::is_valid_channel_id(req.channel_id)) {
            return fail_resp<::lez_indexer::Reset_storage_response,
                             ::lez_indexer::Reset_storage_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Invalid_argument,
                             "channel_id must match ^[A-Za-z0-9_-]{1,64}$"));
        }

        if (indexer_ != nullptr) {
            IndexerServiceFFI* h = std::exchange(indexer_, nullptr);
            const OperationStatus st = ::stop_indexer(h);
            if (st != Ok) {
                return fail_resp<::lez_indexer::Reset_storage_response,
                                 ::lez_indexer::Reset_storage_response_AR_Map_failure>(
                    make_failure(::lez_indexer::Failure_code::Ffi_error,
                                 "failed to stop indexer before wiping storage",
                                 static_cast<std::int64_t>(st)));
            }
        }

        std::uint64_t removed = 0;
        lez_indexer_confinement::ConfinementError cerr;
        if (!lez_indexer_confinement::remove_confined_rocksdb_dir(state_dir_, req.channel_id, removed, cerr)) {
            return fail_resp<::lez_indexer::Reset_storage_response,
                             ::lez_indexer::Reset_storage_response_AR_Map_failure>(
                from_confinement_error(cerr));
        }

        ::lez_indexer::Reset_storage_response resp;
        ::lez_indexer::Reset_storage_response_AR_Ok ok;
        ok.removed_entries = removed;
        resp.arm = ok;
        return resp;
    }

    Result<::lez_indexer::Get_account_response> get_account(
        Invocation&, const ::lez_indexer::Get_account_request& req) override {
        std::lock_guard<std::mutex> lock(mu_);
        if (auto err = check_ready()) {
            return fail_resp<::lez_indexer::Get_account_response,
                             ::lez_indexer::Get_account_response_AR_Map_failure>(std::move(*err));
        }

        FfiAccountId id{};
        if (!marshalling::accountStrToBytes32(req.account_id, &id)) {
            return fail_resp<::lez_indexer::Get_account_response,
                             ::lez_indexer::Get_account_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Invalid_argument,
                             "invalid account_id (need Base58 or 32-byte hex)"));
        }

        const PointerResult_FfiAccount__OperationStatus res = ::query_account(indexer_, id);
        if (res.error != Ok || res.value == nullptr) {
            return fail_resp<::lez_indexer::Get_account_response,
                             ::lez_indexer::Get_account_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Ffi_error,
                             "query_account failed",
                             static_cast<std::int64_t>(res.error)));
        }

        std::string out = marshalling::jsonToCompactString(marshalling::ffiAccountToJson(*res.value));
        ::free_ffi_account(res.value);
        if (out.empty() || out.size() > kMaxAccountBytes) {
            return fail_resp<::lez_indexer::Get_account_response,
                             ::lez_indexer::Get_account_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Too_large, "account JSON exceeds size limit"));
        }

        ::lez_indexer::Get_account_response resp;
        resp.arm = ::lez_indexer::Get_account_response_AR_Map_value{std::move(out)};
        return resp;
    }

    Result<::lez_indexer::Get_block_by_id_response> get_block_by_id(
        Invocation&, const ::lez_indexer::Get_block_by_id_request& req) override {
        std::lock_guard<std::mutex> lock(mu_);
        if (auto err = check_ready()) {
            return fail_resp<::lez_indexer::Get_block_by_id_response,
                             ::lez_indexer::Get_block_by_id_response_AR_Map_failure>(std::move(*err));
        }

        std::uint64_t block_id = 0;
        if (!parse_u64_strict(req.block_id, block_id)) {
            return fail_resp<::lez_indexer::Get_block_by_id_response,
                             ::lez_indexer::Get_block_by_id_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Invalid_argument, "invalid decimal block_id"));
        }

        const PointerResult_FfiBlockOpt__OperationStatus res = ::query_block(indexer_, block_id);
        if (res.error != Ok || res.value == nullptr) {
            return fail_resp<::lez_indexer::Get_block_by_id_response,
                             ::lez_indexer::Get_block_by_id_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Ffi_error,
                             "query_block failed",
                             static_cast<std::int64_t>(res.error)));
        }

        std::string out;
        if (res.value->is_some && res.value->value != nullptr) {
            out = marshalling::jsonToCompactString(marshalling::ffiBlockToJson(*res.value->value));
        }
        ::free_ffi_block_opt(res.value);

        if (out.empty()) {
            return fail_resp<::lez_indexer::Get_block_by_id_response,
                             ::lez_indexer::Get_block_by_id_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Not_found, "block not found"));
        }
        if (out.size() > kMaxBlockBytes) {
            return fail_resp<::lez_indexer::Get_block_by_id_response,
                             ::lez_indexer::Get_block_by_id_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Too_large, "block JSON exceeds size limit"));
        }

        ::lez_indexer::Get_block_by_id_response resp;
        resp.arm = ::lez_indexer::Get_block_by_id_response_AR_Map_value{std::move(out)};
        return resp;
    }

    Result<::lez_indexer::Get_block_by_hash_response> get_block_by_hash(
        Invocation&, const ::lez_indexer::Get_block_by_hash_request& req) override {
        std::lock_guard<std::mutex> lock(mu_);
        if (auto err = check_ready()) {
            return fail_resp<::lez_indexer::Get_block_by_hash_response,
                             ::lez_indexer::Get_block_by_hash_response_AR_Map_failure>(std::move(*err));
        }

        FfiHashType h{};
        if (!marshalling::hexToBytes32(req.hash, &h)) {
            return fail_resp<::lez_indexer::Get_block_by_hash_response,
                             ::lez_indexer::Get_block_by_hash_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Invalid_argument, "invalid hash (need 32-byte hex)"));
        }

        const PointerResult_FfiBlockOpt__OperationStatus res = ::query_block_by_hash(indexer_, h);
        if (res.error != Ok || res.value == nullptr) {
            return fail_resp<::lez_indexer::Get_block_by_hash_response,
                             ::lez_indexer::Get_block_by_hash_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Ffi_error,
                             "query_block_by_hash failed",
                             static_cast<std::int64_t>(res.error)));
        }

        std::string out;
        if (res.value->is_some && res.value->value != nullptr) {
            out = marshalling::jsonToCompactString(marshalling::ffiBlockToJson(*res.value->value));
        }
        ::free_ffi_block_opt(res.value);

        if (out.empty()) {
            return fail_resp<::lez_indexer::Get_block_by_hash_response,
                             ::lez_indexer::Get_block_by_hash_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Not_found, "block not found"));
        }
        if (out.size() > kMaxBlockBytes) {
            return fail_resp<::lez_indexer::Get_block_by_hash_response,
                             ::lez_indexer::Get_block_by_hash_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Too_large, "block JSON exceeds size limit"));
        }

        ::lez_indexer::Get_block_by_hash_response resp;
        resp.arm = ::lez_indexer::Get_block_by_hash_response_AR_Map_value{std::move(out)};
        return resp;
    }

    Result<::lez_indexer::Get_transaction_response> get_transaction(
        Invocation&, const ::lez_indexer::Get_transaction_request& req) override {
        std::lock_guard<std::mutex> lock(mu_);
        if (auto err = check_ready()) {
            return fail_resp<::lez_indexer::Get_transaction_response,
                             ::lez_indexer::Get_transaction_response_AR_Map_failure>(std::move(*err));
        }

        FfiHashType h{};
        if (!marshalling::hexToBytes32(req.hash, &h)) {
            return fail_resp<::lez_indexer::Get_transaction_response,
                             ::lez_indexer::Get_transaction_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Invalid_argument, "invalid hash (need 32-byte hex)"));
        }

        const PointerResult_FfiOption_FfiTransaction_____OperationStatus res = ::query_transaction(indexer_, h);
        if (res.error != Ok || res.value == nullptr) {
            return fail_resp<::lez_indexer::Get_transaction_response,
                             ::lez_indexer::Get_transaction_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Ffi_error,
                             "query_transaction failed",
                             static_cast<std::int64_t>(res.error)));
        }

        std::string out;
        if (res.value->is_some && res.value->value != nullptr) {
            out = marshalling::jsonToCompactString(marshalling::ffiTransactionToJson(*res.value->value));
        }
        ::free_ffi_transaction_opt(res.value);

        if (out.empty()) {
            return fail_resp<::lez_indexer::Get_transaction_response,
                             ::lez_indexer::Get_transaction_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Not_found, "transaction not found"));
        }
        if (out.size() > kMaxTxBytes) {
            return fail_resp<::lez_indexer::Get_transaction_response,
                             ::lez_indexer::Get_transaction_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Too_large, "transaction JSON exceeds size limit"));
        }

        ::lez_indexer::Get_transaction_response resp;
        resp.arm = ::lez_indexer::Get_transaction_response_AR_Map_value{std::move(out)};
        return resp;
    }

    Result<::lez_indexer::Get_blocks_response> get_blocks(
        Invocation&, const ::lez_indexer::Get_blocks_request& req) override {
        std::lock_guard<std::mutex> lock(mu_);
        if (auto err = check_ready()) {
            return fail_resp<::lez_indexer::Get_blocks_response,
                             ::lez_indexer::Get_blocks_response_AR_Map_failure>(std::move(*err));
        }

        std::uint64_t limit_num = 0;
        if (!parse_u64_strict(req.limit, limit_num)) {
            return fail_resp<::lez_indexer::Get_blocks_response,
                             ::lez_indexer::Get_blocks_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Invalid_argument, "invalid decimal limit"));
        }

        std::uint64_t before_val = 0;
        bool has_before = false;
        if (req.before.has_value() && !req.before->empty()) {
            if (!parse_u64_strict(*req.before, before_val)) {
                return fail_resp<::lez_indexer::Get_blocks_response,
                                 ::lez_indexer::Get_blocks_response_AR_Map_failure>(
                    make_failure(::lez_indexer::Failure_code::Invalid_argument, "invalid decimal before cursor"));
            }
            has_before = true;
        }
        FfiOption_u64 before_opt{};
        before_opt.value = has_before ? &before_val : nullptr;
        before_opt.is_some = has_before;

        const PointerResult_FfiVec_FfiBlock_____OperationStatus res =
            ::query_block_vec(indexer_, before_opt, limit_num);
        if (res.error != Ok || res.value == nullptr) {
            return fail_resp<::lez_indexer::Get_blocks_response,
                             ::lez_indexer::Get_blocks_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Ffi_error,
                             "query_block_vec failed",
                             static_cast<std::int64_t>(res.error)));
        }

        nlohmann::json arr = nlohmann::json::array();
        for (std::uintptr_t i = 0; i < res.value->len; ++i) {
            arr.push_back(marshalling::ffiBlockToJson(res.value->entries[i]));
        }
        ::free_ffi_block_vec(res.value);

        std::string out = marshalling::jsonToCompactString(arr);
        if (out.empty() || out.size() > kMaxBlockBytes) {
            return fail_resp<::lez_indexer::Get_blocks_response,
                             ::lez_indexer::Get_blocks_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Too_large, "blocks JSON exceeds size limit"));
        }

        ::lez_indexer::Get_blocks_response resp;
        resp.arm = ::lez_indexer::Get_blocks_response_AR_Map_value{std::move(out)};
        return resp;
    }

    Result<::lez_indexer::Get_last_finalized_block_id_response> get_last_finalized_block_id(
        Invocation&, const ::lez_indexer::Get_last_finalized_block_id_request&) override {
        std::lock_guard<std::mutex> lock(mu_);
        if (auto err = check_ready()) {
            return fail_resp<::lez_indexer::Get_last_finalized_block_id_response,
                             ::lez_indexer::Get_last_finalized_block_id_response_AR_Map_failure>(std::move(*err));
        }

        const LastBlockIdResult res = ::query_last_block(indexer_);
        if (res.error != Ok) {
            return fail_resp<::lez_indexer::Get_last_finalized_block_id_response,
                             ::lez_indexer::Get_last_finalized_block_id_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Ffi_error,
                             "query_last_block failed",
                             static_cast<std::int64_t>(res.error)));
        }
        if (!res.is_some) {
            return fail_resp<::lez_indexer::Get_last_finalized_block_id_response,
                             ::lez_indexer::Get_last_finalized_block_id_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Not_found, "no finalized block yet"));
        }

        ::lez_indexer::Get_last_finalized_block_id_response resp;
        resp.arm = ::lez_indexer::Get_last_finalized_block_id_response_AR_Map_block_id{
            marshalling::u64ToString(res.block_id)};
        return resp;
    }

    Result<::lez_indexer::Get_status_response> get_status(
        Invocation&, const ::lez_indexer::Get_status_request&) override {
        std::lock_guard<std::mutex> lock(mu_);
        if (auto err = check_ready()) {
            return fail_resp<::lez_indexer::Get_status_response,
                             ::lez_indexer::Get_status_response_AR_Map_failure>(std::move(*err));
        }

        char* json = ::query_status(indexer_);
        if (json == nullptr) {
            return fail_resp<::lez_indexer::Get_status_response,
                             ::lez_indexer::Get_status_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Ffi_error, "query_status returned null"));
        }

        std::string out(json);
        ::free_cstring(json);
        if (out.empty()) {
            return fail_resp<::lez_indexer::Get_status_response,
                             ::lez_indexer::Get_status_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Ffi_error, "query_status returned empty string"));
        }
        if (out.size() > kMaxStatusBytes) {
            return fail_resp<::lez_indexer::Get_status_response,
                             ::lez_indexer::Get_status_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Too_large, "status JSON exceeds size limit"));
        }

        ::lez_indexer::Get_status_response resp;
        resp.arm = ::lez_indexer::Get_status_response_AR_Map_value{std::move(out)};
        return resp;
    }

    Result<::lez_indexer::Get_transactions_by_account_response> get_transactions_by_account(
        Invocation&, const ::lez_indexer::Get_transactions_by_account_request& req) override {
        std::lock_guard<std::mutex> lock(mu_);
        if (auto err = check_ready()) {
            return fail_resp<::lez_indexer::Get_transactions_by_account_response,
                             ::lez_indexer::Get_transactions_by_account_response_AR_Map_failure>(std::move(*err));
        }

        FfiAccountId id{};
        if (!marshalling::accountStrToBytes32(req.account_id, &id)) {
            return fail_resp<::lez_indexer::Get_transactions_by_account_response,
                             ::lez_indexer::Get_transactions_by_account_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Invalid_argument,
                             "invalid account_id (need Base58 or 32-byte hex)"));
        }

        std::uint64_t offset_num = 0;
        std::uint64_t limit_num = 0;
        if (!parse_u64_strict(req.offset, offset_num) || !parse_u64_strict(req.limit, limit_num)) {
            return fail_resp<::lez_indexer::Get_transactions_by_account_response,
                             ::lez_indexer::Get_transactions_by_account_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Invalid_argument, "invalid decimal offset or limit"));
        }

        const PointerResult_FfiVec_FfiTransaction_____OperationStatus res =
            ::query_transactions_by_account(indexer_, id, offset_num, limit_num);
        if (res.error != Ok || res.value == nullptr) {
            return fail_resp<::lez_indexer::Get_transactions_by_account_response,
                             ::lez_indexer::Get_transactions_by_account_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Ffi_error,
                             "query_transactions_by_account failed",
                             static_cast<std::int64_t>(res.error)));
        }

        nlohmann::json arr = nlohmann::json::array();
        for (std::uintptr_t i = 0; i < res.value->len; ++i) {
            arr.push_back(marshalling::ffiTransactionToJson(res.value->entries[i]));
        }
        ::free_ffi_transaction_vec(res.value);

        std::string out = marshalling::jsonToCompactString(arr);
        if (out.empty() || out.size() > kMaxTxBytes) {
            return fail_resp<::lez_indexer::Get_transactions_by_account_response,
                             ::lez_indexer::Get_transactions_by_account_response_AR_Map_failure>(
                make_failure(::lez_indexer::Failure_code::Too_large, "transactions JSON exceeds size limit"));
        }

        ::lez_indexer::Get_transactions_by_account_response resp;
        resp.arm = ::lez_indexer::Get_transactions_by_account_response_AR_Map_value{std::move(out)};
        return resp;
    }

private:
    std::optional<::lez_indexer::Failure> check_ready() const {
        if (stopping_.load(std::memory_order_acquire)) {
            return make_failure(::lez_indexer::Failure_code::Stopping, "module is shutting down");
        }
        if (indexer_ == nullptr) {
            return make_failure(::lez_indexer::Failure_code::Not_started, "indexer is not started");
        }
        return std::nullopt;
    }

    void teardown_and_release_slot() noexcept {
        stopping_.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (indexer_ != nullptr) {
                IndexerServiceFFI* h = std::exchange(indexer_, nullptr);
                const OperationStatus st = ::stop_indexer(h);
                if (st != Ok) {
                    std::fprintf(stderr, "lez_indexer_module: Error: destroy stop_indexer failed (status=%d)\n",
                                 static_cast<int>(st));
                }
            }
        }
        if (owns_slot_.exchange(false, std::memory_order_acq_rel)) {
            g_instance_active.store(false, std::memory_order_release);
        }
    }

    const std::filesystem::path state_dir_;
    std::atomic<bool> stopping_{false};
    std::atomic<bool> owns_slot_{false};
    mutable std::mutex mu_;
    IndexerServiceFFI* indexer_ = nullptr;
};

}  // namespace

namespace logos {
namespace module LOGOS_SDK_HIDDEN {

::logos::sdk::Result<std::unique_ptr<LezIndexerModuleBase>> create_lez_indexer_module(
    const ::logos::sdk::ModuleInit& init) {
    if (!init.state_dir.has_value() || init.state_dir->empty()) {
        return ::logos::sdk::unexpected(::logos::sdk::Failure(
            ::logos::sdk::ErrorCode::InvalidParams, "lez_indexer_module requires init.state_dir (LZ-C4)"));
    }

    std::filesystem::path canonical_state_dir;
    lez_indexer_confinement::ConfinementError cerr;
    if (!lez_indexer_confinement::validate_state_dir(*init.state_dir, canonical_state_dir, cerr)) {
        return ::logos::sdk::unexpected(::logos::sdk::Failure(
            ::logos::sdk::ErrorCode::InvalidParams, "invalid init.state_dir: " + cerr.detail));
    }

    bool expected = false;
    if (!g_instance_active.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return ::logos::sdk::unexpected(::logos::sdk::Failure(
            ::logos::sdk::ErrorCode::Module,
            "lez_indexer_module permits only one live instance per process (G111)"));
    }

    return std::unique_ptr<LezIndexerModuleBase>(std::make_unique<LezIndexerModule>(std::move(canonical_state_dir)));
}

}  // namespace module
}  // namespace logos
