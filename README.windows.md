# Remmina4Win (MINGW64)

The native 64-bit Windows build uses GTK3, FreeRDP 3, LibVNCClient and SPICE GTK. RDP, VNC and SPICE are available through the protocol plugins. Saved credentials use Windows Credential Manager when available. SSH tunneling, SFTP, VTE, EXEC, and Linux desktop integrations are currently unavailable in the default Windows build.

## Build

Open the MSYS2 **MINGW64** shell and install the following packages.

```sh
pacman -S --needed git mingw-w64-x86_64-{gcc,cmake,ninja,pkgconf,gtk3,freerdp,libvncserver,spice-gtk,gobject-introspection,gst-plugins-good,gst-plugins-bad,gst-libav,libsodium,json-glib,curl,gettext-tools,libgcrypt,gnutls,openssl,pcre2,python,nsis}
```

From the Remmina source directory, run the release build and staging script.

```sh
bash scripts/build-windows.sh
```

The script builds to `build/mingw64-release/`, stages the stripped Release application and its runtime DLLs in `build/remmina4win-x64/`, and creates `build/remmina4win-x64.zip` and, if NSIS is installed, `build/remmina4win-x64-setup.exe`. It retains the runtime dependency closure, including FreeRDP and SPICE video codecs and Windows audio backends. It also accepts separate build and staging directory arguments. Use a new staging directory for each package.

For LibVNCClient 0.9.15, the release script builds a pinned upstream source revision with the Windows TLS transport fix in `build/windows-deps/`. The source checkout uses the configured Git proxy. The system MSYS2 packages remain untouched. The source revision and patch are included in the release build information and licenses. For manual development builds using this version, run `bash scripts/build-windows-vncclient.sh` first and configure CMake with `LIBVNCSERVER_INCLUDE_DIR`, `LIBVNCSERVER_LIBRARY` and `LIBVNCCLIENT_LIBRARY` pointing to the resulting private prefix's headers and import libraries.

## Run

Run the installer on 64-bit Windows 10 or later. It installs for the current user, adds Start menu shortcuts and registers Remmina4Win as an Open With option for connection files. The optional NTFS compression component uses Windows XPRESS4K compression for application binaries and plugins. Uninstalling or upgrading preserves saved connection profiles and credentials. New installations use a Remmina4Win application data namespace. An upgrade from an earlier Windows port imports existing preferences and keeps the previous profile directory when needed to preserve saved credentials.

For portable use, extract the ZIP and launch `bin/remmina.exe` to open the graphical application without a console. Keep the `bin`, `lib`, and `share` directories together. Both packages include their native runtime dependencies and require no MSYS2 installation on the target computer.

To check which protocol plugins have loaded, run the following from the extracted directory in PowerShell.

```powershell
.\bin\remmina-cli.exe --full-version
```

The output should list `RDP`, `VNC` and `SPICE` protocol plugins and the Git revision. Use `remmina-cli.exe` for terminal commands and scripting. Configure connections using the normal profile editor or quick-connect bar.

## Support

Report Windows-specific issues at [Remmina4Win issues](https://github.com/goodspeed34/remmina4win/issues). The Windows build disables upstream news, statistics, bug-report uploads and the upstream online plugin catalog. Protocol connections and locally installed plugins remain available.

## Validation

For a development build, use CMake with `-DCMAKE_BUILD_TYPE=Debug`, `-DWITH_FREERDP3=ON`, and a separate install prefix. Enable `-DWITH_WINDOWS_TESTS=ON` and run `ctest --test-dir build/mingw64 --output-on-failure` to check the credential backend and executable subsystems. Test connections to RDP, VNC and SPICE servers, including authentication, rendering, keyboard and mouse events, clipboard operations and clean disconnection. On Windows, use TCP server addresses for VNC and SPICE.
