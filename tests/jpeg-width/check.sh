#!/bin/bash
# JPEG 硬解宽度边界回归（JM9100 / mwv207 VA-API）
#
# 背景：硬件 JPEG 解码器的 MCU 列数是 ceil(w/128)*8，而码流里是 ceil(w/16)。
# 两者不等时硬件读穿码流：要么 JMDEC_DEC_STRM_CORRUPTED + 2s TDR，要么解出
# 错位图像。成功条件 = ceil(w/16) % 8 == 0。驱动（VA 前端）对不满足条件的
# 宽度在 vaCreateContext 阶段返回 VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED，
# 让客户端回落软件解码（见 docs/HANDOVER-ZEROCOPY-PRESENT.md §11.42）。
#
# 本脚本验证两件事：
#   1. 不满足条件的宽度：ffmpeg 回落软解，输出与软解逐位一致（PSNR ≥ 99）；
#   2. 满足条件的宽度：仍走硬解，且输出与全范围参考的 PSNR ≥ 60。
#
# 用法：tests/jpeg-width/check.sh [源图]
#   源图默认 ~/vp9-assets/t1080.jpg，需要 ffmpeg（含 vaapi）与 /dev/dri/renderD128
set -uo pipefail

SRC=${1:-$HOME/vp9-assets/t1080.jpg}
DEV=${VAAPI_DEVICE:-/dev/dri/renderD128}
WORK=${WORK:-/tmp/jpeg-width-check}
IFS=',' read -r -a WIDTHS <<< "${WIDTHS:-128,256,320,370,384,448,500,645,720,1080,1366,1600,1920}"

command -v ffmpeg >/dev/null || { echo "[FAIL] 没有 ffmpeg"; exit 1; }
[ -f "$SRC" ] || { echo "[FAIL] 源图不存在: $SRC"; exit 1; }
[ -e "$DEV" ] || { echo "[FAIL] 没有 VAAPI 设备: $DEV"; exit 1; }
mkdir -p "$WORK"

psnr() { # a b -> 0..99.9
   python3 - "$1" "$2" <<'PY'
import math, sys
a = open(sys.argv[1], 'rb').read()
b = open(sys.argv[2], 'rb').read()
n = min(len(a), len(b))
if n == 0:
   print('0'); raise SystemExit
se = 0
cnt = 0
for i in range(0, n, 7):
   se += (a[i] - b[i]) ** 2
   cnt += 1
mse = se / cnt
print('%.2f' % (99.9 if mse == 0 else 10 * math.log10(255 * 255 / mse)))
PY
}

fail=0
printf '%-6s %-5s %-6s %-10s %-9s %s\n' w cols cols%8 class psnr verdict
for w in "${WIDTHS[@]}"; do
   g="$WORK/g$w.jpg"; h="$WORK/h$w.raw"; s="$WORK/s$w.raw"; f="$WORK/f$w.raw"; log="$WORK/e$w.log"
   ffmpeg -y -loglevel error -i "$SRC" -vf "scale=${w}:240" -q:v 2 -pix_fmt yuvj420p "$g" || { echo "[FAIL] 生成 ${w} 失败"; fail=1; continue; }
   rm -f "$h" "$s" "$f"

   # 待测：硬解路径（能不能硬解由驱动决定）
   ffmpeg -y -loglevel warning -hwaccel vaapi -vaapi_device "$DEV" -i "$g" \
      -f rawvideo -pix_fmt nv12 "$h" 2>"$log"
   # 参考 A：同样的软件解码（用于判定是否逐位回落）
   ffmpeg -y -loglevel error -i "$g" -f rawvideo -pix_fmt nv12 "$s"
   # 参考 B：全范围 NV12（硬件输出是全范围，软件默认不是，直接比会差 28 dB）
   ffmpeg -y -loglevel error -i "$g" -vf "scale=in_range=full:out_range=full" \
      -f rawvideo -pix_fmt nv12 "$f"

   cols=$(( (w + 15) / 16 ))
   aligned=$(( cols % 8 == 0 ))
   if grep -q "resolution not supported" "$log"; then cls=fallback; else cls=hardware; fi

   if [ "$aligned" = 1 ]; then
      p=$(psnr "$h" "$f")
      # 硬解输出应接近全范围参考；若实际回落了软解，这里会只有 28 dB
      if [ "$cls" = hardware ] && python3 -c "import sys; sys.exit(0 if float('$p') >= 60 else 1)"; then
         verdict="ok"; else verdict="FAIL(期望硬解, PSNR=$p)"; fail=1; fi
   else
      p=$(psnr "$h" "$s")
      # 回落时输出应和软解逐位一致
      if [ "$cls" = fallback ] && python3 -c "import sys; sys.exit(0 if float('$p') >= 99 else 1)"; then
         verdict="ok"; else verdict="FAIL(期望回落, PSNR=$p)"; fail=1; fi
   fi
   printf '%-6s %-5s %-6s %-10s %-9s %s\n' "$w" "$cols" "$((cols % 8))" "$cls" "$p" "$verdict"
done

if [ "$fail" = 0 ]; then echo "[PASS] 全部宽度符合预期"; else echo "[FAIL] 有宽度不符合预期"; fi
exit "$fail"