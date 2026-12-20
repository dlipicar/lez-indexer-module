# LEZ v0.3.1's `indexer_ffi`, built with our own copy of LEZ's recipe (DECISIONS G546, G549; LZ-C2, LZ-C5).
# LEZ is taken by commit (`1a003bfbfb89fcf987f62975cd08a401169e1b8c`, which tag `v0.3.1` names) with its
# own `Cargo.lock` and `rust-toolchain.toml` (channel 1.98.1, pinned via `lez-rust-overlay` `b2ccad3b`).
# Nothing in LEZ is patched: the build arguments below repeat LEZ v0.3.1's `flake.nix` `commonArgs`
# (l.154-182) and its `indexerFfiPackage` (l.200-214), with three changes, all for macOS:
#
# 1. [G549] The Metal Toolchain is pinned. `LCN_METAL_TOOLCHAIN` is a derivation attribute, so it is
#    hashed into every derivation made from `commonArgs`, and our `xcrun` (itself a hashed input) runs
#    `metal`/`metallib` only from the cryptex mount whose `ToolchainInfo.plist` names that identifier,
#    and fails, naming the pin and what it found, when none does. LEZ's wrapper takes the first mount
#    its glob matches and falls back to the system's own lookup; ours does neither.
# 2. [G549] `/usr/bin` is not appended to the build's PATH. Our `xcrun` calls `/usr/bin/xcrun` by its
#    full path for the SDK path and for every call that is not `metal`/`metallib`; that is the one
#    system tool.
# 3. [IMPL] `indexer_ffi` gets a dependency build of its own (`buildDepsOnly`) with its final cargo
#    arguments (`-p indexer_ffi`).
#
# The darwin sandbox is off on every macOS builder (`sandbox = false`, the macOS default; LEZ
# flake.nix:176): the build reads the Metal Toolchain from the system (the owner's exception, G549).
{ lez, system }:
let
  inherit (lez.inputs)
    nixpkgs
    logos-nix
    rust-overlay
    crane
    logos-blockchain-circuits
    rust-rapidsnark
    ;
  pkgs = import nixpkgs {
    inherit system;
    overlays = logos-nix.lib.nativeOverlays ++ [ rust-overlay.overlays.default ];
  };
  lib = pkgs.lib;
  isDarwin = pkgs.stdenv.isDarwin;
  rustToolchain = pkgs.rust-bin.fromRustupToolchainFile "${lez}/rust-toolchain.toml";
  craneLib = (crane.mkLib pkgs).overrideToolchain rustToolchain;
  src = lez.outPath;

  # LEZ v0.3.1 `Cargo.lock` pins `risc0-circuit-recursion` whose build.rs reads `RECURSION_SRC_PATH`
  # to avoid downloading the zkr zip inside the Nix build (mirrors LEZ v0.3.1 flake.nix l.63-101).
  cargoLock = builtins.fromTOML (builtins.readFile "${lez}/Cargo.lock");
  risc0CircuitRecursion = builtins.head (
    builtins.filter (p: p.name == "risc0-circuit-recursion") cargoLock.package
  );
  risc0CircuitRecursionCrate = pkgs.fetchurl {
    url = "https://static.crates.io/crates/risc0-circuit-recursion/${risc0CircuitRecursion.version}/download";
    sha256 = risc0CircuitRecursion.checksum;
    name = "risc0-circuit-recursion-${risc0CircuitRecursion.version}.crate";
  };
  recursionZkrHash =
    let
      hashFile = pkgs.runCommand "extract-risc0-recursion-zkr-hash"
        { nativeBuildInputs = [ pkgs.gnutar ]; }
        ''
          tmp=$(mktemp -d)
          tar xf ${risc0CircuitRecursionCrate} -C "$tmp"
          hash=$(grep -o '"[0-9a-f]\{64\}"' \
            "$tmp/risc0-circuit-recursion-${risc0CircuitRecursion.version}/build.rs" \
            | head -1 | tr -d '"')
          printf '%s' "$hash" > $out
        '';
    in
    builtins.replaceStrings [ "\n" " " ] [ "" "" ] (builtins.readFile hashFile);
  recursionZkr = pkgs.fetchurl {
    url = "https://risc0-artifacts.s3.us-west-2.amazonaws.com/zkr/${recursionZkrHash}.zip";
    sha256 = recursionZkrHash;
  };

  # [G549] The pinned Metal Toolchain: the `Identifier` of its `ToolchainInfo.plist`.
  metalToolchain = "com.apple.dt.toolchain.Metal.32023.922.4";

  # [G549] `xcrun` for risc0-sys's Metal kernels. The mount is chosen strictly by the pin.
  xcrun = pkgs.writeShellScriptBin "xcrun" ''
    pin=${lib.escapeShellArg metalToolchain}
    orig=("$@")

    sdk=
    tool=
    args=()
    while [ $# -gt 0 ]; do
      case "$1" in
        --sdk) sdk=$2; shift 2 ;;
        metal|metallib)
          if [ -z "$tool" ]; then tool=$1; else args+=("$1"); fi
          shift
          ;;
        *) args+=("$1"); shift ;;
      esac
    done

    if [ -z "$tool" ]; then
      exec /usr/bin/xcrun "''${orig[@]}"
    fi

    chosen=
    found=
    for tc in /var/run/com.apple.security.cryptexd/mnt/*/Metal.xctoolchain; do
      [ -f "$tc/ToolchainInfo.plist" ] || continue
      id=$(${pkgs.python3}/bin/python3 -I -c '
    import plistlib, sys
    with open(sys.argv[1], "rb") as f:
        print(plistlib.load(f).get("Identifier", ""))
    ' "$tc/ToolchainInfo.plist" 2>/dev/null || true)
      found="$found''${found:+, }$tc ($id)"
      if [ "$id" = "$pin" ] && [ -z "$chosen" ]; then
        chosen=$tc
      fi
    done
    if [ -z "$chosen" ]; then
      echo "xcrun (lez_indexer_module): no Metal Toolchain mount names $pin;" \
        "found: ''${found:-none}. Install it with: xcodebuild -downloadComponent MetalToolchain" >&2
      exit 1
    fi
    cand=$chosen/usr/bin/$tool
    if [ ! -x "$cand" ]; then
      echo "xcrun (lez_indexer_module): $cand is missing from the pinned toolchain" >&2
      exit 1
    fi
    if [ "$tool" = metal ] && [ -n "$sdk" ]; then
      sysroot=$(/usr/bin/xcrun --sdk "$sdk" --show-sdk-path 2>/dev/null || true)
      if [ -n "$sysroot" ]; then
        exec "$cand" -isysroot "$sysroot" "''${args[@]}"
      fi
    fi
    exec "$cand" "''${args[@]}"
  '';

  commonArgs = {
    inherit src;
    buildInputs = [
      pkgs.openssl
      pkgs.pcsclite
    ];
    nativeBuildInputs = [
      pkgs.pkg-config
      pkgs.clang
      pkgs.llvmPackages.libclang.lib
      pkgs.gnutar
      pkgs.python3
    ];
    LIBCLANG_PATH = "${pkgs.llvmPackages.libclang.lib}/lib";
    LBC_ROOT_DIR = logos-blockchain-circuits.packages.${system}.default;
    RAPIDSNARK_LIB_DIR = rust-rapidsnark.packages.${system}.rapidsnark;
    RECURSION_SRC_PATH = "${recursionZkr}";
    preBuild = ''
      export HOME=$(mktemp -d)
    ''
    + lib.optionalString isDarwin ''
      export PATH="${xcrun}/bin:$PATH"
    '';
  }
  // lib.optionalAttrs isDarwin {
    LCN_METAL_TOOLCHAIN = metalToolchain;
  };

  version = "0.3.1";

  indexerFfiArgs = "-p indexer_ffi";
  indexerFfiDeps = craneLib.buildDepsOnly (
    commonArgs
    // {
      pname = "lcn-lez-indexer-ffi";
      inherit version;
      cargoExtraArgs = indexerFfiArgs;
    }
  );
  indexerFfi = craneLib.buildPackage (
    commonArgs
    // {
      pname = "lcn-lez-indexer-ffi";
      inherit version;
      cargoArtifacts = indexerFfiDeps;
      cargoExtraArgs = indexerFfiArgs;
      doCheck = false;
      postInstall = ''
        mkdir -p $out/include
        cp lez/indexer/ffi/indexer_ffi.h $out/include/
      ''
      + lib.optionalString isDarwin ''
        install_name_tool -id @rpath/libindexer_ffi.dylib $out/lib/libindexer_ffi.dylib
      '';
    }
  );
in
{
  inherit
    pkgs
    rustToolchain
    craneLib
    metalToolchain
    xcrun
    indexerFfi
    indexerFfiDeps
    ;
  # LEZ's own `indexer_ffi` at this pin: named only so the "ours, not LEZ's" check can compare
  # store paths without fetching or building LEZ's derivation.
  lezIndexerFfi = lez.packages.${system}.indexer;
  # Every derivation the Metal Toolchain pin must reach (G549).
  pinnedDerivations = {
    inherit
      indexerFfiDeps
      indexerFfi
      ;
  };
}
