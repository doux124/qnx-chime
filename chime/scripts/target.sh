#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# Development helper for the QEMU QNX target.
#
#   scripts/target.sh boot [wav:/path.wav|coreaudio]   boot ~/qnx-work/spike-image if not running
#   scripts/target.sh sync                              copy ~/qnx-work/sndbundle + build/ to /tmp/snd
#   scripts/target.sh iosnd [conf]                      (re)start io-snd with /tmp/snd/<conf>
#   scripts/target.sh run 'cmd'                         run a shell command on the target (LD paths set)
#   scripts/target.sh stop                              stop the QEMU guest
#
# The ssh config and key come from ../blockwatch/qnx-ssh (root on 127.0.0.1:2222).
set -eu
HERE=$(cd "$(dirname "$0")/.." && pwd)
SSHCFG="$HERE/qnx-ssh/config"
IMG=${CHIME_IMAGE:-$HOME/qnx-work/spike-image}
BUNDLE=${CHIME_BUNDLE:-$HOME/qnx-work/sndbundle}
ENVSET='export LD_LIBRARY_PATH=/tmp/snd/lib:/tmp/snd/dll:$LD_LIBRARY_PATH PATH=/tmp/snd/bin:$PATH;'

q() { ssh -F "$SSHCFG" -o ServerAliveInterval=5 -o BatchMode=yes qnx "$@" 2>&1 | grep -v -E "post-quantum|store now|upgraded" || true; }

case "${1:-}" in
boot)
  if pgrep -f "qemu-system-aarch64.*$(basename "$IMG")" >/dev/null; then echo "target: already running"; exit 0; fi
  if pgrep -f "qemu-system-aarch64.*qnx-work" >/dev/null; then echo "target: another guest is running (scripts/target.sh stop)" >&2; exit 1; fi
  SND=${2:-wav:$HOME/qnx-work/out/run-$(date +%H%M%S).wav}
  ACCEL=tcg HEADLESS=1 SMP=${SMP:-2} SOUND="$SND" "$HERE/scripts/qemu-run.sh" "$IMG"
  i=0; until ssh -F "$SSHCFG" -o ConnectTimeout=5 -o BatchMode=yes qnx true 2>/dev/null; do
    i=$((i+1)); [ $i -lt 60 ] || { echo "target: no ssh after 5 min" >&2; exit 1; }; sleep 5; done
  echo "target: up (sound: $SND)" ;;
sync)
  for f in "$HERE"/build/aarch64le/*; do case "$f" in *.so) cp "$f" "$BUNDLE/dll/";; *) [ -x "$f" ] && cp "$f" "$BUNDLE/bin/";; esac; done
  [ -d "$HERE/target" ] && cp "$HERE"/target/* "$BUNDLE/" 2>/dev/null || true
  # tar keeps going past files that are busy on the target (running binaries)
  COPYFILE_DISABLE=1 tar -C "$BUNDLE" --no-xattrs -cf - . | q "mkdir -p /tmp/snd && tar -C /tmp/snd -xf - 2>&1 | grep -v -i 'busy' || true"
  echo "target: synced" ;;
iosnd)
  CONF=${2:-io_snd_virtio.conf}
  q "$ENVSET slay -f io-snd >/dev/null 2>&1; sleep 1; io-snd -c /tmp/snd/$CONF </dev/null >/dev/null 2>&1; sleep 2; ls /dev/snd" ;;
run)
  shift; q "$ENVSET $*" ;;
stop)
  pkill -f "qemu-system-aarch64.*qnx-work" && echo "target: stopped" || echo "target: not running" ;;
*)
  sed -n '4,12p' "$0"; exit 2 ;;
esac
