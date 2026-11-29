#!/bin/sh
# Build Release and Debug kext bundles (plus Debug dSYM) and package distributable archives.
set -eu

ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
DRIVER="$ROOT/DisplayHelper/driver"
DIST="$ROOT/dist"

VERSION="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' "$DRIVER/Info.plist")"
BUNDLE_VERSION="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$DRIVER/Info.plist")"
if [ "$VERSION" != "$BUNDLE_VERSION" ]; then
  printf 'Version mismatch: CFBundleShortVersionString=%s != CFBundleVersion=%s\n' \
    "$VERSION" "$BUNDLE_VERSION" >&2
  exit 1
fi
if ! grep -Fq -- "-DMODULE_VERSION=${VERSION}" "$DRIVER/build.sh"; then
  printf 'Version mismatch: Info.plist=%s not found in build.sh (-DMODULE_VERSION)\n' \
    "$VERSION" >&2
  exit 1
fi

"$DRIVER/build.sh" Release
"$DRIVER/build.sh" Debug

# Verify userspace diagnostic tool compiles cleanly too.
xcrun clang -O2 -Wall -Wextra -Werror \
  -o "$DRIVER/build/Release/ddcprobe" "$ROOT/tools/ddcprobe.c" \
  -framework IOKit -framework CoreFoundation

rm -rf "$DIST"
mkdir -p "$DIST/stage-release" "$DIST/stage-debug"

cp -R "$DRIVER/build/Release/DisplayHelper.kext" "$DIST/stage-release/"
cp "$ROOT/LICENSE" "$ROOT/README.md" "$DIST/stage-release/"

cp -R "$DRIVER/build/Debug/DisplayHelper.kext" "$DIST/stage-debug/"
cp -R "$DRIVER/build/Debug/DisplayHelper.kext.dSYM" "$DIST/stage-debug/"
cp "$ROOT/LICENSE" "$ROOT/README.md" "$DIST/stage-debug/"

(cd "$DIST/stage-release" && ditto -c -k --sequesterRsrc . "$DIST/DisplayHelper-${VERSION}-RELEASE.zip")
(cd "$DIST/stage-debug" && ditto -c -k --sequesterRsrc . "$DIST/DisplayHelper-${VERSION}-DEBUG.zip")

rm -rf "$DIST/stage-release" "$DIST/stage-debug"
printf 'Packaged:\n  %s/DisplayHelper-%s-RELEASE.zip\n  %s/DisplayHelper-%s-DEBUG.zip\n' \
  "$DIST" "$VERSION" "$DIST" "$VERSION"
