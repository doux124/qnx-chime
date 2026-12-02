id: qnx8-on-apple-silicon-mac
title: Develop for QNX 8.0 on an Apple-silicon Mac, with no macOS host tools
summary: Install QNX SDP 8.0 with the Linux QNX Software Center inside a Rosetta container, cross-compile with qcc, build an AArch64 QEMU target with mkqnximage, and boot it on macOS.
categories: Getting Started
tags: intermediate
platforms: QEMU, macOS
published: 2026-12-10
featured: false
status: draft
authors: Blockwatch contributors
feedback_link: https://github.com/qnx/codelabs/issues

<!-- Verified end to end on 2026-11-26: Apple M3, macOS 27, Colima 0.10.3 (vz + Rosetta,
     2 CPU / 4 GB), QEMU 11.1.3, QNX Software Center 2.0.4 (Linux), SDP 8.0 with
     microkernel 2.8. Remaining [verify] markers: re-run on a clean machine before publishing. -->

# Develop for QNX 8.0 on an Apple-silicon Mac

## Overview
Duration: 2:00

QNX SDP 8.0 supports Windows and x86_64 Linux as development hosts. It does not support macOS, and it does not support ARM hosts at all. This codelab gets a complete QNX 8.0 workflow running on an Apple-silicon Mac anyway, using:

- a small **Linux VM with Rosetta** (Colima) that runs the *Linux* QNX Software Center and the Linux host tools (`qcc`, `mkifs`, `mkqnximage`);
- **Homebrew QEMU**, which boots an **AArch64** QNX image built with `mkqnximage`.

### What you'll build
A QNX 8.0 target running on your Mac that you can reach over ssh. On it you'll run a "hello" program and then Blockwatch, a deadlock detector for QNX message passing.

