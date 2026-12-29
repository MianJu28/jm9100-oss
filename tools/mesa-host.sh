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
#   4) ref/oh-mesa/User_source_code/mesa-24.1.2  ← 旧位置，仅兼容
#   构建目录：MESA_BUILD → 配置 → <宿主>/build-full
#   glvnd 树：MESA_GLVND_BUILD → 配置 → <宿主>/build-glvnd
#
# 离开 ref/oh-mesa 的标准流程（一次）
#   tools/mesa-host.sh adopt     # 拷源码+ .git（约 155MB，排 build-*）到 mesa-host/，
#                                # 重建两条软链，并从旧构建树反推 meson 参数
#   tools/mesa-host.sh setup     # 按参数 meson setup build-full / build-glvnd
#   ninja -C mesa-host/mesa-24.1.2/build-full        # 全量重编一次（30–60 分钟）
#   ninja -C mesa-host/mesa-24.1.2/build-glvnd       # 出 libEGL_jm.so 用
#   为什么要拷 .git：Mesa 把 `24.1.2 (git-<sha>)` 编进每个库，没有 .git 时戳会退化成
#   `24.1.2`，sim / make-payload 的版本戳自检和 DRI 的 "same build" 检查都会失灵。
#
# 用法
#   tools/mesa-host.sh path | build | glvnd   只打印解析结果（给脚本用）
#   tools/mesa-host.sh status                 宿主 / 来源 / 构建树 / 链接 / 版本戳摘要
#   tools/mesa-host.sh link                   确保 src/gallium/{drivers,winsys}/mwv207 软链正确
#   tools/mesa-host.sh check                  link + FIX 标记 + VA 前端无残留改动
#   tools/mesa-host.sh adopt [--from DIR] [--no-git]
#   tools/mesa-host.sh setup [--glvnd]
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
   echo "构建树  : $build $([ -d "$build" ] && echo '(存在)' || echo '(缺失：需 setup)')"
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

# 从旧构建树的 intro-buildoptions.json 反推 meson 参数。
# 只取 section=user 的工程选项（core 是 meson 内建项：install_umask 之类不能原样回放），
# 补回 -Dbuildtype=debugoptimized；meson CLI 不接受 -Dx=[]，空数组写成 -Dx=。
mh_make_args() {
   local json=$1 out=$2
   python3 - "$json" "$out" <<'PY'
import json, shlex, sys
src, out = sys.argv[1], sys.argv[2]
args = [shlex.quote("-Dbuildtype=debugoptimized")]
for o in json.load(open(src)):
    if o.get("section") != "user":
        continue
    v, name = o.get("value"), o["name"]
    if v is None or v == "auto":
        continue
    if isinstance(v, bool):
        s = "true" if v else "false"
    elif isinstance(v, list):
        s = ",".join(map(str, v))
    else:
        s = str(v)
        if s == "":
            continue
    args.append(shlex.quote("-D%s=%s" % (name, s)))
open(out, "w").write(" ".join(args) + "\n")
PY
}

# 在 mesa-host/ 下立一份独立宿主：拷源码（含 .git，版本戳要用），不拷 build-*/
mh_adopt() {
   local from="" dst="$_MH_DEFAULT" no_git=0 src_build quiet=0
   while [ $# -gt 0 ]; do
      case "$1" in
         --from) [ $# -ge 2 ] || mh_die "--from 需要参数"; from=$2; shift 2 ;;
         --from=*) from=${1#--from=}; shift ;;
         --no-git) no_git=1; shift ;;
         --quiet|-q) quiet=1; shift ;;
         *) mh_die "adopt: 未知参数 $1" ;;
      esac
   done
   if [ -z "$from" ]; then from=$(mh_host) || true; fi
   [ -n "$from" ] || mh_die "adopt 需要源树：--from <Mesa 24.1.2 树>"
   from=$(mh_abs "$from")
   [ -f "$from/meson.build" ] || mh_die "源树不是 Mesa 源码树：$from"

   if [ -f "$dst/meson.build" ]; then
      mh_info "目标已存在，只校验链接与参数文件：$dst"
   else
      local excl=(--exclude 'build-*')
      [ "$no_git" = 1 ] && excl+=(--exclude '.git/')
      [ "$quiet" = 1 ] || mh_warn "复制源码到 $dst（排除 build-*，.git $([ "$no_git" = 1 ] && echo 排除 || echo 保留)）"
      mkdir -p "$dst"
      if command -v rsync >/dev/null 2>&1; then
         rsync -a "${excl[@]}" "$from/" "$dst/"
      else
         tar -C "$from" --exclude='build-*' $( [ "$no_git" = 1 ] && printf '%s' "--exclude=.git/" ) -cf - . | tar -C "$dst" -xf -
      fi
      mh_info "源码已就位"
   fi
   MESA_HOST="$dst" mh_link

   # 参数文件与构建树同级：mesa-host/meson-args.txt、mesa-host/meson-args-glvnd.txt
   local base; base="$(dirname "$dst")"
   for pair in "build-full:meson-args.txt" "build-glvnd:meson-args-glvnd.txt"; do
      src_build="$from/${pair%%:*}"
      if [ -f "$src_build/meson-info/intro-buildoptions.json" ]; then
         mh_make_args "$src_build/meson-info/intro-buildoptions.json" "$base/${pair#*:}"
         mh_info "meson 参数已生成：$base/${pair#*:}"
      else
         mh_warn "源树没有 $src_build/meson-info/intro-buildoptions.json，${pair#*:} 需手工准备"
      fi
   done

   [ "$quiet" = 1 ] || cat <<EOF

