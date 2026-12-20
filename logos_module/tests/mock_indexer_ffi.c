/* mock_indexer_ffi.c: deterministic in-memory mock of LEZ v0.3.1 `indexer_ffi.h`.
 *
 * Used for:
 *   1. C++ unit tests (`test_lez_indexer_unit`)
 *   2. Hosted `logosd` + `logosctl` integration test (`run_hosted_e2e.py`)
 *
 * Writes `<storage_dir>/rocksdb-<channel_id>/CURRENT` and `<storage_dir>/.mock_indexer_running`
 * on `start_indexer`, and removes `<storage_dir>/.mock_indexer_running` on `stop_indexer` so both
 * in-process and cross-process (`logosd`) tests can verify clean `_MODULE_destroy` teardown.
 */
#include <indexer_ffi.h>

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct MockHandleState {
    char* marker_path;
};

static char* dup_cstr(const char* s) {
    size_t n = strlen(s);
    char* out = (char*)malloc(n + 1);
    if (!out) return NULL;
    memcpy(out, s, n + 1);
    return out;
}

static void fill_bytes32(FfiBytes32* dst, uint8_t b) {
    memset(dst->data, b, 32);
}

static void set_u128_le(FfiU128* dst, uint64_t lo) {
    memset(dst->data, 0, 16);
    for (int i = 0; i < 8; ++i) {
        dst->data[i] = (uint8_t)((lo >> (i * 8)) & 0xFFu);
    }
}

static bool extract_channel_id(const char* config_path, char* out, size_t out_cap) {
    FILE* f = fopen(config_path, "rb");
    if (!f) return false;
    char buf[8192];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';

    const char* key = strstr(buf, "\"channel_id\"");
    if (!key) return false;
    const char* colon = strchr(key + 12, ':');
    if (!colon) return false;
    const char* q1 = strchr(colon, '"');
    if (!q1) return false;
    const char* q2 = strchr(q1 + 1, '"');
    if (!q2) return false;
    size_t len = (size_t)(q2 - (q1 + 1));
    if (len == 0 || len >= out_cap) return false;
    memcpy(out, q1 + 1, len);
    out[len] = '\0';
    return true;
}

static void init_public_tx(FfiTransaction* tx) {
    memset(tx, 0, sizeof(*tx));
    tx->kind = Public;
    FfiPublicTransactionBody* body = (FfiPublicTransactionBody*)calloc(1, sizeof(FfiPublicTransactionBody));
    fill_bytes32(&body->hash, 0x11);
    fill_bytes32(&body->message.program_account_id, 0x01);

    body->message.shard_selectors.len = 1;
    body->message.shard_selectors.capacity = 1;
    body->message.shard_selectors.entries = (FfiProgramShardSelector*)calloc(1, sizeof(FfiProgramShardSelector));
    fill_bytes32(&body->message.shard_selectors.entries[0].account_id, 0x02);
    fill_bytes32(&body->message.shard_selectors.entries[0].program_account_id, 0x01);

    body->message.nonces.len = 1;
    body->message.nonces.capacity = 1;
    body->message.nonces.entries = (FfiNonce*)calloc(1, sizeof(FfiNonce));
    set_u128_le(&body->message.nonces.entries[0], 5);

    body->message.instruction_data.len = 3;
    body->message.instruction_data.capacity = 3;
    body->message.instruction_data.entries = (uint8_t*)malloc(3);
    body->message.instruction_data.entries[0] = 0xde;
    body->message.instruction_data.entries[1] = 0xad;
    body->message.instruction_data.entries[2] = 0xbe;

    body->message.has_fee = true;
    fill_bytes32(&body->message.fee.payer, 0x02);
    body->message.fee.gas_limit = 21000;
    body->message.fee.tip = 10;
    set_u128_le(&body->message.fee.max_fee, 50000);

    body->witness_set.len = 1;
    body->witness_set.capacity = 1;
    body->witness_set.entries = (FfiSignaturePubKeyEntry*)calloc(1, sizeof(FfiSignaturePubKeyEntry));

    tx->body.public_body = body;
}

