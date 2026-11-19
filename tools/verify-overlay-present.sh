#!/bin/bash
# verify-overlay-present.sh —— 验证 mwv207oss DDX 的 WIN0 overlay 零拷贝 present 是否生效
#
# 背景见 docs/HANDOVER-ZEROCOPY-PRESENT.md §11。
# 用法: ./tools/verify-overlay-present.sh            # 全部检查（会起一个探针窗口）
#       ./tools/verify-overlay-present.sh --quick    # 只查 Xorg 状态与日志，不起探针
#
# 判定依据(自上而下逐级):
#   1. 当前 Xorg 加载的是 mwv207oss 驱动(而不是 modesetting)
#   2. Xorg 日志里有 "using overlay plane N for zero-copy present"（DDX 已枚举到 WIN0）
#   3. 起一个探针窗口并持续 swap，期间 /sys/kernel/debug/dri/N/state 里
#      该 overlay 平面必须挂上 CRTC 且带非零 framebuffer
#   4. 日志里没有 "failed to point the plane" / "disabling the zero-copy path"
#
# 关于第 3 条为什么不用耗时做判据(重要，2026-11-18 修正):
#   overlay 提交要等扫描完成，DRI3 双缓冲会把吞吐稳定锁在刷新率上 —— 实测恒为
#   10.000 ms/frame；而拷贝路径关掉 vsync 反而能跑到 0.309 ms/frame。用耗时判断
#   会得到与事实完全相反的结论(历史上就因此误判过两次)。唯一可靠的判据是
#   debugfs 里平面的 crtc/fb 字段。
set -u

REPO=$(cd "$(dirname "$0")/.." && pwd)
PROBE_DIR=$REPO/tests/overlay-probe
PROBE=$PROBE_DIR/overlay-probe
PASS=0
FAIL=0

ok()   { printf '[OK]   %s\n' "$*"; PASS=$((PASS+1)); }
bad()  { printf '[FAIL] %s\n' "$*"; FAIL=$((FAIL+1)); }
info() { printf '[INFO] %s\n' "$*"; }
die()  { printf '\n结果: PASS=%s FAIL=%s\n' "$PASS" "$((FAIL+1))"; exit 1; }

quick=false
[ "${1:-}" = "--quick" ] && quick=true

# ---------------------------------------------------------------------------
# 0. 环境：display 与日志路径
#
# lightdm 每次 restart 分配的 display 编号都会变（见过 :0 :2 :3 :4 :5 :6 :7），
# 所以不能假设 :0。Xorg 日志跟着 display 编号走（/var/log/Xorg.<n>.log，
# 注意那个点；写成 /var/log/Xorg<n>.log 是错的）。:0 是个例外，日志叫
# /var/log/Xorg.0.log，两种拼法此时一致。
# ---------------------------------------------------------------------------
DISPLAY_NUM=""
if [ -n "${DISPLAY:-}" ]; then
    DISPLAY_NUM=$DISPLAY
else
    cmd=$(pgrep -af 'Xorg -background' | head -1)
    [ -n "$cmd" ] && DISPLAY_NUM=$(printf '%s' "$cmd" | grep -oE ':[0-9]+' | head -1)
