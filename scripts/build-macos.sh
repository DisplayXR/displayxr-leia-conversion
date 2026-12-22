#!/usr/bin/env bash
# Copyright 2026, Leia Inc.
# SPDX-License-Identifier: Apache-2.0
#
# Build + validate the macOS arm of the Leia conversion provider
# (DisplayXR-LeiaConversion.dylib, CPU transport: the Linux arm's source).
#
#   ./scripts/build-macos.sh [--no-test] [--clean]
#
# Environment:
#   DXR_RUNTIME_SOURCE_DIR  local displayxr-runtime checkout (default:
#                           ../displayxr-runtime). Unset and absent: CMake
#                           fetches the pinned tag (network).
#   NEURD_SDK_ROOT          dir with include/NeurD.h etc. Default:
#                           NeurD-SDK-<NEURD_SDK_REF_LINUX>/ in this repo (the POSIX
#                           arm's headers; macOS needs the same entry points),
#                           fetched with scripts/fetch-neurd-headers.sh when
#                           missing (needs gh / GH_TOKEN with read access to media_sdk).
#   BUILD_DIR               default: build/
#
# Deps (Homebrew): cmake ninja eigen glslang molten-vk vulkan-headers vulkan-loader
# (the runtime's configure needs them; the provider uses only its headers + aux).
#
# What it checks after the build: every ctest (the pure tests, the Apple
# code-signature check, the ABSENT / DISABLED gates, describe_settings, the
# NeurD function-table guard against fake libNeurD.dylib builds, the signature
# gate end to end), that the .dylib exports exactly xrtConversionPluginNegotiate
# and links nothing but the system (no NeurD, no Homebrew).

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build}"

RUN_TEST=1
for arg in "$@"; do
    case "$arg" in
    --no-test) RUN_TEST=0 ;;
    --clean) rm -rf "$BUILD_DIR" ;;
    *)
        echo "Unknown option: $arg (supported: --no-test --clean)" >&2
        exit 2
        ;;
    esac
done

# shellcheck source=scripts/neurd-pins.env
. "$ROOT/scripts/neurd-pins.env"

if [ -z "${NEURD_SDK_ROOT:-}" ]; then
    NEURD_SDK_ROOT="$ROOT/NeurD-SDK-$NEURD_SDK_REF_LINUX"
    if [ ! -f "$NEURD_SDK_ROOT/include/NeurD_version.h" ]; then
        echo "==> Fetching NeurD headers ($NEURD_SDK_REPO@$NEURD_SDK_REF_LINUX)"
        "$ROOT/scripts/fetch-neurd-headers.sh" "$NEURD_SDK_REPO" "$NEURD_SDK_REF_LINUX" "$NEURD_SDK_ROOT" || {
            echo "error: no NeurD headers; the provider cannot be built. Use build-linux.sh --pure for the pure tests." >&2
            exit 1
        }
    fi
fi

RUNTIME_ARGS=()
RUNTIME_DIR="${DXR_RUNTIME_SOURCE_DIR:-$(cd "$ROOT/.." && pwd)/displayxr-runtime}"
if [ -f "$RUNTIME_DIR/CMakeLists.txt" ]; then
    RUNTIME_ARGS=(-DDXR_RUNTIME_SOURCE_DIR="$RUNTIME_DIR")
    echo "==> Configuring (runtime: $RUNTIME_DIR; NeurD headers: $NEURD_SDK_ROOT)"
else
    echo "==> Configuring (runtime: fetched at the pinned tag; NeurD headers: $NEURD_SDK_ROOT)"
fi
cmake -S "$ROOT" -B "$BUILD_DIR" -G Ninja \
    -DCMAKE_BUILD_TYPE="${CMAKE_BUILD_TYPE:-Debug}" \
    -DDXR_CONV_REQUIRE_PROVIDER=ON \
    -DNEURD_SDK_ROOT="$NEURD_SDK_ROOT" \
    "${RUNTIME_ARGS[@]}"

echo "==> Building"
cmake --build "$BUILD_DIR"

LIB="$BUILD_DIR/src/DisplayXR-LeiaConversion.dylib"
[ -f "$LIB" ] || { echo "error: $LIB not built" >&2; exit 1; }

echo "==> Provider: single export, system-only link dependencies"
SYMS="$(nm -gU "$LIB" | awk '{print $NF}')"
if [ "$SYMS" != "_xrtConversionPluginNegotiate" ]; then
    echo "error: unexpected exported symbols in $LIB:" >&2
    nm -gU "$LIB" >&2
    exit 1
fi
# The first line is the file name, the second the library's own install name.
DEPS="$(otool -L "$LIB" | tail -n +3 | awk '{print $1}')"
if echo "$DEPS" | grep -qi neurd; then
    echo "error: $LIB links NeurD at load time; it must only dlopen libNeurD.dylib." >&2
    exit 1
fi
if echo "$DEPS" | grep -Ev '^(/usr/lib/|/System/Library/)' | grep -q .; then
    echo "error: $LIB links something outside the system:" >&2
    echo "$DEPS" | grep -Ev '^(/usr/lib/|/System/Library/)' >&2
    exit 1
fi
echo "    OK: $LIB"

if [ "$RUN_TEST" = 1 ]; then
    # build/src only: the runtime's own tests are not this repo's to run.
    echo "==> ctest"
    ctest --test-dir "$BUILD_DIR/src" --output-on-failure
fi
