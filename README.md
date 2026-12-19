# Remmina4Win

![Remmina4Win](packaging/windows/remmina4win-128.png)

Remmina4Win is an independent native Windows port of the GPL-licensed [Remmina remote desktop client](https://gitlab.com/Remmina/Remmina). It runs on 64-bit Windows 10 and later and supports RDP, VNC and SPICE.

The project retains the upstream architecture and protocol plugins, with Windows-specific integration, a native credential backend, a relocatable runtime, a portable ZIP and an NSIS installer.

## Build and install

Follow the [Windows build instructions](README.windows.md) using MSYS2 MINGW64.

```sh
bash scripts/build-windows.sh
```

The build creates a portable ZIP and a per-user Windows installer. Both include the required runtime libraries, so the target Windows computer does not need MSYS2.

## Support and contribution

Report Windows-specific issues and feature requests in the [Remmina4Win issue tracker](https://github.com/goodspeed34/remmina4win/issues). Include the revision reported by `remmina-cli.exe --full-version` and the protocol and server versions involved.

See [Repository Guidelines](AGENTS.md) and [upstream contributing guidelines](CONTRIBUTING.md). Upstream platform-independent fixes should remain suitable for submission to Remmina.

## License and attribution

Remmina4Win is based on Remmina, with the original contributors credited in [AUTHORS](AUTHORS). It is distributed under [GPL-2.0-or-later](COPYING), with the [OpenSSL exception](LICENSE.OpenSSL) and applicable third-party licenses preserved. Remmina4Win is maintained independently of the upstream Remmina project.
