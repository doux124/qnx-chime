# Chime: a safety-sound service for QNX 8.0, and the driver that lets QEMU play it

**Demo video (2:19):** https://youtu.be/mkGv_oLcqpY

Carmakers are moving infotainment and safety onto one computer, with one processor and one speaker. Chime asks a simple question about that design: when the music app misbehaves, does the seatbelt chime still sound, and does the turn signal still tick on the beat?

To answer it on QNX 8.0 in QEMU, two things had to be built:

1. **Build 1: Chime itself, starting with a sound driver.** QNX 8.0 has no driver for QEMU's virtio sound card on AArch64, so an emulated QNX system is silent. [`chime/src/driver/vsnd.c`](chime/src/driver/vsnd.c) is a new io-snd driver, `sndrv-ctrl-virtio_snd.so`, for the VirtIO sound device. On top of it, `chimed` is a real-time chime service with a resource manager at `/dev/chime`, started and supervised by QNX's System Launch and Monitor (slm). It shares the card with an ordinary low-priority music player through io-snd's software mixer.
2. **Build 2: an inversion detector.** The only attack that broke Chime was a priority-inversion bug, and nothing on the system showed why. The detector (in [`blockwatch/`](blockwatch/), program name `blockwatch`) samples every thread's blocking state through QNX 8.0's `libintrospection`. It builds a system-wide wait-for graph and names the whole inversion chain live: who waits on whom, at what priority, and who is preempting them.

Everything here was written during the hackathon window (from 25 Nov 2026) and runs on **QNX SDP 8.0, AArch64, in QEMU's `virt` machine**.

## What the video shows

| Time | What happens | Code behind it |
|---|---|---|
| 0:00 | Why it matters: unbelted deaths and a seat-belt-chime recall (NHTSA sources on screen) | |
| 0:32 | Chime: a safety-sound service at real-time priority next to a music player | [`chimed.c`](chime/src/apps/chimed.c), [`music.c`](chime/src/apps/music.c) |
| 0:42 | Build 1: QNX had no driver for QEMU's virtio sound card, so this project wrote one | [`vsnd.c`](chime/src/driver/vsnd.c) |
| 0:53 | Attack 1, **starve it**: two FIFO threads flood both cores. The music stutters, and the chimes stay on the beat | [`hog.c`](chime/src/apps/hog.c), `audio_thread()` in `chimed.c` |
| 1:02 | Attack 2, **crash it**: `kill -9` of io-snd, five times. slm restarts the sound system each time and the chimes come back with no reboot | [`make-image.sh`](chime/scripts/make-image.sh) (slm components), `pcm_open_retry()` in `chimed.c` |
| 1:16 | Attack 3, **a bug**: the vehicle-state server is rebuilt with `_NTO_CHF_FIXED_PRIORITY` and the turn signal drifts off the beat | [`vstate.c`](chime/src/apps/vstate.c), [`bodyctl.c`](chime/src/apps/bodyctl.c) |
| 1:25 | Why: QNX normally lends a server its client's priority. The flag turns that off, so the CPU storm cuts in between | |
| 1:40 | Build 2: the inversion detector catches it live and names the chain | `find_inversions()` in [`analyze.c`](blockwatch/src/core/analyze.c), [`collect_qnx.c`](blockwatch/src/platform/qnx/collect_qnx.c) |
| 1:54 | The fix: the server is rebuilt without the flag, and every tick is back on the beat with the storm still running | |

The terminal, dashboard and sound in the video are real recordings from QNX 8.0 in QEMU. The terminal is the session log of the commands in [`chime/demo/run_demo.sh`](chime/demo/run_demo.sh), and the sound is what the guest played through the new driver, captured by QEMU's WAV backend. The dashboard is [`chime/host/dashboard.py`](chime/host/dashboard.py), redrawn from its recorded states.

## Where QNX is used (for reviewers)

