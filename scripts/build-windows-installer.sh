#!/usr/bin/env bash
set -euo pipefail

source_dir=$(cd "$(dirname "$0")/.." && pwd)
build_dir=$(cd "${1:?Specify the Windows build directory}" && pwd)
stage_dir=$(cd "${2:?Specify the staged application directory}" && pwd)
output=${3:-"$stage_dir-setup.exe"}
if (($# >= 3)); then
    shift 3
else
    shift 2
fi

version=$(sed -n 's/^CMAKE_PROJECT_VERSION:STATIC=//p' "$build_dir/CMakeCache.txt")
test -n "$version"
icon="$build_dir/src/remmina.ico"
manifest="$build_dir/windows-uninstall.nsh"
test -f "$icon"
python "$source_dir/packaging/windows/uninstall_manifest.py" "$stage_dir" "$manifest"

MSYS2_ARG_CONV_EXCL='*' "${MAKENSIS:-makensis}" -V3 \
    "-DAPP_VERSION=$version" "-DAPP_FILE_VERSION=$version.0" \
    "-DAPP_ICON=$(cygpath -w "$icon")" \
    "-DSTAGE_DIR=$(cygpath -w "$stage_dir")" \
    "-DUNINSTALL_MANIFEST=$(cygpath -w "$manifest")" \
    "-DOUTPUT_FILE=$(cygpath -aw "$output")" \
    "$@" "$(cygpath -w "$source_dir/packaging/windows/remmina.nsi")"