### What you'll need
- An Apple-silicon Mac with about 15 GB free.
- A free QNX Everywhere licence, from [qnx.software/en/developers/get-started/qnx-everywhere](https://qnx.software/en/developers/get-started/qnx-everywhere).
- [Homebrew](https://brew.sh).

---

## Install the tools
Duration: 5:00

```bash
brew install colima docker qemu
colima start --vm-type=vz --vz-rosetta --cpu 2 --memory 4 --disk 60 --mount-type virtiofs
docker run --rm --platform linux/amd64 ubuntu:22.04 uname -m     # prints x86_64 (Rosetta)
```

Negative
: Colima only shares your home directory with the VM. Keep the repository and any bind-mounted folders under `~`.

---

## Install QNX SDP 8.0 with the Linux Software Center
Duration: 20:00

1. From myQNX, download the **Linux** installer `qnx-setup-2.0.4-…-linux.run`.
2. Clone this repository. It contains the container image used below (`dev/qsc/Dockerfile`: Ubuntu 22.04 amd64 with the GTK libraries the Eclipse-based CLI loads).
3. Run the interactive session script. It does the following:
   - shows you the QNX licence and waits for **you** to accept it;
   - asks for your myQNX email and password (kept in memory only);
   - installs QSC into a Docker volume.

   [verify: publish the session script alongside this codelab]

The Software Center's command-line client is `qnxsoftwarecenter_clt`. These are the commands that worked:

```bash
CLT=/opt/qnx/qsc/qnxsoftwarecenter/qnxsoftwarecenter_clt
AUTH="-myqnx.user <you> -myqnx.password <password>"     # typed interactively, never saved

$CLT $AUTH -mirrorBaseline qnx800                  # also a good login check
$CLT $AUTH -syncLicenseKeys -listLicenseKeys       # a new licence shows as "Disabled"
$CLT $AUTH -activateAll -listLicenseKeys           # ...until you activate it
$CLT $AUTH -destination /qnx-sdp/qnx800 -installBaseline com.qnx.qnx800
$CLT $AUTH -destination /qnx-sdp/qnx800 -installPackage \
  com.qnx.qnx800.target.microkernel.libintrospection.static,com.qnx.qnx800.target.qemuvirt,\
com.qnx.qnx800.target.driver.virtio,com.qnx.qnx800.target.driver.virtio.devb,\
com.qnx.qnx800.target.driver.virtio.devc,com.qnx.qnx800.target.driver.virtio.startup
```

Positive
: Install into a **Docker volume** (`-v qnx-sdp:/qnx-sdp`), not a folder on your Mac. A volume is a case-sensitive ext4 file system, so files whose names differ only in case can't collide the way they would on APFS. On a Linux host the baseline already includes the Linux host tools, so no separate "host tools" package is needed.

Negative
: A licence you have just requested can take up to an hour to appear on myQNX. If `-installBaseline` says "License key is not activated", run `-activateAll` (or `-addLicenseKey <key>`) and list the keys again until the status reads Enabled.

---

## Hello, QNX
Duration: 5:00

```c
// hello.c
#include <stdio.h>
#include <sys/neutrino.h>
int main(void) {
    printf("Hello from QNX, running on CPU %u\n", (unsigned)SchedGetCpuNum());
    return 0;
}
```
```bash
docker run --rm --platform linux/amd64 -v qnx-sdp:/qnx-sdp -v qnx-home:/root/.qnx -v "$PWD:/work" -w /work \
  ubuntu:22.04 bash -c '. /qnx-sdp/qnx800/qnxsdp-env.sh && qcc -Vgcc_ntoaarch64le -o hello hello.c'
file hello     # ELF 64-bit LSB pie executable, ARM aarch64, interpreter /usr/lib/ldqnx-64.so.2
```
The repository wraps this in `scripts/qnx-docker.sh` (set `QNX_SDP_VOLUME=qnx-sdp QNX_HOME_VOLUME=qnx-home`).

---

## Build an AArch64 QEMU target image
Duration: 5:00

```bash
scripts/make-image.sh
```
This runs, inside the container:
```bash
mkqnximage --noprompt --type=qemu --arch=aarch64le --aarch64-version=8.2 --cpu=4 --ram=2G \
  --graphics=no --hostname=blockwatch --ip=dhcp --ssh-ident=qnx-image/ssh/bw_ed25519.pub --build
```
It also adds files to the data partition through `local/snippets/data_files.custom`, for example:
```
[uid=0 gid=0 perms=755] bw/blockwatch=/work/build/qnx-aarch64le/blockwatch
```

Negative
: If the build prints `Host file 'sbin/devb-virtio' missing`, install the `com.qnx.qnx800.target.driver.virtio*` packages. Without them the image boots but cannot mount its disk.

---

## Boot QNX on macOS
Duration: 3:00

```bash
ACCEL=tcg scripts/qemu-run.sh qnx-image
```
In essence this is the command line `mkqnximage` itself uses for aarch64. Two things differ:
- **user-mode networking** replaces the Linux bridge, so no root is needed;
- the target's sshd is forwarded to `localhost:2222`.

```bash
qemu-system-aarch64 -machine virt-7.2 -accel tcg -cpu cortex-a76 -smp 4 -m 2G \
  -drive file=qnx-image/output/disk-qemu.vmdk,if=none,id=drv0 -device virtio-blk-device,drive=drv0 \
  -netdev user,id=net0,hostfwd=tcp:127.0.0.1:2222-:22 -device virtio-net-device,netdev=net0 \
  -kernel qnx-image/output/ifs.bin -nographic -serial mon:stdio
```

Negative
: **Order matters:** the disk must be the *first* virtio device. The image's `devb-virtio` is configured for the last virtio-mmio slot (`smem=0xa003e00,irq=79`), and QEMU assigns that slot to the first device on the command line.

Negative
: **Why not `-accel hvf`?** It starts, but QEMU's HVF only offers a GICv3 without the GIC system-register interface, and `startup-qemu-virt` stops with `gic_v3.c ... ASSERT ... use_memory_mapped_callouts` (QEMU 11.1, macOS 27). HVF does not support GICv2 at all. TCG emulation boots in about a minute and is responsive.

You should see:
```
Startup complete
QNX blockwatch 8.0.0 2026/10/30-09:09:47EDT QEMU_virt aarch64le
```
Then, from another terminal:
```bash
cat > qnx-image/ssh/config <<EOF
Host qnx
  HostName 127.0.0.1
  Port 2222
  User root
  IdentityFile "$PWD/qnx-image/ssh/bw_ed25519"
  IdentitiesOnly yes
  StrictHostKeyChecking accept-new
  UserKnownHostsFile "$PWD/qnx-image/ssh/known_hosts"
EOF
ssh -F qnx-image/ssh/config qnx uname -a
scp -F qnx-image/ssh/config hello qnx:/tmp/ && ssh -F qnx-image/ssh/config qnx /tmp/hello
# Hello from QNX, running on CPU 0
```
A dedicated config keeps the target's host key out of your `~/.ssh/known_hosts`. It also stops ssh offering your other keys first.

---

## Something real: catch a deadlock in QNX message passing
Duration: 10:00

On the target:
```bash
cd /data/bw
./blockwatch -d -p 100 &          # resource manager: /dev/blockwatch/{report,json,dot,send.dot,alerts}
cat /dev/blockwatch/alerts &      # a blocking read that the server answers when something happens
./run_demo.sh cycle               # robot-arm pipeline with an upward MsgSend() bug
```
Within about a second the alert stream prints:
```
WARN SEND_HIERARCHY_VIOLATION: send-hierarchy violation: arm_act and arm_ctl send to each other
CRIT DEADLOCK: deadlock: send-hierarchy violation between arm_act and arm_ctl
```
Then `cat /dev/blockwatch/report` shows the proven chain: `arm_ctl` is REPLY-blocked on `arm_act`, and `arm_act` is SEND-blocked on `arm_ctl`. It also gives the fix: notify upward with `MsgDeliverEvent()` instead.

---

## Clean up
Duration: 1:00

- Quit QEMU with **Ctrl-A, then X** (or kill the PID in `qnx-image/output/qemu.pid`).
- `colima stop` stops the Linux VM. Your SDP stays in the `qnx-sdp` Docker volume.

### What you learned
- The Linux QNX Software Center and host tools run on Apple silicon under Rosetta.
- `mkqnximage` builds AArch64 QEMU targets that boot on macOS QEMU.
- User-mode networking gives you ssh to the target without root.
