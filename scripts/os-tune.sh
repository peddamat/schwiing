#!/usr/bin/env bash
# scripts/os-tune.sh — Topology-aware core affinity & OOM protection
set -euo pipefail

MOVE_PID="${1:?Provide Move.nocap PID}"
NCPU="$(nproc 2>/dev/null || grep -c '^processor' /proc/cpuinfo 2>/dev/null || echo 1)"

if [ "$NCPU" -ge 4 ]; then
  AUDIO_CPUS="0-2"
  NOISE_CPU="3"
elif [ "$NCPU" -ge 2 ]; then
  AUDIO_CPUS="0"
  NOISE_CPU="1"
else
  AUDIO_CPUS="0"
  NOISE_CPU="0"
fi

# 1. Protect Move.nocap from OOM killer and pin all of its threads to audio cores
echo -900 > "/proc/${MOVE_PID}/oom_score_adj" 2>/dev/null || true
taskset -apc "$AUDIO_CPUS" "$MOVE_PID" >/dev/null 2>&1 || true

# 2. Keep schwung-dsp-daemon on audio cores for parallel DSP, but expendable on OOM
for pid in $(pidof schwung-dsp-daemon 2>/dev/null || true); do
  echo 500 > "/proc/${pid}/oom_score_adj" 2>/dev/null || true
  taskset -apc "$AUDIO_CPUS" "$pid" >/dev/null 2>&1 || true
done

# 3. Relegate non-audio sidecars to the housekeeping/noise core
for bg_name in node avahi-daemon connmand swupdate; do
  for pid in $(pidof "$bg_name" 2>/dev/null || true); do
    echo 500 > "/proc/${pid}/oom_score_adj" 2>/dev/null || true
    taskset -apc "$NOISE_CPU" "$pid" >/dev/null 2>&1 || true
  done
done

# 4. Hardware-only hooks (active on physical Move CM4, safe no-ops in Docker)
if [ -d /sys/devices/system/cpu/cpu0/cpufreq ]; then
  for gov in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; do
    echo performance > "$gov" 2>/dev/null || true
  done
fi
if [ -f /proc/interrupts ] && [ "$NCPU" -ge 4 ]; then
  awk '/iwlwifi|xhci|dwc2/ {gsub(":", "", $1); print $1}' /proc/interrupts | while read -r irq; do
    echo 8 > "/proc/irq/${irq}/smp_affinity" 2>/dev/null || true
  done
fi
