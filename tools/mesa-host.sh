#!/bin/bash
# =============================================================================
# mesa-host.sh —— 上游 Mesa 构建宿主的唯一知识入口
#
# 为什么有它
#   mwv207 UMD 不是独立工程：drivers/mwv207 与 winsys/mwv207 必须以软链形式挂进
#   一棵 Mesa 24.1.2 源码树，meson 才能把驱动编进 libGL/libEGL/libmwv207_dri.so。
#   这棵"宿主树"原本写死在 tools/build-umd.sh、tools/make-payload.sh、
#   tests/run-full-regression.sh 里（ref/oh-mesa/User_source_code/mesa-24.1.2）。
#   但 ref/ 是第三方参考材料（.gitignore 整目录忽略、随时可被清理、约 3GB），
#   不该成为构建入口的硬依赖。于是"宿主在哪、链接对不对、构建目录在哪"
#   集中到这一处，其它脚本只问它。
#
# 宿主解析顺序（先到先得；相对路径按仓库根解析）
#   1) 环境变量 MESA_HOST
#   2) tools/mesa-host.conf 里的 MESA_HOST=...
#   3) mesa-host/mesa-24.1.2                     ← `mesa-host.sh adopt` 的产出（推荐）
#   4) ref/oh-mesa/User_source_code/mesa-24.1.2  ← 旧位置，仅兼容，会提示迁移
#   构建目录：MESA_BUILD → 配置 → <宿主>/build-full
#   glvnd 树：MESA_GLVND_BUILD → 配置 → <宿主>/build-glvnd
#
# 用法
#   tools/mesa-host.sh path | build | glvnd   只打印解析结果（给脚本用）
#   tools/mesa-host.sh status                 宿主 / 构建树 / 链接 / 版本戳摘要
#   tools/mesa-host.sh link                   确保 src/gallium/{drivers,winsys}/mwv207 软链正确
#   tools/mesa-host.sh check                  link + FIX 标记 + VA 前端无残留改动
#   tools/mesa-host.sh adopt [--from DIR]     在 mesa-host/ 下立一份独立宿主（只拷源码）
#   source tools/mesa-host.sh                 只加载函数（build-umd.sh 等复用）
# =============================================================================
set -euo pipefail

_MH_W="$(cd "$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")/.." && pwd)"
_MH_OURS="$_MH_W/src/mwv207-umd"
_MH_CONF="$_MH_W/tools/mesa-host.conf"
_MH_DEFAULT="$_MH_W/mesa-host/mesa-24.1.2"
_MH_LEGACY="$_MH_W/ref/oh-mesa/User_source_code/mesa-24.1.2"

mh_die()  { echo "错误: $*" >&2; exit 1; }
mh_info() { echo "[ OK ] $*"; }
mh_warn() { echo "[WARN] $*" >&2; }

# 配置文件是 KEY=VALUE 纯文本；用 sed 读而不是 source，免得执行任意代码
mh_conf() {
   local key=$1 v
   [ -f "$_MH_CONF" ] || return 0
   v=$(sed -n "s/^[[:space:]]*${key}[[:space:]]*=[[:space:]]*//p" "$_MH_CONF" | tail -1)
   v=${v%$'\r'}
   v=$(printf '%s' "$v" | sed -e 's/[[:space:]]*$//' -e 's/^"//' -e 's/"$//')
   printf '%s\n' "$v"
}

# 宿主来自哪里：env / conf / default / legacy（只给 status 用，避免每次调用都刷警告）
mh_host_origin() {
   if [ -n "${MESA_HOST:-}" ]; then echo "环境变量 MESA_HOST"; return; fi
   if [ -n "$(mh_conf MESA_HOST)" ]; then echo "配置文件 $(basename "$_MH_CONF")"; return; fi
   if [ -f "$_MH_DEFAULT/meson.build" ]; then echo "仓库内 mesa-host/"; return; fi
   if [ -f "$_MH_LEGACY/meson.build" ]; then echo "旧位置 ref/oh-mesa（第三方参考材料，建议 adopt 迁移）"; return; fi
   echo "（未找到）"
}

