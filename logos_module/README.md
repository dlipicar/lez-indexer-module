# `lez_indexer_module` (Logos Core C++20 SDK Module)

Native [`logos-sdk-cpp`](https://github.com/logos-co/logos-sdk-cpp) (`v0.7.0-rc`) module port of upstream [`logos-blockchain/lez-indexer-module`](https://github.com/logos-blockchain/lez-indexer-module) (`v1.2.2`, commit `55cf6c7f`) for `logos-core-nim` (`placement: "process"`).

All upstream files outside `logos_module/` remain untouched (`git diff 55cf6c7f -- ':!logos_module'` is empty). This port compiles upstream `../src/lez_ffi_marshalling.cpp` directly alongside the Logos Core C++20 provider and strict `<state_dir>` confinement layer.

---

## Contract & Provenance

- **Module name:** `lez_indexer_module`
- **CDDL contract:** [`lez_indexer_module.cddl`](./lez_indexer_module.cddl)
- **Contract schema root (BLAKE3-256, recomputed from CDDL by `lcn-common describe`):**
  `b24d50e01ccea3976456fd1763965b77f326e214bf1b448f470af2459029eca4`
- **Placement:** `process` (`hosted_dynamic` in `logosd`, enforcing `[G111]` one active instance per process)
- **Upstream base:** `logos-blockchain/lez-indexer-module@55cf6c7f` (`v1.2.2`)

### 11 Typed Methods

| Method | Purpose |
| --- | --- |
| `start_indexer` | Start ingestion from structured `{ channel_id, bedrock_url, ?consensus_info_polling_interval, ?allow_chain_reset }` or validated `{ config_json }`. Idempotent when already running (`already_running: true`). |
| `stop_indexer` | Stop ingestion and release `IndexerServiceFFI*`. Idempotent when stopped (`was_running: false`). |
| `reset_storage` | Validate `channel_id`, stop ingestion if running, and wipe `<state_dir>/rocksdb-<channel_id>`. |
| `get_account` | Query account by Base58 (canonical) or 32-byte hex id (`shards` layout). |
| `get_block_by_id` | Query block by strict unsigned decimal `block_id`. |
| `get_block_by_hash` | Query block by 32-byte hex hash. |
| `get_transaction` | Query transaction by 32-byte hex hash. |
| `get_blocks` | Paginate blocks back from optional decimal `before` cursor with decimal `limit`. |
| `get_last_finalized_block_id` | Tip finalized block id as a bare decimal string. |
| `get_status` | Verbatim `IndexerStatus` JSON owned by `indexer_core`. |
| `get_transactions_by_account` | Paginate transactions touching `account_id` by decimal `offset`/`limit`. |

---

## LEZ `v0.3.1` vs `0.4.x` Compatibility Boundary (`LZ-C2`)

Upstream `lez-indexer-module@55cf6c7f` (`v1.2.2`, latest release tag and tip of `main`) targets **LEZ `v0.3.1`** (`1a003bfbfb89fcf987f62975cd08a401169e1b8c`), where `indexer_ffi` uses the `v0.3.1` **`shards`** account/transaction C ABI (`FfiAccount.shards`, `FfiProgramShardSelectorList`, `query_account -> FfiAccount*`, `free_ffi_account`, `is_error`).

Audit of `logos-execution-zone` `0.4.x` revisions:
- **`34782113` (`v0.4.1`)**: `lez/indexer/ffi` still exists, **but** its C ABI is incompatible with `lez-indexer-module@55cf6c7f`'s `src/lez_ffi_marshalling.cpp` (`shards` was replaced by `actor_states`, `FfiPublicMessage` changed to `FfiPublicExecutionContext` + `FfiRootCall`, `query_account` returns `FfiOption_FfiAccount`, `ffi_types.h` was split out, and `is_error` was removed).
- **`d9224c9b` (`0.4.x`, used by `lez_core` `v0.8.1`)**: `lez/indexer` (`indexer_ffi`) was removed completely; explorer/indexer queries are embedded directly in `core_ffi` (`lez_core`).

Therefore, this port pins LEZ **`v0.3.1` (`1a003bfbfb89fcf987f62975cd08a401169e1b8c`)** with `lez-rust-overlay@b2ccad3b67335d368eef49ec48b9c8166858e73d` (`rust-toolchain.toml` channel `1.98.1`).

> **Wire compatibility note (`LZ-C2`):** An `indexer_ffi` compiled from LEZ `v0.3.1` (`shards`) **cannot** deserialize LEZ `0.4.x` (`actor_states`) accounts or blocks (e.g., `https://testnet.lez.logos.co/` or a `0.4.x` `lez_core` sequencer). For LEZ `0.4.x` networks (including `LEZ App` / `lez_wallet_ui`'s `ExplorerService`), route explorer queries to `lez_core` (`v0.8.1` / `d9224c9b`). Use `lez_indexer_module` strictly against LEZ `v0.3.1` channels/nodes.

---

## Security & Confinement Invariants (`LZ-C4`, `[G111]`, `[G549]`)

1. **Host-provisioned `<state_dir>` required at `_MODULE_init`:**
   - `_MODULE_init` refuses to initialize if `init.state_dir` is absent, empty, relative, contains NUL bytes, does not exist as a directory, or is a symlink (`lstat`).
2. **No caller-supplied filesystem paths (`config_path` removed):**
   - Neither `start_indexer` nor `reset_storage` accepts a filesystem path.
   - `start_indexer` validates structured fields (or `config_json`, rejecting `bedrock_config.auth`) and atomically writes `<state_dir>/indexer_config.json` with mode `0600` using `openat(..., O_CREAT | O_EXCL | O_NOFOLLOW, 0600)` + `fchmod` + `renameat`, refusing symlinks or non-regular files.
3. **Strict `channel_id` validation & confined `reset_storage`:**
   - Every `channel_id` is validated against `^[A-Za-z0-9_-]{1,64}$` (rejecting `/`, `\`, `.`, `..`, NUL, whitespace, empty strings, and strings > 64 bytes).
   - `reset_storage` validates `channel_id` before stopping a running indexer, then removes strictly `<state_dir>/rocksdb-<channel_id>` using `openat`/`fstatat(..., AT_SYMLINK_NOFOLLOW)`/`unlinkat` (`O_NOFOLLOW`), refusing symlinks and leaving sibling files/directories untouched.
4. **One-instance-per-process & clean teardown (`[G111]`):**
   - Only one live `LezIndexerModule` instance is permitted per process (verified by both unit tests and `lcn-conform --one-instance`).
   - `_MODULE_destroy` (and `~LezIndexerModule`) stops any running `IndexerServiceFFI*` via `::stop_indexer` before returning and releasing the `[G111]` slot.
5. **Darwin `[G549]` Metal Toolchain Pin (`nix/lez.nix`, `nix/platform-checks.nix`):**
   - `indexer_ffi` is built from our own `nix/lez.nix` recipe pinning `LCN_METAL_TOOLCHAIN = "com.apple.dt.toolchain.Metal.32023.922.4"` with a hashed `xcrun` wrapper and without appending `/usr/bin` to `PATH`.
   - Verified on `aarch64-darwin` by all three `[G549]` checks:
     - `lez-indexer-module-metal-pin-hashed`
     - `lez-indexer-module-indexer-ffi-ours` (`otool -l` `LC_RPATH` + `otool -L` `@rpath/libindexer_ffi.dylib`)
     - `lez-indexer-module-no-usr-bin`

---

## Building & Running Checks

```bash
# Build the native module package (real LEZ v0.3.1 indexer_ffi)
nix build ./logos_module

# Run all checks (logos-module-check, lcn-conform --one-instance, unit-tests, hosted-e2e,
# plus on aarch64-darwin: metal-pin-hashed, indexer-ffi-ours, no-usr-bin)
nix flake check ./logos_module -L
```
