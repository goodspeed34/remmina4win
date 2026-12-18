# Repository Guidelines

## Porting Goals and Upstream

Deliver a native 64-bit Microsoft Windows port of Remmina using MSYS2 MINGW64, with working RDP and VNC plugins as the minimum supported feature set. Preserve Remmina's existing architecture and upstream-quality code.

Base porting branches on the official [Remmina repository](https://gitlab.com/Remmina/Remmina)'s default branch (`master`). Preserve upstream Git history and record the starting revision. Keep platform-specific behavior isolated, prefer portable GLib/GTK APIs and CMake feature checks, and preserve functionality on existing platforms.

## Project Structure

Use the upstream directory layout after importing the source.

- `src/` contains the GTK3 application and core C code, with public plugin interfaces in `src/include/remmina/`.
- `plugins/rdp/` and `plugins/vnc/` implement RDP (FreeRDP/WinPR) and VNC (LibVNCServer/LibVNCClient).
- `cmake/` contains dependency discovery and build configuration.
- `data/ui/`, `data/icons/`, `res/`, and `po/` contain UI definitions, assets, and translations.
- `.gitlab-ci.yml` and `ci/` define upstream build validation.

## Build and Development

Run commands in the MSYS2 MINGW64 shell with `/mingw64` dependencies (`mingw-w64-x86_64-*` packages). Install the GCC toolchain, CMake, Ninja, GTK3, FreeRDP 3, LibVNCServer, and other dependencies discovered by CMake.

Use this target workflow once the Windows build is enabled.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DWITH_FREERDP3=ON -DHAVE_LIBAPPINDICATOR=OFF \
  -DCMAKE_INSTALL_PREFIX="$(pwd)/build/stage"
cmake --build build
cmake --install build
./build/stage/bin/remmina.exe --full-version
./build/stage/bin/remmina.exe
```

Confirm configuration and runtime plugin discovery both include RDP and VNC. Keep the build reproducible and generated artifacts out of Git.

## Coding Style

Follow upstream `.uncrustify-remmina.cfg` and neighboring code. Use eight-column tabs in C, function opening braces on separate lines, and existing `snake_case` module prefixes such as `remmina_` and `rdp_`. Match existing CMake indentation. Minimize comments, documenting only non-obvious behavior and platform constraints. Preserve license headers and avoid unrelated formatting changes.

## Testing

Upstream CI primarily validates compilation. The inspected baseline has no dedicated test suite or coverage threshold. Build cleanly on Windows and verify existing Unix builds. Smoke-test startup, profile persistence, RDP and VNC authentication, rendering, input, clipboard, disconnect, and reconnection against real servers. Add focused regression checks where practical. Record the environments and results.

## Git and Merge Requests

Track every porting change in focused Git commits. Use concise imperative subjects, e.g. `rdp: Fix Windows socket handling`, with issue identifiers such as `[REM-3667]` when applicable. Explain the rationale and validation in commit bodies. Follow upstream `CONTRIBUTING.md` and the merge request template, including linked issues, test results, documentation updates, and screenshots where applicable.
