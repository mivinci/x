#!/bin/sh
# Run on Linux after building the native BitTorrent and uTP tests.
set -eu

if [ "$#" -ne 1 ]; then
  echo "Usage: sh scripts/check-bt-io.sh <cmake-build-directory>" >&2
  exit 2
fi

trace=$(mktemp "${TMPDIR:-/tmp}/xbt-io.XXXXXXXX")
trap 'unlink "$trace"' EXIT

check() {
  program=$1
  shift
  strace -f -qq -s 160 -o "$trace" -e raw=read,getrandom \
    -e trace=%file,%network,read,write,getrandom,timerfd_create,timer_create,epoll_create1,epoll_ctl,io_uring_setup,clone,clone3 \
    "$program" "$@" >/dev/null
  # The C host initializes its provider before RUN. Google Test repeats
  # the same exchange so that the second invocation has a warm provider.
  awk -v name="$program" '
    /write\(1, .*RUN +\]/ { active = 1; ++runs; next }
    active && /write\(1, .*OK \]/ { active = 0; ++completed; next }
    active && (runs == 2 || name !~ /xbt_test$/) {
      sub(/\(.*/, "", $0)
      print name, "unexpected system call", $0
      failed = 1
    }
    END {
      if (failed || runs != 2 || completed != 2) exit 1
      print name, "passed"
    }
  ' "$trace"
}

check "$1/libx/x/bt/xbt_host_test"
check "$1/libx/x/bt/xbt_test" --gtest_filter=BtSession.V2AndHybridVerifyBeforePublication \
  --gtest_color=no --gtest_repeat=2
if [ -x "$1/libx/x/utp/xutp_test" ]; then
  check "$1/libx/x/utp/xutp_test" --gtest_filter=Utp.ReorderingSelectiveAckLossAndWrap \
    --gtest_color=no --gtest_repeat=2
fi