下一步（一次，全量重编约 30–60 分钟）：
  tools/mesa-host.sh setup
  ninja -C "$base/mesa-24.1.2/build-full"
  ninja -C "$base/mesa-24.1.2/build-glvnd"

之后 build-umd.sh / make-payload.sh 自动优先用 mesa-host/ 这份宿主，ref/oh-mesa 可以删。
EOF
}

# build 入口用：没有独立宿主就从 MESA_HOST / 旧位置 adopt，缺构建树就 setup。
# 已经有 mesa-host/ 时是纯空操作（只 stat 几个路径），不会拖慢日常增量编译。
# MH_NO_BOOTSTRAP=1 可禁用自动 adopt（CI 里想显式控制时用）。
mh_bootstrap() {
   if [ "${MH_NO_BOOTSTRAP:-0}" = "1" ]; then
      mh_host >/dev/null
   elif [ -f "$_MH_DEFAULT/meson.build" ]; then
      : # 已是独立宿主
   else
      local src=""
      if [ -n "${MESA_HOST:-}" ]; then
         src="$(mh_abs "$MESA_HOST")"
         [ -f "$src/meson.build" ] || mh_die "MESA_HOST 不是 Mesa 源码树：$src"
      fi
      if [ -z "$src" ] && [ -f "$_MH_LEGACY/meson.build" ]; then
         src="$_MH_LEGACY"
      fi
      [ -n "$src" ] || mh_die "没有可用的 Mesa 24.1.2 宿主树：设 MESA_HOST=<树>、写 tools/mesa-host.conf，或把树放到 mesa-host/mesa-24.1.2"
      mh_adopt --from "$src" --quiet
      # 刚 adopt 出来就必须钉住它：否则 MESA_HOST 还指着旧树，mh_setup 会把
      # 构建树配到旧树里（实测踩过：产物落在 ref/oh-mesa，mesa-host/ 里只有源码）
      export MESA_HOST="$_MH_DEFAULT"
   fi
   mh_setup
}

mh_setup() {
   local host base full glvnd args
   host=$(mh_host)
   base="$(dirname "$host")"
   full=$(mh_build)
   glvnd=$(mh_glvnd_build)
   if [ -d "$full" ]; then
      : # 已配置，静默
   else
      args="$base/meson-args.txt"
      [ -f "$args" ] || mh_die "缺 $args（先跑 adopt）"
      mh_info "meson setup $full"
      # shellcheck disable=SC2046  # 参数文件里每个 -D 都已 shlex 转义
      meson setup "$full" "$host" $(cat "$args")
   fi
   args="$base/meson-args-glvnd.txt"
   if [ -d "$glvnd" ]; then
      : # 已配置，静默
   elif [ -f "$args" ]; then
      mh_info "meson setup $glvnd"
      # shellcheck disable=SC2046
      meson setup "$glvnd" "$host" $(cat "$args")
   else
      mh_warn "没有 $args，跳过 glvnd 树（make-payload 会缺 libEGL_jm.so.0.0.0）"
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
      setup)  mh_setup ;;
      bootstrap) mh_bootstrap ;;
      -h|--help|help) sed -n '2,40p' "$0" | sed 's/^# \{0,1\}//' ;;
      *) mh_die "未知子命令: $cmd（试 --help）" ;;
   esac
fi
