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
stage_dir=${2:-build/remmina4win-x64}

if [[ -e $stage_dir || -e $stage_dir.zip || -e $stage_dir-setup.exe ]]; then
    echo "Choose a new staging directory: $stage_dir already exists." >&2
    exit 1
fi

mkdir -p "$build_dir" "$stage_dir"
build_dir=$(cd "$build_dir" && pwd)
stage_dir=$(cd "$stage_dir" && pwd)
export PATH="$prefix/bin:$PATH"

vnc_prefix=
vnc_args=(-ULIBVNCSERVER_INCLUDE_DIR -ULIBVNCSERVER_LIBRARY -ULIBVNCCLIENT_LIBRARY)
if [[ $(pkg-config --modversion libvncclient) == 0.9.15 ]]; then
    bash scripts/build-windows-vncclient.sh
    vnc_prefix="$source_dir/build/windows-deps/libvncserver"
    vnc_args=(
        "-DLIBVNCSERVER_INCLUDE_DIR=$(cygpath -m "$vnc_prefix/include")"
        "-DLIBVNCSERVER_LIBRARY=$(cygpath -m "$vnc_prefix/lib/libvncserver.dll.a")"
        "-DLIBVNCCLIENT_LIBRARY=$(cygpath -m "$vnc_prefix/lib/libvncclient.dll.a")"
    )
fi

cmake -S "$source_dir" -B "$build_dir" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_PREFIX_PATH="$(cygpath -m "$prefix")" \
    -DCMAKE_INSTALL_PREFIX="$(cygpath -m "$stage_dir")" \
    -DWITH_FREERDP3=ON -DWITH_LIBVNCSERVER=ON -DWITH_SPICE=ON \
    -DWITH_SSE2=ON -DWITH_TRACE_CALLS=OFF -DWITH_WINDOWS_TESTS=OFF \
    -DWITH_NEWS=OFF -DWITH_STATS=OFF -DWITH_TIP=OFF "${vnc_args[@]}"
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

gst_dir=lib/gstreamer-1.0
gst_scanner=libexec/gstreamer-1.0/gst-plugin-scanner.exe
mkdir -p "$stage_dir/$gst_dir" "$stage_dir/$(dirname "$gst_scanner")" \
    "$stage_dir/lib/gio/modules" "$stage_dir/lib/sasl2"
# SPICE video decoders, playback pipeline and Windows audio backends.
for plugin in app coreelements playback typefindfunctions videoconvertscale \
    jpeg vpx libav videoparsersbad audioconvert audioresample autodetect \
    volume directsound wasapi wasapi2; do
    cp "$prefix/$gst_dir/libgst$plugin.dll" "$stage_dir/$gst_dir/"
done
cp "$prefix/$gst_scanner" "$stage_dir/$gst_scanner"
cp "$prefix/lib/gio/modules/"{libgiognutls,libgioopenssl,libgiolibproxy}.dll "$stage_dir/lib/gio/modules/"
gio-querymodules "$(cygpath -m "$stage_dir/lib/gio/modules")"
cp "$prefix/lib/sasl2/"*.dll "$stage_dir/lib/sasl2/"
cp "$prefix/bin/"{freebl3,softokn3,nssckbi}.dll "$stage_dir/bin/"

system_dir=$(cygpath -u "$WINDIR")/System32
mapfile -d '' -t binaries < <(find "$stage_dir/bin" "$stage_dir/lib" "$stage_dir/libexec" -type f \( -iname '*.dll' -o -iname '*.exe' \) -print0)

for ((i = 0; i < ${#binaries[@]}; i++)); do
    imports=$(objdump -p "${binaries[i]}" | awk '/DLL Name:/ { print $3 }')
    while read -r dll; do
        [[ -n $dll ]] || continue
        case ${dll,,} in
            api-ms-win-*|ext-ms-win-*) continue ;;
        esac
        if [[ -f $stage_dir/bin/$dll ]]; then
            continue
        elif [[ -n $vnc_prefix && -f $vnc_prefix/bin/$dll ]]; then
            cp "$vnc_prefix/bin/$dll" "$stage_dir/bin/"
            binaries+=("$stage_dir/bin/$dll")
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
if [[ -n $vnc_prefix ]]; then
    cp packaging/windows/patches/libvncserver-0.9.15-winsock-tls.patch "$stage_dir/share/licenses/"
fi
{
    git rev-parse HEAD
    gcc --version | sed -n '1p'
    sed -n 's/^CMAKE_C_FLAGS_RELEASE:STRING=/Release C flags: /p' "$build_dir/CMakeCache.txt"
    for library in gtk+-3.0 freerdp3 libvncclient spice-client-gtk-3.0 gstreamer-1.0; do
        printf '%s %s\n' "$library" "$(pkg-config --modversion "$library")"
    done
    if [[ -n $vnc_prefix ]]; then
        printf 'LibVNCServer source: %s (https://github.com/LibVNC/libvncserver)\n' \
            "$(git -C "$source_dir/build/windows-deps/libvncserver-src" rev-parse HEAD)"
        printf 'LibVNCServer patch: libvncserver-0.9.15-winsock-tls.patch\n'
    fi
} > "$stage_dir/BUILD-INFO.txt"

cd "$(dirname "$stage_dir")"
cmake -E tar cf "$(basename "$stage_dir").zip" --format=zip "$(basename "$stage_dir")"

if command -v "${MAKENSIS:-makensis}" >/dev/null 2>&1; then
    "$source_dir/scripts/build-windows-installer.sh" "$build_dir" "$stage_dir"
else
    echo 'Install mingw-w64-x86_64-nsis to also generate the Windows installer.'
fi
