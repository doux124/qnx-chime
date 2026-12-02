#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# Build a QNX 8.0 AArch64 QEMU image with sound:
#   - io-snd, sndrv-ctrl-virtio_snd.so, the mixer DLLs, libasound and chimed
#     live in the boot image (IFS), so they need no disk;
#   - QNX's System Launch and Monitor (slm) starts io-snd right after slogger2
#     and chimed (with the boot chime) right after io-snd, in parallel with
#     the disk, network and ssh, and restarts them if they die;
#   - the demo programs and Blockwatch go on the data partition (/data/chime).
#
#   scripts/make-image.sh        -> ~/qnx-work/chime-image-<stamp>/output/{ifs.bin,disk-qemu.vmdk}
#   scripts/qemu-run.sh ~/qnx-work/chime-image-<stamp>   (SOUND=coreaudio or wav:<file>)
#
# Images go to ~/qnx-work (outside iCloud); nothing is rebuilt in place.
set -eu
HERE=$(cd "$(dirname "$0")/.." && pwd)
BW=$HERE/../blockwatch
STAMP=${STAMP:-$(date +%Y%m%d-%H%M%S)}
NAME=chime-image-$STAMP
IMG=$HOME/qnx-work/$NAME                 # host path
CIMG=/qnx-work/$NAME                     # the same directory inside the build container
[ -e "$IMG" ] && { echo "make-image: $IMG exists" >&2; exit 1; }
# SDP: a host directory (QNX_SDP=~/qnx800) or a Docker volume (default: volumes qnx-sdp and qnx-home)
[ -n "${QNX_SDP:-}" ] || export QNX_SDP_VOLUME=${QNX_SDP_VOLUME:-qnx-sdp} QNX_HOME_VOLUME=${QNX_HOME_VOLUME:-qnx-home}

"$HERE/scripts/build.sh" >/dev/null
( cd "$BW" && scripts/qnx-docker.sh make TARGET=qnx ARCH=aarch64le STAMP="$STAMP" >/dev/null )

# ---- ssh login for the dev VM (root on 127.0.0.1:2222): a key made on first use, never committed
KEY=$BW/qnx-ssh/bw_ed25519
if [ ! -f "$KEY" ]; then mkdir -p "$BW/qnx-ssh"; ssh-keygen -q -t ed25519 -N '' -C chime-qemu -f "$KEY"; fi
if [ ! -f "$HERE/qnx-ssh/config" ]; then
  mkdir -p "$HERE/qnx-ssh"
  cat > "$HERE/qnx-ssh/config" <<EOF
# Local QEMU development VM only. Every rebuilt image has a new host key, so host keys are not pinned.
Host qnx
  HostName 127.0.0.1
  Port 2222
  User root
  IdentityFile "$KEY"
  IdentitiesOnly yes
  StrictHostKeyChecking no
  UserKnownHostsFile /dev/null
  LogLevel ERROR
  ConnectTimeout 20
EOF
fi

