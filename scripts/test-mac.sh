#!/usr/bin/env zsh
# test-mac.sh — Build and test libx on macOS
#
# Usage:
#   scripts/test-mac.sh -t <openssl|mbedtls> [-j <jobs>] [-B <build-dir>] (--asan|--tsan)

set -euo pipefail

TLS_BACKEND="openssl"
JOBS=$(sysctl -n hw.ncpu 2>/dev/null || echo 4)
BUILD_DIR="build"
ASAN=0
TSAN=0
SANITIZER_FLAGS=""

while [[ $# -gt 0 ]]; do
  case "$1" in
    -t) TLS_BACKEND="$2"; shift 2 ;;
    -j) JOBS="$2"; shift 2 ;;
    -B) BUILD_DIR="$2"; shift 2 ;;
    --asan) ASAN=1; shift ;;
    --tsan) TSAN=1; shift ;;
    *) echo "Unknown option: $1"; exit 1 ;;
  esac
done

if [[ $ASAN -eq 1 && $TSAN -eq 1 ]]; then
  echo "error: --asan and --tsan are mutually exclusive (incompatible runtimes); use separate build dirs"
  exit 1
fi

# ── Homebrew dependency detection ───────────────────────────────────────
OPENSSL_ROOT=$(brew --prefix openssl 2>/dev/null || echo "")
MBEDTLS_ROOT=$(brew --prefix mbedtls 2>/dev/null || echo "")

CMAKE_EXTRA_FLAGS=("-DX_QUIC=${X_QUIC:-OFF}" "-DX_HTTP3=${X_HTTP3:-OFF}"
                   "-DX_WEBTRANSPORT=${X_WEBTRANSPORT:-OFF}" "-DX_TRACING=${X_TRACING:-OFF}")
if [[ -n "$OPENSSL_ROOT" ]]; then
  CMAKE_EXTRA_FLAGS+=("-DOPENSSL_ROOT_DIR=$OPENSSL_ROOT")
fi
if [[ -n "$MBEDTLS_ROOT" ]]; then
  CMAKE_EXTRA_FLAGS+=("-DMbedTLS_DIR=$MBEDTLS_ROOT")
fi

# ── Sanitizer configuration ─────────────────────────────────────────────
if [[ $ASAN -eq 1 ]]; then
  export ASAN_OPTIONS="halt_on_error=0:allocator_may_return_null=1"
  LSAN_SUPPRESSIONS="$(cd "$(dirname "$0")" && pwd)/lsan_suppressions.txt"
  if [[ -f "$LSAN_SUPPRESSIONS" ]]; then
    export LSAN_OPTIONS="suppressions=$LSAN_SUPPRESSIONS"
  fi
  SANITIZER_FLAGS="-fsanitize=address -fno-omit-frame-pointer"
elif [[ $TSAN -eq 1 ]]; then
  # TSan catches data races ASan cannot see (order/protocol races in the
  # sync primitives); the two runtimes are incompatible, hence the
  # separate --tsan lane. halt_on_error=1: fail the first race, clean CI signal.
  export TSAN_OPTIONS="halt_on_error=1:allocator_may_return_null=1"
  SANITIZER_FLAGS="-fsanitize=thread -fno-omit-frame-pointer -g"
fi
if [[ -n "$SANITIZER_FLAGS" ]]; then
  CMAKE_EXTRA_FLAGS+=("-DCMAKE_C_FLAGS=$SANITIZER_FLAGS" "-DCMAKE_CXX_FLAGS=$SANITIZER_FLAGS")
fi

# ── Build ───────────────────────────────────────────────────────────────
echo "=== Configuring (TLS: $TLS_BACKEND, jobs: $JOBS, C++${CMAKE_CXX_STANDARD:-20}) ==="
cmake -B "$BUILD_DIR" -DX_TLS_BACKEND="$TLS_BACKEND" -DCMAKE_CXX_STANDARD="${CMAKE_CXX_STANDARD:-20}" "${CMAKE_EXTRA_FLAGS[@]}"

echo "=== Building ==="
build_args=(--build "$BUILD_DIR" -j "$JOBS")
if [[ -n "${X_TEST_TARGET:-}" ]]; then
  build_args+=(--target "$X_TEST_TARGET")
fi
cmake "${build_args[@]}"

# ── Test ────────────────────────────────────────────────────────────────
echo "=== Testing ==="
# CI can combine filters such as "--no-tests=error -L ^xpp$". zsh keeps
# an unquoted scalar in one argument unless word splitting is requested.
cd "$BUILD_DIR"
ctest --output-on-failure ${=CTEST_ARGS:-}

echo "=== Done ==="
