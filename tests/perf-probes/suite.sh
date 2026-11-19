#!/bin/bash
# suite.sh — 一次性跑完整的分层性能矩阵, 供跨栈/跨版本对比
#
# 用法:
#   STACK=oss    ./suite.sh                 # 我方 OSS 栈(默认)
#   STACK=vendor ./suite.sh                 # 厂商栈(需要 __GLX_VENDOR_LIBRARY_NAME=mwv207)
#   STACK=vendor VENDOR_LIBDIR=/tmp/vgl/usr/lib/aarch64-linux-gnu ./suite.sh
#   OUT=/tmp/run.txt ./suite.sh             # 自定输出文件
#
# 说明:
# - 探针二进制统一放在 $BENCH (默认 ~/bench); 缺失时从 tests/perf-probes 现场编译。
# - 每支探针跑两遍, 结果追加写同一个文件, 便于取 min 与看抖动。
# - glmark2 两遍(窗口 800x600 / 全屏 1920x1080), 各自完整跑默认场景。

set -u
STACK=${STACK:-oss}
BENCH=${BENCH:-$HOME/bench}
SRC=${SRC:-$HOME/jm9100-oss/tests/perf-probes}
OUT=${OUT:-$BENCH/suite-$STACK-$(date +%Y%m%d-%H%M).txt}
PASSES=${PASSES:-1}
export DISPLAY=${DISPLAY:-:0}
[ -f "$HOME/.Xauthority" ] && export XAUTHORITY=${XAUTHORITY:-$HOME/.Xauthority}

case "$STACK" in
  vendor)
    export __GLX_VENDOR_LIBRARY_NAME=mwv207
    if [ -n "${VENDOR_LIBDIR:-}" ]; then
      export LD_LIBRARY_PATH="$VENDOR_LIBDIR:$VENDOR_LIBDIR/mwv207${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    fi
    ;;
  oss) unset __GLX_VENDOR_LIBRARY_NAME 2>/dev/null || true ;;
  *) echo "STACK must be oss|vendor" >&2; exit 2 ;;
esac

mkdir -p "$BENCH"
build() { # build <name> <libs...>
  local n=$1; shift
  [ -x "$BENCH/$n" ] && return 0
  echo "# build $n" >&2
  gcc -O2 -o "$BENCH/$n" "$SRC/$n.c" -lGL -lX11 -lm || echo "# build $n FAILED" >&2
}
for p in xzbench fillbench framebench sync1 readbench readsize bigread blitprobe; do
  build "$p"
done

exec > >(tee -a "$OUT") 2>&1
echo "# suite stack=$STACK at $(date -Is)"
echo "# kernel $(uname -r)"
echo "# oss srcversion  $(cat /sys/module/mwv207/srcversion 2>/dev/null || echo -)"
echo "# vendor srcversion $(cat /sys/module/jmgpu/srcversion 2>/dev/null || echo -)"
echo "# env __GLX_VENDOR_LIBRARY_NAME=${__GLX_VENDOR_LIBRARY_NAME:--} LD_LIBRARY_PATH=${LD_LIBRARY_PATH:--}"
echo

for pass in $(seq 1 "$PASSES"); do
  echo "########## pass $pass/$PASSES ##########"
  echo "===== renderer ====="
  timeout 60 "$BENCH/bigread" 64 64 1 | head -2
  echo; echo "===== xzbench ====="
  timeout 180 "$BENCH/xzbench" "$STACK"
  echo; echo "===== fillbench ====="
  timeout 120 "$BENCH/fillbench" 800 600 100
  timeout 120 "$BENCH/fillbench" 1920 1080 100
  echo; echo "===== framebench ====="
  timeout 120 "$BENCH/framebench" 800 600 20
  timeout 120 "$BENCH/framebench" 800 600 20 4
  echo; echo "===== sync1 ====="
  timeout 60 "$BENCH/sync1"
  echo; echo "===== readsize ====="
  timeout 120 "$BENCH/readsize" 800 600 10
  echo; echo "===== bigread ====="
  timeout 120 "$BENCH/bigread" 800 600 20
  timeout 120 "$BENCH/bigread" 1920 1080 20
  echo; echo "===== readbench ====="
  timeout 180 "$BENCH/readbench"
  echo; echo "===== glxgears ====="
  timeout 12 glxgears -geometry 800x600 2>/dev/null | grep "frames in" | tail -2
  timeout 12 glxgears -geometry 1920x1080 2>/dev/null | grep "frames in" | tail -2
  echo; echo "===== glmark2 windowed 800x600 ====="
  timeout 400 glmark2 --size 800x600 -b :duration=2 2>&1 | tail -38
  echo; echo "===== glmark2 fullscreen 1920x1080 ====="
  timeout 400 glmark2 --fullscreen -b :duration=2 2>&1 | tail -38
done
echo "# done $(date -Is)"