mkdir -p "$IMG/local/snippets" "$IMG/stage"
cp "$HERE"/build/aarch64le/* "$IMG/stage/"
cp "$HERE/target/io_snd_virtio_mix.conf" "$IMG/stage/io_snd.conf"
cp "$BW/build/qnx-aarch64le-$STAMP/blockwatch" "$BW/build/qnx-aarch64le-$STAMP/bwctl" "$IMG/stage/"
cp "$HERE/demo/run_demo.sh" "$IMG/stage/" 2>/dev/null || true
cp "$BW/qnx-ssh/bw_ed25519.pub" "$IMG/stage/root_key.pub"

# ---- boot image (IFS) contents: available before any disk is mounted
cat > "$IMG/local/snippets/ifs_files.custom" <<EOF
# Chime: the sound stack and the safety chime service, in the boot image
[perms=0755] io-snd=sbin/io-snd
libasound.so.5=lib/libasound.so.5
libsamplerate.so.0=lib/libsamplerate.so.0.1.9
libsamplerate.so=lib/libsamplerate.so.0.1.9
libpci.so=lib/libpci.so.3.0
snd-swmix.so=lib/dll/snd-swmix.so
snd-splitter.so=lib/dll/snd-splitter.so
snd-restore.so=lib/dll/snd-restore.so
sndrv-ctrl-virtio_snd.so=$CIMG/stage/sndrv-ctrl-virtio_snd.so
io_snd.conf=$CIMG/stage/io_snd.conf
[perms=0755] chimed=$CIMG/stage/chimed
[perms=0755] slmctl=bin/slmctl
[perms=0755] aplay=usr/bin/aplay
EOF

# ---- data partition: the demo cast and Blockwatch
{
  echo "[uid=0 gid=0 dperms=755 type=dir] chime"
  for f in music bodyctl vstate hog vsnd_tone blockwatch bwctl run_demo.sh; do
    [ -f "$IMG/stage/$f" ] && echo "[uid=0 gid=0 perms=755] chime/$f=$CIMG/stage/$f"
  done
} > "$IMG/local/snippets/data_files.custom"

# ---- slm launch line: same as mkqnximage's builtin, but allowing 30 recoveries a
#      minute (default 2/min) so the crash demo can kill io-snd repeatedly
cat > "$IMG/local/snippets/ifs_start.~30.builtin" <<'EOF2'
    #~30.builtin (Chime override: slm -R 30/min)
#if defined(OPT_SLM_yes)
    START_P(slm_t) slm -Vvv -R 30/min __IFS_PATH__/slm.cfg &
#else
    __IFS_PATH__/startup.sh
#endif
EOF2

# ---- QNX System Launch and Monitor components
cat > "$IMG/local/snippets/slm.custom" <<'EOF'
  <!-- Chime: sound comes up right after logging, in parallel with disk/network -->
  <SLM:component name="io-snd">
    <SLM:depend>slog2</SLM:depend>
    <SLM:command>io-snd</SLM:command>
    <SLM:args>-c /proc/boot/io_snd.conf</SLM:args>
    <!-- io-snd must not inherit slm's priority 30 (above its 25 mixer floor) -->
    <SLM:priority>10r</SLM:priority>
    <SLM:waitfor wait="pathname" polltime="10:10000">/dev/snd/pcmC0D0p</SLM:waitfor>
    <SLM:repair>restart</SLM:repair>
  </SLM:component>

  <SLM:component name="chimed">
    <SLM:depend state="stateless">io-snd</SLM:depend>
    <SLM:command>chimed</SLM:command>
    <SLM:args>--boot-chime</SLM:args>
    <SLM:priority>10r</SLM:priority>
    <SLM:stdout iomode="a">/dev/console</SLM:stdout>
    <SLM:waitfor wait="pathname" polltime="10:10000">/dev/chime</SLM:waitfor>
    <SLM:repair>restart</SLM:repair>
  </SLM:component>

  <SLM:component name="vstate">
    <SLM:depend state="stateless">root-fs</SLM:depend>
    <SLM:command>/data/chime/vstate</SLM:command>
    <SLM:repair>restart</SLM:repair>
  </SLM:component>
EOF

"$HERE/scripts/qnx-docker.sh" sh -c "cd $CIMG && mkqnximage --noprompt --type=qemu --arch=aarch64le \
  --aarch64-version=8.2 --cpu=2 --ram=2G --graphics=no --hostname=chime --ip=dhcp --slm=yes \
  --ssh-ident=$CIMG/stage/root_key.pub --build" | tail -5
ls -l "$IMG/output/ifs.bin" "$IMG/output/disk-qemu.vmdk"
echo "image ready: SOUND=wav:/tmp/x.wav ACCEL=tcg HEADLESS=1 SMP=2 scripts/qemu-run.sh $IMG"
