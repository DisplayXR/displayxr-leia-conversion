#!/bin/sh
# Copyright 2026, Leia Inc.
# SPDX-License-Identifier: Apache-2.0
#
# Format interop for the NeurD signature check: a throwaway Ed25519 key made by
# OpenSSL signs a sha512sum manifest the way NeurD's Linux packaging does
# (`openssl pkeyutl -sign -rawin`, a 64-byte pure Ed25519 signature), and
# test_neurd_sig's `verify` mode must accept the library and refuse it once
# modified. No Leia key is involved.
#
#   neurd_sig_openssl.sh <test_neurd_sig> <openssl> <sha512sum>
set -eu
TEST_BIN="$1"
OPENSSL="$2"
SHA512SUM="$3"

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
mkdir "$WORK/rt"
head -c 100000 /dev/urandom >"$WORK/rt/libNeurD.so"
echo "0.6.0" >"$WORK/rt/VERSION.txt"

"$OPENSSL" genpkey -algorithm ed25519 -out "$WORK/key.pem" 2>/dev/null
KEY_HEX="$("$OPENSSL" pkey -in "$WORK/key.pem" -pubout -outform DER | tail -c 32 | od -An -tx1 | tr -d ' \n')"

(cd "$WORK/rt" && "$SHA512SUM" libNeurD.so VERSION.txt >SIGNATURES)
"$OPENSSL" pkeyutl -sign -rawin -inkey "$WORK/key.pem" -in "$WORK/rt/SIGNATURES" -out "$WORK/rt/SIGNATURES.sig"
[ "$(wc -c <"$WORK/rt/SIGNATURES.sig" | tr -d ' ')" = 64 ] || { echo "FAIL: signature is not 64 bytes"; exit 1; }

"$TEST_BIN" verify "$WORK/rt/libNeurD.so" "$KEY_HEX" || { echo "FAIL: the OpenSSL-signed library was refused"; exit 1; }

printf 'x' >>"$WORK/rt/libNeurD.so"
if "$TEST_BIN" verify "$WORK/rt/libNeurD.so" "$KEY_HEX"; then
	echo "FAIL: a modified library was accepted"
	exit 1
fi
echo "PASS openssl interop"
