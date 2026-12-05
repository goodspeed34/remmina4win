# Remmina ARD Plugin — Build & Install

Apple Remote Desktop (macOS Screen Sharing) protocol plugin for
[Remmina](https://gitlab.com/Remmina/Remmina), including the
High-Performance `enc1103` cipher transport and the SRTP H.264 (AVC)
media path (single tile). Implemented in C with local Qwen 3.8 27B;
based on the work, concepts and findings of the 
[iShareScreen](https://github.com/renegadelink/iShareScreen) project.

**What you get:** one self-contained plugin file,
`remmina-plugin-ard.so` (plus two optional icon SVGs). No bundled
libraries — it uses the target machine's own GTK, OpenSSL, zlib and
FFmpeg runtime packages. The plugin is loaded by Remmina via
`dlopen()` at startup.

## Remote audio (optional): libfdk-aac

Audio decoding uses the Fraunhofer FDK-AAC library, which is **not
available in the standard repositories of many distributions** (it is
non-free, so it is excluded from e.g. Ubuntu/Debian main). The plugin
loads it at runtime with `dlopen()`, so it builds and runs fine without
it — video and the GUI are unaffected, only remote audio stays off.

If you want sound, build and install libfdk-aac from source:
instructions are described in [FDK_AAC.md](FDK_AAC.md).

## License

**GPL-2.0-or-later** (with the OpenSSL linking exception Remmina plugins
carry) — the same license as the Remmina host. See `LICENSE` (GPL-2.0
text) and `LICENSE.OpenSSL` (the OpenSSL/SSLeay exception texts) for the
full license texts.

This plugin is based on the work, uses concepts and findings of the
[iShareScreen](https://github.com/renegadelink/iShareScreen) project
written in python (AGPL-3.0-or-later).