static void init_private_tx(FfiTransaction* tx) {
    memset(tx, 0, sizeof(*tx));
    tx->kind = Private;
    FfiPrivateTransactionBody* body = (FfiPrivateTransactionBody*)calloc(1, sizeof(FfiPrivateTransactionBody));
    fill_bytes32(&body->hash, 0x22);

    body->message.public_actions.len = 1;
    body->message.public_actions.capacity = 1;
    body->message.public_actions.entries = (FfiPublicAction*)calloc(1, sizeof(FfiPublicAction));
    fill_bytes32(&body->message.public_actions.entries[0].account_id, 0x03);

    body->message.nonces.len = 1;
    body->message.nonces.capacity = 1;
    body->message.nonces.entries = (FfiNonce*)calloc(1, sizeof(FfiNonce));
    set_u128_le(&body->message.nonces.entries[0], 9);

    body->message.private_actions.len = 2;
    body->message.private_actions.capacity = 2;
    body->message.private_actions.entries = (FfiPrivateAction*)calloc(2, sizeof(FfiPrivateAction));

    body->message.block_validity_window[0] = 10;
    body->message.block_validity_window[1] = 100;

    body->witness_set.len = 2;
    body->witness_set.capacity = 2;
    body->witness_set.entries = (FfiSignaturePubKeyEntry*)calloc(2, sizeof(FfiSignaturePubKeyEntry));

    body->proof.len = 4;
    body->proof.capacity = 4;
    body->proof.entries = (uint8_t*)calloc(4, 1);

    tx->body.private_body = body;
}

static void init_block(FfiBlock* blk, uint64_t block_id) {
    memset(blk, 0, sizeof(*blk));
    blk->header.block_id = block_id;
    fill_bytes32(&blk->header.prev_block_hash, (uint8_t)(block_id - 1));
    fill_bytes32(&blk->header.hash, (uint8_t)block_id);
    blk->header.timestamp = 1700000000ull + block_id;
    blk->bedrock_status = (block_id == 42) ? Finalized : Safe;

    if (block_id == 42) {
        blk->body.len = 2;
        blk->body.capacity = 2;
        blk->body.entries = (FfiTransaction*)calloc(2, sizeof(FfiTransaction));
        init_public_tx(&blk->body.entries[0]);
        init_private_tx(&blk->body.entries[1]);
    } else {
        blk->body.len = 1;
        blk->body.capacity = 1;
        blk->body.entries = (FfiTransaction*)calloc(1, sizeof(FfiTransaction));
        init_public_tx(&blk->body.entries[0]);
    }
}

static void free_tx_contents(FfiTransaction tx) {
    if (tx.kind == Public && tx.body.public_body) {
        FfiPublicTransactionBody* b = tx.body.public_body;
        free(b->message.shard_selectors.entries);
        free(b->message.nonces.entries);
        free(b->message.instruction_data.entries);
        free(b->witness_set.entries);
        free(b);
    } else if (tx.kind == Private && tx.body.private_body) {
        FfiPrivateTransactionBody* b = tx.body.private_body;
        free(b->message.public_actions.entries);
        free(b->message.nonces.entries);
        free(b->message.private_actions.entries);
        free(b->witness_set.entries);
        free(b->proof.entries);
        free(b);
    }
}

