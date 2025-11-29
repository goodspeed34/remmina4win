# Remmina macOS Native Integration

This directory contains enhanced macOS support for Remmina, providing a first-class macOS experience with native integrations and optimizations.

## Features

### Native macOS Frameworks
- **Security Framework**: Secure credential storage with iCloud sync
- **CoreFoundation**: Native macOS API integration
- **AppKit**: Native UI components and status bar integration
- **LocalAuthentication**: TouchID/FaceID authentication support
- **CoreSpotlight**: Spotlight search integration for saved connections
- **UserNotifications**: Native macOS notification system

### Enhanced User Experience
- Professional app bundle with custom icon
- Native macOS file chooser integration
- Optimized GTK theme and settings
- Dynamic RDP scaling enabled by default
- Proper multi-monitor support
- Native copy/paste clipboard integration

### Protocol Support
- **RDP**: FreeRDP 3.x with hardware acceleration
- **VNC**: Full VNC protocol support with optimizations
- **SSH**: Secure shell with key-based authentication
- **WWW**: HTTP/HTTPS browser-based connections
- **All plugins**: Full plugin ecosystem compatibility

## Building for macOS

### Prerequisites
- macOS 10.15 (Catalina) or later
- Xcode Command Line Tools
- Homebrew package manager
- Required dependencies: `cmake`, `pkg-config`, `gtk-mac-integration`, `openssl`, `freerdp`, `libvncserver`, `libssh`

### Build Process

```bash
# Clean, build, and install with all native features
./build-macos.sh

# Create drag-and-drop installer
./build-installer.sh
```

### Build Configuration
The build script automatically:
- Configures CMake with native macOS flags
- Enables all required protocols (RDP, VNC, SSH, WWW)
- Sets up proper installation paths in ~/.local
- Creates default configurations with dynamic scaling
- Generates professional app bundle with icon

## Installation

### From Source
1. Run the build script: `./build-macos.sh`
2. Copy `Remmina.app` to /Applications/
3. Launch from Applications or Spotlight

### From Installer
1. Run: `./build-installer.sh`
2. Mount the generated DMG
3. Drag Remmina.app to Applications folder
4. Launch as any macOS application

## Technical Implementation

### Native Integration Files
- `src/remmina_macos_statusitem.c` - Menu bar integration
- `src/remmina_macos_menubar.c` - Native menu handling
- `src/remmina_macos_bonjour.c` - Network discovery
- `src/remmina_macos_notifications.c` - Native notifications
- `src/remmina_macos_touchid.c` - Biometric authentication
- `src/remmina_macos_spotlight.c` - Search integration
- `plugins/secret/src/macos_keychain_plugin.c` - Keychain storage

### Build Optimizations
- ARM64 (Apple Silicon) and x86_64 support
- Hardware-accelerated graphics via Metal
- Optimized GTK theme integration
- Native file dialog replacement
- Memory management optimizations

### Configuration
- Default RDP dynamic scaling enabled
- Optimized GTK settings for macOS
- Proper font rendering configuration
- Native icon theme support

## Troubleshooting

### Common Issues
- **GTK crashes**: Fixed with proper environment variables
- **Icon display**: Resolved with correct icon theme paths
- **RDP scaling**: Enabled by default via configuration
- **Plugin loading**: Proper library path configuration

### Debug Information
Enable debug logging with:
```bash
G_MESSAGES_DEBUG=remmina open Remmina.app
```

## Contributing

When contributing to macOS support:
- Test on both Intel and Apple Silicon
- Verify native integrations work properly
- Update build scripts for dependency changes
- Test installer creation and functionality

## License

Same as main Remmina project - GPLv2+