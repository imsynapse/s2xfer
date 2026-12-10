#!/bin/bash
# Builds "S2X Browser.app" next to this repo's README. Re-run after moving the folder.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
APP="$HERE/../S2X Browser.app"
PY="$(command -v python3)"
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS"
cat > "$APP/Contents/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>CFBundleName</key><string>S2X Browser</string>
  <key>CFBundleIdentifier</key><string>local.s2x.browser</string>
  <key>CFBundleExecutable</key><string>s2x-browser</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleShortVersionString</key><string>1.0</string>
  <key>LSUIElement</key><true/>
</dict></plist>
PLIST
cat > "$APP/Contents/MacOS/s2x-browser" <<SH
#!/bin/bash
export PATH="/opt/homebrew/bin:/usr/local/bin:\$PATH"
mkdir -p "\$HOME/Library/Logs"
exec "$PY" "$HERE/s2x_browser.py" >>"\$HOME/Library/Logs/s2x-browser.log" 2>&1
SH
chmod +x "$APP/Contents/MacOS/s2x-browser"
echo "Built: $APP"
