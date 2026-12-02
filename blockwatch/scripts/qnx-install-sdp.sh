#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# Install QNX SDP 8.0 plus the Linux x86_64 host tools on macOS, headless,
# with the QNX Software Center's command-line client.  Run it yourself: it
# asks for your myQNX password interactively and never stores it.
#
# Prerequisites: a myQNX account with the free QNX Everywhere licence
# deployed, and "QNX Software Center for macOS" installed (.pkg from myQNX).
#
#   scripts/qnx-install-sdp.sh [destination]      default ~/qnx800
#
# Package IDs: com.qnx.qnx800 is the SDP baseline.  The host-tools and QEMU
# quick-start IDs are looked up with -listPackages because they are not
# published in the docs [verify on first run].
set -eu
DEST=${1:-$HOME/qnx800}
CLT="/Applications/QNX Software Center.app/Contents/Eclipse/qnxsoftwarecenter_clt"
[ -x "$CLT" ] || { echo "QNX Software Center not found at: $CLT" >&2; exit 1; }

printf "myQNX user (email): "
read -r MYQNX_USER
stty -echo; printf "myQNX password: "; read -r MYQNX_PASSWORD; stty echo; echo
AUTH="-myqnx.user=$MYQNX_USER -myqnx.password=$MYQNX_PASSWORD"

# shellcheck disable=SC2086
"$CLT" -syncLicenseKeys $AUTH -activateAll -listLicenseKeys
# shellcheck disable=SC2086
"$CLT" -mirror $AUTH
# shellcheck disable=SC2086
"$CLT" -destination "$DEST" -installBaseline com.qnx.qnx800 $AUTH

echo "Available host-tools / QEMU packages:"
# shellcheck disable=SC2086
"$CLT" -destination "$DEST" -listPackages $AUTH 2>/dev/null | grep -i -E "host.*linux|hosttools|quickstart|qemu" || true
echo
echo "Install the 'QNX SDP Host Tools (Linux 64-bit)' package ID shown above with:"
echo "  \"$CLT\" -destination \"$DEST\" -installPackage <id> -myqnx.user=... -myqnx.password=..."
echo "(or use the QSC GUI: Manage Installation > Available > search 'Host Tools')."
