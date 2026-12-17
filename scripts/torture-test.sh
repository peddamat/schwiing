#!/usr/bin/env bash
# scripts/torture-test.sh — Runs A/B/C torture suite & writes bench-results/REPORT.md
set -euo pipefail

RESULTS_DIR="$(pwd)/bench-results"
MODES_CSV="${SCHWUNG_MODES:-baseline,optimized,isolated}"
STAGE_SECS="${STAGE_SECS:-10}"
HOST_CPUS="$(nproc)"
CAP_CPUS=$(( HOST_CPUS > 4 ? 4 : HOST_CPUS ))
NOISE_CPU=$(( CAP_CPUS > 1 ? CAP_CPUS - 1 : 0 ))

if ! docker volume inspect move-data-vol >/dev/null 2>&1; then
  echo "::error::Missing Docker volume 'move-data-vol'. Run ./build-env.sh <Move-Image.img> first." >&2
  exit 1
fi

mkdir -p "$RESULTS_DIR"
# Allow the container's 'ableton' user to write telemetry CSVs directly to /results
chmod 777 "$RESULTS_DIR"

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
  rm -f "$RESULTS_DIR/${MODE}.csv" "$RESULTS_DIR/${MODE}.alive"

  docker run -d --name "$CNAME" \
    --platform linux/arm64 \
    --cpus="${CAP_CPUS}" --memory=1536m \
    --privileged \
    --cap-add=SYS_NICE --cap-add=IPC_LOCK \
    --ulimit rtprio=99 --ulimit memlock=-1 \
    -v move-data-vol:/data \
    -v "${RESULTS_DIR}:/results" \
    -e "SCHWUNG_MODE=${MODE}" \
    -e "SCHWUNG_METRICS_CSV=/results/${MODE}.csv" \
    -e "NOISE_CPU=${NOISE_CPU}" \
    move-schwung-bench:latest \
    bash -c '
      set -eu

      log() { echo "[bench-boot] $*"; }

      # 1. D-Bus system bus (required by MoveLauncher / Move)
      mkdir -p /run/dbus /var/lib/dbus /tmp
      dbus-uuidgen > /etc/machine-id 2>/dev/null || true
      dbus-uuidgen --ensure=/var/lib/dbus/machine-id 2>/dev/null || true
      dbus-daemon --system --fork 2>/dev/null || true
      log "dbus started"

      # 2. ConnMan + Avahi (Move exits without net.connman on D-Bus)
      connmand 2>/dev/null &
      avahi-daemon -D 2>/dev/null || true
      log "connman + avahi started"

      # 3. SWUpdate IPC (Move waits for /tmp/swupdateprog & /tmp/sockinstctrl)
      /usr/bin/swupdate -f /etc/swupdate/swupdate.conf -l 4 >/tmp/swupdate.log 2>&1 &
      i=0
      while [ "$i" -lt 50 ]; do
        if [ -S /tmp/swupdateprog ] && [ -S /tmp/sockinstctrl ]; then
          log "swupdate IPC ready"
          break
        fi
        i=$((i + 1))
        sleep 0.1
      done
      if [ ! -S /tmp/swupdateprog ] || [ ! -S /tmp/sockinstctrl ]; then
        log "warning: swupdate IPC not ready after 5s"
      fi

      # 4. SPI device placeholder & emulator working directories
      touch /dev/ablspi0.0 2>/dev/null || true
      chown ableton /dev/ablspi0.0 2>/dev/null || true
      mkdir -p /emulator/input /emulator/spi
      chown -R ableton:root /emulator/input /emulator/spi 2>/dev/null || true
      chmod 777 /tmp
      rm -f /emulator/input/midi.bin /emulator/spi/audio.raw \
            /emulator/spi/tx-packets.bin /emulator/spi/rx-packets.bin \
            /emulator/spi/script.log /emulator/spi/ablspi0.0 2>/dev/null || true

      # 5. Ensure /data/UserData is writable by ableton & seed demo set/volume
      mkdir -p /data/UserData/settings /data/UserData/UserLibrary/Sets /data/UserData/Scratch
      chown -R ableton /data/UserData 2>/dev/null || true
      if [ -f /data/UserData/settings/Settings.json ]; then
        sed -i "s/\"currentSongIndex\": -1/\"currentSongIndex\": 1/" /data/UserData/settings/Settings.json || true
        sed -i "s/\"globalVolume\": 0\.0/\"globalVolume\": 0.8/" /data/UserData/settings/Settings.json || true
      fi

      # 6. Non-capability copy of /opt/move/Move so LD_PRELOAD is honored as ableton
      cp /opt/move/Move /emulator/Move.nocap
      chmod 755 /emulator/Move.nocap
      chown ableton /emulator/Move.nocap 2>/dev/null || true
      setcap -r /emulator/Move.nocap 2>/dev/null || true

      # 7. Optional web GUI sidecar (mirrors ableton-move-lab background load)
      NODE_BIN="/data/node-v20.18.1-linux-arm64/bin/node"
      if [ -x "$NODE_BIN" ] && [ -f /data/emulator-gui/server.mjs ]; then
        ( cd /data/emulator-gui && nohup "$NODE_BIN" server.mjs >/tmp/gui.log 2>&1 & )
        log "web GUI started"
      fi

      # 8. Phase 1: MoveLauncher XMOS firmware handshake
      log "starting MoveLauncher (XMOS handshake)"
      su ableton -s /bin/sh -c "MOVE_XMOS_DEVINFO=1 MOVE_XMOS_SCRIPT=battery-full MOVE_XMOS_CAPTURE_RX=0 LD_PRELOAD=/emulator/libablspi_shim.so /opt/move/MoveLauncher >/tmp/move-launcher.log 2>&1 &"

      i=0
      while [ "$i" -lt 300 ]; do
        if grep -q "MoveFirmwareAutoUpdater quit with code 0" /tmp/move-launcher.log 2>/dev/null; then
          log "XMOS handshake completed"
          break
        fi
        i=$((i + 1))
        sleep 0.1
      done
      if [ "$i" -ge 300 ]; then
        log "warning: MoveLauncher handshake timed out after 30s; continuing"
      fi

      # 9. Start out-of-process DSP supervisor daemon in isolated mode
      if [ "$SCHWUNG_MODE" = "isolated" ]; then
        /opt/bench/schwung-dsp-daemon >/tmp/daemon.log 2>&1 &
        i=0
        while [ "$i" -lt 50 ]; do
          [ -e /dev/shm/schwung_bench_ipc ] && break
          i=$((i + 1))
          sleep 0.1
        done
        log "schwung-dsp-daemon started"
      fi

      # 10. Phase 2: Move engine with chained Schwung + XMOS LD_PRELOAD
      echo 0 > /tmp/schwung_torture_ctrl
      chmod 666 /tmp/schwung_torture_ctrl
      rm -f /tmp/move.pid

      log "starting Move.nocap (mode=$SCHWUNG_MODE)"
      su ableton -s /bin/sh -c "
        export MOVE_XMOS_TRANSFER_US=0
        export MOVE_XMOS_DEVINFO=1
        export MOVE_XMOS_SCRIPT=battery-full
        export MOVE_XMOS_CAPTURE_RX=0
        export MOVE_XMOS_FORCE_DISPLAY=0
        export MOVE_AUDIO_STREAM=0
        export SCHWUNG_METRICS_CSV=\"$SCHWUNG_METRICS_CSV\"
        export LD_PRELOAD=\"/opt/bench/libschwung_bench_${SCHWUNG_MODE}.so:/emulator/libablspi_shim.so\"
        echo \$\$ > /tmp/move.pid
        exec /emulator/Move.nocap \
          --user-data-dir /data/UserData \
          --settings-dir /data/UserData/settings \
          --userlib-dir /data/UserData/UserLibrary \
          --scratch-dir /data/UserData/Scratch \
          --log-level error
      " >/tmp/move.log 2>&1 &

      sleep 3
      printf "\013\260\061\177" >> /emulator/input/midi.bin
      sleep 0.2
      printf "\013\260\061\000" >> /emulator/input/midi.bin
      log "boot sequence complete"

      # Keep container alive for post-crash log capture & reap exited children
      while true; do
        wait -n 2>/dev/null || sleep 1
      done
    ' >/dev/null

  # Wait for live XMOS handshake and telemetry CSV rows from Move.nocap
  local READY=0
  for _ in $(seq 1 60); do
    if [ "$(docker inspect -f '{{.State.Running}}' "$CNAME" 2>/dev/null || echo false)" != "true" ]; then
      echo "::warning::[${MODE}] Container exited prematurely during boot."
      break
    fi
    if [ -f "$RESULTS_DIR/${MODE}.csv" ] && [ "$(wc -l < "$RESULTS_DIR/${MODE}.csv")" -ge 2 ]; then
      READY=1
      break
    fi
    sleep 1
  done

  if [ "$READY" -ne 1 ]; then
    echo "::warning::[${MODE}] Readiness check timed out; capturing boot logs and continuing."
    docker logs "$CNAME" 2>&1 | tail -n 40 || true
  else
    echo "[${MODE}] Ready: SPI telemetry active ($(wc -l < "$RESULTS_DIR/${MODE}.csv") lines)."
    if [ "$MODE" != "baseline" ]; then
      docker exec "$CNAME" sh -c 'pid=$(cat /tmp/move.pid 2>/dev/null || true); [ -n "$pid" ] && /opt/bench/scripts/os-tune.sh "$pid"' || true
    fi
  fi

  echo "[${MODE}] Stage 1/5: Denormal IIR Storm (${STAGE_SECS}s)..."
  docker exec "$CNAME" sh -c 'echo 1 > /tmp/schwung_torture_ctrl' || true
  sleep "$STAGE_SECS"

  echo "[${MODE}] Stage 2/5: 4-Slot Heavy Polyphonic DSP (${STAGE_SECS}s)..."
  docker exec "$CNAME" sh -c 'echo 2 > /tmp/schwung_torture_ctrl' || true
  sleep "$STAGE_SECS"

  echo "[${MODE}] Stage 3/5: Hot-Swap dlopen + Mutex/TTS Storm (${STAGE_SECS}s)..."
  docker exec "$CNAME" sh -c 'echo 14 > /tmp/schwung_torture_ctrl' || true
  sleep "$STAGE_SECS"

  echo "[${MODE}] Stage 4/5: Noisy-Neighbor CPU & RAM Pressure (${STAGE_SECS}s)..."
  docker exec "$CNAME" bash -c "
    echo 10 > /tmp/schwung_torture_ctrl
    for w in 1 2; do
      (
        if [ \"\$SCHWUNG_MODE\" != \"baseline\" ]; then
          echo 800 > /proc/self/oom_score_adj 2>/dev/null || true
          taskset -pc \"\$NOISE_CPU\" \"\$BASHPID\" >/dev/null 2>&1 || true
        fi
        end=\$((SECONDS+${STAGE_SECS}))
        while [ \$SECONDS -lt \$end ]; do :; done
      ) &
    done
    wait
  " || true

  echo "[${MODE}] Stage 5/5: Injecting Plugin SIGSEGV Fault..."
  docker exec "$CNAME" sh -c 'echo 16 > /tmp/schwung_torture_ctrl' || true
  sleep 0.2
  docker exec "$CNAME" sh -c 'echo 34 > /tmp/schwung_torture_ctrl' || true
  sleep 3

  local ALIVE="NO (CRASHED)"
  if docker exec "$CNAME" sh -c 'pid=$(cat /tmp/move.pid 2>/dev/null || true); [ -n "$pid" ] && [ -r "/proc/$pid/status" ] && ! grep -q "^State:[[:space:]]*Z" "/proc/$pid/status"' 2>/dev/null; then
    ALIVE="YES (SURVIVED)"
  fi
  echo "$ALIVE" > "$RESULTS_DIR/${MODE}.alive"
  echo "[${MODE}] Stage 5 result: Move.nocap alive = ${ALIVE}"

  # Preserve diagnostic logs (docker logs & docker cp work even if container stopped)
  docker logs "$CNAME" > "$RESULTS_DIR/${MODE}.boot.log" 2>&1 || true
  for fname in move.log move-launcher.log daemon.log gui.log swupdate.log; do
    docker cp "${CNAME}:/tmp/${fname}" "$RESULTS_DIR/${MODE}.${fname}" 2>/dev/null || true
  done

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
empty_modes = []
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
        empty_modes.append(m)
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
    34: "Stage 5b: Post-SIGSEGV Recovery",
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

if empty_modes:
    sys.stderr.write(f"::error::No telemetry samples captured for mode(s): {', '.join(empty_modes)}\n")
    sys.exit(1)
PY