InitializedIndexerServiceFFIResult start_indexer(const struct Runtime* runtime,
                                                 const char* config_path,
                                                 const char* storage_dir) {
    (void)runtime;
    InitializedIndexerServiceFFIResult res;
    res.value = NULL;
    res.error = Ok;

    if (!config_path || !storage_dir || config_path[0] == '\0' || storage_dir[0] == '\0') {
        res.error = NullPointer;
        return res;
    }

    char channel_id[128];
    if (!extract_channel_id(config_path, channel_id, sizeof(channel_id))) {
        res.error = InitializationError;
        return res;
    }

    /* Fail cleanly if caller passed an explicit error trigger channel_id for FFI error tests */
    if (strcmp(channel_id, "trigger_ffi_init_error") == 0) {
        res.error = InitializationError;
        return res;
    }

    /* Create `<storage_dir>/rocksdb-<channel_id>/CURRENT` to mirror real RocksDB layout */
    char db_dir[1024];
    snprintf(db_dir, sizeof(db_dir), "%s/rocksdb-%s", storage_dir, channel_id);
    (void)mkdir(db_dir, 0700);
    char cur_file[1100];
    snprintf(cur_file, sizeof(cur_file), "%s/CURRENT", db_dir);
    FILE* cf = fopen(cur_file, "wb");
    if (cf) {
        fputs("MANIFEST-000001\n", cf);
        fclose(cf);
    }

    /* Create `<storage_dir>/.mock_indexer_running` marker for teardown verification */
    char marker[1024];
    snprintf(marker, sizeof(marker), "%s/.mock_indexer_running", storage_dir);
    FILE* mf = fopen(marker, "wb");
    if (mf) {
        fprintf(mf, "%s\n", channel_id);
        fclose(mf);
    }

    struct MockHandleState* st = (struct MockHandleState*)calloc(1, sizeof(struct MockHandleState));
    st->marker_path = dup_cstr(marker);

    IndexerServiceFFI* h = (IndexerServiceFFI*)calloc(1, sizeof(IndexerServiceFFI));
    h->core = st;
    res.value = h;
    res.error = Ok;
    return res;
}

enum OperationStatus stop_indexer(struct IndexerServiceFFI* indexer) {
    if (!indexer) return NullPointer;
    struct MockHandleState* st = (struct MockHandleState*)indexer->core;
    if (st) {
        if (st->marker_path) {
            (void)unlink(st->marker_path);
            free(st->marker_path);
        }
        free(st);
    }
    free(indexer);
    return Ok;
}

void init_logger(const char* level) {
    (void)level;
}

void free_cstring(char* block) {
    free(block);
}

struct LastBlockIdResult query_last_block(const struct IndexerServiceFFI* indexer) {
    struct LastBlockIdResult res;
    if (!indexer) {
        res.block_id = 0;
        res.is_some = false;
        res.error = NullPointer;
        return res;
    }
    res.block_id = 42;
    res.is_some = true;
    res.error = Ok;
    return res;
}

char* query_status(const struct IndexerServiceFFI* indexer) {
    if (!indexer) return NULL;
    return dup_cstr(
        "{\"state\":\"CaughtUp\",\"indexed_block_id\":42,\"last_error\":null,"
        "\"stall_reason\":null,\"cross_zone_halt\":null,\"cross_zone_peers\":[]}"
    );
}

struct PointerResult_FfiBlockOpt__OperationStatus query_block(const struct IndexerServiceFFI* indexer,
                                                              FfiBlockId block_id) {
    struct PointerResult_FfiBlockOpt__OperationStatus res;
    if (!indexer) {
        res.value = NULL;
        res.error = NullPointer;
        return res;
    }
    FfiBlockOpt* opt = (FfiBlockOpt*)calloc(1, sizeof(FfiBlockOpt));
    if (block_id == 41 || block_id == 42) {
        opt->is_some = true;
        opt->value = (FfiBlock*)calloc(1, sizeof(FfiBlock));
        init_block(opt->value, block_id);
    } else {
        opt->is_some = false;
        opt->value = NULL;
    }
    res.value = opt;
    res.error = Ok;
    return res;
}

struct PointerResult_FfiBlockOpt__OperationStatus query_block_by_hash(const struct IndexerServiceFFI* indexer,
                                                                      FfiHashType hash) {
    struct PointerResult_FfiBlockOpt__OperationStatus res;
    if (!indexer) {
        res.value = NULL;
        res.error = NullPointer;
        return res;
    }
    FfiBlockOpt* opt = (FfiBlockOpt*)calloc(1, sizeof(FfiBlockOpt));
    if (hash.data[0] == 42) {
        opt->is_some = true;
        opt->value = (FfiBlock*)calloc(1, sizeof(FfiBlock));
        init_block(opt->value, 42);
    } else if (hash.data[0] == 41) {
        opt->is_some = true;
        opt->value = (FfiBlock*)calloc(1, sizeof(FfiBlock));
        init_block(opt->value, 41);
    } else {
        opt->is_some = false;
        opt->value = NULL;
    }
    res.value = opt;
    res.error = Ok;
    return res;
}

