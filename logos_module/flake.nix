# lez_indexer_module's Logos Core C++20 SDK flake (`logos_module/`).
#
# Keeps upstream `logos-blockchain/lez-indexer-module@55cf6c7f` (`v1.2.2`) files
# completely untouched while building `liblogos_lez_indexer_module.{so,dylib}` against
# unified `v0.7.0-rc` `logos-sdk-cpp` + `logos-sdk-common` and our `[G549]`-pinned
# LEZ `v0.3.1` (`1a003bfbfb89fcf987f62975cd08a401169e1b8c`) `indexer_ffi`.
{
  description = "lez_indexer_module: LEZ v0.3.1 indexer as a Logos Core C++20 module";

  inputs = {
    logos-sdk-common.url = "github:logos-co/logos-sdk-common/cef76dbea36646ac9cb585e67a00b587f967b336";
    logos-sdk-cpp = {
      url = "github:logos-co/logos-sdk-cpp/226ea98ef0c185d613a346f07e22329008a4c0f3";
      inputs.logos-sdk-common.follows = "logos-sdk-common";
    };
    logos-sdk-nim = {
      url = "github:logos-co/logos-sdk-nim/9226c7aa24e296728bb3f3dcec15f20389a7c86e";
      inputs.logos-sdk-common.follows = "logos-sdk-common";
    };
    logos-core-nim = {
      url = "github:logos-co/logos-core-nim/f1f4a70028a7437799f957b1b5720422062f7bb6";
      inputs.logos-sdk-common.follows = "logos-sdk-common";
      inputs.logos-sdk-nim.follows = "logos-sdk-nim";
    };
    logosd-nim = {
      url = "github:logos-co/logosd-nim/2857cba2e570580e6b38a216ec0b5c4e5448f9bf";
      inputs.logos-sdk-common.follows = "logos-sdk-common";
      inputs.logos-sdk-nim.follows = "logos-sdk-nim";
      inputs.logos-core-nim.follows = "logos-core-nim";
    };
    # Used for `logos-module-check --allow-undef-prefix` (process placement with external C FFI lib).
    logos-sdk-rust = {
      url = "github:logos-co/logos-sdk-rust/b9240f127b52fb447f060c2c27cae244dd7a0b73";
      inputs.logos-sdk-common.follows = "logos-sdk-common";
      inputs.logos-sdk-nim.follows = "logos-sdk-nim";
      inputs.logosd-nim.follows = "logosd-nim";
    };
    nixpkgs.follows = "logos-sdk-common/nixpkgs";

    # LEZ v0.3.1 (`1a003bfbfb89fcf987f62975cd08a401169e1b8c`), pinned to the exact rust-overlay
    # commit from upstream `lez-indexer-module@55cf6c7f` so `rust-toolchain.toml` (1.98.1) resolves.
    lez-rust-overlay.url = "github:oxalica/rust-overlay/b2ccad3b67335d368eef49ec48b9c8166858e73d";
    lez = {
      url = "github:logos-blockchain/logos-execution-zone/1a003bfbfb89fcf987f62975cd08a401169e1b8c";
      inputs.rust-overlay.follows = "lez-rust-overlay";
    };
  };

  outputs =
    {
      self,
      nixpkgs,
      logos-sdk-common,
      logos-sdk-cpp,
      logos-sdk-nim,
      logos-core-nim,
      logosd-nim,
      logos-sdk-rust,
      lez-rust-overlay,
      lez,
    }:
    let
      inherit (nixpkgs) lib;
      systems = [
        "x86_64-linux"
        "aarch64-linux"
        "aarch64-darwin"
      ];
      forAllSystems = f: lib.genAttrs systems f;

      perSystem =
        system:
        let
          pkgs = nixpkgs.legacyPackages.${system};
          isDarwin = pkgs.stdenv.hostPlatform.isDarwin;
          isLinux = pkgs.stdenv.hostPlatform.isLinux;
          ext = if isDarwin then "dylib" else "so";
          expExt = if isDarwin then "exp" else "map";
          stdenv = if isDarwin then pkgs.llvmPackages_21.stdenv else pkgs.gcc15Stdenv;

          lcnCommon = logos-sdk-common.packages.${system}.lcn-common;
          lcnConform = logos-sdk-common.packages.${system}.lcn-conform;
          logosSdkCpp = logos-sdk-cpp.packages.${system}.logos-sdk-cpp;
          logosModuleCheck = lib.getExe' logos-sdk-rust.packages.${system}.logos-module-check "logos-module-check";
          logosd = logosd-nim.packages.${system}.logosd;
          logosctl = logosd-nim.packages.${system}.logosctl;

          # Full repository tree root (needed to compile upstream `../src/lez_ffi_marshalling.cpp`
          # with zero diff outside `logos_module/`).
          repoSrc = self.sourceInfo;

          # [G549] Our pinned LEZ v0.3.1 `indexer_ffi` build.
          lezBuild = import ./nix/lez.nix {
            inherit lez system;
          };
          indexerFfi = lezBuild.indexerFfi;

          # 1. Describe `lez_indexer_module.cddl` and render C++20 provider bindings & export lists.
          generated = pkgs.runCommand "lez-indexer-module-generated"
            {
              nativeBuildInputs = [
                lcnCommon
                logosSdkCpp
                pkgs.python3
              ];
            }
            ''
              set -euo pipefail
              mkdir -p $out

              lcn-common describe --out:$out ${./lez_indexer_module.cddl}
              logos-cpp-gen render $out/lez_indexer_module.lcnbd --out:$out

              python3 - "$out/lez_indexer_module_types.h" "LOGOS_DOCUMENT_lez_indexer_ROOT" "$out/lez_indexer.root" <<'PY'
              import re, sys
              text = open(sys.argv[1]).read()
              prefix = sys.argv[2]
              words = [re.search(rf"#define {prefix}_{i} 0x([0-9a-fA-F]+)ULL", text).group(1).zfill(16) for i in range(4)]
              open(sys.argv[3], "w").write("".join(words).lower())
              PY

              test -s $out/lez_indexer_module.lcnbd
              test -s $out/lez_indexer_module.hpp
              test -s $out/lez_indexer_module_module.cpp
              test -s $out/lez_indexer_module.${expExt}
              test -s $out/lez_indexer.root
            '';

          # 2. In-memory C mock of LEZ v0.3.1 `indexer_ffi.h` for unit + hosted `logosd` tests.
          mockIndexerFfi = stdenv.mkDerivation {
            name = "lcn-lez-indexer-ffi-mock";
            dontUnpack = true;
            buildPhase = ''
              set -eo pipefail
              mkdir -p lib include
              cp ${lez}/lez/indexer/ffi/indexer_ffi.h include/
            ''
            + (
              if isDarwin then
                ''
                  cc -std=c11 -O2 -Wall -Wextra -Werror -dynamiclib \
                    -install_name @rpath/libindexer_ffi.dylib \
                    -Iinclude \
                    -o lib/libindexer_ffi.dylib ${./tests/mock_indexer_ffi.c}
                ''
              else
                ''
                  cc -std=c11 -O2 -Wall -Wextra -Werror -shared -fPIC \
                    -Wl,-soname,libindexer_ffi.so \
                    -Iinclude \
                    -o lib/libindexer_ffi.so ${./tests/mock_indexer_ffi.c}
                ''
            );
            installPhase = ''
              mkdir -p $out/lib $out/include
              cp lib/libindexer_ffi.${ext} $out/lib/
              cp include/indexer_ffi.h $out/include/
            '';
          };

          # Helper to build `liblogos_lez_indexer_module.{so,dylib}` against either real or mock `indexer_ffi`.
          # Uses `LogosSdkConfig.cmake` with `PLACEMENT process` and static C++ runtime (`SHARED_RUNTIME=OFF`).
          mkModuleLib =
            { pname, ffiPkg }:
            stdenv.mkDerivation {
              inherit pname;
              version = "1.2.2";
              src = ./.;
              nativeBuildInputs = [
                pkgs.cmake
                logosSdkCpp
                pkgs.nlohmann_json
                pkgs.python3
              ] ++ (if isLinux then [ pkgs.binutils ] else [ pkgs.darwin.cctools ]);
              cmakeFlags = [
                "-DCMAKE_BUILD_TYPE=Release"
                "-DCMAKE_PREFIX_PATH=${logosSdkCpp}"
                "-DLOGOS_PLACEMENT=process"
                "-DLOGOS_SHARED_RUNTIME=OFF"
                "-DLOGOS_GENERATED_DIR=${generated}"
                "-DLEZ_INDEXER_UPSTREAM_DIR=${repoSrc}"
                "-DLOGOS_INDEXER_FFI_INCLUDE_DIR=${ffiPkg}/include"
                "-DLOGOS_INDEXER_FFI_LIB_DIR=${ffiPkg}/lib"
              ];
              installPhase = ''
                runHook preInstall
                mkdir -p $out/lib
                cp liblogos_lez_indexer_module.${ext} $out/lib/
                runHook postInstall
              '';
            };

          moduleLibReal = mkModuleLib {
            pname = "logos-lez-indexer-module";
            ffiPkg = indexerFfi;
          };

          moduleLibMock = mkModuleLib {
            pname = "logos-lez-indexer-module-mock";
            ffiPkg = mockIndexerFfi;
          };

          # 3. Exported package layout (real `[G549]` LEZ v0.3.1 `indexer_ffi`).
          lez-indexer-module = pkgs.runCommand "lez-indexer-module"
            {
              passthru = {
                inherit
                  moduleLibReal
                  moduleLibMock
                  generated
                  lezBuild
                  indexerFfi
                  mockIndexerFfi
                  ;
              };
            }
            ''
              set -euo pipefail
              mkdir -p $out/lib
              cp ${moduleLibReal}/lib/liblogos_lez_indexer_module.${ext} $out/lib/
              cp ${./lez_indexer_module.cddl} $out/lez_indexer_module.cddl
              cp ${generated}/lez_indexer_module.lcnbd $out/lez_indexer_module.lcnbd
              cp ${generated}/lez_indexer_module.${expExt} $out/lez_indexer_module.${expExt}
              cp ${generated}/lez_indexer.root $out/lez_indexer.root
            '';

          # 4. Binary ABI & packaging hygiene check (`logos-module-check --lang cpp --placement process`).
          glibcFloor = if isLinux then pkgs.glibc.version else null;
          floorFlag = lib.optionalString (glibcFloor != null) "--glibc-floor ${glibcFloor}";
          undefAllowFlags = lib.concatStringsSep " " [
            "--allow-undef-prefix start_indexer"
            "--allow-undef-prefix stop_indexer"
            "--allow-undef-prefix query_"
            "--allow-undef-prefix free_ffi_"
            "--allow-undef-prefix free_cstring"
            # GCC static-libstdc++ weak pthread/eh symbols allowed by logos-sdk-cpp's checker
            "--allow-undef-prefix pthread_"
            "--allow-undef-prefix __register_frame_info"
            "--allow-undef-prefix __deregister_frame_info"
          ];
          moduleCheck = pkgs.runCommand "lez-indexer-module-binary-check"
            {
              nativeBuildInputs = [ pkgs.python3 ] ++ lib.optional isLinux pkgs.binutils ++ lib.optional isDarwin pkgs.darwin.cctools;
            }
            ''
              set -euo pipefail
              ${logosModuleCheck} ${lez-indexer-module}/lib/liblogos_lez_indexer_module.${ext} \
                --exports ${generated}/lez_indexer_module.${expExt} \
                --lang cpp --placement process \
                ${undefAllowFlags} ${floorFlag} 2>&1 | tee $out
            '';

          # 5. Conformance check via `lcn-conform --one-instance --state-dir` directly on the REAL module library.
          conformCheck = pkgs.runCommand "lez-indexer-module-conform" { } ''
            set -euo pipefail
            STATE_DIR=$TMPDIR/state
            mkdir -m 0700 "$STATE_DIR"
            ${lcnConform}/bin/lcn-conform check \
              "${lez-indexer-module}/lib/liblogos_lez_indexer_module.${ext}" \
              --module:lez_indexer_module \
              --one-instance \
              --desc:${generated}/lez_indexer_module.lcnbd \
              --state-dir:"$STATE_DIR" \
              2>&1 | tee report.txt
            mkdir -p $out
            cp report.txt $out/
          '';

          # 6. C++20 unit tests (confinement, path-traversal, symlink refusal, 0600 config, [G111], all 11 methods).
          unitTests = stdenv.mkDerivation {
            name = "lez-indexer-module-unit-tests";
            dontUnpack = true;
            buildPhase = ''
              set -eo pipefail
              c++ -std=c++20 -O2 -Wall -Wextra -Wpedantic -Werror -pthread \
                -I${logosSdkCpp}/include \
                -I${generated} \
                -I${./include} \
                -I${repoSrc}/src \
                -isystem ${mockIndexerFfi}/include \
                -isystem ${pkgs.nlohmann_json}/include \
                -o test_lez_indexer_unit \
                ${./tests/test_lez_indexer_unit.cpp} \
                ${./src/lez_indexer_confinement.cpp} \
                ${./src/lez_indexer_logos.cpp} \
                ${repoSrc}/src/lez_ffi_marshalling.cpp \
                ${mockIndexerFfi}/lib/libindexer_ffi.${ext} \
                -Wl,-rpath,${mockIndexerFfi}/lib
              ./test_lez_indexer_unit 2>&1 | tee report.txt
            '';
            installPhase = ''
              mkdir -p $out
              cp report.txt $out/
            '';
          };

          # 7. Real hosted `logosd` + `logosctl` end-to-end integration test (`placement: "process"`).
          hostedE2e = pkgs.runCommand "lez-indexer-module-hosted-e2e"
            {
              nativeBuildInputs = [
                pkgs.python3
                pkgs.b3sum
                logosd
                logosctl
              ];
            }
            ''
              set -euo pipefail
              mkdir -p $out
              python3 ${./tests/run_hosted_e2e.py} \
                --logosd ${lib.getExe logosd} \
                --logosctl ${lib.getExe logosctl} \
                --module-host ${logosd}/libexec/logos-core/logos-module-host \
                --b3sum ${lib.getExe pkgs.b3sum} \
                --module-lib ${moduleLibMock}/lib/liblogos_lez_indexer_module.${ext} \
                --contract-root "$(cat ${generated}/lez_indexer.root)" \
                2>&1 | tee $out/report.txt
            '';

          # 8. [G549] Darwin Metal Toolchain checks (`metal-pin-hashed`, `indexer-ffi-ours`, `no-usr-bin`).
          platformChecks = lib.optionalAttrs isDarwin (
            import ./nix/platform-checks.nix {
              inherit pkgs lezBuild;
              package = lez-indexer-module;
            }
          );
        in
        {
          packages = {
            inherit lez-indexer-module indexerFfi mockIndexerFfi;
            default = lez-indexer-module;
          };
          checks = {
            logos-module-check = moduleCheck;
            lcn-conform = conformCheck;
            unit-tests = unitTests;
            hosted-e2e = hostedE2e;
          } // platformChecks;
          devShells.default = pkgs.mkShell {
            packages = [
              pkgs.cmake
              pkgs.python3
              pkgs.nlohmann_json
              lcnCommon
              lcnConform
              logosSdkCpp
            ];
          };
        };

      bySystem = forAllSystems perSystem;
    in
    {
      packages = forAllSystems (s: bySystem.${s}.packages);
      checks = forAllSystems (s: bySystem.${s}.checks);
      devShells = forAllSystems (s: bySystem.${s}.devShells);
    };
}
