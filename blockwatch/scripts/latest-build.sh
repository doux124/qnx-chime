#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Prints the newest build directory for a target (host, qnx-aarch64le, qnx-x86_64):
#   scripts/latest-build.sh host        ->  build/host-20261126-153000
REPO=$(cd "$(dirname "$0")/.." && pwd)
t=${1:-host}
d=$(ls -d "$REPO"/build/"$t"-* 2>/dev/null | sort | tail -1)
if [ -z "$d" ]; then
  echo "latest-build: no build for '$t' yet (run make)" >&2
  exit 1
fi
echo "build/${d##*/build/}"
