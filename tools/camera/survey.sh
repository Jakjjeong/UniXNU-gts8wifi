#!/bin/bash
# survey.sh ROOT: text report on camera registration in a mounted macOS root (used by .github/workflows/macos-camera-survey.yml).
R=$1
sec() { echo; echo "===== $*"; }
sec "CoreMediaIO framework resources"; ls -la "$R/System/Library/Frameworks/CoreMediaIO.framework/Versions/A/Resources" 2>&1 | head -80
sec "CoreMediaIO dirs"; find "$R/System/Library" "$R/Library" -maxdepth 4 -iname '*CoreMediaIO*' 2>/dev/null | head -40
sec "DAL / systemextension bundles"; find "$R/System" "$R/Library" -maxdepth 8 \( -iname '*.plugin' -path '*CoreMediaIO*' -o -iname '*.systemextension' \) 2>/dev/null | head -60
sec "launchd jobs mentioning cmio / camera"
for f in "$R"/System/Library/LaunchDaemons/*.plist "$R"/System/Library/LaunchAgents/*.plist; do
  if plutil -convert xml1 -o - "$f" 2>/dev/null | grep -qi 'cmio\|camera\|UVC'; then echo "--- $f"; plutil -convert xml1 -o - "$f" | head -80; fi
done
sec "Info.plist of camera-related bundles"
find "$R/System" "$R/Library" -maxdepth 9 -name Info.plist \( -path '*CoreMediaIO*' -o -path '*UVC*' -o -path '*AppleCamera*' -o -path '*ScreenCapture*' \) 2>/dev/null | head -30 | while read -r p; do
  echo "--- $p"; plutil -convert xml1 -o - "$p" 2>/dev/null | grep -v '^\s*$' | head -120
done
sec "Entitlements of camera-related executables"
find "$R/System" "$R/Library" "$R/usr" -maxdepth 10 -type f -perm -111 \( -ipath '*CoreMediaIO*' -o -ipath '*UVC*' -o -ipath '*AppleCamera*' -o -iname '*cmio*' -o -iname '*registerassistant*' \) 2>/dev/null | head -40 | while read -r b; do
  echo "--- $b"; codesign -d --entitlements :- "$b" 2>/dev/null | plutil -convert xml1 -o - - 2>/dev/null | grep -v '^\s*$' | head -80
done
sec "strings: registerassistant validation hints"
find "$R/System" "$R/usr" -maxdepth 10 -type f -perm -111 \( -iname '*registerassistant*' -o -ipath '*CoreMediaIO*Resources*' \) 2>/dev/null | head -10 | while read -r b; do
  echo "--- $b"; strings -n 8 "$b" | grep -i 'entitle\|com.apple.private\|com.apple.developer\|sysext\|legacy\|plugin\|team\|launchd\|audit' | head -80
done
