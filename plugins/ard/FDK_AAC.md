# FDK_AAC.md — optional AAC-ELD audio for the ARD plugin

The ARD plugin plays the remote Mac's audio (RTCP PT=101). The Mac emits
**AAC-ELD with LD-SBR** (AudioObjectType 39), 48 kHz stereo, 480-sample
access units. Decoding that requires **Fraunhofer libfdk-aac** — the only
open decoder that handles the ELD-SBR config the Mac actually sends.

## Why this is a separate, optional item (licensing)

libfdk-aac's license is **not free** (Fraunhofer non-commercial / free-
for-audio-only terms). So it is deliberately **not** in the plugin's link
line:

- `ard_audio.c` loads it at **run time** with `dlopen("libfdk-aac.so.2")`
  and resolves the `aacDecoder_*` symbols by name. There is **no `NEEDED`
  entry** and no `-lfdk-aac`, so the plugin's license stays
  **GPL-2.0-or-later + OpenSSL exception** (Remmina's), and the plugin
  loads and works **without** libfdk-aac at all.
- If the library is present **and** is an ELD-capable build → remote audio
  plays. If it is absent, or is a build that can't decode ELD (e.g. noble's
  2.0.2, which rejects the Mac's `AudioSpecificConfig`) → audio is simply
  **off**; **video and GUI are unaffected** (`ard_media.c` treats a `NULL`
  `ard_audio_new()` as "audio off" and drops the audio RTP).

So: **ship the plugin and the library independently.** The plugin does not
depend on the library's path.

## Version you need

**libfdk-aac 3.x** (tested on **3.0.0**). The noble package `libfdk-aac2`
(2.0.2) is **not** ELD-SBR capable: `aacDecoder_ConfigRaw()` returns `0x5`
against the Mac's config (`f8 e6 51 32 e0 00`), so audio would stay off.
Any 3.x that exports the standard `aacDecoder_*` C API works.

## How the plugin finds it (run-time resolution order)

`dlopen("libfdk-aac.so.2")` is resolved, in order, from:

1. `LD_LIBRARY_PATH`,
2. the caller's `DT_RUNPATH` (dev builds carry a vestigial RUNPATH into
   `deps/prefix`; target builds do not),
3. the `ld.so` cache / system dirs.

Both 2.0.2 and 3.0.0 carry the same soname `libfdk-aac.so.2`, so whichever
the loader reaches **first** is the one used. On a target machine make sure
the 3.x install is ahead of any 2.0.2 (or remove the 2.0.2).

## Build + install on a fresh machine (no root needed)

```sh
# 1. Get the 3.0.0 source (mstorsjo mirror of Fraunhofer fdk-aac).
git clone --depth 1 --branch v3.0.0 https://github.com/mstorsjo/fdk-aac.git

# 2. Build the shared library (Release, PIC, no CLI tools needed).
cmake -B fdk-aac/build -S fdk-aac \
      -DCMAKE_BUILD_TYPE=Release \
      -DBUILD_SHARED_LIBS=ON \
      -DCMAKE_POSITION_INDEPENDENT_CODE=ON
cmake --build fdk-aac/build -j

# 3. Install into a prefix of your choosing (lib + headers + .pc).
PREFIX=/opt/fdk-aac          # any dir you control
cmake --install fdk-aac/build --prefix "$PREFIX" --component DEV
#   → $PREFIX/lib/libfdk-aac.so.2.0.4  (+ .so.2 / .so symlinks)
#   → $PREFIX/include/fdk-aac/…
```

`$PREFIX/lib/libfdk-aac.so.2.0.4` only needs `libm` and `libc`, so it is
self-contained.

## Make the plugin's `dlopen` find it

- **Dev app (this workspace):** `run-remmina.sh` already exports
  `LD_LIBRARY_PATH=…/deps/prefix/usr/lib/x86_64-linux-gnu`; the 3.0.0 lib
  lives there (`libfdk-aac.so.2 → libfdk-aac.so.2.0.4`), so it resolves
  automatically.
- **Target machine:** put `$PREFIX/lib` on the search path *ahead* of the
  system 2.0.2. Either:
  ```sh
  export LD_LIBRARY_PATH=/opt/fdk-aac/lib:$LD_LIBRARY_PATH   # per session
  ```
  or (root, persistent) drop a file in `/etc/ld.so.conf.d/` and `ldconfig`.
  If the noble `libfdk-aac2` 2.0.2 is installed and you don't want the clash,
  remove it (`dpkg -r libfdk-aac2`) or make sure the 3.x dir sorts first.

## Verify it is ELD-capable (before wiring a Mac in)

A 4-line probe — `0x0` = OK, `0x5` = not ELD-capable:

```sh
LD_LIBRARY_PATH=/opt/fdk-aac/lib python3 - <<'PY'
import ctypes
l = ctypes.CDLL("libfdk-aac.so.2")
l.aacDecoder_Open.restype = ctypes.c_void_p
l.aacDecoder_Open.argtypes = [ctypes.c_int, ctypes.c_int]
l.aacDecoder_ConfigRaw.restype = ctypes.c_int
l.aacDecoder_ConfigRaw.argtypes = [ctypes.c_void_p,
    ctypes.POINTER(ctypes.POINTER(ctypes.c_ubyte)),
    ctypes.POINTER(ctypes.c_uint)]
h = l.aacDecoder_Open(0, 1)
asc = (ctypes.c_ubyte * 6)(*bytes.fromhex("f8e65132e000"))
p = (ctypes.POINTER(ctypes.c_ubyte) * 1)(ctypes.cast(asc, ctypes.POINTER(ctypes.c_ubyte)))
n = (ctypes.c_uint * 1)(6)
print("ConfigRaw:", hex(l.aacDecoder_ConfigRaw(h, p, n)))   # 0x0 = ELD-OK
PY
```

In the running app, the audio pipeline logs
`audio: libfdk-aac loaded (AAC-ELD-SBR ready)` when it comes up, or
`audio: libfdk-aac not found … remote audio off` when it isn't present.

## Where it lives in this workspace

- **Dev prefix (what `run-remmina.sh` uses):**
  `deps/prefix/usr/lib/x86_64-linux-gnu/libfdk-aac.so.2.0.4` (3.0.0, real),
  `libfdk-aac.so.2` → it, `libfdk-aac.so` → `.so.2`.
- Provenance of the *superseded* noble 2.0.2 (kept for reference):
  `deps/debs-audio/libfdk-aac2_2.0.2-3~ubuntu4_amd64.deb` and
  `libfdk-aac-dev_2.0.2-3~ubuntu4_amd64.deb`.

## Reproducing the decode check (the `mac_eld/` proof)

- `mac_eld/mac_eld_test.py` (run on the **Mac**): synthesises a tone,
  encodes it to AAC-ELD-SBR via AudioToolbox, dumps the raw AUs + a
  Mac-decoded reference PCM.
- `mac_eld/linux_decode_check.py` (run on **Linux**): decodes those exact
  AUs with libfdk-aac and compares to the Mac's PCM. Verdict on 3.0.0:
  **PASS** — 100/100 AUs, correlation 1.0000 vs the Mac's own decode.
  That is the confirmation that 3.0.0 decodes the Mac's real ELD-SBR.
