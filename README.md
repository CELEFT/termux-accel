# termux-accel

Hardware acceleration for Linux containers on Android, served from Termux.

A small daemon (`acceld`) plus a shared-memory IPC library. A container sharing
Termux's tmp directory connects over a Unix socket, receives a mapped buffer
pool over `SCM_RIGHTS`, and reads results zero-copy - without opening a device,
without an `ioctl`, and without root.

**Read [doc/USAGE.md](doc/USAGE.md) first.** It covers the build, the daemon
options, the client protocol, all four ways to run it in the background, and
the known limits of the current state.

| Path | What |
|---|---|
| `include/tva.h` | ring + fd handoff + tensor descriptor layout |
| `include/accel.h` | backend abstraction (VDEC/VENC/NPU/GPU), selection, fallback |
| `src/tva.c` | memfd pool, sequence ring, eventfd, `SCM_RIGHTS` |
| `src/accel.c` | backend registry + the always-present fallback backend |
| `src/acceld.c` | the daemon |
| `src/probe.c` | end-to-end health probe (`accel-probe`) |
| `scripts/` | start / stop / watchdog / boot / runit service |

Current state, stated plainly: the IPC layer and the daemon are complete and
the health path produces verified frames. **No real hardware backend exists
yet** - `accel-backend` selection resolves to the synthetic fallback until a
MediaCodec or QNN implementation is registered.

License: MIT.
