# Deadline Guardian

A patient monitor for QNX 8.0 whose alarm deadline is a contract: the
system counts and displays every late alarm it processes; it does not
prevent them.

When 85-99% of monitor alarms need no action, staff learn to ignore them;
Deadline Guardian forwards only alarms that persist, and measures each
forwarded alarm's response time against a 50 ms deadline, even when its
own sensor and watchdog are killed.

![Deadline Guardian dashboard on QNX 8.0 in QEMU](docs/dashboard.png)

## What it does

One screen. The hero is the clock: deadline window vs actual response
time, a deadline-miss counter, and process health. Vital signs are
context in the corner, not the product.

- A sensor process streams simulated heart rate / SpO2 at 10 Hz,
  including brief nuisance artifacts (loose-probe dips).
- A persistence + cross-signal consistency filter suppresses nuisance
  episodes and counts them on screen. Only sustained, consistent
  episodes update the local dashboard alarm state.
- Every forwarded alarm is timed against a 50 ms response deadline.
  The verdict line reads `DEADLINE MISS: 0` and turns red if a miss
  ever occurs.
- A watchdog checks the sensor heartbeat. A supervisor attempts to restart the
  sensor and the watchdog if either is killed (the restart counter
  counts attempts). The alarm path never
  depends on the watchdog; without sensor samples there is nothing new
  to decide on.
- Control mode runs the same load with the alarm demoted below the
  CPU-load processes; in the recorded control run that is where the
  misses appeared.
  It is the same application compared with itself.

## Platform

- QNX version: QNX 8.0.0 (QNX SDP 8.0, QNX Everywhere non-commercial)
- Target: x86_64 in QEMU (`qemu-system-x86_64 -cpu max -smp 2`)
- Toolchain: `qcc` 12.2.0, `-Vgcc_ntox86_64`

## Build and run

```sh
source <qnx-sdp-8.0>/qnxsdp-env.sh
make
# embed ./deadline_guardian into a QNX image (e.g. mkqnximage
# local/snippets/ifs_files.custom), boot QEMU, then on the target:
deadline_guardian supervisor              # realtime mode
deadline_guardian supervisor --control    # control mode (misses)
```

Kill the sensor and watchdog PIDs shown on the dashboard from another
shell; the supervisor attempts to restart both. In the recorded run
both recovered and the miss
counter stayed at 0.

## Evidence of QNX use

- Built with the QNX SDP 8.0 toolchain (`qcc -Vgcc_ntox86_64`, see
  `Makefile`); the binary is a QNX x86_64 ELF using the QNX dynamic
  loader.
- Fixed-priority preemptive scheduling via `sched_setscheduler`
  (`SCHED_FIFO`) in `deadline_guardian.c`: alarm priority 60 in
  realtime mode, demoted to 10 in control mode, CPU load at 15.
- A QNX resource manager at `/dev/vitals` (`resmgr_attach`,
  `dispatch_create`): the sensor `write()`s each sample, the alarm
  `read()`s the latest sample — QNX message passing, not polling a
  file. Dashboard counters live in POSIX shared memory
  (`shm_open`/`mmap`); processes are spawned and supervised with
  `posix_spawn`/`waitpid`.
- Runs on QNX 8.0.0 x86_64 booted in QEMU; the dashboard, forwarded /
  suppressed counters, per-alarm response times, and the
  `DEADLINE MISS` verdict line are shown live on the serial console.

## Licence

MIT — see `LICENSE`.

## Two clocks, never mixed

- **Decision delay** (~2 s): the persistence window. The filter forwards
  an alarm only after 20 low SpO2 samples are observed (about two
  seconds at 10 Hz) AND heart
  rate is at or above the HR threshold (hr >= 95) — one explainable
  rule, no model. Brief dips are
  nuisance and are suppressed and counted.
- **Delivery deadline** (50 ms): a demo measurement target, not a
  code-enforced guarantee. Once the decision is made, delivery is
  measured against 50 ms and misses are counted. The window follows a standalone rule,
  stated before measuring: half the 100 ms sample period, which is the
  interval in which a newer sample can arrive.
  The filter runs inside the alarm path itself, and delivery is timed
  inside that path on one monotonic clock. Measurement starts at the
  deciding sample's timestamp (when the sample was taken), not at entry
  to the decision branch, and ends at the actuation timestamp. The dashboard shows window vs
  actual and the remaining headroom.

## Dependency shape

sensor -> /dev/vitals resource manager -> alarm (filter + deadline). The alarm path
never depends on the watchdog. The watchdog only watches the sensor
heartbeat; the supervisor attempts to restart sensor and watchdog if
either dies, and its counter counts attempts, not only recoveries.

The watchdog is independent of the alarm: killing it does not stop
alarm delivery. The sensor is not independent in that way — without
fresh samples there is nothing new to decide on, which is why the
supervisor attempts to restart it and the dashboard shows COMPONENT DOWN for a
few seconds after a component is lost.

Dashboard labels are demo shorthand: "forwarded to staff" means the
alarm state is raised locally and nothing leaves the device, "HR rises"
means the HR threshold check above, and "non-realtime" means the lower
FIFO priority described below.

## Control mode, honestly

`--control` demotes the alarm process to a lower FIFO priority (10)
below the 10 Hz sensor writer (40) and the CPU-load processes (15):
it requests a lower FIFO priority, and in the recorded control run
that is where the misses appeared. Same
application, same load, compared only with itself.

## Results (QNX 8.0.0 x86_64 in QEMU, 45 s runs)

| Run | Forwarded | Suppressed | Deadline misses | Worst delivery |
| --- | --- | --- | --- | --- |
| Realtime | 3 of 11 episodes | 8 | 0 | 3.00 ms |
| Sensor + watchdog killed mid-run | 2 | 7 | 0 | 2.23 ms (2 supervisor restarts) |
| Control (lower FIFO priority alarm) | 3 | 5 | 2 | 95.46 ms |

Delivery deadline window: 50 ms. Decision delay (persistence
window): about 1.9 s, shown separately on the dashboard.

## Codelab

[docs/codelab.md](docs/codelab.md) — headless QNX SDP 8.0 install,
licence activation with `qnxsoftwarecenter_clt`, and QEMU boot with
`mkqnximage`, from the real setup used for this project.

## Demo video plan

Target length 2:40-2:50. Boot shot 8-10 s, then monitoring, kill
sensor + watchdog, recovery, control run, closing verdict line.