struct PointerResult_FfiAccount__OperationStatus query_account(const struct IndexerServiceFFI* indexer,
                                                               FfiAccountId account_id) {
    struct PointerResult_FfiAccount__OperationStatus res;
    if (!indexer) {
        res.value = NULL;
        res.error = NullPointer;
        return res;
    }
    FfiAccount* acc = (FfiAccount*)calloc(1, sizeof(FfiAccount));
    set_u128_le(&acc->nonce, 7);
    acc->shards_len = 2;
    acc->shards = (FfiShard*)calloc(2, sizeof(FfiShard));

    /* Native token shard (all-zero program id) */
    memset(acc->shards[0].program.data, 0, 32);
    acc->shards[0].data_len = 16;
    acc->shards[0].data_cap = 16;
    acc->shards[0].data = (uint8_t*)calloc(16, 1);
    FfiU128 bal;
    set_u128_le(&bal, 1000000000000ull + (uint64_t)account_id.data[0]);
    memcpy(acc->shards[0].data, bal.data, 16);

    /* Custom program shard */
    fill_bytes32(&acc->shards[1].program, 0xaa);
    acc->shards[1].data_len = 4;
    acc->shards[1].data_cap = 4;
    acc->shards[1].data = (uint8_t*)calloc(4, 1);

    res.value = acc;
    res.error = Ok;
    return res;
}

struct PointerResult_FfiOption_FfiTransaction_____OperationStatus query_transaction(
    const struct IndexerServiceFFI* indexer,
    FfiHashType hash
) {
    struct PointerResult_FfiOption_FfiTransaction_____OperationStatus res;
    if (!indexer) {
        res.value = NULL;
        res.error = NullPointer;
        return res;
    }
    struct FfiOption_FfiTransaction* opt =
        (struct FfiOption_FfiTransaction*)calloc(1, sizeof(struct FfiOption_FfiTransaction));
    if (hash.data[0] == 0x11) {
        opt->is_some = true;
        opt->value = (FfiTransaction*)calloc(1, sizeof(FfiTransaction));
        init_public_tx(opt->value);
    } else if (hash.data[0] == 0x22) {
        opt->is_some = true;
        opt->value = (FfiTransaction*)calloc(1, sizeof(FfiTransaction));
        init_private_tx(opt->value);
    } else {
        opt->is_some = false;
        opt->value = NULL;
    }
    res.value = opt;
    res.error = Ok;
    return res;
}

struct PointerResult_FfiVec_FfiBlock_____OperationStatus query_block_vec(const struct IndexerServiceFFI* indexer,
                                                                         struct FfiOption_u64 before,
                                                                         uint64_t limit) {
    struct PointerResult_FfiVec_FfiBlock_____OperationStatus res;
    if (!indexer) {
        res.value = NULL;
        res.error = NullPointer;
        return res;
    }
    struct FfiVec_FfiBlock* vec = (struct FfiVec_FfiBlock*)calloc(1, sizeof(struct FfiVec_FfiBlock));
    uint64_t ids[2] = {42, 41};
    uint64_t selected[2];
    size_t count = 0;
    for (size_t i = 0; i < 2 && count < limit; ++i) {
        if (before.is_some && before.value && ids[i] >= *before.value) continue;
        selected[count++] = ids[i];
    }
    vec->len = count;
    vec->capacity = count;
    if (count > 0) {
        vec->entries = (FfiBlock*)calloc(count, sizeof(FfiBlock));
        for (size_t i = 0; i < count; ++i) {
            init_block(&vec->entries[i], selected[i]);
        }
    }
    res.value = vec;
    res.error = Ok;
    return res;
}

