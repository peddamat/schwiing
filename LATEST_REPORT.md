# Schwung Ableton Move Torture Benchmark Report

```text
Timestamp UTC: 2026-12-17 21:44:00 UTC
Kernel: Linux runnervm0bzw9 7.0.0-1020-azure #21~24.04.2-Ubuntu SMP PREEMPT Tue Nov 10 01:19:17 UTC 2026 aarch64 aarch64 aarch64 GNU/Linux
Host vCPUs: 4 (Docker cap: 4, Noise pin CPU: 3)
Architecture:                            aarch64
CPU(s):                                  4
Model name:                              Neoverse-N2
Thread(s) per core:                      1
Core(s) per socket:                      4
NUMA node0 CPU(s):                       0-3
               total        used        free      shared  buff/cache   available
Mem:            15Gi       1.1Gi        11Gi        47Mi       2.9Gi        14Gi
Swap:          3.0Gi          0B       3.0Gi
```

## Overall Summary (900 us Real-Time Budget / 2.902 ms SPI Cycle)

| Mode | Samples | p50 (us) | p99 (us) | Max (us) | Xruns (>900us) | Daemon Restarts | Move Survived SIGSEGV? |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | :---: |
| `baseline` | 0 | - | - | - | - | 0 | NO (CRASHED) |
| `optimized` | 0 | - | - | - | - | 0 | NO (CRASHED) |
| `isolated` | 0 | - | - | - | - | 0 | NO (CRASHED) |

## Per-Stage p99 / Max Latency Breakdown (us)

| Stage | `baseline` p99 / max | `optimized` p99 / max | `isolated` p99 / max |
| :--- | ---: | ---: | ---: |
| Stage 1: Denormal Storm | - | - | - |
| Stage 2: 4-Slot Heavy DSP | - | - | - |
| Stage 3: Hot-Swap + Mutex/TTS | - | - | - |
| Stage 4: Noisy Neighbor | - | - | - |
| Stage 5: SIGSEGV Fault | - | - | - |