fi
LOG=${XORG_LOG:-}
if [ -z "$LOG" ] && [ -n "$DISPLAY_NUM" ]; then
    LOG=/var/log/Xorg.${DISPLAY_NUM#:}.log
fi
LOG=${LOG:-/var/log/Xorg.0.log}

echo "== 1. Xorg 状态 =="
pid=$(pgrep -x Xorg | head -1)
[ -z "$pid" ] && { bad "Xorg 没有运行"; die; }
info "Xorg pid=$pid 启动于 $(ps -o lstart= -p "$pid")"
info "display=${DISPLAY_NUM:-未知}  日志=$LOG"

# Xorg 日志与 debugfs 都只有 root 可读，但脚本本身必须以桌面用户身份跑
# （要用该用户的 DISPLAY 与 Xauthority），所以这里只借用 sudo 读文件。
# 三种提权方式依次尝试：
#   1. 已经是 root 或 sudo 免密
#   2. SUDO_ASKPASS 已配置（sudo -A）
#   3. 环境变量 SUDO_PASS 给了密码（sudo -S），用于自动化
asroot() {
    if [ "$(id -u)" = 0 ]; then "$@"; return $?; fi
    if sudo -n true 2>/dev/null; then sudo -n "$@"; return $?; fi
    if [ -n "${SUDO_ASKPASS:-}" ]; then sudo -A "$@"; return $?; fi
    if [ -n "${SUDO_PASS:-}" ]; then
        printf '%s\n' "$SUDO_PASS" | sudo -S -p '' "$@"; return $?
    fi
    return 1
}

readlog() {
    if [ -r "$LOG" ]; then cat "$LOG"; else asroot cat "$LOG" 2>/dev/null; fi
}
LOGTXT=$(readlog)
if [ -z "$LOGTXT" ]; then
    bad "读不到 $LOG（需要 root 权限读日志）"
    info "以桌面用户身份重跑，并让 sudo 能读到密码，任选其一："
    info "  sudo -v && $0 $*                     # 先刷新 sudo 时间戳"
    info "  SUDO_PASS=<密码> $0 $*               # 自动化场景"
    info "  SUDO_ASKPASS=/path/askpass $0 $*     # 图形/脚本式提权"
    die
fi

if printf '%s' "$LOGTXT" | grep -q 'mwv207oss'; then
    ok "日志里出现 mwv207oss（自有 DDX 已加载）"
    printf '%s' "$LOGTXT" | grep -m3 'mwv207oss' | sed 's/^/       /'
else
    bad "日志里没有 mwv207oss —— 仍在用系统 modesetting"
    info "检查 $REPO/tools/build-xddx.sh --status 与 10-mwv207-oss.conf"
fi

echo
echo "== 2. overlay plane 枚举 =="
PLANES=""
if printf '%s' "$LOGTXT" | grep -q 'using overlay plane'; then
    ok "DDX 已枚举到 WIN0 overlay 平面"
    printf '%s' "$LOGTXT" | grep -m4 'using overlay plane' | sed 's/^/       /'
    PLANES=$(printf '%s' "$LOGTXT" | sed -n 's/.*using overlay plane \([0-9]\+\).*/\1/p' | sort -u)
else
    bad "日志里没有 'using overlay plane' —— KMD 可能没注册 overlay 平面"
    if [ -r /sys/module/mwv207/parameters/overlay ]; then
        info "  /sys/module/mwv207/parameters/overlay = $(cat /sys/module/mwv207/parameters/overlay)"
        info "  需要 overlay=Y：sudo modprobe -r mwv207 && sudo modprobe mwv207 overlay=1"
    fi
fi

echo
echo "== 3. 熔断状态 =="
nfail=$(printf '%s' "$LOGTXT" | grep -c 'overlay: failed to point the plane')
nbrk=$(printf '%s' "$LOGTXT" | grep -c 'disabling the zero-copy path')
if [ "$nbrk" -gt 0 ]; then
    bad "零拷贝通路已熔断（$nbrk 次），说明 SetPlane 连续失败 3 次"
    printf '%s' "$LOGTXT" | grep 'overlay: SetPlane failed' | tail -3 | sed 's/^/       /'
    info "检查 /sys/kernel/debug/dri/*/state 里 overlay 平面是否被别的客户端占用"
elif [ "$nfail" -gt 0 ]; then
    info "历史上有 $nfail 次 SetPlane 失败但未熔断（可能是早期的窗口状态）"
else
    ok "没有熔断记录"
fi

if [ "$quick" = true ]; then
    echo; echo "结果: PASS=$PASS FAIL=$FAIL(quick 模式，未起探针)"
    [ "$FAIL" -eq 0 ] || exit 1
    exit 0
fi

# ---------------------------------------------------------------------------
# 4. 结构性验证：起探针，采样 debugfs
# ---------------------------------------------------------------------------
echo
echo "== 4. 结构性验证（探针窗口 + debugfs 采样） =="

if [ ! -x "$PROBE" ]; then
    info "编译 overlay-probe"
    cc -O2 -o "$PROBE" "$PROBE_DIR/overlay-probe.c" -lepoxy -lX11 2>/dev/null \
        || { bad "overlay-probe 编译失败（缺 libepoxy/X11 开发包？）"; die; }
fi

# 注意：debugfs 只有 root 能读，普通用户下 glob 本身就可能不展开，
# 所以这里用 asroot 列目录，不能依赖 shell 的 * 展开。
DEBUGFS=${DEBUGFS:-}
if [ -z "$DEBUGFS" ]; then
    for n in 0 1 2 3; do
        f=/sys/kernel/debug/dri/$n/state
        if [ -n "$(asroot cat "$f" 2>/dev/null | head -1)" ]; then
            DEBUGFS=$f
            break
        fi
    done
fi
if [ -z "$DEBUGFS" ]; then
    bad "读不到 /sys/kernel/debug/dri/N/state"
    info "需要 root；并确认 debugfs 已挂载：mount | grep debugfs"
    die
fi
info "debugfs=$DEBUGFS"
info "overlay plane（来自日志）: ${PLANES:-未知}"

readstate() { asroot cat "$DEBUGFS" 2>/dev/null; }

# 抽某颗平面的一段状态（从 "plane[N]:" 到下一个 "plane[" 之前）。
# 注意用 index() 做字面量匹配，不能写成 $0 ~ "^plane[35]:" —— 方括号在正则里
# 是字符类，那样写只会匹配 "plane3:" 与 "plane5:"，永远匹配不到字面量。
plane_block() {
    readstate | awk -v id="plane[$1]:" '
        index($0, id) == 1 { on=1; print; next }
        on && index($0, "plane[") == 1 { exit }
        on { print }
    '
}

run_probe() {
    local first=1 hit=""
    DISPLAY="$DISPLAY_NUM" setsid "$PROBE" 800 600 3000 >/tmp/overlay-probe.out 2>&1 &
    local ppid_=$!
    # 采样窗口：探针预热后 plane 才会挂上，给它最多 12 秒
    for _ in $(seq 1 24); do
        sleep 0.5
        for p in $PLANES; do
            blk=$(plane_block "$p")
            [ -z "$blk" ] && continue
            if printf '%s' "$blk" | grep -qE 'crtc=crtc_' \
               && ! printf '%s' "$blk" | grep -q 'crtc=(null)' \
               && printf '%s' "$blk" | grep -qE '^[[:space:]]*fb=[1-9]'; then
                hit=$p
                # 打印到 stderr：这个函数的 stdout 被 $(run_probe) 捕获着。
                printf '%s\n' "$blk" | head -8 | sed 's/^/       /' >&2
                break 2
            fi
        done
    done
    kill $ppid_ 2>/dev/null
    wait $ppid_ 2>/dev/null
    printf '%s' "$hit"
}

run_probe_retry() {
    local h="" a
    for a in 1 2 3; do
        h=$(run_probe)
        [ -n "$h" ] && break
        info "第 $a 次探针未命中 overlay，重试..."
    done
    printf "%s" "$h"
}

hit=$(run_probe_retry)
if [ -n "$hit" ]; then
    ok "overlay plane $hit 已挂上 CRTC 并持有非零 framebuffer —— 零拷贝通路生效"
else
    bad "overlay 平面始终是 crtc=(null)/fb=0 —— 探针窗口没有走零拷贝"
    info "探针输出: $(head -2 /tmp/overlay-probe.out 2>/dev/null | tr '\n' ' ')"
    info "看日志里的拒绝原因:"
    printf '%s' "$(readlog)" | grep 'overlay: not used' | tail -4 | sed 's/^/       /'
    info "常见原因: 窗口被遮挡(bit10)、缓冲非 64 字节对齐(bit12)、缓冲非线性(bit13)"
fi

echo
echo "== 5. 参考数据（不作判定） =="
if command -v glmark2 >/dev/null && [ -n "$DISPLAY_NUM" ]; then
    fps=$(vblank_mode=0 DISPLAY="$DISPLAY_NUM" glmark2 -b build:duration=3 2>/dev/null \
          | sed -n 's/.*glmark2 Score: *\([0-9]*\).*/\1/p' | tail -1)
    [ -n "$fps" ] && info "glmark2 build: ${fps} FPS"
fi
info "注意: overlay 生效后 glmark2/glxgears 会被锁在面板刷新率上（实测 100Hz 面板"
info "      恒定 ~100 FPS，加不加 vblank_mode=0 都一样），因为 overlay 提交要等扫描"
info "      完成。这个数字变低不代表变慢，拷贝路径下那个 2000+ FPS 是没同步到扫描的"
info "      结果。所以 ms/frame 与 FPS 都不能用来判断 overlay 是否生效。"
info "      正确的判据是上面第 4 项：debugfs 里平面是否挂上 CRTC。"

echo
echo "结果: PASS=$PASS FAIL=$FAIL"
[ "$FAIL" -eq 0 ] || exit 1
