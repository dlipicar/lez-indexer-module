# [G549] / `LZ-C5` Darwin Metal Toolchain checks for `lez_indexer_module`.
# Mirrors `logos-lez-rln-module/logos_module/nix/platform-checks.nix`:
#   1. `metal-pin-hashed`: every pinned LEZ derivation's `.drv` names `LCN_METAL_TOOLCHAIN`
#      and our hashed `xcrun` wrapper (never reading LEZ's unpinned wrapper).
#   2. `indexer-ffi-ours`: `liblogos_lez_indexer_module.dylib` loads `@rpath/libindexer_ffi.dylib`
#      strictly from our `indexerFfi` derivation (`LC_RPATH == ${ours}/lib`, never LEZ's own).
#   3. `no-usr-bin`: no pinned derivation names `/usr/bin`, and our `xcrun` wrapper names only
#      `/usr/bin/xcrun` as the single system tool.
{
  pkgs,
  lezBuild,
  package,
}:
let
  lib = pkgs.lib;
  pin = lezBuild.metalToolchain;
  drvFile = d: builtins.unsafeDiscardOutputDependency d.drvPath;
  pinned = lib.mapAttrsToList (name: d: "${name}=${drvFile d}") lezBuild.pinnedDerivations;
  wrapperDrv = drvFile lezBuild.xcrun;
  lezPath = builtins.unsafeDiscardStringContext lezBuild.lezIndexerFfi.outPath;
  ours = lezBuild.indexerFfi;
  libName = "liblogos_lez_indexer_module.dylib";
  cctools = pkgs.cctools or pkgs.darwin.cctools;
in
{
  lez-indexer-module-metal-pin-hashed = pkgs.runCommand "lez-indexer-module-metal-pin-hashed" { } ''
    for entry in ${lib.escapeShellArgs pinned}; do
      name=''${entry%%=*} drv=''${entry#*=}
      if ! grep -qF ${lib.escapeShellArg pin} "$drv"; then
        echo "$name ($drv) does not hold the Metal Toolchain pin ${pin}" >&2
        exit 1
      fi
      if ! grep -qF ${lib.escapeShellArg "${lezBuild.xcrun}"} "$drv"; then
        echo "$name ($drv) does not use the pinned xcrun ${lezBuild.xcrun}" >&2
        exit 1
      fi
      echo "$name: pin and wrapper hashed"
    done
    grep -qF ${lib.escapeShellArg pin} ${wrapperDrv}
    touch $out
  '';

  lez-indexer-module-indexer-ffi-ours = pkgs.runCommand "lez-indexer-module-indexer-ffi-ours" { } ''
    if [ ${lib.escapeShellArg "${ours}"} = ${lib.escapeShellArg lezPath} ]; then
      echo "the module's indexer_ffi is LEZ's own derivation (${lezPath})" >&2
      exit 1
    fi
    rpaths=$(${cctools}/bin/otool -l ${package}/lib/${libName} \
      | awk '/cmd LC_RPATH/ {getline; getline; print $2}')
    echo "LC_RPATH: $rpaths"
    if [ "$rpaths" != ${lib.escapeShellArg "${ours}/lib"} ]; then
      echo "the library's rpath is not our indexer_ffi's (${ours}/lib)" >&2
      exit 1
    fi
    ${cctools}/bin/otool -L ${package}/lib/${libName} \
      | grep -qF '@rpath/libindexer_ffi.dylib'
    touch $out
  '';

  lez-indexer-module-no-usr-bin = pkgs.runCommand "lez-indexer-module-no-usr-bin" { } ''
    for entry in ${lib.escapeShellArgs pinned}; do
      name=''${entry%%=*} drv=''${entry#*=}
      if grep -qF /usr/bin "$drv"; then
        echo "$name ($drv) names /usr/bin:" >&2
        grep -oF /usr/bin "$drv" | head >&2
        exit 1
      fi
    done
    script=${lezBuild.xcrun}/bin/xcrun
    left=$(grep -oE '(^|[[:space:]"'"'"'=(])/usr/bin[^[:space:]"'"'"';)]*' "$script" \
      | sed -E 's/^[[:space:]"'"'"'=(]//' | grep -vx /usr/bin/xcrun || true)
    grep -qE '(^|[[:space:]"'"'"'=(])/usr/bin/xcrun' "$script"
    if [ -n "$left" ]; then
      echo "the xcrun wrapper names other system tools: $left" >&2
      exit 1
    fi
    touch $out
  '';
}
