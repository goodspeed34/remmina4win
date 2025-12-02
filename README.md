[![](https://img.shields.io/liberapay/receives/Remmina.svg?logo=liberapay)](https://liberapay.com/Remmina/donate)
[![](https://img.shields.io/liberapay/patrons/remmina.svg?logo=liberapay)](https://liberapay.com/Remmina/donate)
[![](https://opencollective.com/remmina/tiers/badge.svg)](https://opencollective.com/remmina)
[![Build Status](https://gitlab.com/Remmina/Remmina/badges/master/pipeline.svg)](https://gitlab.com/Remmina/Remmina/pipelines)
[![Translation status](https://hosted.weblate.org/widgets/remmina/-/remmina/svg-badge.svg)](https://hosted.weblate.org/engage/remmina/?utm_source=widget)
[![remmina](https://snapcraft.io//remmina/badge.svg)](https://snapcraft.io/remmina)

## Remmina remote desktop client

*Use other desktops remotely, from a tiny screen or large monitors.*


* RDP, VNC, SPICE, X2Go, SSH, WWW (HTTP protocol) and EXEC network protocols are supported.
* Written in GTK, with a port to Qt underway.
* Released as "remmina" (the main program) and "remmina-plugins".

### Installation

[How to install Remmina](https://remmina.org/how-to-install-remmina/),
editable on [the wiki](https://gitlab.com/Remmina/Remmina/-/wikis/home).

#### macOS Installation

For macOS users, a custom build with native integrations is available:

```bash
# Build Remmina with native macOS features
./build-macos.sh

# Create drag-and-drop installer package
./build-installer.sh
```

**macOS Features:**
- Native macOS Keychain integration for credential storage
- Professional app bundle with proper icon
- Dynamic RDP scaling enabled by default
- Native status item and notifications
- Support for RDP (FreeRDP3), VNC, SSH, and WWW protocols
- Optimized GTK configuration for macOS

**Installation Steps:**
1. Run `./build-macos.sh` to build and generate the app bundle
2. Run `./build-installer.sh` to create a DMG package
3. Mount the DMG and drag `Remmina.app` to Applications folder
4. Launch from Applications or Spotlight

**Requirements:**
- macOS 10.15+
- Xcode Command Line Tools
- Homebrew (for dependency installation)

The build script automatically installs required dependencies:
```bash
# Dependencies installed automatically by build-macos.sh:
brew install json-glib libsecret pillow  # PIL/Pillow for icon generation
```

**Manual dependency installation** (if needed):
```bash
# If the script fails to install dependencies, run:
brew install json-glib libsecret
python3 -m pip install pillow --user
```

### Configuration

Set up everything from the graphical interface, or from $HOME/.config/remmina

### Contributing

1. Fork it
2. Create your feature branch (`git checkout -b my-new-feature`)
3. Commit your changes (`git commit -am 'Add some feature'`)
4. Push to the branch (`git push origin my-new-feature`)
5. Create a new merge request

There are [other ways](CONTRIBUTING.md) to contribute too, get in contact on IRC (#remmina on libera.chat), or on [Matrix](https://riot.im/app/#/group/+remmina:matrix.org).

### Donations

This is the website [donation page](https://remmina.org/wp/donations/).
[THANKS](THANKS.md) is a list of supporters.

### Authors

Maintained by [Hiroyuki Tanaka](https://gitlab.com/myheroyuki), [Antenore Gatta](https://gitlab.com/antenore), [Giovanni Panozzo](https://gitlab.com/giox069) and [Allan Nordhøy](https://gitlab.com/kingu).
Add yourself in [AUTHORS](AUTHORS) if you have contributed.

### Resources

 * [Website](https://www.remmina.org/)
 * IRC room on libera.chat, in the #remmina channel, you can also use a [web client](https://web.libera.chat/?nick=remminer|?#remmina).

### License

Copylefted libre software, licensed [GPLv2+](https://gitlab.com/Remmina/Remmina/blob/master/COPYING). \
Initially developed by [Vic Lee](https://github.com/llyzs).
