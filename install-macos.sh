#!/bin/bash

# Remmina macOS Install Script
# Installs the build from source directory to system

set -e

BUILD_DIR="build-macos"
INSTALL_PREFIX="$HOME/.local"

echo "🍎 Installing Remmina on macOS..."

# Check if build directory exists
if [ ! -d "$BUILD_DIR" ]; then
    echo "❌ Build directory '$BUILD_DIR' not found. Run build-macos.sh first."
    exit 1
fi

cd "$BUILD_DIR"

echo "📦 Installing Remmina to $INSTALL_PREFIX..."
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

echo ""
echo "✅ Installation Complete!"
echo ""
echo "📍 Remmina installed to: $INSTALL_PREFIX/bin/remmina"
echo "🔧 Configuration: $HOME/.config/remmina/"
echo "📚 Plugins: $(find $INSTALL_PREFIX/lib/remmina/plugins -name "*.so" 2>/dev/null | wc -l) installed"
echo ""
echo "🚀 To run:"
echo "   $INSTALL_PREFIX/bin/remmina"
echo ""
echo "📱 To create app bundle:"
echo "   Run build-macos.sh (includes app bundle creation)"