struct PointerResult_FfiVec_FfiTransaction_____OperationStatus query_transactions_by_account(
    const struct IndexerServiceFFI* indexer,
    FfiAccountId account_id,
    uint64_t offset,
    uint64_t limit
) {
    (void)account_id;
    struct PointerResult_FfiVec_FfiTransaction_____OperationStatus res;
    if (!indexer) {
        res.value = NULL;
        res.error = NullPointer;
        return res;
    }
    struct FfiVec_FfiTransaction* vec =
        (struct FfiVec_FfiTransaction*)calloc(1, sizeof(struct FfiVec_FfiTransaction));
    FfiTransaction all[2];
    init_public_tx(&all[0]);
    init_private_tx(&all[1]);

    size_t start = (offset >= 2) ? 2 : (size_t)offset;
    size_t avail = 2 - start;
    size_t count = (limit < avail) ? (size_t)limit : avail;
    vec->len = count;
    vec->capacity = count;
    if (count > 0) {
        vec->entries = (FfiTransaction*)calloc(count, sizeof(FfiTransaction));
        for (size_t i = 0; i < count; ++i) {
            vec->entries[i] = all[start + i];
        }
    }
    for (size_t i = 0; i < 2; ++i) {
        if (i < start || i >= start + count) {
            free_tx_contents(all[i]);
        }
    }
    res.value = vec;
    res.error = Ok;
    return res;
}

struct PointerResult_FfiVec_FfiEventRecord_____OperationStatus query_events(const struct IndexerServiceFFI* indexer,
                                                                            uint64_t from_block,
                                                                            struct FfiOption_u64 to_block,
                                                                            const FfiHashType* tx_hash,
                                                                            const FfiAccountId* program_account_id,
                                                                            const FfiSelector* selector) {
    (void)from_block;
    (void)to_block;
    (void)tx_hash;
    (void)program_account_id;
    (void)selector;
    struct PointerResult_FfiVec_FfiEventRecord_____OperationStatus res;
    if (!indexer) {
        res.value = NULL;
        res.error = NullPointer;
        return res;
    }
    res.value = (struct FfiVec_FfiEventRecord*)calloc(1, sizeof(struct FfiVec_FfiEventRecord));
    res.error = Ok;
    return res;
}

void free_ffi_account(struct FfiAccount* val) {
    if (!val) return;
    for (uintptr_t i = 0; i < val->shards_len; ++i) {
        free(val->shards[i].data);
    }
    free(val->shards);
    free(val);
}

void free_ffi_block(struct FfiBlock val) {
    for (uintptr_t i = 0; i < val.body.len; ++i) {
        free_tx_contents(val.body.entries[i]);
    }
    free(val.body.entries);
}

void free_ffi_block_opt(FfiBlockOpt* val) {
    if (!val) return;
    if (val->is_some && val->value) {
        free_ffi_block(*val->value);
        free(val->value);
    }
    free(val);
}

void free_ffi_block_vec(struct FfiVec_FfiBlock* val) {
    if (!val) return;
    for (uintptr_t i = 0; i < val->len; ++i) {
        free_ffi_block(val->entries[i]);
    }
    free(val->entries);
    free(val);
}

void free_ffi_event_record_vec(struct FfiVec_FfiEventRecord* val) {
    if (!val) return;
    for (uintptr_t i = 0; i < val->len; ++i) {
        free(val->entries[i].data.entries);
    }
    free(val->entries);
    free(val);
}

void free_ffi_transaction(struct FfiTransaction val) {
    free_tx_contents(val);
}

void free_ffi_transaction_opt(struct FfiOption_FfiTransaction* val) {
    if (!val) return;
    if (val->is_some && val->value) {
        free_tx_contents(*val->value);
        free(val->value);
    }
    free(val);
}

void free_ffi_transaction_vec(struct FfiVec_FfiTransaction* val) {
    if (!val) return;
    for (uintptr_t i = 0; i < val->len; ++i) {
        free_tx_contents(val->entries[i]);
    }
    free(val->entries);
    free(val);
}

bool is_ok(const enum OperationStatus* self) {
    return self && *self == Ok;
}

bool is_error(const enum OperationStatus* self) {
    return !self || *self != Ok;
}
