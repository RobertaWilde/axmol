#!/usr/bin/env bash

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="${GPU_MONITOR_BUILD_DIR:-/tmp/axmol-gpu-resource-monitor-tests}"
SANITIZE="${GPU_MONITOR_SANITIZE:-0}"

mkdir -p "${BUILD_DIR}"
cat > "${BUILD_DIR}/doctest_main.cpp" <<'EOF'
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"
EOF

SANITIZE_FLAGS=()
OUTPUT_NAME="GpuResourceMonitorTests"
if [[ "${SANITIZE}" == "1" ]]; then
    SANITIZE_FLAGS=(-fsanitize=address,undefined -fno-omit-frame-pointer)
    OUTPUT_NAME="GpuResourceMonitorTestsSan"
fi

g++ -std=c++23 -O1 -g -Wall -Wextra -pthread "${SANITIZE_FLAGS[@]}" \
    -I"${ROOT_DIR}" \
    -I"${ROOT_DIR}/3rdparty/doctest" \
    -I"${ROOT_DIR}/3rdparty/fmt/include" \
    -I"${ROOT_DIR}/3rdparty/robin-map/include" \
    -I"${ROOT_DIR}/3rdparty/yasio" \
    "${ROOT_DIR}/tests/unit-tests/Source/axmol/rhi/GpuResourceMonitorTests.cpp" \
    "${ROOT_DIR}/axmol/rhi/GpuResourceMonitor.cpp" \
    "${ROOT_DIR}/axmol/rhi/RHIUtils.cpp" \
    "${ROOT_DIR}/axmol/base/Logging.cpp" \
    "${ROOT_DIR}/3rdparty/fmt/src/format.cc" \
    "${BUILD_DIR}/doctest_main.cpp" \
    -o "${BUILD_DIR}/${OUTPUT_NAME}"

"${BUILD_DIR}/${OUTPUT_NAME}" \
    --test-suite='rhi/GpuResourceMonitor' \
    --reporters=console
