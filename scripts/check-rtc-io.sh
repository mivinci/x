#!/bin/sh
# Trace the first in-memory ICE / WebRTC exchange in a fresh Linux process.
set -eu

if [ "$#" -ne 1 ]; then
  echo "Usage: sh scripts/check-rtc-io.sh <cmake-build-directory>" >&2
  exit 2
fi

rtc_dir="$1/libx/x/rtc"
trace_file=$(mktemp "${TMPDIR:-/tmp}/xrtc-io.XXXXXXXX")
trap 'unlink "$trace_file"' EXIT

probe() {
  suite=$1
  scenario=$2
  for mode in cold prepared; do
    unset XRTC_TEST_PREPARE_PROVIDER
    if [ "$mode" = prepared ]; then
      export XRTC_TEST_PREPARE_PROVIDER=1
    fi
    strace -f -qq -o "$trace_file" -s 160 -e raw=read,getrandom \
      -e trace=%file,%network,read,write,getrandom,timerfd_create,timer_create,epoll_create1,epoll_ctl,io_uring_setup,clone,clone3 \
      "$rtc_dir/$suite" --gtest_filter="$scenario" --gtest_color=no --gtest_repeat=2 >/dev/null
    # Each run includes construction and destruction of both peers. Exclude
    # program loading, the host startup hook and the test runner's output.
    awk -v suite="$suite" -v mode="$mode" '
      /write\(1, .*RUN +\]/ { active = 1; ++run; entropy = files = other = 0; next }
      active && /write\(1, .*OK \]/ {
        active = 0
        ++completed
        print suite, mode, "run", run, "file calls", files, "entropy calls", entropy, "other", other
        next
      }
      active && /getrandom\(/ { ++entropy; next }
      active {
        if (/(openat2?|read|newfstatat|statx?|access)\(/ && !/O_WRONLY|O_RDWR/) {
          ++files
          if (mode == "cold" && run == 1) next
        } else ++other
        sub(/\(.*/, "", $0)
        print "Unexpected system call:", $0
        failed = 1
      }
      END { if (failed || run != 2 || completed != 2) exit 1 }
    ' "$trace_file"
  done
}

probe xice_test IceLink.SilentStunDoesNotBlockHostNomination
if [ -x "$rtc_dir/xrtc_test" ] || grep -q '^XRTC_BUILD_TESTS:BOOL=ON$' "$1/CMakeCache.txt"; then
  probe xrtc_test RtcPeer.TrickleDataAndOwnedMessages
fi
