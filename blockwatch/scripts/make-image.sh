#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# Build a QNX 8.0 AArch64 QEMU image that contains blockwatch, bwctl and the
# robotarm demo, with mkqnximage from the SDP, inside the build container.
#
#   scripts/make-image.sh            -> qnx-image-<stamp>/output/{ifs.bin,disk-qemu.vmdk}
#   scripts/qemu-run.sh              -> boot the newest image (TCG on macOS, KVM on Linux)
#
# Nothing is rebuilt in place: each run makes a new build/qnx-aarch64le-<stamp>/
# and qnx-image-<stamp>/.  A dedicated ssh key pair for root login lives in
# qnx-ssh/ (it never touches ~/.ssh), with an ssh config: ssh -F qnx-ssh/config qnx.  The same SDP selection variables as scripts/qnx-docker.sh
# apply (QNX_SDP or QNX_SDP_VOLUME / QNX_HOME_VOLUME).
set -eu
REPO=$(cd "$(dirname "$0")/.." && pwd)
STAMP=${STAMP:-$(date +%Y%m%d-%H%M%S)}
ARCH=aarch64le
BUILD=build/qnx-$ARCH-$STAMP          # a new build directory every time
IMG=qnx-image-$STAMP                  # and a new image directory every time
SSHDIR=qnx-ssh                        # the root-login key pair persists across images
CPUS=${CPUS:-4}
RAM=${RAM:-2G}

if [ -e "$REPO/$IMG" ]; then echo "make-image: $IMG already exists" >&2; exit 1; fi
"$REPO/scripts/qnx-docker.sh" make TARGET=qnx ARCH=$ARCH STAMP="$STAMP"

mkdir -p "$REPO/$IMG/local/snippets" "$REPO/$SSHDIR"
if [ ! -f "$REPO/$SSHDIR/bw_ed25519" ]; then
  ssh-keygen -q -t ed25519 -N '' -C blockwatch-qemu -f "$REPO/$SSHDIR/bw_ed25519"
fi
if [ ! -f "$REPO/$SSHDIR/config" ]; then
  cat > "$REPO/$SSHDIR/config" <<EOF
Host qnx
  HostName 127.0.0.1
  Port 2222
  User root
  IdentityFile "$REPO/$SSHDIR/bw_ed25519"
  IdentitiesOnly yes
  StrictHostKeyChecking accept-new
  UserKnownHostsFile "$REPO/$SSHDIR/known_hosts"
  ConnectTimeout 20
EOF
fi
cp "$REPO/$SSHDIR/bw_ed25519.pub" "$REPO/$IMG/root_key.pub"

# Our files on the image's data partition (mounted at /data on the target).
cat > "$REPO/$IMG/local/snippets/data_files.custom" <<EOF
[uid=0 gid=0 dperms=755 type=dir] bw
[uid=0 gid=0 perms=755] bw/blockwatch=/work/$BUILD/blockwatch
[uid=0 gid=0 perms=755] bw/bwctl=/work/$BUILD/bwctl
[uid=0 gid=0 perms=755] bw/robotarm=/work/$BUILD/robotarm
[uid=0 gid=0 perms=755] bw/run_demo.sh=/work/demo/run_demo.sh
EOF

"$REPO/scripts/qnx-docker.sh" sh -c "cd /work/$IMG && mkqnximage --noprompt --type=qemu --arch=$ARCH \
  --aarch64-version=8.2 --cpu=$CPUS --ram=$RAM --graphics=no --hostname=blockwatch --ip=dhcp \
  --ssh-ident=/work/$IMG/root_key.pub --build"
echo "image ready in $IMG/output; boot it with: scripts/qemu-run.sh   (ssh -F $SSHDIR/config qnx)"
