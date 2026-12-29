#!/bin/bash
# =============================================================================
# build-umd.sh —— 增量编译 mwv207 UMD（宿主 = Mesa 24.1.2 源码树）
#
# 用法:
#   tools/build-umd.sh            # 编译（默认）= 自动准备宿主 + check + ninja
#   UMD_SDK=1 tools/build-umd.sh build   # 用独立 SDK 编译（无需 Mesa 源码树）
#   tools/build-umd.sh sdk-pack   # 从宿主构建树生成独立 SDK（tools/umd-sdk.sh pack）
#   tools/build-umd.sh sdk-build  # 用独立 SDK 编译并链接 4 个 UMD .so
#   tools/build-umd.sh check      # 只校验宿主链接与源码标记
#   tools/build-umd.sh relink     # 只修复宿主树里的软链（= mesa-host.sh link）
#   tools/build-umd.sh sim        # 把构建产物装配成 /tmp/mwv207-sim
#
# 宿主在哪、软链对不对、构建目录在哪、缺了怎么建，全部由 tools/mesa-host.sh
# 负责；build 会先调它的 bootstrap：没有独立宿主就 adopt（源: MESA_HOST →
# 旧位置 ref/oh-mesa/...），缺构建树就 meson setup，然后才 ninja。已经有
# mesa-host/ 宿主时这两步是空操作（只 stat 几个路径），日常增量编译不受影响。
# 想禁掉自动 adopt: MH_NO_BOOTSTRAP=1 tools/build-umd.sh build
#
# 环境变量: SIM_DIR（sim 输出目录，默认 /tmp/mwv207-sim）
#           UMD_SDK_DIR（SDK 目录，默认 umd-sdk）、UMD_SDK_OUT（SDK 产物目录）
# =============================================================================
set -euo pipefail

W="$(cd "$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")/.." && pwd)"
OURS="$W/src/mwv207-umd"
# shellcheck source=tools/mesa-host.sh
. "$W/tools/mesa-host.sh"

die() { echo "错误: $*" >&2; exit 1; }
info() { echo "[ OK ] $*"; }

[ -d "$OURS/drivers/mwv207" ] || die "找不到源码: $OURS/drivers/mwv207"

# 原先这里的 relink / verify_links / verify_va_frontend_clean 已搬进
# tools/mesa-host.sh —— 本脚本不再直接改上游树，只调用它。

