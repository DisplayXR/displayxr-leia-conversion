#!/bin/bash
# Copyright 2026, Leia Inc.
# SPDX-License-Identifier: Apache-2.0
#
# Build the macOS installer for the Leia conversion provider:
#   DisplayXRLeiaConversion-<version>.pkg   (unsigned, arm64)
#
#   CMAKE_BUILD_TYPE=Release BUILD_DIR=build-macos-release ./scripts/build-macos.sh
#   ./installer/macos/build_pkg.sh
#
# Options
#   --build-dir <dir>   provider build tree (default: build-macos-release)
#   --version <X.Y.Z>   package version (default: the build's identity,
#                       DXR_PLUGIN_GIT_DESC, from the generated dev manifest)
#   --out <dir>         output directory (default: <build-dir>/_pkg)
#
# Payload (pkgbuild --install-location /, root-owned), the Leia SR plug-in's
# layout (displayxr-leia-plugin installer/macos/build_pkg.sh):
#   /Library/Application Support/DisplayXR/lib/displayxr/plugins/DisplayXR-LeiaConversion.dylib
#   /Library/Application Support/DisplayXR/DisplayProcessors/050-leia-conversion-conversion-provider.json
#   /Library/Application Support/DisplayXR/LeiaConversion/uninstall.sh
# The manifest root is one the runtime's POSIX loader scans on macOS; the
# `-conversion-provider.json` suffix routes it to the conversion loader
# (target_conversion_plugin_loader.h). Everything sits under the runtime's
# platform-trusted prefix.
#
# NeurD is NOT bundled: it has its own .pkg (media_sdk package.sh), installed in
# /Library/Application Support/Immersity/NeurD-Runtime, where the provider looks
# first. Without it the provider reports ABSENT.
#
# Signing: none yet. The linker ad-hoc signs the arm64 dylib; displayxr-service
# and displayxr-conversion-host carry com.apple.security.cs.disable-library-validation,
# so they load it.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

BUILD_DIR="$ROOT/build-macos-release"
VERSION=""
OUT_DIR=""
while [ $# -gt 0 ]; do
    case "$1" in
    --build-dir) BUILD_DIR="$(cd "${2:?}" && pwd)"; shift 2 ;;
    --version) VERSION="${2:?}"; shift 2 ;;
    --out) OUT_DIR="${2:?}"; shift 2 ;;
    *) echo "Unknown option: $1 (supported: --build-dir --version --out)" >&2; exit 2 ;;
    esac
done
OUT_DIR="${OUT_DIR:-$BUILD_DIR/_pkg}"
mkdir -p "$OUT_DIR"
OUT_DIR="$(cd "$OUT_DIR" && pwd)"

die() { echo "error: $*" >&2; exit 1; }

DYLIB="$BUILD_DIR/src/DisplayXR-LeiaConversion.dylib"
DEV_MANIFEST="$BUILD_DIR/src/_conv_manifest/050-leia-conversion-conversion-provider.json"
[ -f "$DYLIB" ] || die "$DYLIB not found: build it first (see the header)"

BUILD_TYPE="$(sed -n 's/^CMAKE_BUILD_TYPE:[A-Z]*=//p' "$BUILD_DIR/CMakeCache.txt" 2>/dev/null || true)"
if [ "$BUILD_TYPE" != "Release" ]; then
    [ "${DXR_PKG_ALLOW_NON_RELEASE:-0}" = "1" ] ||
        die "$BUILD_DIR is a '${BUILD_TYPE:-unknown}' build; package a Release build (or set DXR_PKG_ALLOW_NON_RELEASE=1)"
    echo "warning: packaging a '$BUILD_TYPE' build (DXR_PKG_ALLOW_NON_RELEASE=1)"
fi