| QNX feature | Where |
|---|---|
| **io-snd driver API** (Audio DDK): `card_dll_init()`, `ado_pcm_create()`, `ado_attach_interrupt()`, `hw_capabilities()`, `hw_prepare()`, `hw_trigger()`, `dma_interrupt_n()` | [`chime/src/driver/vsnd.c`](chime/src/driver/vsnd.c) |
| **VirtIO sound protocol** (VirtIO 1.2 §5.14) over virtio-mmio: device discovery by scanning the mmio slots, virtqueue setup, PCM stream commands, zero-copy TX chains taken straight from io-snd's ring | `device_init()`, `vq_setup()`, `vsnd_ctl()`, `queue_next()`, `vsnd_isr()` in `vsnd.c`; protocol structs in [`virtio_snd.h`](chime/src/driver/virtio_snd.h) |
| **Resource manager**: `/dev/chime` accepts chime requests by `write()` and reports statistics by `read()` | `io_write()`, `io_read()`, `resmgr_attach()` in [`chimed.c`](chime/src/apps/chimed.c) |
| **Real-time scheduling**: SCHED_FIFO 60 audio thread, FIFO 50 turn signal, RR 10 music, FIFO 20 CPU storm | `set_prio()` in [`common.h`](chime/src/apps/common.h) and each program |
| **Native message passing and priority inheritance**: the turn signal `MsgSend()`s to the vehicle-state server, which normally inherits its priority. `_NTO_CHF_FIXED_PRIORITY` is the deliberate bug | [`bodyctl.c`](chime/src/apps/bodyctl.c), [`vstate.c`](chime/src/apps/vstate.c) (`name_attach()`, `MsgReceive()`, `MsgReply()`) |
| **Timer pulses**: the turn signal is driven by `timer_create()` with a `SIGEV_PULSE` | [`bodyctl.c`](chime/src/apps/bodyctl.c) |
| **System Launch and Monitor (slm)**: io-snd starts right after slogger2, chimed right after io-snd (with a boot chime), and both are restarted if they die. The recovery limit is raised for the crash demo | slm components and the `ifs_start` override in [`make-image.sh`](chime/scripts/make-image.sh) |
| **Boot image (IFS) customisation with `mkqnximage`**: the sound stack and chimed live in the IFS, so sound is up before any disk is mounted | `ifs_files.custom` in [`make-image.sh`](chime/scripts/make-image.sh) |
| **Physically contiguous named shared memory** (`shm_open()`, `shm_ctl(SHMCTL_PHYS)`, `mem_offset64()`): everything the virtual sound card writes to outlives a killed io-snd, so a `kill -9` cannot leave the device writing into freed memory | `arena_map()` in [`vsnd.c`](chime/src/driver/vsnd.c) |
| **Supervision inside the service**: if io-snd stops consuming audio, or a restart does not come back, chimed kills it and slm restarts it | `watchdog_thread()` in [`chimed.c`](chime/src/apps/chimed.c) |
| **`libintrospection`** (new in QNX 8.0): every process and thread, its blocking state, the server it waits on, and mutex owners | `bw_live_collect()` in [`collect_qnx.c`](blockwatch/src/platform/qnx/collect_qnx.c) |
| **Detector as a resource manager**: `/dev/blockwatch/{report,json,dot,alerts}`, with deferred replies for blocking alert reads and `MsgDeliverEvent()` subscriptions | [`daemon_qnx.c`](blockwatch/src/platform/qnx/daemon_qnx.c) |

## Results seen on QNX 8.0 in QEMU

These come from the runs recorded for the video ([`chime/demo/run_demo.sh`](chime/demo/run_demo.sh)). Counts come from chimed's own statistics (`cat /dev/chime`).

- **Starve:** during the CPU storm the music starves, as designed, and every chime and turn-signal tick stays on the beat with no underrun.
- **Crash:** five `kill -9`s of io-snd lead to five slm restarts and no reboot, and chimed reconnects by itself each time. When a restarted io-snd hangs during startup (see below), chimed's watchdog restarts it again.
- **Bug:** with `_NTO_CHF_FIXED_PRIORITY` and the storm running, the ticks drift off the beat. The detector reports `CRIT PRIORITY_INVERSION` and names the turn signal, the server and the storm thread.
- **Fix:** with a normal channel, under the same storm, the ticks are back on the beat.

## Build and run

**You need:** QNX SDP 8.0 (the free QNX Everywhere licence) with the "QNX SDP Host Tools (Linux 64-bit)" and the SDP's io-snd and ALSA sound packages, plus Docker and QEMU 8.2 or later (the first version with `virtio-sound-device`). The toolchain is `qcc` with `gcc_ntoaarch64le`, run inside an x86_64 Linux container that the scripts build on first use from [`blockwatch/docker`](blockwatch/docker). These steps were run on an Apple-silicon Mac, with that container under Rosetta (Colima).

