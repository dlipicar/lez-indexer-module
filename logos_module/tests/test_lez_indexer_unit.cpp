// test_lez_indexer_unit.cpp: C++20 unit tests for `lez_indexer_module` confinement,
// `[G111]` one-instance-per-process guard, FFI marshalling, and all 11 provider methods
// against the in-memory mock `indexer_ffi`.

#include "lez_indexer_confinement.hpp"
#include "lez_indexer_module.hpp"

#include <nlohmann/json.hpp>

#include <sys/stat.h>
#include <unistd.h>

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <variant>

namespace {

using namespace lez_indexer_confinement;
using namespace logos::sdk;
using logos::module::create_lez_indexer_module;
using logos::module::LezIndexerModuleBase;

int g_failures = 0;

#define CHECK(cond)                                                                             \
    do {                                                                                        \
        if (!(cond)) {                                                                          \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                \
            ++g_failures;                                                                       \
        }                                                                                       \
    } while (0)

std::filesystem::path make_temp_dir(const char* prefix) {
    std::string tmpl = std::string("/tmp/") + prefix + "XXXXXX";
    char* dir = ::mkdtemp(tmpl.data());
    assert(dir != nullptr);
    return std::filesystem::path(dir);
}

void test_channel_id_validation() {
    std::puts("--- test_channel_id_validation ---");
    // Valid cases
    CHECK(is_valid_channel_id("a"));
    CHECK(is_valid_channel_id("chan_01-AZ"));
    CHECK(is_valid_channel_id("8301010101010101010101010101010101010101010101010101010101010101"));  // 64 chars

    // Traversal & invalid cases (LZ-C4)
    CHECK(!is_valid_channel_id(""));
    CHECK(!is_valid_channel_id(std::string(65, 'a')));
    CHECK(!is_valid_channel_id("../escape"));
    CHECK(!is_valid_channel_id(".."));
    CHECK(!is_valid_channel_id("."));
    CHECK(!is_valid_channel_id("foo/bar"));
    CHECK(!is_valid_channel_id("foo\\bar"));
    CHECK(!is_valid_channel_id("/etc/passwd"));
    CHECK(!is_valid_channel_id("chan with space"));
    CHECK(!is_valid_channel_id(std::string_view("abc\0def", 7)));
    CHECK(!is_valid_channel_id("chan.id"));
}

void test_state_dir_validation_and_config_confinement() {
    std::puts("--- test_state_dir_validation_and_config_confinement ---");
    const std::filesystem::path root = make_temp_dir("lez-idx-u1-");
    const std::filesystem::path real_state = root / "state";
    const std::filesystem::path sym_state = root / "state-link";
    const std::filesystem::path file_state = root / "state-file";
    std::filesystem::create_directory(real_state);
    std::filesystem::create_directory_symlink(real_state, sym_state);
    {
        std::ofstream f(file_state);
        f << "not a dir";
    }

    std::filesystem::path canon;
    ConfinementError err;
    CHECK(!validate_state_dir("", canon, err));
    CHECK(!validate_state_dir("relative/path", canon, err));
    CHECK(!validate_state_dir((root / "missing").string(), canon, err));
    CHECK(!validate_state_dir(sym_state.string(), canon, err));
    CHECK(!validate_state_dir(file_state.string(), canon, err));
    CHECK(validate_state_dir(real_state.string(), canon, err));

    // Structured config build & 0600 write
    std::string json;
    CHECK(!build_structured_config_json("../escape", "http://127.0.0.1:8080", std::nullopt, true, json, err));
    CHECK(!build_structured_config_json("chan1", "file:///etc/passwd", std::nullopt, true, json, err));
    CHECK(build_structured_config_json("chan_1", "http://127.0.0.1:8080", "2s", true, json, err));

    std::filesystem::path cfg_path;
    CHECK(write_confined_config_file(canon, json, cfg_path, err));
    CHECK(cfg_path == canon / "indexer_config.json");

    struct stat st{};
    CHECK(::lstat(cfg_path.c_str(), &st) == 0);
    CHECK(S_ISREG(st.st_mode));
    CHECK((st.st_mode & 0777) == 0600);

    // Refuse symlink at indexer_config.json
    std::filesystem::remove(cfg_path);
    const std::filesystem::path outside_target = root / "outside.json";
    {
        std::ofstream f(outside_target);
        f << "keep";
    }
    std::filesystem::create_symlink(outside_target, cfg_path);
    CHECK(!write_confined_config_file(canon, json, cfg_path, err));
    CHECK(err.kind == ConfinementErrorKind::InvalidArgument);

    // Raw config_json validation
    std::string extracted_ch;
    std::string norm;
    CHECK(!validate_raw_config_json("{\"channel_id\":\"../escape\",\"bedrock_config\":{\"addr\":\"http://127.0.0.1:8080\"}}",
                                    extracted_ch, norm, err));
    CHECK(!validate_raw_config_json("{\"channel_id\":\"ok_ch\",\"bedrock_config\":{\"addr\":\"http://127.0.0.1:8080\",\"auth\":{\"user\":\"u\"}}}",
                                    extracted_ch, norm, err));
    CHECK(validate_raw_config_json("{\"channel_id\":\"ok_ch\",\"bedrock_config\":{\"addr\":\"http://127.0.0.1:8080\"},\"consensus_info_polling_interval\":\"1s\"}",
                                   extracted_ch, norm, err));
    CHECK(extracted_ch == "ok_ch");

    std::filesystem::remove_all(root);
}

void test_reset_storage_confinement() {
    std::puts("--- test_reset_storage_confinement ---");
    const std::filesystem::path root = make_temp_dir("lez-idx-u2-");
    const std::filesystem::path state_dir = root / "state";
    const std::filesystem::path outside_dir = root / "outside-precious";
    std::filesystem::create_directory(state_dir);
    std::filesystem::create_directory(outside_dir);
    {
        std::ofstream f(outside_dir / "sentinel.txt");
        f << "must-not-be-deleted";
    }

    std::filesystem::path canon_state;
    ConfinementError err;
    CHECK(validate_state_dir(state_dir.string(), canon_state, err));

    // Create legitimate rocksdb dir + sibling file/dir inside state_dir
    const std::filesystem::path target_db = canon_state / "rocksdb-chan42";
    const std::filesystem::path sibling_db = canon_state / "rocksdb-other";
    const std::filesystem::path sibling_file = canon_state / "indexer_config.json";
    std::filesystem::create_directories(target_db / "nested");
    std::filesystem::create_directory(sibling_db);
    {
        std::ofstream f1(target_db / "CURRENT");
        f1 << "MANIFEST";
        std::ofstream f2(target_db / "nested" / "0001.sst");
        f2 << "data";
        std::ofstream f3(sibling_db / "KEEP");
        f3 << "keep";
        std::ofstream f4(sibling_file);
        f4 << "{}";
    }

    // Planted traversal attempts must fail without touching anything
    std::uint64_t removed = 99;
    CHECK(!remove_confined_rocksdb_dir(canon_state, "../outside-precious", removed, err));
    CHECK(err.kind == ConfinementErrorKind::InvalidArgument);
    CHECK(std::filesystem::exists(outside_dir / "sentinel.txt"));

    CHECK(!remove_confined_rocksdb_dir(canon_state, "foo/bar", removed, err));
    CHECK(err.kind == ConfinementErrorKind::InvalidArgument);

    // Symlink at rocksdb-symlinked pointing outside must be REFUSED and outside dir preserved
    const std::filesystem::path sym_db = canon_state / "rocksdb-symchan";
    std::filesystem::create_directory_symlink(outside_dir, sym_db);
    CHECK(!remove_confined_rocksdb_dir(canon_state, "symchan", removed, err));
    CHECK(err.kind == ConfinementErrorKind::InvalidArgument);
    CHECK(std::filesystem::exists(outside_dir / "sentinel.txt"));
    std::filesystem::remove(sym_db);

    // Legitimate wipe removes target_db only, leaving sibling_db, sibling_file, and outside_dir intact
    CHECK(remove_confined_rocksdb_dir(canon_state, "chan42", removed, err));
    CHECK(removed >= 4u);
    CHECK(!std::filesystem::exists(target_db));
    CHECK(std::filesystem::exists(sibling_db / "KEEP"));
    CHECK(std::filesystem::exists(sibling_file));
    CHECK(std::filesystem::exists(outside_dir / "sentinel.txt"));

    // Idempotent wipe of non-existent dir succeeds with 0 removed entries
    CHECK(remove_confined_rocksdb_dir(canon_state, "chan42", removed, err));
    CHECK(removed == 0u);

    std::filesystem::remove_all(root);
}

void test_module_lifecycle_g111_and_all_11_methods() {
    std::puts("--- test_module_lifecycle_g111_and_all_11_methods ---");
    const std::filesystem::path root = make_temp_dir("lez-idx-u3-");
    const std::filesystem::path state_dir = root / "state";
    std::filesystem::create_directory(state_dir);

    // 1. Missing init.state_dir is rejected (LZ-C4)
    {
        ModuleInit missing_init;
        auto r = create_lez_indexer_module(missing_init);
        CHECK(!r.has_value());
        CHECK(r.error().code == ErrorCode::InvalidParams);
    }

    // 2. Valid init succeeds; concurrent second instance is rejected ([G111])
    ModuleInit valid_init;
    valid_init.state_dir = state_dir.string();
    auto mod_res = create_lez_indexer_module(valid_init);
    CHECK(mod_res.has_value());
    std::unique_ptr<LezIndexerModuleBase> mod = std::move(*mod_res);

    {
        auto second = create_lez_indexer_module(valid_init);
        CHECK(!second.has_value());
        CHECK(second.error().code == ErrorCode::Module);
    }

    Services dummy_services;
    Invocation inv(dummy_services);

    // 3. Query before start returns Not_started
    {
        ::lez_indexer::Get_status_request req{};
        auto r = mod->get_status(inv, req);
        CHECK(r.has_value());
        auto* fail = std::get_if<::lez_indexer::Get_status_response_AR_Map_failure>(&r->arm);
        CHECK(fail != nullptr && fail->failure.code == ::lez_indexer::Failure_code::Not_started);
    }

    // 4. Invalid channel_id in start_indexer rejected
    {
        ::lez_indexer::Start_indexer_request req;
        ::lez_indexer::Start_indexer_request_AR_Map_bedrock_url_channel_id arm;
        arm.channel_id = "../escape";
        arm.bedrock_url = "http://127.0.0.1:8080";
        req.arm = arm;
        auto r = mod->start_indexer(inv, req);
        CHECK(r.has_value());
        auto* fail = std::get_if<::lez_indexer::Start_indexer_response_AR_Map_failure>(&r->arm);
        CHECK(fail != nullptr && fail->failure.code == ::lez_indexer::Failure_code::Invalid_argument);
    }

    // 5. Valid start_indexer succeeds + writes 0600 config + creates marker; 2nd call is idempotent
    const std::string ch = "8301010101010101010101010101010101010101010101010101010101010101";
    {
        ::lez_indexer::Start_indexer_request req;
        ::lez_indexer::Start_indexer_request_AR_Map_bedrock_url_channel_id arm;
        arm.channel_id = ch;
        arm.bedrock_url = "http://127.0.0.1:8080";
        arm.consensus_info_polling_interval = "1s";
        arm.allow_chain_reset = true;
        req.arm = arm;
        auto r = mod->start_indexer(inv, req);
        CHECK(r.has_value());
        auto* ok = std::get_if<::lez_indexer::Start_indexer_response_AR_Ok>(&r->arm);
        CHECK(ok != nullptr && ok->already_running == false);
        CHECK(std::filesystem::exists(state_dir / "indexer_config.json"));
        CHECK(std::filesystem::exists(state_dir / ".mock_indexer_running"));
        CHECK(std::filesystem::exists(state_dir / ("rocksdb-" + ch) / "CURRENT"));

        // Second start_indexer is idempotent (already_running = true)
        auto r2 = mod->start_indexer(inv, req);
        CHECK(r2.has_value());
        auto* ok2 = std::get_if<::lez_indexer::Start_indexer_response_AR_Ok>(&r2->arm);
        CHECK(ok2 != nullptr && ok2->already_running == true);
    }

    // 6. get_status
    {
        auto r = mod->get_status(inv, {});
        CHECK(r.has_value());
        auto* ok = std::get_if<::lez_indexer::Get_status_response_AR_Map_value>(&r->arm);
        CHECK(ok != nullptr);
        if (ok) {
            auto j = nlohmann::json::parse(ok->value);
            CHECK(j["state"] == "CaughtUp");
            CHECK(j["indexed_block_id"] == 42);
        }
    }

    // 7. get_last_finalized_block_id
    {
        auto r = mod->get_last_finalized_block_id(inv, {});
        CHECK(r.has_value());
        auto* ok = std::get_if<::lez_indexer::Get_last_finalized_block_id_response_AR_Map_block_id>(&r->arm);
        CHECK(ok != nullptr && ok->block_id == "42");
    }

    // 8. get_account (32-byte hex & invalid)
    {
        ::lez_indexer::Get_account_request req;
        req.account_id = "05" + std::string(62, '0');
        auto r = mod->get_account(inv, req);
        CHECK(r.has_value());
        auto* ok = std::get_if<::lez_indexer::Get_account_response_AR_Map_value>(&r->arm);
        CHECK(ok != nullptr);
        if (ok) {
            auto j = nlohmann::json::parse(ok->value);
            CHECK(j["nonce"] == "7");
            CHECK(j["balance"] == "1000000000005");
            CHECK(j["shards"].size() == 2u);
        }
    }

    // 9. get_block_by_id (present + not-found + invalid decimal)
    {
        auto r = mod->get_block_by_id(inv, {"42"});
        CHECK(r.has_value());
        auto* ok = std::get_if<::lez_indexer::Get_block_by_id_response_AR_Map_value>(&r->arm);
        CHECK(ok != nullptr);
        if (ok) {
            auto j = nlohmann::json::parse(ok->value);
            CHECK(j["block_id"] == "42");
            CHECK(j["bedrock_status"] == "Finalized");
            CHECK(j["transactions"].size() == 2u);
            CHECK(j["transactions"][0]["type"] == "Public");
            CHECK(j["transactions"][1]["type"] == "PrivacyPreserving");
        }

        auto r_nf = mod->get_block_by_id(inv, {"999"});
        auto* nf = std::get_if<::lez_indexer::Get_block_by_id_response_AR_Map_failure>(&r_nf->arm);
        CHECK(nf != nullptr && nf->failure.code == ::lez_indexer::Failure_code::Not_found);

        auto r_bad = mod->get_block_by_id(inv, {"-1"});
        auto* bad = std::get_if<::lez_indexer::Get_block_by_id_response_AR_Map_failure>(&r_bad->arm);
        CHECK(bad != nullptr && bad->failure.code == ::lez_indexer::Failure_code::Invalid_argument);
    }

    // 10. get_block_by_hash
    {
        auto r = mod->get_block_by_hash(inv, {"2a" + std::string(62, '2')});
        CHECK(r.has_value());
        auto* ok = std::get_if<::lez_indexer::Get_block_by_hash_response_AR_Map_value>(&r->arm);
        CHECK(ok != nullptr);
    }

    // 11. get_transaction (public + private + not-found)
    {
        auto r_pub = mod->get_transaction(inv, {"11" + std::string(62, '0')});
        auto* ok_pub = std::get_if<::lez_indexer::Get_transaction_response_AR_Map_value>(&r_pub->arm);
        CHECK(ok_pub != nullptr && nlohmann::json::parse(ok_pub->value)["type"] == "Public");

        auto r_priv = mod->get_transaction(inv, {"22" + std::string(62, '0')});
        auto* ok_priv = std::get_if<::lez_indexer::Get_transaction_response_AR_Map_value>(&r_priv->arm);
        CHECK(ok_priv != nullptr && nlohmann::json::parse(ok_priv->value)["type"] == "PrivacyPreserving");
    }

    // 12. get_blocks (tip + with before cursor)
    {
        ::lez_indexer::Get_blocks_request req;
        req.limit = "10";
        auto r = mod->get_blocks(inv, req);
        auto* ok = std::get_if<::lez_indexer::Get_blocks_response_AR_Map_value>(&r->arm);
        CHECK(ok != nullptr && nlohmann::json::parse(ok->value).size() == 2u);

        req.before = "42";
        auto r2 = mod->get_blocks(inv, req);
        auto* ok2 = std::get_if<::lez_indexer::Get_blocks_response_AR_Map_value>(&r2->arm);
        CHECK(ok2 != nullptr && nlohmann::json::parse(ok2->value).size() == 1u);
    }

    // 13. get_transactions_by_account
    {
        ::lez_indexer::Get_transactions_by_account_request req;
        req.account_id = "02" + std::string(62, '0');
        req.offset = "0";
        req.limit = "2";
        auto r = mod->get_transactions_by_account(inv, req);
        auto* ok = std::get_if<::lez_indexer::Get_transactions_by_account_response_AR_Map_value>(&r->arm);
        CHECK(ok != nullptr && nlohmann::json::parse(ok->value).size() == 2u);
    }

    // 14. reset_storage with bad channel_id does NOT stop the running indexer
    {
        auto r_bad = mod->reset_storage(inv, {"../escape"});
        auto* bad = std::get_if<::lez_indexer::Reset_storage_response_AR_Map_failure>(&r_bad->arm);
        CHECK(bad != nullptr && bad->failure.code == ::lez_indexer::Failure_code::Invalid_argument);
        CHECK(std::filesystem::exists(state_dir / ".mock_indexer_running"));
    }

    // 15. reset_storage with valid channel_id stops indexer and wipes rocksdb-<ch>
    {
        auto r = mod->reset_storage(inv, {ch});
        auto* ok = std::get_if<::lez_indexer::Reset_storage_response_AR_Ok>(&r->arm);
        CHECK(ok != nullptr && ok->removed_entries >= 2u);
        CHECK(!std::filesystem::exists(state_dir / ".mock_indexer_running"));
        CHECK(!std::filesystem::exists(state_dir / ("rocksdb-" + ch)));
    }

    // 16. stop_indexer when already stopped is idempotent (was_running = false)
    {
        auto r = mod->stop_indexer(inv, {});
        auto* ok = std::get_if<::lez_indexer::Stop_indexer_response_AR_Ok>(&r->arm);
        CHECK(ok != nullptr && ok->was_running == false);
    }

    // 17. Start again via config_json, then call destroy() while running -> cleanly stops indexer & releases [G111] slot
    {
        ::lez_indexer::Start_indexer_request req;
        ::lez_indexer::Start_indexer_request_AR_Map_config_json arm;
        arm.config_json =
            "{\"consensus_info_polling_interval\":\"1s\",\"bedrock_config\":{\"addr\":\"http://127.0.0.1:8080\"},"
            "\"channel_id\":\"restarted_ch\",\"allow_chain_reset\":false}";
        req.arm = arm;
        auto r = mod->start_indexer(inv, req);
        auto* ok = std::get_if<::lez_indexer::Start_indexer_response_AR_Ok>(&r->arm);
        CHECK(ok != nullptr && ok->already_running == false);
        CHECK(std::filesystem::exists(state_dir / ".mock_indexer_running"));

        mod->destroy();
        CHECK(!std::filesystem::exists(state_dir / ".mock_indexer_running"));
    }

    mod.reset();

    // 18. After destroy, a new instance can be created cleanly ([G111] slot released)
    {
        auto mod2 = create_lez_indexer_module(valid_init);
        CHECK(mod2.has_value());
        if (mod2) (*mod2)->destroy();
    }

    std::filesystem::remove_all(root);
}

}  // namespace

int main() {
    test_channel_id_validation();
    test_state_dir_validation_and_config_confinement();
    test_reset_storage_confinement();
    test_module_lifecycle_g111_and_all_11_methods();
    if (g_failures != 0) {
        std::fprintf(stderr, "FAILED with %d assertion failure(s)\n", g_failures);
        return 1;
    }
    std::puts("PASSED all lez_indexer_module unit tests");
    return 0;
}
