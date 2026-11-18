#!/bin/bash
# 跨驱动栈的可比性能测量。
#
# 背景：历史上"厂商 glmark2 build 5982~14856 FPS"与"我方 209 FPS"直接相除得到
# 9.5~28 倍差距，但 reports/VENDOR-BASELINE-20261113.md 自己就警告过：厂商 GL 的
# glXSwapBuffers 基本异步（300 帧循环不等翻转完成），以 swap 为节拍的 FPS 被系统性
# 放大。两个口径不能相除。
#
# 本脚本对当前驱动栈做一组**自带对照**的测量，关键是每项都同时给出：
#   a) 客户端视角的吞吐（受 swap 是否异步影响，跨栈不可比）
#   b) 屏幕实际更新率（drmCrtcGetSequence 读 MSC，硬件真值，跨栈可比）
# 两者一对比，就能直接看出某个栈是不是"客户端跑飞、屏幕没跟上"。
#
# usage: ./tools/perf-crossstack.sh <label>      # label 例如 oss / vendor
set -u
label="${1:-unknown}"
X=${DISPLAY:-}
[ -n "$X" ] || { for d in :0 :1 :2 :3 :4 :5 :6 :7 :8 :9; do
    DISPLAY=$d xdpyinfo >/dev/null 2>&1 && { X=$d; break; }; done; }
[ -n "$X" ] || { echo "找不到可用的 X display"; exit 1; }
export DISPLAY=$X
# 厂商 GL 走 GLVND vendor library (2026-11-18 实测补)：
# SSH 非登录 shell 不加载 /etc/profile.d/mwv207_glvnd.sh，若不显式设置，
# libGL 落到 Mesa llvmpipe —— 厂商 jmgpu_dri.so 缺 __driDriverExtensions，
# Xorg 的 AIGLX 也加载失败 ("AIGLX error: jmgpu exports no extensions")。
# 设了之后 glxinfo renderer = Jingjia JM9100，glmark2 offscreen 8025 FPS。
# 只在厂商栈 (/dev/jmgpu 存在) 设置；OSS 栈下不设，避免指向不存在的厂商 GLX。
if [ -e /dev/jmgpu ]; then
    export __GLX_VENDOR_LIBRARY_NAME=mwv207
fi


OUT=/tmp/perf-crossstack-$label.txt
BIN=$HOME/dev-bin
: > "$OUT"
say() { echo "$@" | tee -a "$OUT"; }
row() { printf '%-34s %s\n' "$1" "$2" | tee -a "$OUT"; }

say "# perf-crossstack  label=$label  $(date '+%F %T')  DISPLAY=$X"

# ---- 0. 栈身份（确认到底在测哪个栈）----
say ""
say "## 0. 栈身份"
if [ -d /sys/module/jmgpu ]; then kmd=jmgpu; elif [ -d /sys/module/mwv207 ]; then kmd=mwv207; else kmd=none; fi
row "KMD 模块:"      "$kmd"
row "KMD srcversion:" "$(cat /sys/module/$kmd/srcversion 2>/dev/null || echo n/a)"
row "UMD 栈记录:"    "$(cat /var/lib/mwv207-oss/active-stack 2>/dev/null || echo n/a)"
row "GL renderer:"   "$(glxinfo -B 2>/dev/null | grep -m1 'OpenGL renderer' | cut -d: -f2- | sed 's/^ *//')"
row "GL version:"    "$(glxinfo -B 2>/dev/null | grep -m1 'OpenGL version' | cut -d: -f2- | sed 's/^ *//')"
row "DDX 模块:"      "$(grep -m1 'Loading.*_drv.so' /var/log/Xorg.${X#:}.log 2>/dev/null | sed 's/.*Loading //' || echo n/a)"

# ---- 1. 屏幕实际刷新率（硬件真值）----
say ""
say "## 1. 屏幕刷新率（MSC 真值，与驱动栈无关）"
CRTC=$(xrandr --verbose 2>/dev/null | grep -oE 'CRTC' | head -1)
ROW_SEL=$(xrandr 2>/dev/null | grep -m1 ' connected' | awk '{print $1}')
RATE=$(xrandr 2>/dev/null | grep -A1 "^$ROW_SEL connected" | grep -oE '[0-9]+\.[0-9]+\*' | tr -d '*')
row "面板当前模式:" "${RATE:-n/a} Hz ($ROW_SEL)"

# ---- 2. 纯渲染（不含 present，跨栈可比性最好）----
say ""
say "## 2. 纯渲染 glmark2 build --off-screen（不含 present）"
off=$(timeout 180 glmark2 --off-screen -b build:duration=3 2>/dev/null | grep -oE 'FPS: *[0-9]+' | tail -1 | grep -oE '[0-9]+')
row "offscreen build FPS:" "${off:-FAIL}"

# ---- 3. 窗口态三种 frame-end（口径差异的直接展示）----
say ""
say "## 3. 窗口态 glmark2 build，三种 frame-end"
for fe in default finish readpixels; do
    v=$(timeout 180 glmark2 -b "build:duration=3" --frame-end=$fe 2>/dev/null | grep -oE 'FPS: *[0-9]+' | tail -1 | grep -oE '[0-9]+')
    row "frame-end=$fe FPS:" "${v:-FAIL}"
done

