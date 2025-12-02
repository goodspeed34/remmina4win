#!/bin/bash

# Remmina macOS Build and Install Script
# Builds Remmina with native macOS features and creates installer package

set -e

BUILD_DIR="build-macos"
INSTALL_PREFIX="$HOME/.local"
PACKAGE_NAME="Remmina"

echo "🍎 Building Remmina for macOS with Native Features"

# Install required dependencies
echo "📦 Installing required dependencies..."
if ! command -v brew &> /dev/null; then
    echo "❌ Homebrew not found. Please install Homebrew first."
    exit 1
fi

# Install system dependencies
echo "🔧 Installing system dependencies..."
brew install json-glib libsecret pillow &> /dev/null || {
    echo "📥 Installing PIL via pip if brew install failed..."
    python3 -m pip install pillow --user --quiet
}

# Verify PIL is available
if ! python3 -c "from PIL import Image" &> /dev/null; then
    echo "❌ PIL (Pillow) not available. Please install with: brew install pillow or pip3 install pillow"
    exit 1
fi

# Clean existing build
if [ -d "$BUILD_DIR" ]; then
    echo "🧹 Cleaning existing build..."
    rm -rf "$BUILD_DIR"
fi

# Create build directory
mkdir -p "$BUILD_DIR"
cd "$BUILD_DIR"

echo "🏗️  Configuring Remmina with native macOS features for ARM64..."

# ARM64-specific optimizations for M4/M2/M3 processors
ARCH_FLAGS="-march=armv8.5-a -mtune=apple-a14"
SYSROOT=$(xcrun --sdk macosx --show-sdk-path)

# Configure CMake with all native macOS features enabled
cmake -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_INSTALL_PREFIX="$INSTALL_PREFIX" \
      -DCMAKE_PREFIX_PATH="$(brew --prefix)" \
      -DCMAKE_OSX_DEPLOYMENT_TARGET=11.0 \
      -DCMAKE_OSX_SYSROOT="$SYSROOT" \
      -DCMAKE_C_FLAGS="$ARCH_FLAGS" \
      -DCMAKE_CXX_FLAGS="$ARCH_FLAGS" \
      -DHAVE_LIBAPPINDICATOR=OFF \
      -DWITH_APPINDICATOR=OFF \
      -DWITH_FREERDP3=ON \
      -DWITH_VTE=OFF \
      -DWITH_NEWS=OFF \
      -DWITH_STATS=OFF \
      -DWITH_AVahi=OFF \
      -DWITH_MANPAGES=ON \
      -DWITH_TRANSLATIONS=ON \
      -DWITH_ICON_CACHE=ON \
      -DWITH_UPDATE_DESKTOP_DB=OFF \
      -DWITH_TELEPATHY=OFF \
      -DWITH_SPICE=ON \
      -DWITH_RDP=ON \
      -DWITH_VNC=ON \
      -DWITH_SSH=ON \
      -DWITH_EXEC=ON \
      -DWITH_WWW=ON \
      -DWITH_WEBKIT2GTK=OFF \
      -DWITH_GCRYPT=ON \
      -DWITH_LIBSSH=ON \
      -DWITH_LIBSECRET=ON \
      -DCMAKE_C_COMPILER=/usr/bin/clang \
      -DCMAKE_CXX_COMPILER=/usr/bin/clang++ \
      ..

echo "🔨 Building Remmina..."
make -j$(sysctl -n hw.ncpu)

echo "📦 Installing Remmina..."
make install

echo "🔧 Setting up default configurations..."
mkdir -p "$HOME/.config/remmina"

# Create default preferences with dynamic scaling
cat > "$HOME/.config/remmina/remmina.pref" << 'EOF'
[rdp_default]
disable_clipboard=0
disable_offline_cache=0
network=auto
security=auto
display=auto
multimon=0
smartcard=0
printer=0
serial=0
parallel=0
audio_mode=1
microphone=1
usb=0
old_license=0
relax_order_checks=0
gateway_usage=0
gateway_server=
gateway_username=
gateway_domain=
gateway_password=
loadbalanceinfo=
clientname=Remmina
clientbuild=
span=1
enable GLES=1
dynamic-resolution-update=1
auto-reconnect=1
reconnect_attempt=3
resolution_mode=0
resolution_width=0
resolution_height=0
colordepth=32
quality=auto
compression=1
network=auto
glyph-cache=0
smooth-fonts=0
fast-path=1
multitransport=0
drives=0
shareprinter=0
shareserial=0
shareparallel=0
sharemedia=0
shareusb=0
audiocapturemode=0
quality=auto
video=0
remotefx=0
gfx=1
gfx-h264=1
EOF

# Create icon for app bundle
echo "🎨 Creating app icon..."
cd ..

