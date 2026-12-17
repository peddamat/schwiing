#!/usr/bin/env bash
# scripts/torture-test.sh — Runs A/B/C torture suite & writes bench-results/REPORT.md
set -euo pipefail

RESULTS_DIR="$(pwd)/bench-results"
MODES_CSV="${SCHWUNG_MODES:-baseline,optimized,isolated}"
STAGE_SECS="${STAGE_SECS:-10}"
HOST_CPUS="$(nproc)"
CAP_CPUS=$(( HOST_CPUS > 4 ? 4 : HOST_CPUS ))
NOISE_CPU=$(( CAP_CPUS > 1 ? CAP_CPUS - 1 : 0 ))

mkdir -p "$RESULTS_DIR"

# Record runner specs so results are reproducible
{
  echo "Timestamp UTC: $(date -u '+%Y-%m-%d %H:%M:%S UTC')"
  echo "Kernel: $(uname -a)"
  echo "Host vCPUs: ${HOST_CPUS} (Docker cap: ${CAP_CPUS}, Noise pin CPU: ${NOISE_CPU})"
  lscpu 2>/dev/null | grep -E 'Model name|Architecture|CPU\(s\):|Thread|Core' || true
  free -h || true
} > "$RESULTS_DIR/env.txt"

run_mode() {
  local MODE="$1"
  local CNAME="move-bench-${MODE}"
  echo "============================================================"
  echo " Running Torture Suite in Mode: ${MODE} (${CAP_CPUS} vCPUs)"
  echo "============================================================"

  docker rm -f "$CNAME" >/dev/null 2>&1 || true

  docker run -d --name "$CNAME" \
    --platform linux/arm64 \
    --cpus="${CAP_CPUS}" --memory=1536m \
    --privileged \
    -v "${RESULTS_DIR}:/results" \
    -e "SCHWUNG_MODE=${MODE}" \
    -e "SCHWUNG_METRICS_CSV=/results/${MODE}.csv" \
    -e "NOISE_CPU=${NOISE_CPU}" \
    move-schwung-bench:latest \
    bash -lc '
      set -e
      /opt/container/entrypoint.sh --services-only 2>/dev/null || {
        mkdir -p /run/dbus /tmp
        dbus-daemon --system --fork || true
        swupdate -v >/tmp/swupdate.log 2>&1 &
        (cd /opt/emulator && node server.mjs >/tmp/gui.log 2>&1 &)
      }
      sleep 2

      if [ "$SCHWUNG_MODE" = "isolated" ]; then
        /opt/bench/schwung-dsp-daemon >/tmp/daemon.log 2>&1 &
        sleep 1
      fi

      export LD_PRELOAD="/opt/bench/libschwung_bench_${SCHWUNG_MODE}.so:/opt/emulator/libablspi_shim.so"
      echo 0 > /tmp/schwung_torture_ctrl

      /opt/move/Move.nocap >/tmp/move.log 2>&1 &
      MOVE_PID=$!
      echo "$MOVE_PID" > /tmp/move.pid

      if [ "$SCHWUNG_MODE" != "baseline" ]; then
        /opt/bench/scripts/os-tune.sh "$MOVE_PID"
      fi

      wait "$MOVE_PID" || true
    ' >/dev/null

  # Wait for live XMOS handshake and telemetry CSV creation
  local READY=0
  for _ in $(seq 1 40); do
    if docker exec "$CNAME" bash -lc 'curl -sf http://localhost:9090/api/status | grep -q running && [ -s "$SCHWUNG_METRICS_CSV" ]' 2>/dev/null; then
      READY=1
      break
    fi
    sleep 1
  done
  if [ "$READY" -ne 1 ]; then
    echo "::warning::[${MODE}] Readiness check timed out; continuing to capture logs."
  fi

  echo "[${MODE}] Stage 1/5: Denormal IIR Storm (${STAGE_SECS}s)..."
  docker exec "$CNAME" bash -lc 'echo 1 > /tmp/schwung_torture_ctrl' || true
  sleep "$STAGE_SECS"

  echo "[${MODE}] Stage 2/5: 4-Slot Heavy Polyphonic DSP (${STAGE_SECS}s)..."
  docker exec "$CNAME" bash -lc 'echo 2 > /tmp/schwung_torture_ctrl' || true
  sleep "$STAGE_SECS"

  echo "[${MODE}] Stage 3/5: Hot-Swap dlopen + Mutex/TTS Storm (${STAGE_SECS}s)..."
  docker exec "$CNAME" bash -lc 'echo 14 > /tmp/schwung_torture_ctrl' || true
  sleep "$STAGE_SECS"

  echo "[${MODE}] Stage 4/5: Noisy-Neighbor CPU & RAM Pressure (${STAGE_SECS}s)..."
  docker exec "$CNAME" bash -lc "
    echo 10 > /tmp/schwung_torture_ctrl
    for w in 1 2; do
      (
        if [ \"\$SCHWUNG_MODE\" != \"baseline\" ]; then
          echo 800 > /proc/self/oom_score_adj 2>/dev/null || true
          taskset -pc \"\$NOISE_CPU\" \$\$ >/dev/null 2>&1 || true
        fi
        end=\$((SECONDS+${STAGE_SECS}))
        while [ \$SECONDS -lt \$end ]; do :; done
      ) &
    done
    wait
  " || true

  echo "[${MODE}] Stage 5/5: Injecting Plugin SIGSEGV Fault..."
  docker exec "$CNAME" bash -lc 'echo 16 > /tmp/schwung_torture_ctrl' || true
  sleep 1
  docker exec "$CNAME" bash -lc 'echo 2 > /tmp/schwung_torture_ctrl' || true
  sleep 3

  local ALIVE="NO (CRASHED)"
  if docker exec "$CNAME" bash -lc 'kill -0 $(cat /tmp/move.pid) 2>/dev/null'; then
    ALIVE="YES (SURVIVED)"
  fi
  echo "$ALIVE" > "$RESULTS_DIR/${MODE}.alive"

  # Preserve diagnostic logs for post-run inspection
  docker exec "$CNAME" bash -lc '
    cp /tmp/move.log "/results/${SCHWUNG_MODE}.move.log" 2>/dev/null || true
    cp /tmp/daemon.log "/results/${SCHWUNG_MODE}.daemon.log" 2>/dev/null || true
    cp /tmp/gui.log "/results/${SCHWUNG_MODE}.gui.log" 2>/dev/null || true
  ' 2>/dev/null || true

  docker rm -f "$CNAME" >/dev/null 2>&1 || true
}

IFS=',' read -ra MODE_LIST <<< "$MODES_CSV"
for m in "${MODE_LIST[@]}"; do
  run_mode "$m"
done

# Generate Markdown report both to stdout and bench-results/REPORT.md
python3 - "$RESULTS_DIR" "$MODES_CSV" <<'PY' | tee "$RESULTS_DIR/REPORT.md"
import csv, pathlib, sys

res_dir = pathlib.Path(sys.argv[1])
modes = [m.strip() for m in sys.argv[2].split(",") if m.strip()]
env_txt = (res_dir / "env.txt").read_text().strip() if (res_dir / "env.txt").exists() else ""

print("# Schwung Ableton Move Torture Benchmark Report\n")
print("```text")
print(env_txt)
print("```\n")
print("## Overall Summary (900 us Real-Time Budget / 2.902 ms SPI Cycle)\n")
print("| Mode | Samples | p50 (us) | p99 (us) | Max (us) | Xruns (>900us) | Daemon Restarts | Move Survived SIGSEGV? |")
print("| :--- | ---: | ---: | ---: | ---: | ---: | ---: | :---: |")

per_stage = {}
for m in modes:
    p = res_dir / f"{m}.csv"
    alive_p = res_dir / f"{m}.alive"
    alive = alive_p.read_text().strip() if alive_p.exists() else "UNKNOWN"
    dts, xruns, restarts = [], 0, 0
    per_stage[m] = {}
    if p.exists():
        with p.open() as f:
            for row in csv.DictReader(f):
                dt = int(row["dt_us"])
                fl = int(row["flags"])
                xr = int(row["xrun"])
                dts.append(dt)
                xruns += xr
                restarts = max(restarts, int(row["daemon_restarts"]))
                per_stage[m].setdefault(fl, []).append(dt)
    if not dts:
        print(f"| `{m}` | 0 | - | - | - | - | {restarts} | {alive} |")
        continue
    dts.sort()
    n = len(dts)
    p50 = dts[int(n * 0.50)]
    p99 = dts[min(n - 1, int(n * 0.99))]
    mx  = dts[-1]
    print(f"| `{m}` | {n} | {p50} | {p99} | {mx} | {xruns} | {restarts} | {alive} |")

stage_names = {
    1: "Stage 1: Denormal Storm",
    2: "Stage 2: 4-Slot Heavy DSP",
    14: "Stage 3: Hot-Swap + Mutex/TTS",
    10: "Stage 4: Noisy Neighbor",
    16: "Stage 5: SIGSEGV Fault",
}
print("\n## Per-Stage p99 / Max Latency Breakdown (us)\n")
header = "| Stage | " + " | ".join(f"`{m}` p99 / max" for m in modes) + " |"
sep    = "| :--- | " + " | ".join("---:" for _ in modes) + " |"
print(header)
print(sep)
for fl, name in stage_names.items():
    cells = []
    for m in modes:
        vals = sorted(per_stage.get(m, {}).get(fl, []))
        if vals:
            p99 = vals[min(len(vals) - 1, int(len(vals) * 0.99))]
            cells.append(f"{p99} / {vals[-1]}")
        else:
            cells.append("-")
    print(f"| {name} | " + " | ".join(cells) + " |")
PY
