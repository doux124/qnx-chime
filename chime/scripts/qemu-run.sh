#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# Boot the QNX 8.0 AArch64 QEMU image built by scripts/make-image.sh directly
# on the host (macOS with HVF, Linux with KVM, or plain emulation).
#
#   scripts/qemu-run.sh [image_dir]           interactive (default: newest qnx-image-*)
#   HEADLESS=1 scripts/qemu-run.sh            background: console -> <image>/output/qemu.out
#   ssh -F qnx-ssh/config qnx
#
# Mirrors the command line that mkqnximage's own runimage script uses for
# aarch64le (virtio-mmio devices; the disk must be the FIRST virtio device
# because the image's devb-virtio is configured for the last mmio slot), but
# replaces Linux bridge networking with user-mode networking, which needs no
# root: the target's sshd is forwarded to 127.0.0.1:$SSH_PORT.
#
#   ACCEL=kvm|tcg|hvf   default: kvm if /dev/kvm is writable, else tcg.
#   HVF (macOS) starts, but QEMU's HVF only offers a GICv3 without the GIC
#   system-register interface and QNX's startup-qemu-virt asserts in
#   gic_v3_initialize(), so TCG is the default on macOS (tested with QEMU 11.1).
set -eu
IMG=${1:-$(ls -d qnx-image-* 2>/dev/null | sort | tail -1)}
[ -n "$IMG" ] || { echo "qemu-run: no qnx-image-* directory (run scripts/make-image.sh)" >&2; exit 1; }
OUT="$IMG/output"
SMP=${SMP:-4}
MEM=${MEM:-2G}
SSH_PORT=${SSH_PORT:-2222}
if [ -z "${ACCEL:-}" ]; then
  if [ -w /dev/kvm ]; then ACCEL=kvm; else ACCEL=tcg; fi
fi
case "$ACCEL" in
  hvf|kvm) MACHINE=virt; CPU=host ;;
  *)       MACHINE=virt-7.2; CPU=cortex-a76 ;;   # what mkqnximage uses for --aarch64-version=8.2
esac

[ -f "$OUT/ifs.bin" ] || { echo "qemu-run: $OUT/ifs.bin not found (run scripts/make-image.sh first)" >&2; exit 1; }
command -v qemu-system-aarch64 >/dev/null || { echo "qemu-run: qemu-system-aarch64 not found" >&2; exit 1; }

set -- -machine "$MACHINE" -accel "$ACCEL" -cpu "$CPU" -smp "$SMP" -m "$MEM" \
  -drive "file=$OUT/disk-qemu.vmdk,if=none,id=drv0" -device virtio-blk-device,drive=drv0 \
  -netdev "user,id=net0,hostfwd=tcp:127.0.0.1:${SSH_PORT}-:22" \
  -device virtio-net-device,netdev=net0,mac=52:54:00:b1:0c:01 \
  -object rng-random,filename=/dev/urandom,id=rng0 -device virtio-rng-device,rng=rng0 \
  -kernel "$OUT/ifs.bin" -nographic

# Chime: a virtio-snd sound card (added after the disk, which must stay first).
#   SOUND=coreaudio        play through the Mac's speakers
#   SOUND=wav:/path/x.wav  record everything the guest plays into a WAV file
#   MMIO_MODERN=1          virtio-mmio version 2 for every device
case "${SOUND:-none}" in
  none) ;;
  coreaudio) set -- "$@" -audiodev coreaudio,id=snd0 -device virtio-sound-device,audiodev=snd0 ;;
  wav:*) set -- "$@" -audiodev "wav,id=snd0,path=${SOUND#wav:}" -device virtio-sound-device,audiodev=snd0 ;;
  *) echo "qemu-run: SOUND must be none, coreaudio or wav:<file>" >&2; exit 1 ;;
esac
[ "${MMIO_MODERN:-0}" = 1 ] && set -- "$@" -global virtio-mmio.force-legacy=false

if [ "${HEADLESS:-0}" = 1 ]; then
  LOGF="$OUT/qemu-$(date +%Y%m%d-%H%M%S).out"   # a new console log per boot
  qemu-system-aarch64 "$@" -serial "file:$LOGF" -monitor none </dev/null >/dev/null 2>"$LOGF.err" &
  echo "qemu-run: started $IMG (accel=$ACCEL, pid $!); console in $LOGF; ssh -F qnx-ssh/config qnx" >&2
else
  echo "qemu-run: booting (accel=$ACCEL); quit with Ctrl-A x; ssh -p $SSH_PORT root@localhost" >&2
  exec qemu-system-aarch64 "$@" -serial mon:stdio
fi
