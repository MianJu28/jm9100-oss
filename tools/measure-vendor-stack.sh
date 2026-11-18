#!/bin/bash
# 在厂商栈上跑同口径性能测量。
#
# 前置条件（危险操作，必须由人手动执行，见 MEMORY 里的约定）：
#   sudo STACK_WD_TIMEOUT=1800 ./switch-mwv207.sh stack vendor
#
# 为什么需要这个脚本：stack vendor 的应用阶段刻意**不启动桌面**
# （switch-mwv207.sh 的 stack_apply_stage 里 vendor 分支打完 "桌面保持停止"
#  就 return 了），而所有 GL 探针都需要一个 X display。所以这里负责在厂商栈
# 下把 lightdm 拉起来、等到 X 可用、确认 GL 真的走的是厂商 UMD（不是 Mesa），
# 然后再调 tools/perf-crossstack.sh vendor。
#
# 用法: ./tools/measure-vendor-stack.sh
set -u
cd "$(dirname "$0")/.." || exit 1

say() { echo "$@"; }

# ---- 1. 确认当前确实是厂商栈 ----
if [ ! -d /sys/module/jmgpu ]; then
    say "[错误] /sys/module/jmgpu 不存在 —— 当前不在厂商栈。"
    say "       请先手动执行: sudo STACK_WD_TIMEOUT=1800 ./switch-mwv207.sh stack vendor"
    exit 1
fi
if [ -d /sys/module/mwv207 ]; then
    say "[错误] mwv207 与 jmgpu 同时加载，状态不干净。请先 stack oss 再重试。"
    exit 1
fi
say "[ok] 厂商 KMD 已加载: jmgpu srcversion=$(cat /sys/module/jmgpu/srcversion 2>/dev/null || echo '?')"

# ---- 2. 厂商 DDX 与 OutputClass 是否就位 ----
VDDX=/usr/lib/xorg/modules/drivers/mwv207_drv.so
[ -f "$VDDX" ] || { say "[错误] 找不到厂商 DDX $VDDX"; exit 1; }
say "[ok] 厂商 DDX: $VDDX"
if [ -f /usr/share/X11/xorg.conf.d/10-mwv207-oss.conf ]; then
    say "[注意] 10-mwv207-oss.conf 仍在。它 MatchDriver \"mwv207\"，jmgpu 加载时不会匹配，"
    say "       理论上无影响；若 X 起不来可临时移走该文件。"
fi

# ---- 3. 起桌面 ----
if systemctl is-active --quiet lightdm; then
    say "[ok] lightdm 已在运行"
else
    say "启动 lightdm（厂商栈下需要桌面才能测 GL）..."
    systemctl start lightdm || { say "[错误] lightdm 启动失败"; exit 1; }
fi

# ---- 4. 等 X 可用 ----
D=""
for i in $(seq 60); do
    for c in :0 :1 :2 :3 :4 :5 :6 :7 :8 :9; do
        if DISPLAY=$c XAUTHORITY=/home/admin/.Xauthority xdpyinfo >/dev/null 2>&1; then
            D=$c; break 2
        fi
    done
    sleep 2
done
[ -n "$D" ] || { say "[错误] 120s 内没有可用的 X display，厂商 DDX 可能起不来。"; say "       请看: sudo tail -50 /var/log/Xorg*.log"; exit 1; }
export DISPLAY=$D
export XAUTHORITY=/home/admin/.Xauthority
# 厂商 GL 走 GLVND vendor library (2026-11-18 实测补)：
# SSH 非登录 shell 不加载 /etc/profile.d/mwv207_glvnd.sh，若不显式设置，
# libGL 落到 Mesa llvmpipe —— 厂商 jmgpu_dri.so 缺 __driDriverExtensions，
# Xorg 的 AIGLX 也加载失败 ("AIGLX error: jmgpu exports no extensions")。
# 设了之后 glxinfo renderer = Jingjia JM9100，glmark2 offscreen 8025 FPS。
# 只在厂商栈 (/dev/jmgpu 存在) 设置；OSS 栈下不设，避免指向不存在的厂商 GLX。
if [ -e /dev/jmgpu ]; then
    export __GLX_VENDOR_LIBRARY_NAME=mwv207
fi

say "[ok] X 在 $D"

# ---- 5. 确认 GL 真的走厂商 UMD ----
REND=$(glxinfo -B 2>/dev/null | grep -m1 'OpenGL renderer' | cut -d: -f2- | sed 's/^ *//')
VER=$(glxinfo -B 2>/dev/null | grep -m1 'OpenGL version' | cut -d: -f2- | sed 's/^ *//')
say "     GL renderer: $REND"
say "     GL version : $VER"
case "$REND$VER" in
    *Mesa*) say "[警告] renderer/version 里出现 Mesa —— 可能没有真正切到厂商 UMD！"
            say "       此时测出来的不是厂商栈，结果无效。" ;;
    *)      say "[ok] 未见 Mesa 字样，应为厂商 UMD" ;;
esac

# ---- 6. 跑同口径套件 ----
say ""
say "==== 开始测量（约 3-5 分钟）===="
./tools/perf-crossstack.sh vendor

say ""
say "==== 测量结束 ===="
say "结果: /tmp/perf-crossstack-vendor.txt"
say ""
say "跑完请手动切回开源栈:"
say "  sudo ./switch-mwv207.sh stack oss"
