# Schwung Ableton Move Torture Benchmark Report

```text
Timestamp UTC: 2026-12-17 22:48:25 UTC
Kernel: Linux runnervm0bzw9 7.0.0-1020-azure #21~24.04.2-Ubuntu SMP PREEMPT Tue Nov 10 01:19:17 UTC 2026 aarch64 aarch64 aarch64 GNU/Linux
Host vCPUs: 4 (Docker cap: 4, Noise pin CPU: 3)
Architecture:                            aarch64
CPU(s):                                  4
Model name:                              Neoverse-N2
Thread(s) per core:                      1
Core(s) per socket:                      4
NUMA node0 CPU(s):                       0-3
               total        used        free      shared  buff/cache   available
Mem:            15Gi       1.2Gi        11Gi        47Mi       2.9Gi        14Gi
Swap:          3.0Gi          0B       3.0Gi
```

## Overall Summary (900 us Real-Time Budget / 2.902 ms SPI Cycle)

| Mode | Samples | p50 (us) | p99 (us) | Max (us) | Xruns (>900us) | Daemon Restarts | Move Survived SIGSEGV? |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | :---: |
| `baseline` | 718 | 36 | 391 | 10109832 | 2 | 0 | YES (SURVIVED) |
| `optimized` | 1384 | 207 | 237 | 252 | 0 | 0 | NO (CRASHED) |
| `isolated` | 1527 | 240 | 778 | 831 | 0 | 7 | YES (SURVIVED) |

## Per-Stage p99 / Max Latency Breakdown (us)

| Stage | `baseline` p99 / max | `optimized` p99 / max | `isolated` p99 / max |
| :--- | ---: | ---: | ---: |
| Stage 1: Denormal Storm | 37 / 47 | 62 / 70 | 85 / 148 |
| Stage 2: 4-Slot Heavy DSP | 391 / 408 | 237 / 252 | 779 / 831 |
| Stage 3: Hot-Swap + Mutex/TTS | 10109832 / 10109832 | 238 / 246 | 345 / 358 |
| Stage 4: Noisy Neighbor | - | 238 / 241 | 371 / 420 |
| Stage 5: SIGSEGV Fault | - | - | 801 / 801 |
