#!/bin/bash
# JPEG 硬解宽度回归（JM9100 / mwv207 VA-API）
#
# 背景：硬件 JPEG 解码器的 MCU 列数是 ceil(w/128)*8，而码流里是 ceil(w/16)。
# 两者不等时硬件会按 128 像素的倍数推进行地址，stride 不够就整体斜移。
# 驱动现在做两件事（见 docs/HANDOVER-ZEROCOPY-PRESENT.md §11.43）：
#   1. 视频表面宽度按 128 像素对齐（mwv207_video_buffer.c）；
#   2. 码流在驱动里补到 ceil(w/128)*8 个 MCU 列（mwv207_dec_jpeg.c 的
#      jpeg_pad_ecs()），每个 MCU 行尾补若干个“全零 MCU”。
# 两者同时满足时，任意宽度都由硬件正确解出，不再回落软解。
#
# 本脚本验证三件事：
#   1. 每个宽度都真的走了硬解（没有 “resolution not supported”）；
#   2. 硬解输出接近全范围参考（PSNR ≥ 55，对齐/非对齐同一阈值）；
#   3. 关掉补零（MWV207_JPEG_NOPAD=1）后，非对齐宽度必须干净失败（0 字节），
#      不能出错图、也不能 TDR。
#
# 用法：tests/jpeg-width/check.sh [源图]
#   源图默认 ~/vp9-assets/t1080.jpg，需要 ffmpeg（含 vaapi）与 /dev/dri/renderD128
set -uo pipefail

SRC=${1:-$HOME/vp9-assets/t1080.jpg}
DEV=${VAAPI_DEVICE:-/dev/dri/renderD128}
WORK=${WORK:-/tmp/jpeg-width-check}
IFS=',' read -r -a WIDTHS <<< "${WIDTHS:-128,256,320,352,370,384,448,480,500,608,645,720,768,1366,1600,1920}"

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

ge() { python3 -c "import sys; sys.exit(0 if float('$1') >= float('$2') else 1)"; }

fail=0
printf '%-6s %-6s %-8s %-9s %-6s %s\n' w cols pad class psnr verdict
for w in "${WIDTHS[@]}"; do
   g="$WORK/g$w.jpg"; h="$WORK/h$w.raw"; f="$WORK/f$w.raw"; n="$WORK/n$w.raw"
   log="$WORK/e$w.log"; nlog="$WORK/n$w.log"
   ffmpeg -y -loglevel error -i "$SRC" -vf "scale=${w}:240" -q:v 2 -pix_fmt yuvj420p "$g" \
      || { echo "[FAIL] 生成 ${w} 失败"; fail=1; continue; }
   rm -f "$h" "$f" "$n"

   # 待测：硬解（补零由驱动内部完成，这里不需要任何环境变量）
   ffmpeg -y -loglevel warning -hwaccel vaapi -vaapi_device "$DEV" -i "$g" \
      -f rawvideo -pix_fmt nv12 "$h" 2>"$log"
   # 参考：全范围 NV12（硬件输出是全范围，软件默认不是，直接比会差 28 dB）
   ffmpeg -y -loglevel error -i "$g" -vf "scale=in_range=full:out_range=full" \
      -f rawvideo -pix_fmt nv12 "$f"

   cols=$(( (w + 15) / 16 ))
   pad=$(( ((w + 127) / 128) * 8 - cols ))
   if grep -q "resolution not supported" "$log"; then cls=fallback; else cls=hardware; fi
   p=$(psnr "$h" "$f")
   if [ "$cls" = hardware ] && ge "$p" 55; then
      verdict="ok"
   else
      verdict="FAIL(期望硬件解出, PSNR=$p)"; fail=1
   fi

   # 关掉补零：非对齐宽度必须干净失败（0 字节 + 明确的 sync 错误）
   if [ "$pad" -gt 0 ]; then
      MWV207_JPEG_NOPAD=1 ffmpeg -y -loglevel warning -hwaccel vaapi -vaapi_device "$DEV" \
         -i "$g" -f rawvideo -pix_fmt nv12 "$n" 2>"$nlog"
      sz=$(stat -c %s "$n" 2>/dev/null || echo 0)
      if [ "$sz" -eq 0 ] && grep -q "Failed to sync surface" "$nlog"; then
         verdict="$verdict,nopad=fail-clean"
      else
         verdict="$verdict,FAIL(关补零后 sz=$sz, 期望 0)"; fail=1
      fi
   fi
   printf '%-6s %-6s %-8s %-9s %-6s %s\n' "$w" "$cols" "$pad" "$cls" "$p" "$verdict"
done

if [ "$fail" = 0 ]; then echo "[PASS] 全部宽度符合预期"; else echo "[FAIL] 有宽度不符合预期"; fi
exit "$fail"