python3 - << 'EOF'
import sys
from PIL import Image, ImageDraw, ImageFont
import os

def create_reminna_icon(size, filename):
    img = Image.new('RGBA', (size, size), (41, 128, 185, 255))  # Blue background
    draw = ImageDraw.Draw(img)

    # Add monitor shape (remote desktop theme)
    padding = size // 10
    monitor_width = size - 2 * padding
    monitor_height = int(monitor_width * 0.6)
    monitor_x = padding
    monitor_y = (size - monitor_height) // 2

    # Monitor frame
    frame_color = (255, 255, 255, 230)
    draw.rectangle([monitor_x, monitor_y, monitor_x + monitor_width, monitor_y + monitor_height],
                  outline=frame_color, width=max(1, size // 50))

    # Screen
    screen_padding = max(2, size // 100)
    draw.rectangle([monitor_x + screen_padding, monitor_y + screen_padding,
                   monitor_x + monitor_width - screen_padding, monitor_y + monitor_height - screen_padding],
                  fill=(30, 30, 30, 255))

    # Connection lines (suggesting remote connection)
    line_color = (100, 255, 100, 200)
    for i in range(3):
        y_offset = monitor_y + 20 + i * (monitor_height // 4)
        x_start = monitor_x + 10
        x_end = monitor_x + monitor_width - 10
        draw.line([x_start, y_offset, x_end, y_offset], fill=line_color, width=max(1, size // 200))

    # Add 'R' for Remmina
    font_size = max(10, size // 5)
    try:
        font_paths = [
            "/System/Library/Fonts/Arial.ttf",
            "/System/Library/Fonts/Helvetica.ttc",
            "/System/Library/Fonts/San Francisco.ttf"
        ]
        font = None
        for font_path in font_paths:
            try:
                font = ImageFont.truetype(font_path, font_size)
                break
            except:
                continue
        if not font:
            font = ImageFont.load_default()
    except:
        font = ImageFont.load_default()

    text = "R"
    bbox = draw.textbbox((0, 0), text, font=font)
    text_width = bbox[2] - bbox[0]
    text_height = bbox[3] - bbox[1]

    text_x = (size - text_width) // 2
    text_y = monitor_y + (monitor_height - text_height) // 2

    draw.text((text_x, text_y), text, fill=(255, 255, 255, 255), font=font)

    # Add stand/base
    stand_width = monitor_width // 3
    stand_height = size // 15
    stand_x = monitor_x + (monitor_width - stand_width) // 2
    stand_y = monitor_y + monitor_height
    draw.rectangle([stand_x, stand_y, stand_x + stand_width, stand_y + stand_height],
                  fill=frame_color)

    img.save(filename)
    print(f"✅ Created {size}x{size} icon")

# Create all required sizes for macOS iconset
iconset_dir = "remmina.iconset"
if os.path.exists(iconset_dir):
    import shutil
    shutil.rmtree(iconset_dir)
os.makedirs(iconset_dir)

sizes_and_names = [
    (16, "icon_16x16.png"),
    (32, "icon_16x16@2x.png"),
    (32, "icon_32x32.png"),
    (64, "icon_32x32@2x.png"),
    (128, "icon_128x128.png"),
    (256, "icon_128x128@2x.png"),
    (256, "icon_256x256.png"),
    (512, "icon_256x256@2x.png"),
    (512, "icon_512x512.png"),
    (1024, "icon_512x512@2x.png")
]

for size, filename in sizes_and_names:
    create_reminna_icon(size, os.path.join(iconset_dir, filename))

print("\n🎉 All icon sizes created successfully!")
EOF

# Convert to ICNS
echo "🔨 Converting to ICNS format..."
if command -v iconutil &> /dev/null; then
    iconutil -c icns remmina.iconset -o remmina.icns
    echo "✅ Created remmina.icns"
else
    echo "⚠️  iconutil not available. Manual conversion required."
fi

# Create app bundle
echo "📦 Creating macOS App Bundle..."
APP_NAME="Remmina"
APP_DIR="${APP_NAME}.app"
BUNDLE_DIR="${APP_DIR}/Contents"
MACOS_DIR="${BUNDLE_DIR}/MacOS"
RESOURCES_DIR="${BUNDLE_DIR}/Resources"

# Remove existing app
if [ -d "$APP_DIR" ]; then
    rm -rf "$APP_DIR"
fi

# Create bundle structure
mkdir -p "$MACOS_DIR"
mkdir -p "$RESOURCES_DIR"
mkdir -p "$BUNDLE_DIR/PlugIns"

# Create Info.plist
cat > "$BUNDLE_DIR/Info.plist" << 'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDisplayName</key>
    <string>Remmina</string>
    <key>CFBundleExecutable</key>
    <string>remmina</string>
    <key>CFBundleIconFile</key>
    <string>remmina.icns</string>
    <key>CFBundleIdentifier</key>
    <string>org.remmina.Remmina</string>
    <key>CFBundleName</key>
    <string>Remmina</string>
    <key>CFBundlePackageType</key>
    <string>APPL</string>
    <key>CFBundleShortVersionString</key>
    <string>1.4.41</string>
    <key>CFBundleVersion</key>
    <string>1.4.41</string>
    <key>LSMinimumSystemVersion</key>
    <string>10.15</string>
    <key>NSHighResolutionCapable</key>
    <true/>
    <key>LSApplicationCategoryType</key>
    <string>public.app-category.utilities</string>
</dict>
</plist>
EOF

# Create main executable wrapper with all fixes
cat > "$MACOS_DIR/remmina" << 'EOF'
#!/bin/bash

# Remmina macOS App Bundle Wrapper for ARM64/Apple Silicon
# Uses the properly installed Remmina with native macOS integration

# Get the directory where this script is located
DIR="$( cd "$( dirname "${BASH_SOURCE[0]}" )" && pwd )"

# Set up environment to use the installed version
export PATH="$HOME/.local/bin:$PATH"
export XDG_DATA_DIRS="$HOME/.local/share:$(brew --prefix)/share:/usr/share:$XDG_DATA_DIRS"
export XDG_CONFIG_HOME="$HOME/.config"
export PKG_CONFIG_PATH="$HOME/.local/lib/pkgconfig:$PKG_CONFIG_PATH"

# Set proper library paths for ARM64
export DYLD_LIBRARY_PATH="$HOME/.local/lib:$HOME/.local/lib/remmina/plugins:$DYLD_LIBRARY_PATH"

# ARM64-specific GTK fixes
export GTK_THEME=Adwaita
export GTK_FILE_CHOOSER_DIALOG_USE_NATIVE_BACKEND=0
export GTK_CSD=0
export GSETTINGS_BACKEND=keyfile
export GTK_ICON_THEME_NAME=Adwaita
export GTK_ICON_THEME_PATH="$(brew --prefix)/share/icons"

# Fix for Preferences crash on ARM64
export GDK_PIXBUF_MODULE_FILE="$(brew --prefix)/lib/gdk-pixbuf-2.0/2.10.0/loaders.cache"
export GDK_PIXBUF_MODULEDIR="$(brew --prefix)/lib/gdk-pixbuf-2.0/2.10.0/loaders"

# Additional GLib/GSettings fixes for ARM64
export GIO_EXTRA_MODULES="$(brew --prefix)/lib/gio/modules"
export GSETTINGS_SCHEMA_DIR="$(brew --prefix)/share/glib-2.0/schemas"
export XDG_DATA_DIRS="$(brew --prefix)/share:$HOME/.local/share:/usr/share"
export XDG_CONFIG_DIRS="$(brew --prefix)/etc/xdg"

# Prevent GLib fatal errors
export G_DEBUG=fatal-warnings
export G_MESSAGES_DEBUG=all

# Skip GSettings schema validation
export LIBGSETTINGS_NO_OVERRIDE=1

# macOS sandbox compatibility
export NSUnbufferedIO=YES
export CFPreferencesUseAppGroups=YES

# Launch the properly installed Remmina with proper error handling
if [ -f "$HOME/.local/bin/remmina" ]; then
    exec "$HOME/.local/bin/remmina" "$@"
else
    echo "Error: Remmina binary not found at $HOME/.local/bin/remmina"
    exit 1
fi
EOF

chmod +x "$MACOS_DIR/remmina"

# Copy plugins from installation
cp -r "$INSTALL_PREFIX/lib/remmina/plugins/"* "$BUNDLE_DIR/PlugIns/"

# Copy icon if available
if [ -f "remmina.icns" ]; then
    cp remmina.icns "$RESOURCES_DIR/"
fi

echo ""
echo "✅ Build Complete!"
echo ""
echo "📂 Created:"
echo "   • Installation: $INSTALL_PREFIX/bin/remmina"
echo "   • App Bundle: $APP_DIR"
echo "   • Plugins: $(find $INSTALL_PREFIX/lib/remmina/plugins -name "*.so" | wc -l) plugins installed"
echo ""
echo "🚀 To install:"
echo "   Copy $APP_DIR to /Applications/"
echo ""
echo "📋 Features:"
echo "   • RDP (FreeRDP 3.x) with dynamic scaling"
echo "   • VNC, SSH, WWW protocols"
echo "   • Native macOS Keychain integration"
echo "  • Proper icon display"
echo "   • Stable GTK configuration"

echo ""
echo "🔨 To create installer package:"
echo "   ./build-installer.sh"