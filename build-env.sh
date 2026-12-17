#!/usr/bin/env bash
# build-env.sh — Usage: ./build-env.sh /path/to/Move-Image-2.0.5.img
set -euo pipefail

IMG_PATH="${1:?Provide path to official Ableton Move recovery .img}"
ROOT_DIR="$(cd "$(dirname "$0")" && pwd)"

if [ ! -d "$ROOT_DIR/ableton-move-lab" ]; then
  git clone --depth 1 https://github.com/simoianni/ableton-move-lab.git "$ROOT_DIR/ableton-move-lab"
fi

# 1. Build base move-rootfs:latest from the official recovery image
(cd "$ROOT_DIR/ableton-move-lab/container" && ./build.sh "$IMG_PATH")

# 2. Layer benchmark toolchain, 3 shim variants, DSP daemon, and torture suite
docker build \
  --platform linux/arm64 \
  -f "$ROOT_DIR/Dockerfile.bench" \
  -t move-schwung-bench:latest \
  "$ROOT_DIR"

echo "Built move-schwung-bench:latest successfully."
