\# move-schwung-bench



An automated A/B/C performance and fault-isolation torture test suite for \*\*Schwung\*\* on \*\*Ableton Move\*\*, running against Ableton's unmodified `Move-Image-\*.img` recovery firmware inside a native `linux/arm64` Docker container.



This repository benchmarks three architectural implementations of Schwung's `LD\_PRELOAD` SPI interception layer under realistic real-time audio failure modes—denormal storms, heavy 4-slot polyphonic DSP, live `dlopen()` hot-swap stalls, mutex contention, noisy-neighbor CPU pressure, and third-party plugin `SIGSEGV` crashes—and enforces Ableton Move's \*\*900 µs real-time callback budget\*\* per \*\*2.902 ms\*\* (128-frame @ 44.1 kHz) SPI cycle.



\---



\## Architecture Overview



Ableton Move's stock `aarch64` binary (`/opt/move/Move.nocap`) multiplexes stereo PCM audio, pad/encoder MIDI events, LED state, and the 128×64 OLED display over a single 4 KB memory-mapped SPI mailbox (`/dev/ablspi\*`) to an XMOS coprocessor.



Using \[`simoianni/ableton-move-lab`](https://github.com/simoianni/ableton-move-lab) to extract Move's Yocto rootfs and emulate the XMOS SPI handshake, this harness chains two `LD\_PRELOAD` libraries in front of the unmodified Move binary:



```text

/opt/move/Move.nocap (Unmodified Ableton Move Firmware)

&#x20;       │  open / open64 / openat / mmap / ioctl (/dev/ablspi\*)

&#x20;       ▼

/opt/bench/libschwung\_bench\_<mode>.so   ◄── Measures callback time (CLOCK\_MONOTONIC)

&#x20;       │  (baseline | optimized | isolated)  Logs CSV telemetry \& xruns (>900 µs)

&#x20;       │  RTLD\_NEXT

&#x20;       ▼

/opt/emulator/libablspi\_shim.so         ◄── Emulates XMOS coprocessor @ 44.1 kHz / 128f

```



\### Three Benchmarked Modes



| Mode | Binary / Shim Artifacts | Key Implementation Details |

| :--- | :--- | :--- |

| \*\*`baseline`\*\* | `libschwung\_bench\_baseline.so`<br>`libtorture\_baseline.so` | Reproduces current Schwung bottlenecks: generic `-O2` build, subnormal floats active, sequential 4-slot DSP on the SPI thread, synchronous `dlopen()` / `create\_instance()` (12 ms stall) and teardown on the RT thread, blocking `pthread\_mutex\_lock` contention (3.5 ms hold), no core pinning, and in-process plugin execution. |

| \*\*`optimized`\*\* | `libschwung\_bench\_optimized.so`<br>`libtorture\_optimized.so` | Compiled with `-mcpu=cortex-a72 -O3 -ffast-math -fno-math-errno -flto`. Enables AArch64 `FPCR` Flush-to-Zero (`FZ`) + Default NaN (`DN`), a 3-worker parallel DSP thread pool for Slots 1–3 (audio thread runs Slot 0), an async background loader with atomic pointer swap, a 64-entry lock-free SPSC ring buffer replacing the mutex, and `os-tune.sh` core affinity + OOM protection. |

| \*\*`isolated`\*\* | `libschwung\_bench\_isolated.so`<br>`schwung-dsp-daemon`<br>`libtorture\_optimized.so` | Hybrid microkernel architecture: keeps a minimal `LD\_PRELOAD` SPI transport shim inside `Move.nocap` and moves the optimized 4-slot parallel DSP host into a supervised out-of-process daemon over POSIX shared memory (`/schwung\_bench\_ipc`) + cross-process `futex`. Enforces a \*\*750 µs\*\* wait timeout so a hung or crashing plugin cannot stall or kill Move; the supervisor respawns the child automatically after `SIGSEGV`. |



\---



\## Repository Layout



```text

move-schwung-bench/

├── build-env.sh                                  # Extracts Move-Image-\*.img \& builds ARM64 Docker image

├── Dockerfile.bench                              # ubuntu:22.04 (glibc 2.35) builder layered onto move-rootfs

├── src/

│   ├── bench\_abi.h                               # Plugin ABI, AArch64 FPCR FTZ, SPSC ring, /dev/shm futex IPC

│   ├── torture\_plugin.c                          # Stress DSP plugin (denormals, 24-voice synth, slow init, SIGSEGV)

│   ├── schwung\_bench\_shim.c                      # LD\_PRELOAD SPI interceptor compiled in 3 modes

│   └── schwung\_dsp\_daemon.c                      # Forking supervisor + isolated 4-slot parallel DSP worker

├── scripts/

│   ├── os-tune.sh                                # Topology-aware CPU affinity, oom\_score\_adj, real-Move hooks

│   └── torture-test.sh                           # A/B/C runner, 5-stage fault injector, Markdown report generator

└── .github/workflows/

&#x20;   └── schwung-torture-bench.yml                 # workflow\_dispatch CI on GitHub-hosted ARM64 runners

```



> \*\*glibc ABI Compatibility:\*\* Ableton Move's Yocto rootfs ships \*\*glibc 2.35\*\*. `Dockerfile.bench` compiles all shared libraries and `schwung-dsp-daemon` in an `ubuntu:22.04` (`linux/arm64`) builder stage to match glibc 2.35 cleanly without touching Move's system libraries.



\---



\## The 5-Stage Torture Suite



Stages are controlled live without restarting Move by writing a decimal bitmask to `/tmp/schwung\_torture\_ctrl` (polled every 50 ms off the hot path):



| Stage | Control Bitmask | Flags Enabled | Stress Pattern \& What It Proves |

| :---: | :---: | :--- | :--- |

| \*\*1\*\* | `1` | `TORTURE\_DENORMALS` | 24-voice decaying 2-pole IIR feedback bank seeded at `1e-34f` (re-seeded at `1e-36f`) to remain continuously inside subnormal range. Validates hardware `FPCR.FZ` flush-to-zero. |

| \*\*2\*\* | `2` | `TORTURE\_HEAVY\_DSP` | 4 chain slots × 24 voices of `sinf`/`cosf`/`tanhf` oscillators and saturating filters. Validates `-mcpu=cortex-a72 -O3 -ffast-math -flto` NEON auto-vectorization and 4-slot multi-core parallelism. |

| \*\*3\*\* | `14` | `HEAVY\_DSP \\| RELOAD\_STORM \\| MUTEX\_NOISE` | Heavy DSP combined with a 12 ms `create\_instance()` hot-swap every 120 SPI cycles (\~350 ms) and a background thread holding a shared resource for 3.5 ms (simulating TTS/state serialization). Validates async atomic slot swapping and the lock-free SPSC ring buffer. |

| \*\*4\*\* | `10` (+ 2 CPU burners) | `HEAVY\_DSP \\| MUTEX\_NOISE` | Adds two busy-loop background processes inside the 1,536 MB container. In `optimized`/`isolated`, `os-tune.sh` pins Move to dedicated audio cores (`0-2` on ≥4 vCPUs, `0` on 2 vCPUs) at `oom\_score\_adj -900` and relegates sidecars/noise to the final core (`3` or `1`) at `oom\_score\_adj 500`/`800`. |

| \*\*5\*\* | `16` → `2` | `TORTURE\_CRASH\_PLUGIN` → `HEAVY\_DSP` | Injects a deliberate null-pointer dereference (`\*boom = 0xDEAD`) in Slot 0, then restores normal DSP for 3 s and checks `kill -0 $(cat /tmp/move.pid)`. Validates process crash isolation and supervisor respawn (`daemon\_restarts`). |



\---



\## Prerequisites



\* \*\*Official Ableton Move Recovery Image:\*\* `Move-Image-\*.img` (raw `.img` or compressed `.zip`/`.gz`/`.xz`). Ableton's proprietary firmware is \*\*not\*\* included in this repository.

\* \*\*Native `linux/arm64` Docker Host:\*\* Apple Silicon macOS (Docker Desktop / OrbStack / Colima), Linux ARM64 server, Raspberry Pi 4/5, or GitHub-hosted `ubuntu-24.04-arm` runners. \*(Running under QEMU `x86\_64` emulation will functionally execute but skews microsecond real-time timing.)\*

\* \*\*Host Tools:\*\* `bash`, `git`, `docker`, `python3`, and optionally GitHub CLI (`gh`) for CI dispatch.



\---



\## Local Quick Start



\### 1. Build the Recovery Container \& Benchmark Shims



Pass the path to your local official Move recovery `.img`:



```bash

chmod +x ./build-env.sh ./scripts/\*.sh

./build-env.sh /path/to/Move-Image-2.0.5.img

```



Verify the image and compiled artifacts:



```bash

docker run --rm --platform linux/arm64 move-schwung-bench:latest ls -la /opt/bench

```



You should see `libschwung\_bench\_{baseline,optimized,isolated}.so`, `libtorture\_{baseline,optimized}.so`, and `schwung-dsp-daemon`.



\### 2. Run the Torture Test



```bash

./scripts/torture-test.sh

```



Optional environment overrides:



```bash

\# Run only specific modes or change per-stage duration (default: 10s)

SCHWUNG\_MODES="baseline,isolated" STAGE\_SECS=15 ./scripts/torture-test.sh

```



\### 3. Inspect Results



All artifacts are written to `./bench-results/`:



| File | Description |

| :--- | :--- |

| `REPORT.md` | Full Markdown summary table (overall p50/p99/Max, xruns, daemon restarts, `SIGSEGV` survival, and per-stage p99/Max breakdown) |

| `{baseline,optimized,isolated}.csv` | Raw per-callback telemetry (`cycle,flags,dt\_us,xrun,daemon\_restarts`), sampled every 10th cycle plus every cycle exceeding `900 µs` |

| `{baseline,optimized,isolated}.alive` | `YES (SURVIVED)` or `NO (CRASHED)` result of Stage 5 |

| `{baseline,optimized,isolated}.{move,daemon,gui}.log` | Captured stdout/stderr from `Move.nocap`, `schwung-dsp-daemon`, and the emulator web bridge |

| `env.txt` | Host kernel, CPU model, vCPU topology, Docker CPU cap, and memory snapshot |



\---



\## Running on GitHub-Hosted ARM64 Runners (`workflow\_dispatch`)



The included workflow (`.github/workflows/schwung-torture-bench.yml`) runs natively on GitHub-hosted ARM64 runners (`ubuntu-24.04-arm` or `ubuntu-22.04-arm`), downloads your recovery image ephemerally at runtime, runs the full torture suite, publishes `REPORT.md` to the Actions Job Summary, uploads an artifact zip, and commits timestamped results to a dedicated branch.



\### 1. Configure Firmware Secret



Upload your `Move-Image-\*.img` (or `.zip`/`.gz`/`.xz`) to private storage that yields a direct download URL (e.g., pre-signed S3/R2/Backblaze B2 URL or private asset) and store it as a repository secret:



```bash

gh secret set MOVE\_IMAGE\_URL --body "https://your-private-storage-url/Move-Image-2.0.5.img.zip"

```



Ensure repository workflow permissions allow writing to branches (\*\*Settings → Actions → General → Workflow permissions → Read and write permissions\*\*; the workflow also declares `permissions: contents: write`).



\### 2. Trigger the Workflow



From the CLI:



```bash

gh workflow run schwung-torture-bench.yml \\

&#x20; -f results\_branch=bench-

