#!/bin/sh
# Exercise the release from a relocated prefix outside the producer's build tree.
set -eu

if [ "$#" -ne 1 ]; then
  echo "Usage: sh scripts/test-packages.sh build/packages/xpp-<version>.tar.gz" >&2
  exit 2
fi
name=${1##*/}
case "$name" in
  xpp-[0-9]*.tar.gz) ;;
  *) echo "Unexpected SDK archive: $name" >&2; exit 2 ;;
esac

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
prefix="$work/moved SDK"
tar -xzf "$1" -C "$work"
mv "$work/${name%.tar.gz}" "$prefix"
cmake -S cmake/consumer -B "$work/build" -G Ninja "-DX_PREFIX=$prefix"
cmake --build "$work/build"
cmake -E chdir "$work/build" ctest --output-on-failure
