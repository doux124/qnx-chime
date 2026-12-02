# Blockwatch

**A live deadlock, priority-inversion and send-hierarchy radar for QNX 8.0 message passing.**

QNX systems are built from processes that talk with synchronous `MsgSend()` / `MsgReceive()` / `MsgReply()`. That design gives QNX its reliability, but it has well-known failure modes:

- **Send-hierarchy violations.** Two processes send to each other. The day both sends are in flight at once, neither can reply, and the system hangs.
- **Lost priority inheritance.** A channel is created with `_NTO_CHF_FIXED_PRIORITY`, or a mutex uses `PTHREAD_PRIO_NONE`. A 1 kHz control loop then ends up waiting on a preempted low-priority thread.
- **Lock-order inversions,** and **mutexes held across `MsgSend()`.**

Today you find these by staring at `pidin` (one thread at a time, and only the server *pid* is shown), or by recording a kernel trace and analysing it afterwards.

Blockwatch watches the whole system live instead. **On QNX, the kernel knows exactly who every blocked thread is waiting for.** For SEND and REPLY the server pid and channel are recorded, for MUTEX the sync object, for JOIN the thread. QNX 8.0's new `libintrospection` API exposes this. Blockwatch samples it, builds a system-wide **wait-for graph**, and proves deadlocks, explains inversions and flags latent send-hierarchy violations, with the fix for each.

```
# captured on QNX 8.0 (QEMU aarch64) with the robotarm demo in "cycle" mode; replay it anywhere:
$ blockwatch --replay tests/scenarios/21_real_cycle.bws
...
[CRIT] DEADLOCK  confirmed, seen in 5 sample(s) over 1.2 s
  deadlock: send-hierarchy violation between arm_act and arm_ctl
       arm_act(1163286)/1[act] prio 40: SEND-blocked on arm_ctl(1163288) chid 1 (waiting for the server to MsgReceive)
    -> arm_ctl(1163288)/1[ctl-loop] prio 40: REPLY-blocked on arm_act(1163286) chid 1 (waiting for MsgReply)
    -> back to arm_act(1163286)/1[act]
  1 other thread(s) are blocked behind this cycle.
  Fix: Messages must flow one way down a send hierarchy. Replace the upward MsgSend() with a non-blocking notification: MsgDeliverEvent() of a pulse the client registered (SIGEV_PULSE), or MsgSendPulse().
```

> Category: **Developer Tooling & Host Tools**. It runs on the QNX 8.0 target, and its analysis, viewer and AI interface also run on the host.

---

## What it finds

| Finding | How | Severity |
|---|---|---|
| **DEADLOCK** | Graph reduction over an AND/OR wait-for graph. A SEND/REPLY waiter can be released by *any* thread of the server process, a MUTEX/JOIN waiter only by its owner. Threads that can never be released are *proven* deadlocked. Cycles are classified as send-hierarchy violation, lock-order inversion, mutex held across `MsgSend()`, self-send or join cycle. | CRIT |
| **PROBABLE_DEADLOCK** | The same reduction following only the *likely handler* threads (`last_chid` matches the channel). Catches cycles that an idle helper thread would otherwise hide. | WARN |
| **PRIORITY_INVERSION** | A blocked thread's wait chain ends at a thread running *below* its effective priority, meaning the kernel did not propagate priority. It reports which threads are using the CPU in between, and the likely cause (`_NTO_CHF_FIXED_PRIORITY`, `PTHREAD_PRIO_NONE`, a busy single-threaded server). | CRIT if the low thread is preempted |
| **SEND_HIERARCHY_VIOLATION** | A cycle (Tarjan SCC) in the *cumulative* process-level send graph: a **latent deadlock flagged before it ever fires**. Blockwatch also computes the hierarchy levels. | WARN, or CRIT while deadlocked |
| **STUCK** | A client blocked on a server thread that is working on its channel but has not replied for longer than a threshold. Deferred replies (blocking reads, `select()`) are recognised and ignored. | WARN |

A live snapshot is not atomic, so findings must **persist across N samples** (default 3) before they are confirmed. A "deadlock" whose threads consumed CPU between samples is discarded as aliasing. See `tests/scenarios/15_aliasing.bws`.

## Where QNX is used (for reviewers)

