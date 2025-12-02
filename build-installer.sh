#!/bin/bash

# Remmina macOS Installer Package Builder
# Creates a drag-and-drop installer package

set -e

APP_NAME="Remmina"
APP_DIR="${APP_NAME}.app"
INSTALLER_NAME="Remmina-macOS"
DMG_NAME="Remmina-macOS"

echo "📦 Building Remmina macOS Installer Package"

# Check if app bundle exists
if [ ! -d "$APP_DIR" ]; then
    echo "❌ $APP_DIR not found. Run ./build-macos.sh first."
    exit 1
fi

echo "🗑️  Cleaning previous installer artifacts..."
rm -rf "$INSTALLER_NAME" "$DMG_NAME.dmg"

echo "📁 Creating installer package structure..."
mkdir -p "$INSTALLER_NAME"

# Copy app bundle to installer
echo "📱 Adding Remmina.app..."
cp -R "$APP_DIR" "$INSTALLER_NAME/"

# Create Applications folder symlink
echo "🔗 Adding Applications symlink..."
ln -s /Applications "$INSTALLER_NAME/Applications"

# Create installer background and layout
mkdir -p "$INSTALLER_NAME/.background"
python3 -c "
from PIL import Image, ImageDraw
img = Image.new('RGB', (400, 300), '#f5f5f5')
draw = ImageDraw.Draw(img)
draw.rectangle([0, 0, 400, 300], outline='#333333', width=2)
draw.text((20, 20), 'Drag Remmina to Applications', fill='#333333')
img.save('$INSTALLER_NAME/.background/installer.png')
"

# Create installer script
cat > "$INSTALLER_NAME/install.sh" << 'EOF'
#!/bin/bash
# Remmina Installer Script
# drag and drop installer

echo "🍎 Remmina macOS Installer"
echo ""
echo "Drag Remmina.app to Applications folder to install."
echo ""
echo "Once installed, launch from Applications or Spotlight."
EOF

chmod +x "$INSTALLER_NAME/install.sh"

# Create dmg
echo "💿 Creating DMG image..."
if command -v hdiutil &> /dev/null; then
    # Create temporary DMG
    hdiutil create -srcfolder "$INSTALLER_NAME" -volname "$DMG_NAME" -fs HFS+ -fsargs "-c c=64,a=16,e=16" -format UDRW -size 100m "$DMG_NAME-temp.dmg"

    # Mount and configure
    DEVICE=$(hdiutil attach -readwrite -noverify -noautoopen "$DMG_NAME-temp.dmg" | egrep '^/dev/' | sed 1q | awk '{print $1}')

    # Set up DMG layout
    echo '
    tell application "Finder"
        tell disk "'$DMG_NAME'"
            open
            set current view of container window to icon view
            set toolbar visible of container window to false
            set statusbar visible of container window to false
            set the bounds of container window to {400, 100, 920, 440}
            set theViewOptions to the icon view options of container window
            set arrangement of theViewOptions to not arranged
            set icon size of theViewOptions to 96
            set background picture of theViewOptions to file ".background:installer.png"
            make new alias file at container window to POSIX file "/Applications" with properties {name:"Applications"}
            set position of item "Applications" of container window to {450, 150}
            set position of item "'$APP_NAME'.app" of container window to {150, 150}
            close
            update
            delay 1
        end tell
    end tell
    ' | osascript

    # Finalize DMG
    chmod -Rf go-w /Volumes/"$DMG_NAME"
    sync
    hdiutil detach $DEVICE
    hdiutil convert "$DMG_NAME-temp.dmg" -format UDZO -imagekey zlib-level=9 -o "$DMG_NAME.dmg"
    rm -f "$DMG_NAME-temp.dmg"

    echo "✅ DMG created: $DMG_NAME.dmg"
else
    echo "⚠️  hdiutil not available. Creating ZIP instead..."
    ditto -c -k --sequesterRsrc --keepParent "$INSTALLER_NAME" "$DMG_NAME.zip"
    echo "✅ ZIP created: $DMG_NAME.zip"
fi

echo ""
echo "🎉 Installer package ready!"
echo ""
echo "📦 Created: $DMG_NAME.dmg"
echo "📦 Size: $(du -h "$DMG_NAME.dmg" | cut -f1)"
echo ""
echo "💡 Installation:"
echo "   1. Mount $DMG_NAME.dmg"
echo "   2. Drag Remmina.app to Applications folder"
echo "   3. Launch from Applications"
echo ""
echo "✨ Features included:"
echo "   • RDP with dynamic scaling enabled by default"
echo "   • VNC, SSH, WWW protocols"
echo "   • Native macOS integration"
echo "   • Professional app icon"
echo "   • All plugins properly installed"