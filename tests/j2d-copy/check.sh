#!/bin/bash
# tests/j2d-copy/check.sh —— 2D 引擎 fill/copy 回归
set -u
W="$(cd "$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")/../.." && pwd)"
T=${TMPDIR:-/tmp}/j2d-check
mkdir -p "$T"
fail=0
cc -O2 -I/usr/include/libdrm -I"$W/tools/j2d" -o "$T/j2d_selftest" \
   "$W/tests/j2d-copy/j2d_selftest.c" "$W/tools/j2d/mwv207_2d.c" -ldrm || exit 1
for sz in "64 64" "800 600" "1920 1080" "2560 1440"; do
  out=$(echo 666 | sudo -S -p "" "$T/j2d_selftest" $sz 2>&1)
  if echo "$out" | grep -q FAIL; then
    echo "[FAIL] $sz"; echo "$out" | sed "s/^/    /"; fail=1
  else
    echo "[ ok ] $sz  $(echo "$out" | tr "\n" " ")"
  fi
done
[ $fail -eq 0 ] && echo "[PASS] 2D fill/copy 全部尺寸通过" || echo "[FAIL] 有尺寸未通过"
exit $fail