| QNX technology | Where |
|---|---|
| **QNX 8.0 introspection API**: `introspection_allocate_and_get_all_pids()`, `introspection_get_thread_status()` → `debug_thread_t.blocked.{connect,channel,sync,join}`, `introspection_read_process_memory()` (mutex owner from `sync_t.__owner`) | `src/platform/qnx/collect_qnx.c`, `bw_live_collect()` |
| **Resource manager** (`resmgr_attach`, iofunc layer, extended OCB): `/dev/blockwatch/{report,json,dot,send.dot,alerts}` | `src/platform/qnx/daemon_qnx.c`, `bw_daemon_run()`, `bw_io_read()` |
| **Pulses + timers:** `timer_create()` with `SIGEV_PULSE_INIT` drives sampling at a chosen priority, so the monitor never outranks the real-time work | `daemon_qnx.c`, `pulse_attach()` / `on_pulse()` |
| **Deferred reply:** `read()` on `/dev/blockwatch/alerts` blocks until the next finding, and unblock pulses are handled | `daemon_qnx.c`, `bw_io_read()`, `bw_io_unblock()` |
| **Event delivery:** clients `MsgRegisterEvent()` a pulse and subscribe via `devctl()`, and the daemon `MsgDeliverEvent()`s it. This is the upward notification the send hierarchy prescribes | `daemon_qnx.c`, `bw_io_devctl()`; `src/cli/bwctl.c`, `cmd_watch()` |
| **Thread names** via `DCMD_PROC_THREADCTL` / `_NTO_TCTL_NAME` on `/proc/<pid>/ctl` | `collect_qnx.c`, `thread_name()` |
| **Demo workload:** `name_attach()`/`name_open()`, `MsgSend`/`MsgReceive`/`MsgReply`, a channel with `_NTO_CHF_FIXED_PRIORITY` via `dispatch_create_channel()`, `MsgDeliverEvent()` fault pulses, `ThreadCtl(_NTO_TCTL_RUNMASK)` CPU pinning, `SCHED_FIFO` hog | `demo/robotarm/robotarm.c` |
| **Built with the QNX SDP 8.0 toolchain:** `qcc -Vgcc_ntoaarch64le`, linked with `-lintrospection` | `Makefile` (`TARGET=qnx`), `scripts/qnx-docker.sh` |

## Architecture

```
 QNX 8.0 target (QEMU AArch64 or x86_64)                      host (macOS / Linux / Windows)
 ┌──────────────────────────────────────────────┐
 │ blockwatch -d                                 │   ssh cat /dev/blockwatch/json
 │  timer pulse ─► bw_live_collect()             │◄────────────────────────── host/blockwatch_mcp.py
 │                 (libintrospection)            │                            ├─ MCP stdio server for AI assistants
 │              ─► bw_engine_update()            │                            └─ --http: local viewer (host/viewer.html)
 │                 portable core (src/core/)     │
 │              ─► /dev/blockwatch/* (resmgr)    │   blockwatch --record cap.bws (on target)
 │              ─► MsgDeliverEvent → bwctl watch │   blockwatch --replay cap.bws (on any host, or in CI)
 └──────────────────────────────────────────────┘
```

- **`src/core/`** is portable C11: the snapshot model, the `.bws` capture format, graph building and reduction, Tarjan SCC, findings and persistence, and the text/JSON/DOT emitters. It builds and is unit-tested on any host.
- **`src/platform/qnx/`** is the only QNX-specific code, kept thin on purpose: the collector and the resource manager.
- **`blockwatch --record`** writes captures on the target, and **`--replay`** analyses them anywhere. The exit status (0 clean, 2 warnings, 3 critical) makes it a **CI gate** for system tests run in QEMU.

## Build and run

**QNX version:** QNX SDP 8.0 (QNX Everywhere licence). **Target:** QEMU `virt` AArch64 (`aarch64le`), built with `mkqnximage`; x86_64 also builds. **Toolchain:** SDP 8.0 `qcc` (GCC for `nto`), with `libintrospection`.

### On the host (any OS): analysis core, tests, replay
```sh
make            # build/host/blockwatch + build/host/test_core
make test       # 15 scenario captures, CLI exit codes, JSON/DOT, MCP end-to-end
./build/host/blockwatch --replay tests/scenarios/02_send_cycle_deadlock.bws -v
```

### For QNX 8.0 (Linux or Windows host)
```sh
source ~/qnx800/qnxsdp-env.sh
make TARGET=qnx                 # build/qnx-aarch64le/{blockwatch,bwctl,robotarm}
make TARGET=qnx ARCH=x86_64     # for the x86_64 QEMU quick-start image
```

