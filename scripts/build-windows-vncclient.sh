#!/usr/bin/env bash
set -euo pipefail

if [[ ${MSYSTEM:-} != MINGW64 ]]; then
    echo 'Run this script from the MSYS2 MINGW64 shell.' >&2
    exit 1
fi

source_dir=$(cd "$(dirname "$0")/.." && pwd)
prefix=${MINGW_PREFIX:-/mingw64}
deps_dir="$source_dir/build/windows-deps"
vnc_source="$deps_dir/libvncserver-src"
vnc_build="$deps_dir/libvncserver-build"
vnc_prefix="$deps_dir/libvncserver"
revision=9b54b1ec32731bd23158ca014dc18014db4194c3
patch="$source_dir/packaging/windows/patches/libvncserver-0.9.15-winsock-tls.patch"

mkdir -p "$deps_dir"
if [[ ! -d $vnc_source/.git ]]; then
    git clone --depth 1 --branch LibVNCServer-0.9.15 https://github.com/LibVNC/libvncserver.git "$vnc_source"
fi
test "$(git -C "$vnc_source" rev-parse HEAD)" = "$revision"
if ! git -C "$vnc_source" -c core.autocrlf=true apply --reverse --check "$patch" 2>/dev/null; then
    git -C "$vnc_source" -c core.autocrlf=true apply "$patch"
fi

export PATH="$prefix/bin:$PATH"
cmake -S "$vnc_source" -B "$vnc_build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=ON -DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
    -DCMAKE_PREFIX_PATH="$(cygpath -m "$prefix")" \
    -DCMAKE_INSTALL_PREFIX="$(cygpath -m "$vnc_prefix")" \
    -DWITH_EXAMPLES=OFF -DWITH_TESTS=OFF \
    -DWITH_GNUTLS=ON -DWITH_OPENSSL=ON
cmake --build "$vnc_build" --parallel "${JOBS:-4}"
cmake --install "$vnc_build" --strip