```sh
# Where your SDP is: a host directory, or (as used here) a Docker volume
export QNX_SDP=~/qnx800                      # or QNX_SDP_VOLUME=<volume> QNX_HOME_VOLUME=<volume with ~/.qnx>

# 1. Build the driver and the demo programs with qcc (aarch64le)
chime/scripts/build.sh

# 2. Build a QNX 8.0 AArch64 QEMU image with the sound stack in the IFS
#    (also builds the detector and makes a local ssh key for the VM)
chime/scripts/make-image.sh                  # -> ~/qnx-work/chime-image-<stamp>

# 3. Boot it with a virtio sound card: through the speakers (macOS), or into a WAV file
SOUND=coreaudio ACCEL=tcg SMP=2 chime/scripts/qemu-run.sh ~/qnx-work/chime-image-<stamp>
#    SOUND=wav:/tmp/chime.wav HEADLESS=1 ...  records everything the guest plays

# 4. On the target (ssh -F chime/qnx-ssh/config qnx): run the demo scenes
/data/chime/run_demo.sh all                  # baseline, storm, inversion (+ fix), crash, collision
cat /dev/chime                               # chimed's statistics
```

Useful extras:
- `chime/host/dashboard.py --blockwatch` serves the live dashboard from the video at http://127.0.0.1:8765/ (host side, local only).
- `chime/tools/wavcheck.py` checks a recorded WAV for gaps and tone frequencies.
- `chime/spike/vsnd_tone.c` is the first user-space proof that QEMU's virtio sound device works from QNX. It plays a tone with no io-snd at all.
- The detector has its own README, tests (`make test`, which replays real QNX captures) and an MCP server for AI assistants: see [`blockwatch/README.md`](blockwatch/README.md).
- [`blockwatch/docs/codelab-macos.md`](blockwatch/docs/codelab-macos.md) is a codelab for developing for QNX 8.0 on an Apple-silicon Mac.

## Limitations and known issues

- **Emulator only.** The driver targets QEMU's `virtio-sound-device` on the AArch64 `virt` machine (virtio-mmio, legacy v1 by default, v2 with `MMIO_MODERN=1`), playback only. It has not run on real hardware.
- **TCG only on Apple silicon.** QNX 8.0's `startup-qemu-virt` asserts on the GICv3 under HVF, so the guest runs under QEMU's TCG emulation. Heavy load on the host can stall the emulated guest's audio. Keep the host quiet when you judge timing by ear.
- **Fixed on 2 Dec 2026: audio could freeze, and repeated `kill -9`s could crash the kernel.** While recording the video, the audio sometimes stopped until io-snd was restarted. Stress-testing the crash demo (40 kills in a row) found two causes:
  1. **A driver bug.** A killed io-snd cannot reset the virtual sound card, and the card still completed the buffers it held, writing into memory that QNX had just freed. Those late writes could land in whatever reused the pages, and once in our tests that was the kernel. The driver now keeps all device-writable memory in a named shared-memory object that outlives io-snd (`arena_map()` in `vsnd.c`), and the next io-snd resets the card before reusing it. No kernel crash has been seen since.
  2. **io-snd sometimes hangs while starting up**, if clients reconnect while it is still initialising (two of its threads end up waiting on each other). The same hang happens with the image the video was recorded on, so it is not caused by these fixes. It is inside io-snd, so chimed now covers it, and any other freeze, with a watchdog (`watchdog_thread()` in `chimed.c`). If no audio gets out for 250 ms while connected, or a reconnect has not finished in four times that, it kills io-snd, slm restarts it and chimed reconnects. `cat /dev/chime` counts these restarts, and `--watchdog-ms` sets the limit. Whole-system pauses (for example, the host starving QEMU) do not count as stalls, and we saw no false restarts when we froze QEMU and forced client underruns.
- **QEMU's stream can pause briefly during an io-snd restart.** The video keeps these pauses as silence rather than hiding them. The demo video was recorded before these fixes, on the earlier build.

## Credits and licence

- The driver's io-snd structure is modelled on QNX's Apache-2.0 Raspberry Pi 4 audio driver source (the `rpi4_snd.src` package). The virtio-snd protocol code follows the VirtIO 1.2 specification.
- The music in the demo is an original chord progression synthesised by [`music.c`](chime/src/apps/music.c).
- Video statistics: NHTSA DOT HS 813 573 (2022 occupant deaths by restraint use) and NHTSA recall 22V-045.
- Licensed under the Apache License 2.0 ([`LICENSE`](LICENSE)).