mh_abs() { case "$1" in /*) printf '%s\n' "$1" ;; *) printf '%s\n' "$_MH_W/$1" ;; esac; }

mh_host() {
   local d="${MESA_HOST:-}"
   [ -n "$d" ] || d=$(mh_conf MESA_HOST)
   if [ -z "$d" ] && [ -f "$_MH_DEFAULT/meson.build" ]; then
      d="$_MH_DEFAULT"
   fi
   if [ -z "$d" ] && [ -f "$_MH_LEGACY/meson.build" ]; then
      d="$_MH_LEGACY"
   fi
   [ -n "$d" ] || mh_die "找不到 Mesa 宿主树。设 MESA_HOST=<树>、写 tools/mesa-host.conf，或 tools/mesa-host.sh adopt --from <树>"
   d=$(mh_abs "$d")
   [ -f "$d/meson.build" ] || mh_die "不是 Mesa 源码树（缺 meson.build）：$d"
   printf '%s\n' "$d"
}

mh_build() {
   local b="${MESA_BUILD:-}"
   [ -n "$b" ] || b=$(mh_conf MESA_BUILD)
   [ -n "$b" ] || b="$(mh_host)/build-full"
   mh_abs "$b"
}

mh_glvnd_build() {
   local b="${MESA_GLVND_BUILD:-}"
   [ -n "$b" ] || b=$(mh_conf MESA_GLVND_BUILD)
   [ -n "$b" ] || b="$(mh_host)/build-glvnd"
   mh_abs "$b"
}

mh_link() {
   local host fixed=0 pair dst src
   host=$(mh_host)
   for pair in "drivers/mwv207" "winsys/mwv207"; do
      dst="$host/src/gallium/$pair"
      src="$_MH_OURS/$pair"
      [ -d "$src" ] || mh_die "找不到我们的源码：$src"
      if [ -L "$dst" ] && [ "$(readlink -f "$dst")" = "$(readlink -f "$src")" ]; then
         continue
      fi
      if [ -e "$dst" ] && [ ! -L "$dst" ]; then
         # 上游树里是真实目录：先确认它不是我们改过的那份，再替换
         if grep -rqs 'FIX(jm9100-oss)' "$dst"; then
            mh_die "$dst 是含我们改动的真实目录，请先人工比对再搬"
         fi
         echo "  备份上游原始目录: $dst.orig"
         mv "$dst" "$dst.orig"
      fi
      ln -sfn "$(realpath --relative-to="$(dirname "$dst")" "$src")" "$dst"
      mh_info "已链接 $pair"
      fixed=1
   done
   [ "$fixed" = 0 ] && mh_info "链接均正确"
   return 0
}

mh_check() {
   local host n f
   host=$(mh_host)
   for pair in "drivers/mwv207" "winsys/mwv207"; do
      local dst="$host/src/gallium/$pair"
      [ -L "$dst" ] || mh_die "$dst 不是符号链接（构建会用到错误代码）"
      [ -d "$dst/" ] || mh_die "$dst 断链"
   done
   # FIX 标记必须出现在构建路径上，否则编译的不是我们的代码
   n=$(grep -rl 'FIX(jm9100-oss)' "$host/src/gallium/drivers/mwv207" 2>/dev/null | wc -l)
   [ "$n" -gt 0 ] || mh_die "构建路径上看不到 FIX(jm9100-oss) 标记，源码可能不是我们的"
   mh_info "构建路径校验通过（含 FIX 标记的文件: $n）"

   # 曾经要给 Mesa 前端打一支 VA 补丁：vaCreateContext 拒绝 MCU 列数不满足 8 对齐
   # 的 JPEG 宽度（docs §11.42）。驱动侧改成"码流补零 MCU"后（docs §11.43），
   # 前端不需要任何改动 —— 反过来，残留的拒绝会让新能力永远用不上。故反查。
   f="$host/src/gallium/frontends/va/context.c"
   [ -f "$f" ] || mh_die "找不到 VA 前端源码：$f"
   if grep -qF "MWV207 的 JPEG 硬解只认" "$f"; then
      mh_die "宿主树的 VA 前端还留着旧的 JPEG 宽度拒绝（docs §11.43 已撤销）：先 cd $host && git checkout -- src/gallium/frontends/va/context.c"
   fi
   mh_info "VA 前端无残留改动（JPEG 宽度拒绝已撤销）"
}

mh_status() {
   local host build glvnd lib stamp pair dst
   host=$(mh_host)
   build=$(mh_build)
   glvnd=$(mh_glvnd_build)
   echo "宿主树  : $host"
   echo "宿主来源: $(mh_host_origin)"
   echo "构建树  : $build $([ -d "$build" ] && echo '(存在)' || echo '(缺失：需 meson setup)')"
   echo "glvnd树 : $glvnd $([ -d "$glvnd" ] && echo '(存在)' || echo '(缺失)')"
   for pair in "drivers/mwv207" "winsys/mwv207"; do
      dst="$host/src/gallium/$pair"
      if [ -L "$dst" ] && [ -d "$dst/" ]; then
         echo "链接    : $pair -> $(readlink "$dst")"
      elif [ -e "$dst" ]; then
         echo "链接    : $pair 是真实目录（上游原始代码）"
      else
         echo "链接    : $pair 缺失（跑 link 修复）"
      fi
   done
   lib="$build/src/glx/libGL_mwv207.so.1.2.0"
   [ -f "$lib" ] || lib="$build/src/glx/libGL.so.1.2.0"
   stamp=$([ -f "$lib" ] && strings "$lib" | grep -oE '24\.1\.2 \(git-[0-9a-f]+\)' | head -1 || true)
   echo "版本戳  : ${stamp:-（构建树里还没有 libGL）}"
}

# 在 mesa-host/ 下立一份独立宿主：只拷源码（~130MB），不拷 build-*/ 与 .git/
mh_adopt() {
   local from="" dst="$_MH_DEFAULT" opts
   while [ $# -gt 0 ]; do
      case "$1" in
         --from) [ $# -ge 2 ] || mh_die "--from 需要参数"; from=$2; shift 2 ;;
         --from=*) from=${1#--from=}; shift ;;
         *) mh_die "adopt: 未知参数 $1" ;;
      esac
   done
   if [ -z "$from" ]; then from=$(mh_host) || true; fi
   [ -n "$from" ] || mh_die "adopt 需要源树：--from <Mesa 24.1.2 树>"
   from=$(mh_abs "$from")
   [ -f "$from/meson.build" ] || mh_die "源树不是 Mesa 源码树：$from"
   if [ -f "$dst/meson.build" ]; then
      mh_info "目标已存在，只校验链接：$dst"
   else
      mh_warn "复制源码到 $dst（排除 build-*/ 与 .git/）"
      mkdir -p "$dst"
      if command -v rsync >/dev/null 2>&1; then
         rsync -a --exclude 'build-*' --exclude '.git/' "$from/" "$dst/"
      else
         tar -C "$from" -cf - --exclude='build-*' --exclude='.git' . | tar -C "$dst" -xf -
      fi
      mh_info "源码已就位"
   fi
   MESA_HOST="$dst" mh_link

   opts="$from/build-full/meson-info/intro-buildoptions.json"
   if [ -f "$opts" ]; then
      python3 - "$opts" "$(dirname "$dst")/meson-args.txt" <<'PY'
import json, shlex, sys
src, out = sys.argv[1], sys.argv[2]
args, seen = [], set()
for o in json.load(open(src)):
    # section=user 才是 Mesa 自己的 174 个选项里的工程选项；core 是 meson 内建项
    # （install_umask 之类不能原样回放：它是八进制字符串，introspect 给的是十进制整数）
    if o.get("section") != "user":
        continue
    v = o.get("value")
    name = o["name"]
    if v is None or v == "auto":
        continue
    if isinstance(v, bool):
        s = "true" if v else "false"
    elif isinstance(v, list):
        # meson CLI 不接受 -Dx=[]，空数组要写成 -Dx=（留空即空列表）
        s = ",".join(map(str, v))
    else:
        s = str(v)
        if s == "":
            continue
    seen.add(name)
    args.append(shlex.quote("-D%s=%s" % (name, s)))
# buildtype 是 core 项，但决定了 -O 级别，单独补回（mesa 默认即 debugoptimized）
args.insert(0, shlex.quote("-Dbuildtype=debugoptimized"))
open(out, "w").write(" ".join(args) + "\n")
PY
      mh_info "meson 参数已生成：$(dirname "$dst")/meson-args.txt"
      cat <<EOF

下一步（一次）：
  cd $_MH_W
  meson setup $(dirname "$dst")/build-full "$dst" \$(cat $(dirname "$dst")/meson-args.txt)
  ninja -C $(dirname "$dst")/build-full

之后 build-umd.sh / make-payload.sh 会自动优先用 mesa-host/ 这份宿主，不再碰 ref/oh-mesa。
EOF
   else
      mh_warn "源树的 build-full 里没有 intro-buildoptions.json，meson 参数需手工给"
      cat <<EOF

下一步（一次）：
  meson setup $(dirname "$dst")/build-full "$dst" <你原来的 -D 选项>
  ninja -C $(dirname "$dst")/build-full
EOF
   fi
}

if [ "${BASH_SOURCE[0]}" = "$0" ]; then
   cmd=${1:-status}
   [ $# -gt 0 ] && shift
   case "$cmd" in
      path)   mh_host ;;
      build)  mh_build ;;
      glvnd)  mh_glvnd_build ;;
      status) mh_status ;;
      link)   mh_link ;;
      check)  mh_link; mh_check ;;
      adopt)  mh_adopt "$@" ;;
      -h|--help|help) sed -n '2,30p' "$0" | sed 's/^# \{0,1\}//' ;;
      *) mh_die "未知子命令: $cmd（试 --help）" ;;
   esac
fi
