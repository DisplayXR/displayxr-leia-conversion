#!/bin/bash
# Copyright 2026, Leia Inc.
# SPDX-License-Identifier: Apache-2.0
#
# Uninstall the DisplayXR Leia conversion provider (macOS). Installed by the .pkg as
#   /Library/Application Support/DisplayXR/LeiaConversion/uninstall.sh
# Never touches the runtime, the Leia SR plug-in or NeurD. The manifest goes
# first, so a service that restarts finds no provider.
set -u

PREFIX="/Library/Application Support/DisplayXR"
PKG_ID="com.displayxr.leia-conversion"
AGENT_LABEL="com.displayxr.service"

if [ "$(id -u)" != "0" ]; then
    exec sudo "$0" "$@"
fi

echo "=== DisplayXR Leia conversion provider uninstaller ==="
rm -f "$PREFIX/DisplayProcessors/050-leia-conversion-conversion-provider.json"
rm -f "$PREFIX/lib/displayxr/plugins/DisplayXR-LeiaConversion.dylib"
echo "Removed the leia-conversion manifest and DisplayXR-LeiaConversion.dylib."

console_user="$(stat -f%Su /dev/console 2>/dev/null || true)"
if [ -n "$console_user" ] && [ "$console_user" != "root" ]; then
    console_uid="$(id -u "$console_user" 2>/dev/null || true)"
    if [ -n "$console_uid" ] &&
        launchctl print "gui/$console_uid/$AGENT_LABEL" 2>/dev/null | grep -q 'state = running'; then
        echo "Restarting the DisplayXR service without the provider..."
        launchctl kickstart -k "gui/$console_uid/$AGENT_LABEL" 2>/dev/null || true
    fi
fi
pkgutil --forget "$PKG_ID" >/dev/null 2>&1 || true
rm -rf "$PREFIX/LeiaConversion"
echo "=== DisplayXR Leia conversion provider uninstalled ==="