### For QNX 8.0 from macOS (including Apple silicon), verified end to end
QNX SDP 8.0 has no macOS or ARM host tools. Everything below runs on an Apple-silicon Mac, using only a small Linux VM (Colima with Rosetta) and Homebrew QEMU. The step-by-step guide is [`docs/codelab-macos.md`](docs/codelab-macos.md).
1. **Install the SDP.** Run the *Linux* QNX Software Center 2.0.4 CLI in a `linux/amd64` container and install `com.qnx.qnx800` into a Docker volume. Add `…libintrospection.static`, `…target.qemuvirt` and the `…driver.virtio*` packages. A volume is case-sensitive, and the Linux host tools come with the SDP.
2. **Cross-compile:** `QNX_SDP_VOLUME=qnx-sdp QNX_HOME_VOLUME=qnx-home scripts/qnx-docker.sh make TARGET=qnx`, using real `qcc` (GCC 12.2) under Rosetta.
3. **Build the image:** `scripts/make-image.sh` runs `mkqnximage --type=qemu --arch=aarch64le` with our binaries on `/data/bw`, plus a dedicated ssh key.
4. **Boot:** `ACCEL=tcg scripts/qemu-run.sh` boots on macOS with user-mode networking (ssh on `localhost:2222`, no root needed).
   - **Why not HVF:** HVF does start QEMU, but QEMU's HVF only offers a GICv3 without the GIC system-register interface, and QNX's `startup-qemu-virt` then asserts in `gic_v3_initialize()`. TCG works, and is fast enough: one Blockwatch sample of 27 processes and 111 threads takes about 37 ms.

### Run the demo on the target
```sh
cd /data/bw
./blockwatch -d -p 100 &                # resource manager at /dev/blockwatch
./run_demo.sh cycle               # robot-arm pipeline with an upward MsgSend bug
# in another ssh session:
cat /dev/blockwatch/report        # or: ./bwctl watch    or: cat /dev/blockwatch/alerts
```
The other modes are `clean`, `latent` (a two-way send that has not deadlocked yet), `inversion` (`_NTO_CHF_FIXED_PRIORITY` plus a CPU hog) and `abba` (mutex order). Live view on the host:
```sh
python3 host/blockwatch_mcp.py --ssh "ssh -p 2222 root@localhost" --http 8765   # open http://127.0.0.1:8765
```

### Ask an AI assistant (MCP)
`host/blockwatch_mcp.py` is a dependency-free MCP server with five read-only tools: `blockwatch_findings`, `blockwatch_explain_thread`, `blockwatch_wait_graph`, `blockwatch_send_hierarchy` and `qnx_pidin`. Register it with any MCP-capable assistant as a stdio server:
```json
{ "command": "python3", "args": ["host/blockwatch_mcp.py", "--ssh", "ssh -p 2222 root@localhost"] }
```
Then ask "why did the control loop stop?" The assistant gets the proven wait chain and the fix, not a guess.

## Tests
`make test` runs:
- `tests/test_core.c`: 19 data-driven scenarios (`tests/scenarios/*.bws`, each with `#expect` lines), 333 checks in all.
  - They cover every finding type and the false-positive guards: thread pools, deferred replies, transient sends, torn samples and aliasing.
  - They include a parser/writer round trip.
  - **Four of the scenarios (`20_real_*` to `23_real_*`) are real captures from QNX 8.0 on QEMU:** a healthy 25-process system (no findings), and the `cycle`, `inversion` and `abba` demos.
- `tests/run_scenarios.sh`: CLI exit codes and JSON/DOT validity.
- `tests/test_mcp.py`: the MCP server end to end over stdio. It has also been run live over ssh against the target.

Verified on the target (QNX 8.0, microkernel 2.8, QEMU `virt` aarch64):
- `/dev/blockwatch/*` reads;
- a blocking read on `alerts`, which is a deferred reply;
- `bwctl watch` receiving `MsgDeliverEvent` pulses;
- `bwctl stats` and `period` over `devctl`;
- thread names via `DCMD_PROC_THREADCTL`;
- mutex owners from `sync_t.__owner`.

## Limitations
- Sampling misses waits shorter than the period. Deadlocks persist, so they are always caught, but the send-hierarchy graph only contains edges that were observed. A tracelogger-based collector would make it exact (future work).
- Mutex owners are decoded from `sync_t.__owner`. On QNX 8.0 it holds `((pid & 0x7fff) << 16) | tid`; Blockwatch resolves the process from the snapshot. When the owner cannot be resolved, the wait is treated as external, which errs towards missing a deadlock rather than inventing one.
- `debug_thread_t.last_chid` is deprecated in QNX 8.0 and not populated. As a result, the server thread that handles a request can only be named when the server is single-threaded. For thread pools, deadlock proofs stay sound because they work at the process level, but stuck-client reports become less specific.
- Priority inversions are often intermittent, for example a 10 Hz call that waits on a preempted thread. They are confirmed after 2 sightings (consecutive or not) and stay reported for 10 s.
- Waits across Qnet nodes are treated as external.

## Licence
Apache License 2.0. See `LICENSE`.