cmd=${1:-build}
case "$cmd" in
   relink)  "$W/tools/mesa-host.sh" link ;;
   check)   "$W/tools/mesa-host.sh" check ;;
   sdk-pack) shift; "$W/tools/umd-sdk.sh" pack "$@" ;;
   sdk-build) shift; "$W/tools/umd-sdk.sh" build "$@" ;;
   build)
      # 独立 SDK 路径：完全不碰 mesa-host/、ref/oh-mesa、MESA_HOST
      if [ -n "${UMD_SDK:-}" ] && [ "$UMD_SDK" != 0 ]; then
         "$W/tools/umd-sdk.sh" build
         exit 0
      fi
      # adopt → setup → ninja 一条龙：冷机器/新 clone 上直接跑这一条就能出产物，
      # 已有独立宿主时 adopt/setup 都是空操作。
      mh_bootstrap
      BUILD="$(mh_build)"
      mh_link
      mh_check
      # ninja 要跑两遍: build.ninja 里 git_sha1.h 是"每次构建都可能重新生成"的
      # 自定义命令（版本戳），ninja 1.12 在这条边上会跑完它就返回 0 —— 后面真正
      # 该重编的边一条都不跑，改动静默失联（曾被坑过，以为驱动没生效）。
      ninja -C "$BUILD" || die "ninja 失败"
      ninja -C "$BUILD" || die "ninja 失败（第二遍）"
      # glvnd 树提供 libEGL_jm.so.0.0.0（make-payload 要用），一起增量编
      ninja -C "$(mh_glvnd_build)" || die "ninja 失败（glvnd 树）"
      info "产物: $BUILD/src/gallium/targets/dri/libmwv207_dri.so"
      ;;
   sim)
      # 把构建产物装配成"可直接跑的模拟安装目录"。
      #
      # 为什么需要它：Mesa 加载器会比对 DRI 驱动与 libGL 的版本戳
      # （`24.1.2 (git-<sha>)`，取自构建时上游树的 git HEAD）。一旦上游树有了新
      # 提交（例如“驱动迁出”那次），构建树里的戳就和系统里已安装的 libGL 不一致，
      # 直连 `LIBGL_DRIVERS_PATH=<构建树>` 会报
      #   DRI driver not from this Mesa build ('X' vs 'Y')
      # 而回退到软件渲染。把**所有**库都从同一棵构建树装配进一个目录、
      # 用 LD_LIBRARY_PATH 一起覆盖，戳就自洽了。
      BUILD="$(mh_build)"
      SIM=${SIM_DIR:-/tmp/mwv207-sim}
      [ -f "$BUILD/src/gallium/targets/dri/libmwv207_dri.so" ] || die "还没构建: $BUILD（先跑 build）"
      rm -rf "$SIM"; mkdir -p "$SIM"
      # 名字 → 构建树里的真实文件（与 switch-mwv207.sh 的 REAL_FILES 同源）
      copy_one() {
         local dst="$1"; shift
         for cand in "$@"; do
            if [ -f "$cand" ]; then cp -a "$cand" "$SIM/$dst"; return 0; fi
         done
         die "构建树里找不到 $dst 的源文件（试过: $*）"
      }
      copy_one libmwv207_dri.so       "$BUILD/src/gallium/targets/dri/libmwv207_dri.so"
      copy_one libmwv207_drv_video.so "$BUILD/src/gallium/targets/va/libmwv207_drv_video.so"
      copy_one libvdpau_mwv207.so.1.0.0 "$BUILD/src/gallium/targets/vdpau/libvdpau_mwv207.so.1.0.0"
      copy_one libmwv207OpenCL.so.1.0.0 "$BUILD/src/gallium/targets/rusticl/libmwv207OpenCL.so.1.0.0"
      copy_one libGL_mwv207.so.1.2.0  "$BUILD/src/glx/libGL_mwv207.so.1.2.0" "$BUILD/src/glx/libGL.so.1.2.0"
      copy_one libEGL_mwv207.so.1.0.0 "$BUILD/src/egl/libEGL_mwv207.so.1.0.0" "$BUILD/src/egl/libEGL.so.1.0.0"
      copy_one libgbm_mwv207.so.1.0.0 "$BUILD/src/gbm/libgbm_mwv207.so.1.0.0" "$BUILD/src/gbm/libgbm.so.1.0.0"
      copy_one libGLESv2_mwv207.so.2.0.0  "$BUILD/src/mapi/es2api/libGLESv2_mwv207.so.2.0.0"
      copy_one libGLESv1_CM_mwv207.so.1.1.0 "$BUILD/src/mapi/es1api/libGLESv1_CM_mwv207.so.1.1.0"
      copy_one libglapi_mwv207.so.0.0.0 "$BUILD/src/mapi/shared-glapi/libglapi_mwv207.so.0.0.0"
      # SONAME 软链 + 安装时生成的 glvnd 胶水名
      for pair in libGL_mwv207.so.1:libGL_mwv207.so.1.2.0 libGL_mwv207.so:libGL_mwv207.so.1.2.0 \
                  libEGL_mwv207.so.1:libEGL_mwv207.so.1.0.0 libEGL_mwv207.so:libEGL_mwv207.so.1.0.0 \
                  libgbm_mwv207.so.1:libgbm_mwv207.so.1.0.0 libgbm_mwv207.so:libgbm_mwv207.so.1.0.0 \
                  libGLESv2_mwv207.so.2:libGLESv2_mwv207.so.2.0.0 libGLESv1_CM_mwv207.so.1:libGLESv1_CM_mwv207.so.1.1.0 \
                  libglapi_mwv207.so.0:libglapi_mwv207.so.0.0.0 libvdpau_mwv207.so.1:libvdpau_mwv207.so.1.0.0 \
                  libmwv207OpenCL.so.1:libmwv207OpenCL.so.1.0.0 \
                  mwv207_dri.so:libmwv207_dri.so; do
         # 目标名与链接名相同时不能建链（会变成自指死循环，strings 直接报
         # "符号连接的层数过多"，进而让后面的版本戳自检静默退出）
         [ "${pair%%:*}" = "${pair#*:}" ] && continue
         ln -sfn "${pair#*:}" "$SIM/${pair%%:*}"
      done
      for pair in libGL.so.1:libGL_mwv207.so.1.2.0 libGL.so:libGL_mwv207.so.1.2.0 \
                  libEGL.so.1:libEGL_mwv207.so.1.0.0 libgbm.so.1:libgbm_mwv207.so.1.0.0 \
                  libGLESv2.so.2:libGLESv2_mwv207.so.2.0.0 libGLESv1_CM.so.1:libGLESv1_CM_mwv207.so.1.1.0; do
         ln -sfn "${pair#*:}" "$SIM/${pair%%:*}"
      done
      # 版本戳自检：目录里出现多于一个 24.1.2 (git-xxxx) 就是装配错了
      stamps=$(strings "$SIM"/*.so* 2>/dev/null | grep -oE '24\.1\.2 \(git-[0-9a-f]+\)' | sort -u || true)
      n=$(printf '%s\n' "$stamps" | grep -c . || true)
      [ "$n" -eq 1 ] || die "模拟目录里版本戳不一致（$n 种）: $stamps"
      info "模拟目录: $SIM  版本戳: $stamps"
      info "跑探针: DISPLAY=:0 LD_LIBRARY_PATH=$SIM LIBGL_DRIVERS_PATH=$SIM MESA_LOADER_DRIVER_OVERRIDE=mwv207 <程序>"
      ;;
   *)
      sed -n '2,9p' "$0" | sed 's/^# \{0,1\}//'
      echo "用法: $(basename "$0") [build|relink|check|sim]"
      echo "  或: UMD_SDK=1 tools/build-umd.sh build | tools/build-umd.sh sdk-pack | sdk-build"
      exit 1 ;;
esac
