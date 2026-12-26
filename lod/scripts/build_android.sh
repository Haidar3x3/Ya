#!/usr/bin/env bash
set -euo pipefail

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CMAKE="${CMAKE:-/tmp/toolchain/cmake-3.30.5-linux-x86_64/bin/cmake}"
NINJA="${NINJA:-/tmp/toolchain/bin/ninja}"
ANDROID_NDK="${ANDROID_NDK:-/tmp/toolchain/android-ndk-r27c}"
PRELOADER_DIR="${PRELOADER_DIR:-/tmp/research/preloader-android}"
BUILD_DIR="${BUILD_DIR:-${PROJECT_DIR}/build/android-arm64}"

if [[ ! -d "${ANDROID_NDK}" ]]; then
  echo "ERROR: ANDROID_NDK not found at ${ANDROID_NDK}" >&2
  exit 1
fi

EXTRA_ARGS=()
if [[ -d "${PRELOADER_DIR}" ]]; then
  EXTRA_ARGS+=("-DPRELOADER_ANDROID_DIR=${PRELOADER_DIR}" "-DBEDROCK_LOD_USE_PRELOADER=ON")
fi

echo "==> Configuring ARM64 (arm64-v8a) release build..."
"${CMAKE}" -S "${PROJECT_DIR}" -B "${BUILD_DIR}" \
  -G Ninja \
  -DCMAKE_MAKE_PROGRAM="${NINJA}" \
  -DCMAKE_TOOLCHAIN_FILE="${ANDROID_NDK}/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a \
  -DANDROID_PLATFORM=android-26 \
  -DANDROID_STL=c++_shared \
  -DCMAKE_BUILD_TYPE=Release \
  "${EXTRA_ARGS[@]}"

echo "==> Building libbedrock_lod.so & LeviLauncher .levipack..."
"${CMAKE}" --build "${BUILD_DIR}" --target bedrock_lod levi_package --parallel

echo "==> Build complete:"
ls -lh "${BUILD_DIR}/libbedrock_lod.so" "${BUILD_DIR}"/*.levipack
