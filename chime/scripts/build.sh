#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# Build the driver and the demo programs with qcc inside the SDP container.
#   scripts/build.sh            # aarch64le (default)
#   ARCH=x86_64 scripts/build.sh
set -eu
HERE=$(cd "$(dirname "$0")/.." && pwd)
ARCH=${ARCH:-aarch64le}
case "$ARCH" in aarch64le) V=gcc_ntoaarch64le ;; x86_64) V=gcc_ntox86_64 ;; *) echo "bad ARCH" >&2; exit 2 ;; esac
OUT=build/$ARCH
mkdir -p "$HERE/$OUT"
# SDP: a host directory (QNX_SDP=~/qnx800) or a Docker volume (default: volumes qnx-sdp and qnx-home)
[ -n "${QNX_SDP:-}" ] || export QNX_SDP_VOLUME=${QNX_SDP_VOLUME:-qnx-sdp} QNX_HOME_VOLUME=${QNX_HOME_VOLUME:-qnx-home}
CF="-V$V -O2 -Wall -Wextra -Wno-unused-parameter -Werror"
"$HERE/scripts/qnx-docker.sh" sh -c "
  set -e
  qcc $CF -shared -fPIC -o $OUT/sndrv-ctrl-virtio_snd.so src/driver/vsnd.c
  qcc $CF -o $OUT/chimed  src/apps/chimed.c  -lasound -lm
  qcc $CF -o $OUT/music   src/apps/music.c   -lasound -lm
  qcc $CF -o $OUT/bodyctl src/apps/bodyctl.c
  qcc $CF -o $OUT/vstate  src/apps/vstate.c
  qcc $CF -o $OUT/hog     src/apps/hog.c
  qcc $CF -o $OUT/vsnd_tone spike/vsnd_tone.c -lm
"
ls -l "$HERE/$OUT"