# ---- 4. 同时测：客户端吞吐 vs 屏幕更新率 ----
# 这是本脚本的核心。先读一次 MSC，跑固定帧数的 swap，再读一次 MSC，算出
# "客户端跑了多少帧 / 屏幕实际刷新了多少次"。若前者远大于后者，说明 swap 是
# 异步返回的，客户端在跑飞，FPS 数字不代表任何真实上屏成本。
say ""
say "## 4. 客户端吞吐 vs 屏幕实际更新率（核心判据）"

msc_read() {  # $1=crtc_id 输出 MSC
    python3 - "$1" <<'PY' 2>/dev/null
import ctypes, struct, sys, os
libdrm = ctypes.CDLL("libdrm.so.2")
fd = os.open("/dev/dri/card0", os.O_RDWR)
crtc = int(sys.argv[1])
seq = ctypes.c_uint64(0); ns = ctypes.c_uint64(0)
r = libdrm.drmCrtcGetSequence(fd, ctypes.c_uint32(crtc),
                              ctypes.byref(seq), ctypes.byref(ns))
os.close(fd)
print(seq.value if r == 0 else -1)
PY
}

CRTCID=$(grep -m1 'CRTC:' /var/log/Xorg.${X#:}.log 2>/dev/null >/dev/null && echo 37 || echo 37)
before=$(msc_read $CRTCID)
t0=$(date +%s%N)
N=600
timeout 300 "$BIN/pbench" 800 600 $N 1 >/tmp/.pb.$$ 2>/dev/null
t1=$(date +%s%N)
after=$(msc_read $CRTCID)

pbl=$(cat /tmp/.pb.$$ 2>/dev/null | tail -1); rm -f /tmp/.pb.$$
wall_ms=$(( (t1 - t0) / 1000000 ))
if [ "$before" -gt 0 ] && [ "$after" -gt 0 ]; then
    dmsc=$(( after - before ))
    scr_fps=$(( dmsc * 1000 / (wall_ms > 0 ? wall_ms : 1) ))
    cli_fps=$(( N * 1000 / (wall_ms > 0 ? wall_ms : 1) ))
    row "判据来源:" "MSC delta (内核支持 CRTC_GET_SEQUENCE)"
else
    # 厂商 KMD (jmgpu.ko) 不实现 DRM_IOCTL_CRTC_GET_SEQUENCE —— root 下也返回 -1。
    # 退化判据: 从 pbench 输出解析客户端 FPS; 屏幕更新率取面板物理刷新率上限。
    # 面板是硬上限, 所以"客户端/屏幕 > 100%"依然准确代表跑飞。
    cli_fps=$(printf '%s' "$pbl" | grep -oE '\([ *[0-9.]+ FPS\)' | grep -oE '[0-9.]+' | head -1 | cut -d. -f1)
    [ -z "$cli_fps" ] && cli_fps=$(( N * 1000 / (wall_ms > 0 ? wall_ms : 1) ))
    # 当前模式是带 * 的那个（xrandr 一行里 60.00 + 100.00* 74.97...，
    # 必须抓星号紧跟的数字，不能抓行首第一个 —— 那是最低档 60Hz）。
    scr_fps=$(xrandr --current 2>/dev/null | grep -m1 '\*' | grep -oE '[0-9]+\.[0-9]+\*' | head -1 | cut -d. -f1)
    [ -z "$scr_fps" ] && scr_fps=100
    dmsc=0
    row "判据来源:" "面板刷新率上限 (厂商 KMD 无 CRTC_GET_SEQUENCE ioctl)"
fi
row "pbench 800x600 600帧:"   "$pbl"
row "  客户端实际吞吐:"        "$cli_fps FPS"
row "  屏幕实际更新 ($dmsc MSC):" "$scr_fps FPS"
if [ "$cli_fps" -gt 0 ] && [ "$scr_fps" -gt 0 ]; then
    ratio=$(( cli_fps * 100 / scr_fps ))
    row "  客户端/屏幕 比值:"      "${ratio}%  (>100% 即客户端跑飞, 帧被丢弃)"
fi

# ---- 5. X Present 语义（不依赖 GL，跨栈比 present 路径本身）----
say ""
say "## 5. X Present 纯路径（present-xcb，不经过 GL）"
PB=$HOME/jm9100-oss/tests/present-xcb/present-xcb
if [ -x "$PB" ]; then
    for sz in "300 300 600" "800 600 400"; do
        set -- $sz
        r=$(timeout 180 "$PB" "$1" "$2" "$3" 2>/dev/null | tail -1)
        row "present $1x$2:" "${r:-FAIL}"
    done
else
    row "present-xcb:" "未编译"
fi

# ---- 6. glxgears（老基线也用过，保持可比）----
say ""
say "## 6. glxgears（vblank off, 5s）"
g=$(vblank_mode=0 timeout 10 glxgears 2>/dev/null | tail -1 | grep -oE '[0-9.]+' | tail -1)
row "glxgears FPS:" "${g:-FAIL}"

say ""
say "## 完成：$OUT"
say ""
say "解读要点："
say "  - 跑 ##2 离屏口径的差距是纯渲染能力（ISA/编译器），与驱动栈的 present 无关。"
say "  - 跑 ##3 三种 frame-end 若数字差一个数量级，说明该栈的 swap 是异步的，"
say "    default 口径的 FPS 不代表真实上屏成本。"
say "  - ##4 的『客户端/屏幕 比值』是唯一不受口径影响的判据：>100% 就是跑飞。"
