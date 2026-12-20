#!/usr/bin/env python3
"""Hosted `logosd` + `logosctl` integration test for `lez_indexer_module`.

Runs `liblogos_lez_indexer_module.{so,dylib}` (linked against `mock_indexer_ffi`)
in `hosted_dynamic` `placement: "process"` under a real `logosd` daemon and verifies:
  1. All 11 typed methods (`start_indexer`, `stop_indexer`, `reset_storage`,
     `get_account`, `get_block_by_id`, `get_block_by_hash`, `get_transaction`,
     `get_blocks`, `get_last_finalized_block_id`, `get_status`,
     `get_transactions_by_account`).
  2. Idempotent `start_indexer` (`already_running: true`) and `stop_indexer` (`was_running: false`).
  3. `<state_dir>` confinement: `<state_dir>/indexer_config.json` created with mode `0600`;
     `reset_storage` rejects `../escape` & `foo/bar` and wipes only `<state_dir>/rocksdb-<channel_id>`,
     leaving sibling files/directories untouched.
  4. Clean `_MODULE_destroy` on `logosctl daemon stop --wait` stops a running indexer
     (verifying `.mock_indexer_running` marker disappears).
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import stat
import subprocess
import sys
import tempfile
import time
from pathlib import Path


def run(cmd: list[str], *, check: bool = True) -> subprocess.CompletedProcess[str]:
    proc = subprocess.run(cmd, capture_output=True, text=True)
    if check and proc.returncode != 0:
        raise RuntimeError(
            f"command failed ({proc.returncode}): {' '.join(cmd)}\n"
            f"--- stdout ---\n{proc.stdout}\n--- stderr ---\n{proc.stderr}"
        )
    return proc


def blake3_hex(b3sum: str, path: Path) -> str:
    out = run([b3sum, "--no-names", str(path)]).stdout.strip()
    if len(out) != 64:
        raise RuntimeError(f"unexpected blake3 digest for {path}: {out!r}")
    return out


def commitment_diag(root_hex: str) -> str:
    return (
        '{'
        '"commitment_model": "logos.commitment-model.2026-10", '
        '"hash_profile": "logos.hash-profile.2026-08.choice-index", '
        '"hash_suite": "logos.hash-suite.blake3-256", '
        f'"schema_root": h\'{root_hex}\''
        '}'
    )


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--logosd", required=True)
    ap.add_argument("--logosctl", required=True)
    ap.add_argument("--module-host", required=True)
    ap.add_argument("--b3sum", required=True)
    ap.add_argument("--module-lib", required=True)
    ap.add_argument("--contract-root", required=True)
    args = ap.parse_args()

    work = Path(tempfile.mkdtemp(prefix="lez-idx-", dir="/tmp"))
    session_dir = work / "s"
    cfg_dir = work / "cfg"
    host_dir = work / "host"
    cfg_dir.mkdir()
    host_dir.mkdir()

    host_bin = host_dir / "logos-module-host"
    shutil.copy2(args.module_host, host_bin)
    host_bin.chmod(0o755)

    mod_hash = blake3_hex(args.b3sum, Path(args.module_lib))

    daemon_cfg = f"""{{
  "format": "logos-core-nim.daemon-config.v1",
  "runtime": {{
    "runtime_instance_id": "assigned-by-init",
    "module_host": "{host_bin}",
    "stop_deadline_ms": 15000,
    "shutdown_grace_ms": 20000
  }},
  "transport": {{
    "write_stall_timeout_ms": 10000
  }},
  "policy": {{
    "kind": "capability-authority",
    "source": "lez-indexer-e2e",
    "recovery": true,
    "rules": []
  }},
  "modules": [
    {{
      "instance": "lez_indexer",
      "module": "lez_indexer_module",
      "implementation": {{
        "strategy": "hosted_dynamic",
        "placement": "process",
        "artifact": {{
          "id": "lez_indexer_module",
          "local_path": "{args.module_lib}",
          "hash": h'{mod_hash}',
          "hash_suite": "logos.hash-suite.blake3-256"
        }}
      }},
      "primary_contract": {commitment_diag(args.contract_root)},
      "state_assignment": "lez_indexer"
    }}
  ],
  "ordering": [],
  "orchestration": {{
    "start": ["lez_indexer"],
    "preparations": [
      {{
        "instance": "lez_indexer",
        "method": "stop_indexer",
        "deadline_ms": 5000
      }}
    ]
  }}
}}
"""
    (cfg_dir / "daemon-config.diag").write_text(daemon_cfg, encoding="utf-8")

    policy_diag = f"""[
  {{
    "kind": "allow",
    "subject": {{"instances": ["lcn_call"]}},
    "scopes": [
      {{
        "kind": "provider-access",
        "contract": {commitment_diag(args.contract_root)},
        "actions": ["discover"]
      }},
      {{
        "kind": "provider-access",
        "contract": {commitment_diag(args.contract_root)},
        "actions": ["call", "establish-route", "renew-route"],
        "providers": {{"instances": ["lez_indexer"]}}
      }}
    ]
  }}
]
"""
    (cfg_dir / "policy.diag").write_text(policy_diag, encoding="utf-8")

    def ctl(*ctl_args: str, check: bool = True) -> subprocess.CompletedProcess[str]:
        return run([args.logosctl, "--session-dir", str(session_dir), *ctl_args], check=check)

    def ctl_call(method: str, params_json: str | None = None) -> dict:
        cmd = ["--json", "call", "lez_indexer_module", method]
        if params_json is not None:
            cmd.extend(["--request", params_json])
        out = ctl(*cmd).stdout
        parsed = json.loads(out)
        if parsed.get("status") != "ok":
            raise RuntimeError(f"call {method} failed: {parsed}")
        return parsed["result"]

    logosd_err = work / "logosd.err"
    proc: subprocess.Popen[str] | None = None
    try:
        print("=== 1. logosctl init ===")
        ctl(
            "init",
            "--config", f"@{cfg_dir / 'daemon-config.diag'}",
            "--policy", f"@{cfg_dir / 'policy.diag'}",
        )

        print("=== 2. Start logosd ===")
        err_fh = logosd_err.open("w", encoding="utf-8")
        proc = subprocess.Popen([args.logosd, "--session-dir", str(session_dir)], stderr=err_fh)

        deadline = time.monotonic() + 60.0
        ready = False
        while time.monotonic() < deadline:
            if proc.poll() is not None:
                err_fh.flush()
                raise RuntimeError(f"logosd exited early ({proc.returncode}):\n{logosd_err.read_text()}")
            res = ctl("--text", "module", "ls", check=False)
            if res.returncode == 0:
                if any(
                    line.startswith("lez_indexer ") and " ready" in line
                    for line in res.stdout.splitlines()
                ):
                    ready = True
                    break
            time.sleep(0.2)
        if not ready:
            err_fh.flush()
            raise RuntimeError(f"lez_indexer did not reach ready:\n{logosd_err.read_text()}")

        # Find the host-provisioned state_dir for `lez_indexer`
        state_dir = session_dir / "state" / "modules" / "lez_indexer"
        assert state_dir.is_dir(), f"expected state dir at {state_dir}, got {list((session_dir / 'state' / 'modules').iterdir())}"
        print(f"state_dir: {state_dir}")

        print("=== 3. Query before start returns not-started ===")
        st_pre = ctl_call("get_status")
        assert st_pre["failure"]["code"] == "not-started", st_pre

        print("=== 4. start_indexer (structured) + idempotency + 0600 config ===")
        ch = "8301010101010101010101010101010101010101010101010101010101010101"
        r_start = ctl_call(
            "start_indexer",
            f'{{"channel_id": "{ch}", "bedrock_url": "http://127.0.0.1:8080", "allow_chain_reset": true}}',
        )
        assert r_start == {"status": "ok", "already_running": False}, r_start

        cfg_file = state_dir / "indexer_config.json"
        assert cfg_file.is_file(), f"missing {cfg_file}"
        mode = stat.S_IMODE(os.lstat(cfg_file).st_mode)
        assert mode == 0o600, f"expected 0600 on {cfg_file}, got {oct(mode)}"
        assert (state_dir / ".mock_indexer_running").is_file()
        assert (state_dir / f"rocksdb-{ch}" / "CURRENT").is_file()

        # Idempotent second start_indexer
        r_start2 = ctl_call(
            "start_indexer",
            f'{{"channel_id": "{ch}", "bedrock_url": "http://127.0.0.1:8080"}}',
        )
        assert r_start2 == {"status": "ok", "already_running": True}, r_start2

        print("=== 5. Exercise all 8 query methods ===")
        st = json.loads(ctl_call("get_status")["value"])
        assert st["state"] == "CaughtUp" and st["indexed_block_id"] == 42, st

        tip = ctl_call("get_last_finalized_block_id")
        assert tip == {"block_id": "42"}, tip

        acc = json.loads(ctl_call("get_account", f'{{"account_id": "07{"0" * 62}"}}')["value"])
        assert acc["nonce"] == "7" and acc["balance"] == "1000000000007", acc

        blk = json.loads(ctl_call("get_block_by_id", '{"block_id": "42"}')["value"])
        assert blk["block_id"] == "42" and blk["bedrock_status"] == "Finalized", blk

        blk_h = json.loads(ctl_call("get_block_by_hash", f'{{"hash": "2a{"2" * 62}"}}')["value"])
        assert blk_h["block_id"] == "42", blk_h

        tx = json.loads(ctl_call("get_transaction", f'{{"hash": "11{"0" * 62}"}}')["value"])
        assert tx["type"] == "Public", tx

        blks = json.loads(ctl_call("get_blocks", '{"limit": "10"}')["value"])
        assert len(blks) == 2 and blks[0]["block_id"] == "42", blks

        txs = json.loads(
            ctl_call("get_transactions_by_account", f'{{"account_id": "02{"0" * 62}", "offset": "0", "limit": "5"}}')["value"]
        )
        assert len(txs) == 2, txs

        print("=== 6. Path-traversal rejection & reset_storage confinement ===")
        sibling = state_dir / "keep_me.txt"
        sibling.write_text("do-not-delete", encoding="utf-8")

        for bad_ch in ("../escape", "foo/bar"):
            r_bad = ctl_call("reset_storage", f'{{"channel_id": "{bad_ch}"}}')
            assert r_bad["failure"]["code"] == "invalid-argument", (bad_ch, r_bad)
        # Running indexer must NOT have been disrupted by invalid reset_storage
        assert (state_dir / ".mock_indexer_running").is_file()

        r_reset = ctl_call("reset_storage", f'{{"channel_id": "{ch}"}}')
        assert r_reset["status"] == "ok" and int(r_reset["removed_entries"]) >= 2, r_reset
        assert not (state_dir / f"rocksdb-{ch}").exists()
        assert not (state_dir / ".mock_indexer_running").exists()
        assert sibling.is_file(), "reset_storage touched sibling file!"
        assert cfg_file.is_file(), "reset_storage touched indexer_config.json!"

        print("=== 7. stop_indexer idempotency & config_json start + clean destroy ===")
        r_stop = ctl_call("stop_indexer")
        assert r_stop == {"status": "ok", "was_running": False}, r_stop

        cfg_json = json.dumps({
            "consensus_info_polling_interval": "1s",
            "bedrock_config": {"addr": "http://127.0.0.1:8080"},
            "channel_id": "chan_from_json",
            "allow_chain_reset": False,
        })
        r_start3 = ctl_call("start_indexer", json.dumps({"config_json": cfg_json}))
        assert r_start3 == {"status": "ok", "already_running": False}, r_start3
        assert (state_dir / ".mock_indexer_running").is_file()

        print("=== 8. Clean logosd shutdown (verifies _MODULE_destroy stops running indexer) ===")
        ctl("daemon", "stop", "--wait")
        rc = proc.wait(timeout=30)
        if rc != 0:
            err_fh.flush()
            raise RuntimeError(f"logosd exited with {rc}:\n{logosd_err.read_text()}")
        proc = None
        assert not (state_dir / ".mock_indexer_running").exists(), "_MODULE_destroy did not stop indexer!"

        print("PASSED hosted lez_indexer_module end-to-end test")
        return 0
    except Exception:
        if logosd_err.exists():
            print("=== logosd.err ===", file=sys.stderr)
            print(logosd_err.read_text(errors="replace"), file=sys.stderr)
        logs_dir = session_dir / "logs"
        if logs_dir.exists():
            for p in sorted(logs_dir.iterdir()):
                print(f"=== {p.name} ===", file=sys.stderr)
                print(p.read_text(errors="replace"), file=sys.stderr)
        raise
    finally:
        if proc is not None and proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
