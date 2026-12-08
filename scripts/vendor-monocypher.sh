#!/usr/bin/env bash
# Copyright 2026, Leia Inc.
# SPDX-License-Identifier: Apache-2.0
#
# The vendored Monocypher (third_party/monocypher): Ed25519 + SHA-512 for the
# NeurD signature check on Linux (src/leia_neurd_sig.c). Pinned to one release
# tarball from monocypher.org by SHA-256; the files in the repository are that
# tarball's, byte for byte, unmodified.
#
#   ./scripts/vendor-monocypher.sh           re-extract the pinned files
#   ./scripts/vendor-monocypher.sh --check   verify the committed files match (CI)
#
# To move the pin: change VERSION and SHA256 (check the new tarball against the
# SHA-512 monocypher.org publishes next to it), re-run without --check, and
# read the upstream changelog for anything touching crypto_ed25519_check or
# crypto_sha512_*.

set -euo pipefail

VERSION="4.0.2"
URL="https://monocypher.org/download/monocypher-${VERSION}.tar.gz"
SHA256="38d07179738c0c90677dba3ceb7a7b8496bcfea758ba1a53e803fed30ae0879c"
FILES=(
    src/monocypher.c
    src/monocypher.h
    src/optional/monocypher-ed25519.c
    src/optional/monocypher-ed25519.h
    LICENCE.md
)

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEST="$ROOT/third_party/monocypher"
CHECK=0
case "${1:-}" in
"") ;;
--check) CHECK=1 ;;
*)
    echo "usage: $0 [--check]" >&2
    exit 2
    ;;
esac

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
curl -fsSL --retry 3 -o "$WORK/monocypher.tar.gz" "$URL"
if command -v sha256sum >/dev/null 2>&1; then
    got="$(sha256sum "$WORK/monocypher.tar.gz" | cut -d' ' -f1)"
else
    got="$(shasum -a 256 "$WORK/monocypher.tar.gz" | cut -d' ' -f1)"
fi
if [ "$got" != "$SHA256" ]; then
    echo "error: $URL has SHA-256 $got, pinned $SHA256" >&2
    exit 1
fi
tar -xzf "$WORK/monocypher.tar.gz" -C "$WORK"
SRC="$WORK/monocypher-$VERSION"

rc=0
for f in "${FILES[@]}"; do
    if [ "$CHECK" = 1 ]; then
        if ! cmp -s "$SRC/$f" "$DEST/$f"; then
            echo "error: third_party/monocypher/$f differs from Monocypher $VERSION" >&2
            rc=1
        fi
    else
        mkdir -p "$(dirname "$DEST/$f")"
        cp "$SRC/$f" "$DEST/$f"
    fi
done
# Nothing else in the directory but these files and the README.
extra="$(cd "$DEST" && find . -type f ! -name README.md | sed 's|^\./||' | sort)"
want="$(printf '%s\n' "${FILES[@]}" | sort)"
if [ "$extra" != "$want" ]; then
    echo "error: third_party/monocypher holds files other than the pinned set:" >&2
    diff <(echo "$want") <(echo "$extra") >&2 || true
    rc=1
fi
[ "$rc" = 0 ] && echo "Monocypher $VERSION: third_party/monocypher matches $URL (sha256 $SHA256)"
exit "$rc"
