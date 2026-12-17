# move-schwung-bench

An automated A/B/C performance and fault-isolation torture test suite for **Schwung** on **Ableton Move**, running against Ableton's unmodified `Move-Image-*.img` recovery firmware inside a native `linux/arm64` Docker container.

This repository benchmarks three architectural implementations of Schwung's `LD_PRELOAD` SPI interception layer under realistic real-time audio failure modes—denormal storms, heavy 4-slot polyphonic DSP, live `dlopen()` hot-swap stalls, mutex contention, noisy-neighbor CPU pressure, and third-party plugin `SIGSEGV` crashes—and enforces Ableton Move's **900 µs real-time callback budget** per **2.902 ms** (128-frame @ 44.1 kHz) SPI cycle.

---

## Architecture Overview

Ableton Move's stock `aarch64` binary (`/opt/move/Move.nocap`) multiplexes stereo PCM audio, pad/encoder MIDI events, LED state, and the 128×64 OLED display over a single 4 KB memory-mapped SPI mailbox (`/dev/ablspi*`) to an XMOS coprocessor.

Using [`simoianni/ableton-move-lab`](https://github.com/simoianni/ableton-move-lab) to extract Move's Yocto rootfs and emulate the XMOS SPI handshake, this harness chains two `LD_PRELOAD` libraries in front of the unmodified Move binary:

```text
/emulator/Move.nocap (Unmodified Ableton Move Firmware copy, caps stripped)
        │  open / open64 / openat / openat64 / mmap / ioctl / syscall (/dev/ablspi*)
        ▼
/opt/bench/libschwung_bench_<mode>.so   ◄── Measures callback time (CLOCK_MONOTONIC)
        │  (baseline | optimized | isolated)  Logs CSV telemetry & xruns (>900 µs)
        │  RTLD_NEXT
        ▼
/emulator/libablspi_shim.so             ◄── Emulates XMOS coprocessor @ 44.1 kHz / 128f
```

### Three Benchmarked Modes

| Mode | Binary / Shim Artifacts | Key Implementation Details |
| :--- | :--- | :--- |
| **`baseline`** | `libschwung_bench_baseline.so`<br>`libtorture_baseline.so` | Reproduces current Schwung bottlenecks: generic `-O2` build, subnormal floats active, sequential 4-slot DSP on the SPI thread, synchronous `dlopen()` / `create_instance()` (12 ms stall) and teardown on the RT thread, blocking `pthread_mutex_lock` contention (3.5 ms hold), no core pinning, and in-process plugin execution. |
| **`optimized`** | `libschwung_bench_optimized.so`<br>`libtorture_optimized.so` | Compiled with `-mcpu=cortex-a72 -O3 -ffast-math -fno-math-errno -flto`. Enables AArch64 `FPCR` Flush-to-Zero (`FZ`) + Default NaN (`DN`), a 3-worker parallel DSP thread pool for Slots 1–3 (audio thread runs Slot 0), an async background loader with atomic pointer swap, a 64-entry lock-free SPSC ring buffer replacing the mutex, and `os-tune.sh` core affinity + OOM protection. |
| **`isolated`** | `libschwung_bench_isolated.so`<br>`schwung-dsp-daemon`<br>`libtorture_optimized.so` | Hybrid microkernel architecture: keeps a minimal `LD_PRELOAD` SPI transport shim inside `Move.nocap` and moves the optimized 4-slot parallel DSP host into a supervised out-of-process daemon over POSIX shared memory (`/schwung_bench_ipc`) + cross-process `futex`. Enforces a **750 µs** wait timeout so a hung or crashing plugin cannot stall or kill Move; the supervisor respawns the child automatically after `SIGSEGV`. |

---

## Repository Layout

```text
move-schwung-bench/
├── build-env.sh                                  # Extracts Move-Image-*.img & builds ARM64 Docker image
├── Dockerfile.bench                              # ubuntu:22.04 (glibc 2.35) builder layered onto move-rootfs
├── src/
│   ├── bench_abi.h                               # Plugin ABI, AArch64 FPCR FTZ, SPSC ring, /dev/shm futex IPC
│   ├── torture_plugin.c                          # Stress DSP plugin (denormals, 24-voice synth, slow init, SIGSEGV)
│   ├── schwung_bench_shim.c                      # LD_PRELOAD SPI interceptor compiled in 3 modes
│   └── schwung_dsp_daemon.c                      # Forking supervisor + isolated 4-slot parallel DSP worker
├── scripts/
│   ├── os-tune.sh                                # Topology-aware CPU affinity, oom_score_adj, real-Move hooks
│   └── torture-test.sh                           # A/B/C runner, 5-stage fault injector, Markdown report generator
└── .github/workflows/
    └── schwung-torture-bench.yml                 # workflow_dispatch CI on GitHub-hosted ARM64 runners
```

> **glibc ABI Compatibility:** Ableton Move's Yocto rootfs ships **glibc 2.35**. `Dockerfile.bench` compiles all shared libraries and `schwung-dsp-daemon` in an `ubuntu:22.04` (`linux/arm64`) builder stage to match glibc 2.35 cleanly without touching Move's system libraries.

---

## The 5-Stage Torture Suite

Stages are controlled live without restarting Move by writing a decimal bitmask to `/tmp/schwung_torture_ctrl` (polled every 50 ms off the hot path):

| Stage | Control Bitmask | Flags Enabled | Stress Pattern & What It Proves |
| :---: | :---: | :--- | :--- |
| **1** | `1` | `TORTURE_DENORMALS` | 24-voice decaying 2-pole IIR feedback bank seeded at `1e-34f` (re-seeded at `1e-36f`) to remain continuously inside subnormal range. Validates hardware `FPCR.FZ` flush-to-zero. |
| **2** | `2` | `TORTURE_HEAVY_DSP` | 4 chain slots × 24 voices of `sinf`/`cosf`/`tanhf` oscillators and saturating filters. Validates `-mcpu=cortex-a72 -O3 -ffast-math -flto` NEON auto-vectorization and 4-slot multi-core parallelism. |
| **3** | `14` | `HEAVY_DSP \| RELOAD_STORM \| MUTEX_NOISE` | Heavy DSP combined with a 12 ms `create_instance()` hot-swap every 120 SPI cycles (~350 ms) and a background thread holding a shared resource for 3.5 ms (simulating TTS/state serialization). Validates async atomic slot swapping and the lock-free SPSC ring buffer. |
| **4** | `10` (+ 2 CPU burners) | `HEAVY_DSP \| MUTEX_NOISE` | Adds two busy-loop background processes inside the 1,536 MB container. In `optimized`/`isolated`, `os-tune.sh` pins Move to dedicated audio cores (`0-2` on ≥4 vCPUs, `0` on 2 vCPUs) at `oom_score_adj -900` and relegates sidecars/noise to the final core (`3` or `1`) at `oom_score_adj 500`/`800`. |
| **5** | `16` → `2` | `TORTURE_CRASH_PLUGIN` → `HEAVY_DSP` | Injects a deliberate null-pointer dereference (`*boom = 0xDEAD`) in Slot 0, then restores normal DSP for 3 s and checks `kill -0 $(cat /tmp/move.pid)`. Validates process crash isolation and supervisor respawn (`daemon_restarts`). |

---

## Prerequisites

* **Official Ableton Move Recovery Image:** `Move-Image-*.img` (raw `.img` or compressed `.zip`/`.gz`/`.xz`). Ableton's proprietary firmware is **not** included in this repository.
* **Native `linux/arm64` Docker Host:** Apple Silicon macOS (Docker Desktop / OrbStack / Colima), Linux ARM64 server, Raspberry Pi 4/5, or GitHub-hosted `ubuntu-24.04-arm` runners. *(Running under QEMU `x86_64` emulation will functionally execute but skews microsecond real-time timing.)*
* **Host Tools:** `bash`, `git`, `docker`, `python3`, and optionally GitHub CLI (`gh`) for CI dispatch.

---

## Local Quick Start

### 1. Build the Recovery Container & Benchmark Shims

Pass the path to your local official Move recovery `.img`:

```bash
chmod +x ./build-env.sh ./scripts/*.sh
./build-env.sh /path/to/Move-Image-2.0.5.img
```

Verify the image and compiled artifacts:

```bash
docker run --rm --platform linux/arm64 move-schwung-bench:latest ls -la /opt/bench
```

You should see `libschwung_bench_{baseline,optimized,isolated}.so`, `libtorture_{baseline,optimized}.so`, and `schwung-dsp-daemon`.

### 2. Run the Torture Test

```bash
./scripts/torture-test.sh
```

Optional environment overrides:

```bash
# Run only specific modes or change per-stage duration (default: 10s)
SCHWUNG_MODES="baseline,isolated" STAGE_SECS=15 ./scripts/torture-test.sh
```

### 3. Inspect Results

All artifacts are written to `./bench-results/`:

| File | Description |
| :--- | :--- |
| `REPORT.md` | Full Markdown summary table (overall p50/p99/Max, xruns, daemon restarts, `SIGSEGV` survival, and per-stage p99/Max breakdown) |
| `{baseline,optimized,isolated}.csv` | Raw per-callback telemetry (`cycle,flags,dt_us,xrun,daemon_restarts`), sampled every 10th cycle plus every cycle exceeding `900 µs` |
| `{baseline,optimized,isolated}.alive` | `YES (SURVIVED)` or `NO (CRASHED)` result of Stage 5 |
| `{baseline,optimized,isolated}.{move,daemon,gui}.log` | Captured stdout/stderr from `Move.nocap`, `schwung-dsp-daemon`, and the emulator web bridge |
| `env.txt` | Host kernel, CPU model, vCPU topology, Docker CPU cap, and memory snapshot |

---

## Running on GitHub-Hosted ARM64 Runners (`workflow_dispatch`)

The included workflow (`.github/workflows/schwung-torture-bench.yml`) runs natively on GitHub-hosted ARM64 runners (`ubuntu-24.04-arm` or `ubuntu-22.04-arm`), downloads your recovery image ephemerally at runtime, runs the full torture suite, publishes `REPORT.md` to the Actions Job Summary, uploads an artifact zip, and commits timestamped results to a dedicated branch.

### 1. Configure Firmware Secret

Upload your `Move-Image-*.img` (or `.zip`/`.gz`/`.xz`) to private storage that yields a direct download URL (e.g., pre-signed S3/R2/Backblaze B2 URL or private asset) and store it as a repository secret:

```bash
gh secret set MOVE_IMAGE_URL --body "https://your-private-storage-url/Move-Image-2.0.5.img.zip"
```

Ensure repository workflow permissions allow writing to branches (**Settings → Actions → General → Workflow permissions → Read and write permissions**; the workflow also declares `permissions: contents: write`).

### 2. Trigger the Workflow

From the CLI:

```bash
gh workflow run schwung-torture-bench.yml \
  -f results_branch=bench-results \
  -f modes=baseline,optimized,isolated \
  -f stage_seconds=10 \
  -f runner_label=ubuntu-24.04-arm
```

Or open **Actions → Schwung Move Torture Benchmark → Run workflow** in the GitHub UI.

### Workflow Inputs

| Input | Default | Description |
| :--- | :--- | :--- |
| `results_branch` | `bench-results` | Target branch where `LATEST_REPORT.md` and `runs/<timestamp>-<sha>-run<id>/` are committed (created automatically if absent). |
| `modes` | `baseline,optimized,isolated` | Comma-separated list of modes to execute. |
| `stage_seconds` | `10` | Duration in seconds for each of Stages 1–4. |
| `runner_label` | `ubuntu-24.04-arm` | GitHub-hosted ARM64 runner (`ubuntu-24.04-arm` or `ubuntu-22.04-arm`). |
| `move_image_url` | `""` | Optional one-off override URL; falls back to `secrets.MOVE_IMAGE_URL`. |

### Runner Resource Notes

* **Disk Space (14 GB SSD):** The workflow reclaims unused runner toolchains (`/usr/share/dotnet`, `/opt/ghc`, Android SDK, Swift) before download, unpacks the recovery image, and immediately deletes `/tmp/move-img` plus Docker builder cache after building `move-schwung-bench:latest`.
* **Public vs. Private Repo vCPUs:** Standard `ubuntu-24.04-arm` runners provide **4 vCPUs / 16 GB RAM** on public repositories and **2 vCPUs / 8 GB RAM** on private repositories. `os-tune.sh` and `torture-test.sh` inspect `nproc` dynamically; on 2-vCPU private runners, Stage 2 parallelism scales up to ~2× (instead of ~3.5× on 4 cores), while denormal FTZ, async reload, lock-free queues, and `SIGSEGV` isolation behave identically.

---

## Expected Pass / Fail Signature

| Stage | `baseline` | `optimized` | `isolated` |
| :--- | :--- | :--- | :--- |
| **1. Denormal Storm** | Elevated tail latency from subnormal floating-point penalties | Sharp latency drop (`FPCR.FZ` hardware flush-to-zero) | Matches `optimized` + ~15–30 µs `futex` IPC |
| **2. 4-Slot Heavy DSP** | Highest p50/p99 (single-threaded, generic `-O2`) | ~2.5–3.5× lower p50/p99 on 4 vCPUs (~1.8–2× on 2 vCPUs) | Matches `optimized` + IPC overhead |
| **3. Hot-Swap + Mutex** | **Multi-ms xruns (Max > 12,000 µs)** from 12 ms `create_instance` and 3.5 ms mutex stalls | **Zero multi-ms spikes** (async loader + SPSC ring) | **Zero multi-ms spikes** |
| **4. Noisy Neighbor** | Higher p99 jitter as background loops preempt audio | Tight p99 (`taskset` isolates noise; Move at `oom_score_adj -900`) | Tight p99 + isolated daemon memory space |
| **5. Plugin `SIGSEGV`** | **FAIL** (`NO (CRASHED)` — `Move.nocap` dies) | **FAIL** (`NO (CRASHED)` — `Move.nocap` dies) | **PASS** (`YES (SURVIVED)` — `daemon_restarts >= 1`, bounded 750 µs timeout) |

---

## Caveats & Physical Hardware Notes

* **Docker vs. Physical Move CM4:** Containerized ARM64 hosts (Neoverse N2 or Apple Silicon) have higher single-core IPC than Move's Raspberry Pi Compute Module 4 (Cortex-A72) and do not run Move's `5.15.92-rt57-v8` `PREEMPT_RT` kernel or real PCIe Wi-Fi/USB IRQs. Absolute `dt_us` numbers are faster in Docker, so evaluate relative speedup ratios, elimination of multi-millisecond spikes, and `SIGSEGV` survival rather than treating Docker µs totals as raw CM4 headroom.
* **Real Hardware Hooks in `scripts/os-tune.sh`:** The `cpufreq` (`performance` governor) and `/proc/irq/*/smp_affinity` (pinning `iwlwifi`, `xhci`, and `dwc2` IRQs to Core 3 via bitmask `8`) blocks are safe no-ops in Docker and activate automatically if you run `os-tune.sh` over SSH on a physical Ableton Move.
* **Upstream `ableton-move-lab` Path Alignment:** If a readiness timeout warning appears or `*.csv` has `0` samples, inspect `bench-results/<mode>.{boot,move,move-launcher,swupdate}.log` and `ableton-move-lab/container/entrypoint.sh` to verify that `libablspi_shim.so`, `server.mjs`, and `Move.nocap` match the paths referenced in `scripts/torture-test.sh` (`/emulator/libablspi_shim.so`, `/data/emulator-gui/server.mjs`, `/emulator/Move.nocap`) and that `move-data-vol` is mounted at `/data`.

---

## Disclaimer

This repository contains only original C benchmark code, shell scripts, Dockerfiles, and CI workflows. It does not include, modify, or redistribute any proprietary Ableton binaries or recovery images. Always keep a verified Ableton Move recovery image on hand before experimenting on physical hardware.
