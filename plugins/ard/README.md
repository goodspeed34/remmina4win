# Remmina ARD Plugin — Build & Install

Apple Remote Desktop (macOS Screen Sharing) protocol plugin for
[Remmina](https://gitlab.com/Remmina/Remmina), including the
High-Performance `enc1103` cipher transport and the SRTP H.264 (AVC)
media path (single tile). Implemented in C; based on the work, concepts
and findings of the
[iShareScreen](https://github.com/renegadelink/iShareScreen) project
(AGPL-3.0-or-later).

**What you get:** one self-contained plugin file,
`remmina-plugin-ard.so` (plus two optional icon SVGs). No bundled
libraries — it uses the target machine's own GTK, OpenSSL, zlib and
FFmpeg runtime packages. The plugin is loaded by Remmina via
`dlopen()` at startup.

## Compatibility — pick the right build version

Build the plugin against the **same Remmina release** the target machine
runs. Ubuntu ships different stock versions:

| Target machine | Stock Remmina (apt) | Build command |
|---|---|---|
| Ubuntu 24.04 (noble) | `1.4.43` (1.4.43+dfsg-0ubuntu0.24.04.2) | `./plugin_build/build.sh 1.4.43` |
| Ubuntu 22.04 (jammy) | `1.4.25` (1.4.25+dfsg-1ubuntu0.1) | `./plugin_build/build.sh 1.4.25` |
| Any other / source-built Remmina | whatever it is | `./plugin_build/build.sh <version>` |

Check the target's version with `dpkg -s remmina | grep Version`. The
plugin binds to Remmina's public plugin API lazily, so neighbouring
versions *often* work, but a matching version is the correct
configuration.

> **Tested build matrix:** `1.4.43` and `1.4.44` are verified builds
> (the plugin has been live-tested against 1.4.44 and 1.4.43 on a real Mac).
> `1.4.25` builds with the same tooling but has not been live-tested —
> if it misbehaves, that's the first thing to suspect.

## Build the plugin library

### Prerequisites (build machine, Ubuntu 22.04 / 24.04)

```sh
sudo apt update
sudo apt install build-essential cmake git pkg-config \
  libgtk-3-dev libssl-dev zlib1g-dev \
  libavutil-dev libavcodec-dev libswscale-dev
```

The FFmpeg `-dev` packages provide the headers, the unversioned linker
symlinks and the `.pc` files; the `pkg-config` based build picks up
whatever major version the distro ships (5.x on jammy, 6.x on noble) —
no hard-coded sonames. If CMake reports another missing module, install
the corresponding `-dev` package (e.g. `libsecret-1-dev`).

### Run the build

From the workspace root (the folder that contains `plugin_build/` and
the `remmina/plugins/ard` sources):

```sh
./plugin_build/build.sh 1.4.43   # for Ubuntu 24.04 stock Remmina
# or
./plugin_build/build.sh 1.4.25   # for Ubuntu 22.04 stock Remmina
# or
./plugin_build/build.sh          # default: 1.4.44
```

The script is **one-shot and re-runnable** — every run:

1. cleans `plugin_build/remmina/` and `plugin_build/build/`,
2. clones Remmina at the requested tag (`gitlab.com/Remmina/Remmina`,
   depth 1),
3. copies the plugin sources in, applies the generic
   `plugin_build/CMakeLists.txt` and registers the `ard` subdirectory,
4. configures and builds **only** the `remmina-plugin-ard` target,
5. verifies the result with an `ldd "not found"` sweep.

### Build artifacts

```
plugin_build/build/plugins/ard/remmina-plugin-ard.so   ← the plugin
remmina/plugins/ard/scalable/emblems/org.remmina.Remmina-ard-symbolic.svg
remmina/plugins/ard/scalable/emblems/org.remmina.Remmina-ard-ssh-symbolic.svg
                                                    ← optional protocol icons
```

Sanity-check the library yourself (should print no "not found" lines):

```sh
ldd plugin_build/build/plugins/ard/remmina-plugin-ard.so | grep "not found"
readelf -d plugin_build/build/plugins/ard/remmina-plugin-ard.so | grep NEEDED
```

> **Building on a non-plain system?** The script honors the standard
> environment (`PKG_CONFIG_PATH`, `CMAKE_PREFIX_PATH`,
> `CMAKE_LIBRARY_PATH`, …) and accepts extra CMake options via
> `export CMAKE_EXTRA_FLAGS="-DWITH_…=…"`. On a clean Ubuntu with the
> apt packages from above nothing extra is needed.

## Install on the target machine (stock Remmina already installed)

### 1. Make the FFmpeg runtime libraries available

Stock Remmina does *not* pull in the FFmpeg runtime libs, so a bare
machine may miss them. Install the ones matching the target's release:

```sh
# Ubuntu 24.04 (noble)
sudo apt install libavutil58 libavcodec60 libswscale7
# Ubuntu 22.04 (jammy)
sudo apt install libavutil56 libavcodec58 libswscale5
```

(Everything else the plugin needs — GTK3, glib, OpenSSL, zlib — is
already present as a dependency of stock Remmina.)

### 2. Copy the files over

Transfer `remmina-plugin-ard.so` (and, optionally, the two icon SVGs) to
the target, e.g.:

```sh
scp plugin_build/build/plugins/ard/remmina-plugin-ard.so user@target:~/
```

### 3a. Option A — per-user install (no root)

Remmina checks the user plugin directory **before** the system one, so
this is enough for a single user and the easiest way to test:

```sh
# 1) drop the plugin into the user plugin dir
mkdir -p ~/.config/remmina/plugins
cp ~/remmina-plugin-ard.so ~/.config/remmina/plugins/

# 2) optional: protocol icons (cosmetic only)
mkdir -p ~/.local/share/icons/hicolor/scalable/emblems
cp org.remmina.Remmina-ard-symbolic.svg \
     org.remmina.Remmina-ard-ssh-symbolic.svg \
     ~/.local/share/icons/hicolor/scalable/emblems/
gtk-update-icon-cache -qfT ~/.local/share/icons/hicolor 2>/dev/null || true
```

### 3b. Option B — system-wide install (root)

This is where Ubuntu's stock plugin packages (e.g.
`remmina-plugin-rdp`) place their `.so` files —
`/usr/lib/x86_64-linux-gnu/remmina/plugins/`:

```sh
# 1) the plugin (matches the stock remmina-plugin-* package layout)
sudo install -m 0755 remmina-plugin-ard.so \
     /usr/lib/x86_64-linux-gnu/remmina/plugins/remmina-plugin-ard.so

# 2) optional: protocol icons
sudo install -m 0644 org.remmina.Remmina-ard-symbolic.svg \
     org.remmina.Remmina-ard-ssh-symbolic.svg \
     /usr/share/icons/hicolor/scalable/emblems/
sudo gtk-update-icon-cache -qfT /usr/share/icons/hicolor 2>/dev/null || true
```

> **Plugins are loaded once at startup** — start Remmina fresh after
> installing.

### Verify

```sh
remmina --full-version
```

…look for the `ard` row in the plugin table. Then launch Remmina:
**"ARD"** should appear in the protocol list of a new profile, with the
Mac address/port of the Screen-Sharing server.

### Uninstall

```sh
# Option A (user)
rm ~/.config/remmina/plugins/remmina-plugin-ard.so
# Option B (system)
sudo rm /usr/lib/x86_64-linux-gnu/remmina/plugins/remmina-plugin-ard.so
```

## Troubleshooting

| Symptom | Likely cause / fix |
|---|---|
| "Failed to load plugin … cannot open shared object" in Remmina's log | Missing runtime library (usually an FFmpeg one) → `ldd …/remmina-plugin-ard.so \| grep "not found"`, install the package from step 1. |
| Plugin loads but crashes / misbehaves | Version mismatch → rebuild against the target's Remmina release (table above). |
| ARD missing from the protocol list but `--full-version` shows it | An already-running Remmina instance was started before the plugin was copied — restart Remmina. |
| No protocol icon next to "ARD" | Cosmetic only — copy the emblem SVGs per 3a/3b. |

**Verbose load diagnostics:**

```sh
G_MESSAGES_DEBUG=remmina remmina 2>&1 | grep -i "plugin"
```

prints per-plugin `dlopen` results, including the exact missing-symbol
reason.

> **Note on builds made inside the remmina_ard workspace:** they carry a
> vestigial `RUNPATH` pointing at this workspace's `deps/prefix` (a path
> that does not exist on the target). It is harmless — the dynamic
> linker simply falls through to the system library path — but a build
> performed directly on the target machine (or any clean Ubuntu) has no
> such entry.

## License

**GPL-2.0-or-later** (with the OpenSSL linking exception Remmina plugins
carry) — the same license as the Remmina host. See `LICENSE` (GPL-2.0
text) and `LICENSE.OpenSSL` (the OpenSSL/SSLeay exception texts) for the
full license texts.

This plugin is based on the work, uses concepts and findings of the
[iShareScreen](https://github.com/renegadelink/iShareScreen) project
(AGPL-3.0-or-later); after the modifications and additions made here it
is no longer a byte-for-byte copy of iShareScreen. The provenance is
stated in the header of every source file.
