#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"

arch=${ARCH:-$(uname -m)}
version=$(/usr/libexec/PlistBuddy -c "Print :CFBundleShortVersionString" Packaging/Info.plist)
dist="$PWD/dist"
mkdir -p "$dist"

if [[ -z "${SIGN_IDENTITY:-}" ]]; then
    SIGN_IDENTITY=$(security find-identity -v -p codesigning | awk -F'"' '/Developer ID Application:/ {print $2; exit}' || true)
    if [[ -z "$SIGN_IDENTITY" ]]; then
        echo "Warning: no 'Developer ID Application' certificate found in keychain; falling back to local dev signing." >&2
    fi
fi

if [[ -n "$SIGN_IDENTITY" ]]; then
    export SIGN_IDENTITY
    if [[ "$SIGN_IDENTITY" == "Developer ID Application:"* ]]; then
        export HARDENED_RUNTIME=1
    fi
fi

../tailrtc/scripts/build_mbedtls_min.sh
./build.sh
app="$PWD/.build/TailRemote.app"
base="TailRemote-${version}-${arch}"
zip_path="$dist/${base}.zip"
dmg_path="$dist/${base}.dmg"
staging="$dist/.dmg-staging"

rm -f "$zip_path" "$dmg_path"
rm -rf "$staging"
mkdir -p "$staging"
cp -R "$app" "$staging/TailRemote.app"
ln -s /Applications "$staging/Applications"

ditto -c -k --norsrc --noextattr --keepParent "$app" "$zip_path"
hdiutil create -volname "TailRemote" -srcfolder "$staging" -fs HFS+ -fsargs "-c c=64,a=16,e=16" -layout NONE -ov -format ULMO "$dmg_path" >/dev/null
rm -rf "$staging"

if [[ "$SIGN_IDENTITY" == "Developer ID Application:"* ]]; then
    codesign --force --sign "$SIGN_IDENTITY" --timestamp "$dmg_path"
fi

if [[ -n "${NOTARY_PROFILE:-}" ]]; then
    echo "Submitting $dmg_path for Apple notarization (profile: $NOTARY_PROFILE)..."
    xcrun notarytool submit "$dmg_path" --keychain-profile "$NOTARY_PROFILE" --wait
    xcrun stapler staple "$dmg_path"
    xcrun stapler staple "$app"
    rm -f "$zip_path"
    ditto -c -k --norsrc --noextattr --keepParent "$app" "$zip_path"
    spctl -a -vvv "$app" || true
    echo "Notarized and stapled:"
else
    echo "Built (not yet notarized). Once your Developer ID cert is installed, store credentials once:"
    echo "  xcrun notarytool store-credentials tailremote --apple-id <email> --team-id <TEAM_ID> --password <app-specific-password>"
    echo "Then run:"
    echo "  NOTARY_PROFILE=tailremote ./macos/release.sh"
fi

ls -lh "$dmg_path" "$zip_path"

bin_bytes=$(stat -f%z "$app/Contents/MacOS/TailRemote")
web_bytes=$(find "$app/Contents/Resources/Web" -type f -exec stat -f%z {} + | awk '{s+=$1} END {print s+0}')
dmg_bytes=$(stat -f%z "$dmg_path")
budget_limit=500000
if (( dmg_bytes < budget_limit )); then
    budget_status="PASS ($((budget_limit - dmg_bytes)) B under 500 KB)"
else
    budget_status="FAIL ($((dmg_bytes - budget_limit)) B at/over 500 KB)"
fi
awk -v bin="$bin_bytes" -v web="$web_bytes" -v dmg="$dmg_bytes" -v status="$budget_status" 'BEGIN {
    printf "Size ledger (macOS):\n"
    printf "  Binary:             %d B (%.1f KB)\n", bin, bin/1000
    printf "  Web assets:         %d B (%.1f KB)\n", web, web/1000
    printf "  Installer (.dmg):   %d B (%.1f KB)\n", dmg, dmg/1000
    printf "  Budget (< 500 KB):  %s\n", status
}'
if (( dmg_bytes >= budget_limit )); then
    if [[ "${TAILREMOTE_ALLOW_OVER_500KB:-0}" == "1" ]]; then
        echo "::warning::macOS DMG is ${dmg_bytes} bytes (>= ${budget_limit} B budget; allowed via TAILREMOTE_ALLOW_OVER_500KB=1)." >&2
    else
        echo "::error::macOS DMG is ${dmg_bytes} bytes (>= ${budget_limit} B budget)." >&2
        exit 1
    fi
fi
