#!/usr/bin/env bash
set -euo pipefail

if [[ ${MSYSTEM:-} != MINGW64 ]]; then
    echo 'Run this script from the MSYS2 MINGW64 shell.' >&2
    exit 1
fi

source_dir=$(cd "$(dirname "$0")/.." && pwd)
cd "$source_dir"
prefix=${MINGW_PREFIX:-/mingw64}
build_dir=${1:-build/mingw64-release}
stage_dir=${2:-build/windows-x64}

if [[ -e $stage_dir || -e $stage_dir.zip || -e $stage_dir-setup.exe ]]; then
    echo "Choose a new staging directory: $stage_dir already exists." >&2
    exit 1
fi

mkdir -p "$build_dir" "$stage_dir"
build_dir=$(cd "$build_dir" && pwd)
stage_dir=$(cd "$stage_dir" && pwd)
export PATH="$prefix/bin:$PATH"

cmake -S "$source_dir" -B "$build_dir" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_PREFIX_PATH="$(cygpath -m "$prefix")" \
    -DCMAKE_INSTALL_PREFIX="$(cygpath -m "$stage_dir")" \
    -DWITH_FREERDP3=ON -DWITH_LIBVNCSERVER=ON \
    -DWITH_SSE2=ON -DWITH_TRACE_CALLS=OFF -DWITH_WINDOWS_TESTS=OFF
cmake --build "$build_dir" --parallel "${JOBS:-4}"
cmake --install "$build_dir" --component Unspecified --strip

pixbuf_dir=lib/gdk-pixbuf-2.0/2.10.0
mkdir -p "$stage_dir/$pixbuf_dir/loaders" "$stage_dir/share/icons" "$stage_dir/share/glib-2.0"
gdk-pixbuf-query-loaders | sed '/^# LoaderDir = /d' > "$stage_dir/$pixbuf_dir/loaders.cache"
cp "$prefix/$pixbuf_dir/loaders/"*.dll "$stage_dir/$pixbuf_dir/loaders/"
cp -r "$prefix/share/icons/"{Adwaita*,hicolor} "$stage_dir/share/icons/"
gtk-update-icon-cache -f "$stage_dir/share/icons/hicolor"
cp -r "$prefix/share/glib-2.0/schemas" "$stage_dir/share/glib-2.0/"
glib-compile-schemas "$stage_dir/share/glib-2.0/schemas"

for dir in share/gtk-3.0 share/fontconfig etc/fonts; do
    if [[ -d $prefix/$dir ]]; then
        mkdir -p "$stage_dir/$(dirname "$dir")"
        cp -rL "$prefix/$dir" "$stage_dir/$dir"
    fi
done

mkdir -p "$stage_dir/etc/ssl" "$stage_dir/lib/ossl-modules"
cp "$prefix/lib/ossl-modules/legacy.dll" "$stage_dir/lib/ossl-modules/"
if [[ -s $prefix/etc/ssl/cert.pem ]]; then
    cp "$prefix/etc/ssl/cert.pem" "$stage_dir/etc/ssl/"
else
    trust extract --format=pem-bundle --filter=ca-anchors --purpose=server-auth "$(cygpath -m "$stage_dir/etc/ssl/cert.pem")"
fi
test -s "$stage_dir/etc/ssl/cert.pem"

system_dir=$(cygpath -u "$WINDIR")/System32
mapfile -d '' -t binaries < <(find "$stage_dir/bin" "$stage_dir/lib" -type f \( -iname '*.dll' -o -iname '*.exe' \) -print0)

for ((i = 0; i < ${#binaries[@]}; i++)); do
    imports=$(objdump -p "${binaries[i]}" | awk '/DLL Name:/ { print $3 }')
    while read -r dll; do
        [[ -n $dll ]] || continue
        case ${dll,,} in
            api-ms-win-*|ext-ms-win-*) continue ;;
        esac
        if [[ -f $stage_dir/bin/$dll ]]; then
            continue
        elif [[ -f $prefix/bin/$dll ]]; then
            cp "$prefix/bin/$dll" "$stage_dir/bin/"
            binaries+=("$stage_dir/bin/$dll")
        elif [[ ! -f $system_dir/$dll ]]; then
            echo "Unresolved runtime dependency: $dll (${binaries[i]})" >&2
            exit 1
        fi
    done <<< "$imports"
done

mkdir -p "$stage_dir/share/licenses"
cp -r "$prefix/share/licenses/." "$stage_dir/share/licenses/"
cp COPYING LICENSE LICENSE.OpenSSL AUTHORS README.windows.md "$stage_dir/"
{
    git rev-parse HEAD
    gcc --version | sed -n '1p'
    sed -n 's/^CMAKE_C_FLAGS_RELEASE:STRING=/Release C flags: /p' "$build_dir/CMakeCache.txt"
    for library in gtk+-3.0 freerdp3 libvncclient; do
        printf '%s %s\n' "$library" "$(pkg-config --modversion "$library")"
    done
} > "$stage_dir/BUILD-INFO.txt"

cd "$(dirname "$stage_dir")"
cmake -E tar cf "$(basename "$stage_dir").zip" --format=zip "$(basename "$stage_dir")"

if command -v "${MAKENSIS:-makensis}" >/dev/null 2>&1; then
    "$source_dir/scripts/build-windows-installer.sh" "$build_dir" "$stage_dir"
else
    echo 'Install mingw-w64-x86_64-nsis to also generate the Windows installer.'
fi