if [ -z "$VERSION" ]; then
    IDENTITY="$(sed -n 's/.*"version": *"\([^"]*\)".*/\1/p' "$DEV_MANIFEST" 2>/dev/null | head -1)"
    VERSION="${IDENTITY#v}"
    [ -n "$VERSION" ] || die "cannot derive a version from $DEV_MANIFEST; pass --version"
fi
# pkgbuild wants something version-like: v2.24.0-3-gabc1234 -> 2.24.0.3
PKG_VERSION="$(sed -E 's/^([0-9]+\.[0-9]+\.[0-9]+)(-([0-9]+))?.*/\1\2/; s/-/./' <<<"$VERSION")"
[[ "$PKG_VERSION" =~ ^[0-9]+(\.[0-9]+)+$ ]] || die "version '$VERSION' does not start with X.Y.Z"
[[ "$PKG_VERSION" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] ||
    echo "warning: '$VERSION' is not a release X.Y.Z: package version $PKG_VERSION"

MIN_MACOS="$(otool -l "$DYLIB" | awk '/LC_BUILD_VERSION/{f=1} f && $1=="minos"{print $2; exit}')"
[ -n "$MIN_MACOS" ] || die "cannot read the dylib's minimum macOS (LC_BUILD_VERSION)"

echo "=== DisplayXR Leia conversion provider .pkg ==="
echo "  build:          $BUILD_DIR ($BUILD_TYPE)"
echo "  version:        $VERSION (package $PKG_VERSION)"
echo "  minimum macOS:  $MIN_MACOS"

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
INSTALL_PREFIX="/Library/Application Support/DisplayXR"
PAYLOAD="$WORK/payload"
P_PREFIX="$PAYLOAD$INSTALL_PREFIX"
mkdir -p "$P_PREFIX/lib/displayxr/plugins" "$P_PREFIX/DisplayProcessors" "$P_PREFIX/LeiaConversion"

# --- Dylib + guards (as scripts/build-macos.sh and scripts/package_deb.sh) -----
P_DYLIB="$P_PREFIX/lib/displayxr/plugins/DisplayXR-LeiaConversion.dylib"
cp "$DYLIB" "$P_DYLIB"
chmod 0755 "$P_DYLIB"

[ "$(lipo -archs "$P_DYLIB")" = "arm64" ] || die "expected an arm64-only dylib, got: $(lipo -archs "$P_DYLIB")"
EXPORTS="$(nm -gU "$P_DYLIB" | awk '{print $NF}')"
[ "$EXPORTS" = "_xrtConversionPluginNegotiate" ] || die "dylib exports more than _xrtConversionPluginNegotiate: $EXPORTS"
! otool -L "$P_DYLIB" | tail -n +2 | grep -qi neurd || die "the dylib links NeurD; it must only dlopen libNeurD.dylib"
strings "$P_DYLIB" | grep -qF 'NeurD_convert_stream_cpu_ex -> ' ||
    die "built against NeurD headers without NeurD_convert_stream_cpu_ex (no look-around)"

for r in $(otool -l "$P_DYLIB" | awk '/LC_RPATH/{f=1} f && $1=="path"{print $2; f=0}'); do
    case "$r" in
    /*) echo "  removing build-tree LC_RPATH $r"; install_name_tool -delete_rpath "$r" "$P_DYLIB" ;;
    esac
done
BAD="$(otool -L "$P_DYLIB" | tail -n +2 | awk '{print $1}' |
    grep -E '^(/opt/homebrew|/usr/local|/tmp|/private/tmp|/Users)/|^@rpath/' |
    grep -v '^@rpath/DisplayXR-LeiaConversion.dylib$' || true)"
[ -z "$BAD" ] || die "DisplayXR-LeiaConversion.dylib depends on build-box paths:
$BAD"
# install_name_tool invalidates the ad-hoc signature: sign it again (ad hoc)
codesign --force --sign - "$P_DYLIB"
echo "  load paths OK:"
otool -L "$P_DYLIB" | tail -n +2 | sed 's/^/    /'

# --- Manifest + uninstaller --------------------------------------------------
MANIFEST="$P_PREFIX/DisplayProcessors/050-leia-conversion-conversion-provider.json"
cat >"$MANIFEST" <<EOF
{
    "file_format_version": "1.0",
    "plugin": {
        "id":           "leia-conversion",
        "display_name": "DXR Leia Conversion",
        "vendor":       "Leia Inc.",
        "version":      "$VERSION",
        "binary_path":  "$INSTALL_PREFIX/lib/displayxr/plugins/DisplayXR-LeiaConversion.dylib",
        "probe_order":  50
    }
}
EOF
python3 -c 'import json,sys; json.load(open(sys.argv[1]))' "$MANIFEST" || die "generated manifest is not valid JSON"
chmod 0644 "$MANIFEST"
cp "$SCRIPT_DIR/uninstall.sh" "$P_PREFIX/LeiaConversion/uninstall.sh"
chmod 0755 "$P_PREFIX/LeiaConversion/uninstall.sh"

xattr -cr "$PAYLOAD" 2>/dev/null || true
export COPYFILE_DISABLE=1

# --- Component + product -----------------------------------------------------
mkdir -p "$WORK/scripts"
cp "$SCRIPT_DIR/scripts/postinstall" "$WORK/scripts/postinstall"
chmod 0755 "$WORK/scripts/postinstall"

pkgbuild --root "$PAYLOAD" \
    --scripts "$WORK/scripts" \
    --identifier com.displayxr.leia-conversion \
    --version "$PKG_VERSION" \
    --install-location / \
    --ownership recommended \
    "$WORK/leia-conversion.pkg"

if pkgutil --payload-files "$WORK/leia-conversion.pkg" | grep -q '/\._'; then
    die "pkgbuild archived AppleDouble ._ entries (unremovable xattrs on the staged files); build from an ordinary terminal"
fi

cat >"$WORK/Distribution.xml" <<EOF
<?xml version="1.0" encoding="utf-8" standalone="no"?>
<installer-gui-script minSpecVersion="2">
    <title>DXR Leia Conversion $VERSION</title>
    <organization>com.displayxr</organization>
    <os-version min="$MIN_MACOS"/>
    <options customize="never" require-scripts="false" hostArchitectures="arm64" rootVolumeOnly="true"/>
    <license file="LICENSE.txt" mime-type="text/plain"/>
    <choices-outline>
        <line choice="leia_conversion"/>
    </choices-outline>
    <choice id="leia_conversion" visible="true" title="DXR Leia Conversion"
        description="2D to 3D conversion provider (Leia NeurD) for the DisplayXR runtime. Needs the NeurD runtime.">
        <pkg-ref id="com.displayxr.leia-conversion"/>
    </choice>
    <pkg-ref id="com.displayxr.leia-conversion" version="$PKG_VERSION" onConclusion="none">leia-conversion.pkg</pkg-ref>
</installer-gui-script>
EOF
mkdir -p "$WORK/resources"
cp "$ROOT/LICENSE" "$WORK/resources/LICENSE.txt"

OUT_PKG="$OUT_DIR/DisplayXRLeiaConversion-$VERSION.pkg"
rm -f "$OUT_PKG"
productbuild --distribution "$WORK/Distribution.xml" \
    --resources "$WORK/resources" \
    --package-path "$WORK" \
    "$OUT_PKG"

# --- Verify what we built (no install) ---------------------------------------
EXPECTED="./Library/Application Support/DisplayXR/DisplayProcessors/050-leia-conversion-conversion-provider.json
./Library/Application Support/DisplayXR/LeiaConversion/uninstall.sh
./Library/Application Support/DisplayXR/lib/displayxr/plugins/DisplayXR-LeiaConversion.dylib"
GOT="$(pkgutil --payload-files "$OUT_PKG" | grep -E '\.(json|sh|dylib)$' | sort)"
[ "$GOT" = "$EXPECTED" ] || die "payload mismatch:
$GOT"

echo "=== Built: $OUT_PKG ==="
ls -lh "$OUT_PKG"
