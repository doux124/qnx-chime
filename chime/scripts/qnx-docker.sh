#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# Run a command with the QNX SDP 8.0 environment, inside the x86_64 build
# container.  The repository is mounted at /work.
#
#   scripts/qnx-docker.sh make TARGET=qnx            # aarch64le build
#   scripts/qnx-docker.sh make TARGET=qnx ARCH=x86_64
#   scripts/qnx-docker.sh qcc -V                     # list QNX compilers
#
# Where the SDP comes from (first match wins):
#   QNX_SDP_VOLUME=<docker volume>  SDP installed inside a Docker volume (for
#                                   example by running the Linux QNX Software
#                                   Center in a container); the SDP is at
#                                   <volume>/$QNX_SDP_SUBDIR (default qnx800)
#   QNX_SDP=<dir>                   SDP directory on the host (default ~/qnx800),
#                                   with the "QNX SDP Host Tools (Linux 64-bit)"
# The QNX licence (~/.qnx) comes from QNX_HOME_VOLUME=<docker volume> or ~/.qnx.
#
# On Apple silicon this needs a Docker engine with Rosetta for linux/amd64
# (colima start --vm-type=vz --vz-rosetta, or Docker Desktop with Rosetta on).
set -eu
REPO=$(cd "$(dirname "$0")/.." && pwd)
IMAGE=${BW_BUILD_IMAGE:-blockwatch-qnx-build}
SUBDIR=${QNX_SDP_SUBDIR:-qnx800}

if [ -n "${QNX_SDP_VOLUME:-}" ]; then
  SDP_MOUNT="$QNX_SDP_VOLUME:/qnx-sdp"
  ENV_SH="/qnx-sdp/$SUBDIR/qnxsdp-env.sh"
else
  SDP=${QNX_SDP:-$HOME/qnx800}
  if [ ! -f "$SDP/qnxsdp-env.sh" ] || [ ! -d "$SDP/host/linux/x86_64" ]; then
    echo "qnx-docker: no QNX SDP with Linux host tools at $SDP (set QNX_SDP or QNX_SDP_VOLUME)" >&2
    exit 1
  fi
  SDP_MOUNT="$SDP:/qnx-sdp/$SUBDIR:ro"
  ENV_SH="/qnx-sdp/$SUBDIR/qnxsdp-env.sh"
fi
if [ -n "${QNX_HOME_VOLUME:-}" ]; then
  HOME_MOUNT="$QNX_HOME_VOLUME:/root/.qnx"
else
  HOME_MOUNT="$HOME/.qnx:/root/.qnx:ro"
fi

docker image inspect "$IMAGE" >/dev/null 2>&1 || \
  docker build --platform linux/amd64 -t "$IMAGE" "$REPO/../blockwatch/docker"

# Chime: large outputs (images) go to ~/qnx-work, outside iCloud, mounted at /qnx-work.
mkdir -p "$HOME/qnx-work"
exec docker run --rm -i --platform linux/amd64 \
  -v "$SDP_MOUNT" -v "$HOME_MOUNT" -v "$REPO:/work" -v "$HOME/qnx-work:/qnx-work" -w /work -e ENV_SH="$ENV_SH" \
  "$IMAGE" bash -c '. "$ENV_SH" >/dev/null && "$@"' qnx "$@"
