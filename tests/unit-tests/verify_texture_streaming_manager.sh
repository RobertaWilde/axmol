#!/usr/bin/env bash

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="${TEXTURE_STREAMING_BUILD_DIR:-/tmp/axmol-texture-streaming-tests}"
SANITIZE="${TEXTURE_STREAMING_SANITIZE:-0}"

mkdir -p "${BUILD_DIR}"
cat > "${BUILD_DIR}/doctest_main.cpp" <<'EOF'
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"
EOF

SANITIZE_FLAGS=()
OUTPUT_NAME="TextureStreamingManagerTests"
if [[ "${SANITIZE}" == "1" || "${SANITIZE}" == "asan" ]]; then
    SANITIZE_FLAGS=(-fsanitize=address,undefined -fno-omit-frame-pointer)
    OUTPUT_NAME="TextureStreamingManagerTestsSan"
elif [[ "${SANITIZE}" == "thread" || "${SANITIZE}" == "tsan" ]]; then
    SANITIZE_FLAGS=(-fsanitize=thread -fno-omit-frame-pointer)
    OUTPUT_NAME="TextureStreamingManagerTestsThread"
fi

g++ -std=c++20 -O2 -g -Wall -Wextra -Wpedantic "${SANITIZE_FLAGS[@]}" \
    -I"${ROOT_DIR}" \
    -I"${ROOT_DIR}/3rdparty/doctest" \
    "${ROOT_DIR}/tests/unit-tests/Source/axmol/renderer/TextureStreamingManagerTests.cpp" \
    "${BUILD_DIR}/doctest_main.cpp" \
    -o "${BUILD_DIR}/${OUTPUT_NAME}" \
    -pthread

"${BUILD_DIR}/${OUTPUT_NAME}" \
    --test-suite='renderer/TextureStreamingManager' \
    --reporters=console
