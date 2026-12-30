#!/bin/bash
set -euo pipefail

root=$(cd -- "$(dirname -- "$0")/.." && pwd -P)
package="$root/macos"
bundle="$package/dist/LightHome.app"
mode=${1:-run}
case "$mode" in
    run|--build-only|--demo) ;;
    *) echo "Usage: $0 [--build-only | --demo]" >&2; exit 2 ;;
esac
swift build --package-path "$package"
mkdir -p "$bundle/Contents/"{MacOS,Resources}
binary_dir=$(swift build --package-path "$package" --show-bin-path)
install -m 755 "$binary_dir/LightHome" "$bundle/Contents/MacOS/LightHome"
install -m 644 "$package/LightHome.icns" "$bundle/Contents/Resources/LightHome.icns"
cat > "$bundle/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleExecutable</key><string>LightHome</string>
  <key>CFBundleName</key><string>LightHome</string>
  <key>CFBundleIdentifier</key><string>org.lighthome.mac</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleIconFile</key><string>LightHome.icns</string>
  <key>LSMinimumSystemVersion</key><string>14.0</string>
  <key>NSDocumentsFolderUsageDescription</key>
  <string>LightHome uses the SSH identity and trusted-hosts file from your existing setup if they are stored in Documents.</string>
  <key>NSLocalNetworkUsageDescription</key>
  <string>LightHome checks your ESP over HTTPS and manages your Raspberry Pi over SSH on your local network.</string>
  <key>NSPrincipalClass</key><string>NSApplication</string>
</dict>
</plist>
PLIST
common=$(git -C "$root" rev-parse --path-format=absolute --git-common-dir)
for setup in "$root/.local" "$(dirname -- "$common")/.local"; do
    if [[ -f "$setup/pi-target" ]]; then
        /usr/libexec/PlistBuddy -c "Add :LightHomeSSHSetup string '$setup'" "$bundle/Contents/Info.plist"
        break
    fi
done
/usr/bin/codesign --force --sign - "$bundle"
case "$mode" in
    --build-only) ;;
    --demo) /usr/bin/open -n "$bundle" --args --demo ;;
    run) /usr/bin/open "$bundle" ;;
esac
