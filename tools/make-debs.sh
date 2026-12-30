#!/usr/bin/env bash
# ============================================================================
# make-debs.sh —— 独立可移植的 mwv207 KMD/UMD deb 打包
#
# 目标: 目标机器【不需要仓库、不需要 switch-mwv207.sh 或任何其它脚本】，
#       只安装 deb 并重启即生效。
#
# 安全边界: postinst 只做文件部署、dkms install、depmod、ldconfig、initramfs，
#           【不会】热替换正在运行的内核模块、不会重启 lightdm、不会主动重启系统；
#           由操作者手动重启完成激活。原有栈在 dpkg 解包前由 postinst 备份，
#           prerm/remove 时恢复。
#
# 产物:
#   mwv207-oss-dkms_<kver>_all.deb   -> DKMS 源码 + dkms install + depmod + initramfs
#   mwv207-oss-umd_<uver>_arm64.deb  -> 预处理好的完整载荷 + ICD/ldconf/env 激活
#
# 用法: tools/make-debs.sh [-k 1.0.9] [-u 74] [-o debs]
# ============================================================================
set -euo pipefail

ROOT="$(cd "$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")/.." && pwd)"
KVER=""
UVER=""
OUT=""
ARCH="$(dpkg --print-architecture)"

while getopts ":k:u:o:" opt; do
   case "$opt" in
      k) KVER="$OPTARG" ;;
      u) UVER="$OPTARG" ;;
      o) OUT="$OPTARG" ;;
      *) echo "用法: $0 [-k KMD版本] [-u UMD载荷号] [-o 输出目录]" >&2; exit 2 ;;
   esac
done

if [ -z "$KVER" ]; then
   last="$(dkms status -m mwv207-oss 2>/dev/null \
           | sed -n 's/^mwv207-oss\/\([0-9][0-9.]*\).*/\1/p' \
           | sort -V | tail -1 || true)"
   if [ -n "$last" ]; then
      KVER="$(python3 -c 'import sys;p=sys.argv[1].split(".");p[-1]=str(int(p[-1])+1);print(".".join(p))' "$last")"
   else
      KVER="1.0.0"
   fi
fi
if [ -z "$UVER" ]; then
   UVER="$(ls -1d "$ROOT"/payload-* 2>/dev/null | sed 's/.*payload-//' | sort -n | tail -1 || true)"
fi
[ -n "$UVER" ] || { echo "找不到 payload-*，请用 -u 指定" >&2; exit 1; }
PAYLOAD="$ROOT/payload-$UVER"
[ -d "$PAYLOAD" ] || { echo "缺少 $PAYLOAD" >&2; exit 1; }
KMD_SRC="$ROOT/src/kernel-6.6"
[ -d "$KMD_SRC" ] || { echo "缺少 $KMD_SRC" >&2; exit 1; }
command -v patchelf >/dev/null || { echo "打包机需要 patchelf" >&2; exit 1; }

OUT="${OUT:-$ROOT/debs}"
mkdir -p "$OUT"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

echo "[make-debs] 独立包: KMD=$KVER (DKMS)  UMD=$UVER (payload)  arch=$ARCH"

# ---------------------------------------------------------------- 预处理载荷
# 在打包机上完成 patchelf 胶水副本与 SONAME 软链，目标机无需 patchelf。
READY="$WORK/payload-ready"
cp -a "$PAYLOAD" "$READY"

set_glue() { # $1=链接名 $2=实体文件
   cp -L "$READY/$2" "$READY/$1"
   patchelf --set-soname "$1" "$READY/$1"
   patchelf --set-rpath '$ORIGIN' "$READY/$1"
   chmod 0644 "$READY/$1"
}
set_glue libEGL.so.1       libEGL_mwv207.so.1.0.0
set_glue libGL.so.1        libGL_mwv207.so.1.2.0
set_glue libGL.so          libGL_mwv207.so.1.2.0
set_glue libgbm.so.1       libgbm_mwv207.so.1.0.0
set_glue libGLESv2.so.2    libGLESv2_mwv207.so.2.0.0
set_glue libGLESv1_CM.so.1 libGLESv1_CM_mwv207.so.1.1.0

# DRI 驱动实体副本 + $ORIGIN rpath（Xorg AIGLX/glamor 必需）
cp -l "$READY/libmwv207_dri.so" "$READY/mwv207_dri.so" 2>/dev/null \
   || cp -L "$READY/libmwv207_dri.so" "$READY/mwv207_dri.so"
patchelf --set-rpath '$ORIGIN' "$READY/mwv207_dri.so"
chmod 0644 "$READY/mwv207_dri.so"

# 内部 SONAME 软链（与 switch-mwv207.sh 的 SONAME_LINKS 保持一致）
while read -r link target; do
   [ -n "$link" ] && ln -sfn "$target" "$READY/$link"
done <<'LINKS'
libEGL_mwv207.so.1 libEGL_mwv207.so.1.0.0
libEGL_mwv207.so libEGL_mwv207.so.1.0.0
libEGL_jm.so.0 libEGL_jm.so.0.0.0
libEGL_jm.so libEGL_jm.so.0.0.0
libgbm_mwv207.so.1 libgbm_mwv207.so.1.0.0
libgbm_mwv207.so libgbm_mwv207.so.1.0.0
libglapi_mwv207.so.0 libglapi_mwv207.so.0.0.0
libglapi_mwv207.so libglapi_mwv207.so.0.0.0
libGL_mwv207.so.1 libGL_mwv207.so.1.2.0
libGL_mwv207.so libGL_mwv207.so.1.2.0
libGLESv2_mwv207.so.2 libGLESv2_mwv207.so.2.0.0
libGLESv2_mwv207.so libGLESv2_mwv207.so.2.0.0
libGLESv1_CM_mwv207.so.1 libGLESv1_CM_mwv207.so.1.1.0
libGLESv1_CM_mwv207.so libGLESv1_CM_mwv207.so.1.1.0
mwv207_drv_video.so libmwv207_drv_video.so
libvdpau_mwv207.so.1.0 libvdpau_mwv207.so.1.0.0
libvdpau_mwv207.so.1 libvdpau_mwv207.so.1.0.0
libvdpau_mwv207.so libvdpau_mwv207.so.1.0.0
libmwv207OpenCL.so.1 libmwv207OpenCL.so.1.0.0
libmwv207OpenCL.so libmwv207OpenCL.so.1.0.0
LINKS

# ---------------------------------------------------------------- KMD (DKMS)
KROOT="$WORK/kmd"
mkdir -p "$KROOT/DEBIAN" "$KROOT/usr/src/mwv207-oss-$KVER"
rsync -a \
   --exclude '*.o' --exclude '*.ko' --exclude '*.mod' --exclude '*.mod.c' \
   --exclude '*.cmd' --exclude '.*.cmd' --exclude 'modules.order' \
   --exclude 'Module.symvers' --exclude '.tmp_versions' --exclude '*.d' \
   "$KMD_SRC"/ "$KROOT/usr/src/mwv207-oss-$KVER/"

cat > "$KROOT/usr/src/mwv207-oss-$KVER/dkms.conf" <<EOF
PACKAGE_NAME="mwv207-oss"
PACKAGE_VERSION="$KVER"
MAKE[0]="make -C /lib/modules/\${kernelver}/build M=\${build_dir} CONFIG_DRM_MWV207=m"
CLEAN="make -C /lib/modules/\${kernelver}/build M=\${build_dir} clean"
BUILT_MODULE_NAME[0]="mwv207"
DEST_MODULE_LOCATION[0]="/kernel/drivers/gpu/drm"
AUTOINSTALL="YES"
EOF

cat > "$KROOT/DEBIAN/control" <<EOF
Package: mwv207-oss-dkms
Version: $KVER
Section: kernel
Priority: optional
Architecture: all
Depends: dkms, make, gcc | clang, linux-libc-dev
Maintainer: jm9100-oss <jm9100-oss@local>
Description: MWV207 open-source DRM kernel module (DKMS, active after reboot)
 Builds and installs the open-source mwv207.ko for the current kernel into
 /lib/modules/\$(uname -r)/updates/dkms via DKMS, then runs depmod and updates
 initramfs. Does not swap the running module or reboot the machine by itself.
EOF

cat > "$KROOT/DEBIAN/postinst" <<EOF
#!/bin/sh
set -e
KVER="$KVER"
KRUN="\$(uname -r)"
if [ -n "\${MWV207_ROOT:-}" ]; then
   echo "[mwv207-oss-dkms] 测试根模式: 跳过 DKMS/depmod"
   exit 0
fi
if [ ! -d "/lib/modules/\$KRUN/build" ]; then
   echo "[mwv207-oss-dkms] 警告: 缺少 linux-headers-\$KRUN，模块未编译；请安装内核头文件后重配 dkms" >&2
   exit 0
fi
dkms add -m mwv207-oss -v "\$KVER" >/dev/null 2>&1 || true
if ! dkms install -m mwv207-oss -v "\$KVER"; then
   echo "[mwv207-oss-dkms] 警告: DKMS 编译失败，保留原内核模块不变" >&2
   exit 0
fi
depmod -a
if command -v update-initramfs >/dev/null 2>&1; then
   update-initramfs -u || true
fi
echo "[mwv207-oss-dkms] 已安装 /lib/modules/\$KRUN/updates/dkms/mwv207.ko，重启后生效"
EOF

cat > "$KROOT/DEBIAN/prerm" <<EOF
#!/bin/sh
set -e
if [ -z "\${MWV207_ROOT:-}" ] && command -v dkms >/dev/null 2>&1; then
   dkms remove -m mwv207-oss -v "$KVER" --all >/dev/null 2>&1 || true
   depmod -a || true
   command -v update-initramfs >/dev/null 2>&1 && update-initramfs -u || true
fi
EOF
chmod 0755 "$KROOT/DEBIAN/postinst" "$KROOT/DEBIAN/prerm"

KDEB="$OUT/mwv207-oss-dkms_${KVER}_all.deb"
dpkg-deb --root-owner-group --build "$KROOT" "$KDEB" >/dev/null

# ---------------------------------------------------------------- UMD (激活)
UROOT="$WORK/umd"
mkdir -p "$UROOT/DEBIAN" "$UROOT/opt/mwv207-oss/payload-$UVER" \
         "$UROOT/usr/share/doc/mwv207-oss-umd"
cp -a "$READY"/. "$UROOT/opt/mwv207-oss/payload-$UVER/"

cat > "$UROOT/DEBIAN/control" <<EOF
Package: mwv207-oss-umd
Version: $UVER
Section: libs
Priority: optional
Architecture: $ARCH
Depends: libc6
Maintainer: jm9100-oss <jm9100-oss@local>
Description: MWV207 open-source Mesa userspace driver (active after reboot)
 Installs a pre-patched payload to /opt/mwv207-oss/payload-$UVER and activates
 it (ld.so.conf, glvnd EGL ICD, DRI/VA/VDPAU links, OpenCL ICD, environment)
 without restarting display services; effective after reboot.
EOF

cat > "$UROOT/DEBIAN/postinst" <<EOF
#!/bin/sh
# 自包含 UMD 激活脚本（内嵌于 deb，不依赖仓库或外部脚本）
set -e
R="\${MWV207_ROOT:-}"
UVER="$UVER"
SRC="\$R/opt/mwv207-oss/payload-\$UVER"
INST="\$R/usr/local/lib/mwv207-oss"
CACHE="\$R/var/lib/mwv207-oss"
BACKUP="\$CACHE/pre-deb-backup"
LDCONF="\$R/etc/ld.so.conf.d/00-mwv207-oss.conf"
ENV_D="\$R/etc/environment.d/60-mwv207-oss.conf"
PROFILE_D="\$R/etc/profile.d/60-mwv207-oss.sh"
SYS_ENV="\$R/etc/environment"
OPENCL_DIR="\$R/etc/OpenCL/vendors"
ICD_DIR="\$R/usr/share/glvnd/egl_vendor.d"
VENDOR_ICD="\$ICD_DIR/10_mwv207.json"

[ -d "\$SRC" ] || { echo "[mwv207-oss-umd] 缺少 \$SRC" >&2; exit 1; }

# 1) 备份旧栈（仅一次；prerm/remove 时恢复）
mkdir -p "\$CACHE"
if [ -d "\$INST" ] && [ ! -e "\$BACKUP/payload" ]; then
   mkdir -p "\$BACKUP"
   mv "\$INST" "\$BACKUP/payload"
fi
for cfg in "\$LDCONF" "\$ENV_D" "\$PROFILE_D" "\$SYS_ENV" "\$VENDOR_ICD"; do
   base="\$(basename "\$cfg")"
   if [ -f "\$cfg" ] && [ ! -e "\$BACKUP/\$base" ]; then
      mkdir -p "\$BACKUP"
      cp -a "\$cfg" "\$BACKUP/\$base"
   fi
done

# 2) 部署平面载荷（patchelf 胶水与软链已在打包机预处理完成）
rm -rf "\$INST"
mkdir -p "\$INST"
cp -a "\$SRC"/. "\$INST/"
chmod 0644 "\$INST"/*.so* 2>/dev/null || true

# 3) ld.so 优先级
mkdir -p "\$(dirname "\$LDCONF")"
echo "\$INST" > "\$LDCONF"
chmod 0644 "\$LDCONF"

# 4) DRI / VA / VDPAU 搜索路径
mkdir -p "\$R/usr/local/lib/aarch64-linux-gnu/dri" \\
         "\$R/usr/lib/aarch64-linux-gnu/dri" \\
         "\$R/usr/lib/aarch64-linux-gnu/vdpau"
ln -sfn "\$INST/mwv207_dri.so"            "\$R/usr/local/lib/aarch64-linux-gnu/dri/mwv207_dri.so"
ln -sfn "\$INST/mwv207_dri.so"            "\$R/usr/lib/aarch64-linux-gnu/dri/mwv207_dri.so"
ln -sfn "\$INST/libmwv207_drv_video.so"   "\$R/usr/lib/aarch64-linux-gnu/dri/mwv207_drv_video.so"
ln -sfn "\$INST/libvdpau_mwv207.so.1.0.0" "\$R/usr/lib/aarch64-linux-gnu/vdpau/libvdpau_mwv207.so.1"
ln -sfn "\$INST/libvdpau_mwv207.so.1.0.0" "\$R/usr/lib/aarch64-linux-gnu/vdpau/libvdpau_mwv207.so.1.0"

# 5) OpenCL: 禁用厂商 ICD，写 rusticl 门控 ICD
mkdir -p "\$OPENCL_DIR"
if [ -f "\$OPENCL_DIR/jmgpu.icd" ] && [ ! -e "\$OPENCL_DIR/jmgpu.icd.oss-disabled" ]; then
   mv "\$OPENCL_DIR/jmgpu.icd" "\$OPENCL_DIR/jmgpu.icd.oss-disabled"
fi
echo "\$INST/libmwv207OpenCL.so.1" > "\$OPENCL_DIR/mwv207.icd"
chmod 0644 "\$OPENCL_DIR/mwv207.icd"

# 6) glvnd EGL ICD：原地改写厂商 json（保留文件本体供 CDI/玲珑挂载）
mkdir -p "\$ICD_DIR"
if [ -f "\$ICD_DIR/10_mwv207.json.oss-disabled" ] && [ ! -e "\$VENDOR_ICD" ]; then
   mv "\$ICD_DIR/10_mwv207.json.oss-disabled" "\$VENDOR_ICD"
fi
rm -f "\$ICD_DIR/20_jm.json" "\$ICD_DIR/20_jm.json.oss-disabled"
if [ -f "\$VENDOR_ICD" ] && [ ! -e "\$VENDOR_ICD.vendor-orig" ]; then
   cp -a "\$VENDOR_ICD" "\$VENDOR_ICD.vendor-orig"
fi
cat > "\$VENDOR_ICD" <<EGLJSON
{
    "file_format_version" : "1.0.0",
    "ICD" : {
        "library_path" : "\$INST/libEGL_jm.so.0"
    }
}
EGLJSON
chmod 0644 "\$VENDOR_ICD"

# 7) 环境变量（重复安装幂等）
mkdir -p "\$(dirname "\$ENV_D")" "\$(dirname "\$PROFILE_D")"
printf 'RUSTICL_ENABLE=mwv207\nVDPAU_DRIVER=mwv207\n' > "\$ENV_D"
printf '# mwv207 开源栈: rusticl 设备门控\nexport RUSTICL_ENABLE=mwv207\nexport VDPAU_DRIVER=mwv207\n' > "\$PROFILE_D"
if [ -f "\$SYS_ENV" ]; then
   sed -i '/^RUSTICL_ENABLE=/d; /^VDPAU_DRIVER=/d' "\$SYS_ENV"
   [ -n "\$(tail -c1 "\$SYS_ENV" 2>/dev/null)" ] && echo >> "\$SYS_ENV"
   printf 'RUSTICL_ENABLE=mwv207\nVDPAU_DRIVER=mwv207\n' >> "\$SYS_ENV"
fi

# 8) 生效（只更新库缓存，不重启显示服务）
if [ -n "\$R" ]; then
   ldconfig -r "\$R" 2>/dev/null || true
else
   ldconfig
fi
printf 'oss-%s\n' "\$UVER" > "\$CACHE/active-stack"
echo "[mwv207-oss-umd] 已激活 oss-\$UVER，重启后生效（未重启显示服务）"
EOF

cat > "$UROOT/DEBIAN/prerm" <<EOF
#!/bin/sh
set -e
R="\${MWV207_ROOT:-}"
INST="\$R/usr/local/lib/mwv207-oss"
CACHE="\$R/var/lib/mwv207-oss"
BACKUP="\$CACHE/pre-deb-backup"
VENDOR_ICD="\$R/usr/share/glvnd/egl_vendor.d/10_mwv207.json"
rm -rf "\$INST"
if [ -d "\$BACKUP/payload" ]; then
   mv "\$BACKUP/payload" "\$INST"
fi
for cfg in 00-mwv207-oss.conf 60-mwv207-oss.conf 60-mwv207-oss.sh environment 10_mwv207.json; do
   if [ -f "\$BACKUP/\$cfg" ]; then
      case "\$cfg" in
         00-mwv207-oss.conf) cp -a "\$BACKUP/\$cfg" "\$R/etc/ld.so.conf.d/\$cfg" ;;
         60-mwv207-oss.conf) cp -a "\$BACKUP/\$cfg" "\$R/etc/environment.d/\$cfg" ;;
         60-mwv207-oss.sh)   cp -a "\$BACKUP/\$cfg" "\$R/etc/profile.d/\$cfg" ;;
         environment)        cp -a "\$BACKUP/\$cfg" "\$R/etc/environment" ;;
         10_mwv207.json)     cp -a "\$BACKUP/\$cfg" "\$VENDOR_ICD" ;;
      esac
   else
      case "\$cfg" in
         00-mwv207-oss.conf) rm -f "\$R/etc/ld.so.conf.d/\$cfg" ;;
         60-mwv207-oss.conf) rm -f "\$R/etc/environment.d/\$cfg" ;;
         60-mwv207-oss.sh)   rm -f "\$R/etc/profile.d/\$cfg" ;;
         10_mwv207.json)     [ -f "\$VENDOR_ICD.vendor-orig" ] && cp -a "\$VENDOR_ICD.vendor-orig" "\$VENDOR_ICD" ;;
      esac
   fi
done
rm -f "\$R/usr/local/lib/aarch64-linux-gnu/dri/mwv207_dri.so" \\
      "\$R/usr/lib/aarch64-linux-gnu/dri/mwv207_dri.so" \\
      "\$R/usr/lib/aarch64-linux-gnu/dri/mwv207_drv_video.so" \\
      "\$R/usr/lib/aarch64-linux-gnu/vdpau/libvdpau_mwv207.so.1" \\
      "\$R/usr/lib/aarch64-linux-gnu/vdpau/libvdpau_mwv207.so.1.0" \\
      "\$R/etc/OpenCL/vendors/mwv207.icd"
if [ -f "\$R/etc/OpenCL/vendors/jmgpu.icd.oss-disabled" ]; then
   mv "\$R/etc/OpenCL/vendors/jmgpu.icd.oss-disabled" "\$R/etc/OpenCL/vendors/jmgpu.icd"
fi
rm -f "\$CACHE/active-stack"
if [ -n "\$R" ]; then ldconfig -r "\$R" 2>/dev/null || true; else ldconfig; fi
EOF
chmod 0755 "$UROOT/DEBIAN/postinst" "$UROOT/DEBIAN/prerm"

cat > "$UROOT/usr/share/doc/mwv207-oss-umd/README.md" <<EOF
# mwv207-oss-umd payload-$UVER（独立 deb）

安装即激活用户态开源栈，无需仓库或其它脚本；重启后生效。
原有栈已备份到 /var/lib/mwv207-oss/pre-deb-backup，卸载 deb 时自动恢复。
EOF

UDEB="$OUT/mwv207-oss-umd_${UVER}_${ARCH}.deb"
dpkg-deb --root-owner-group --build "$UROOT" "$UDEB" >/dev/null

echo "[make-debs] 完成（独立包）:"
ls -lh "$KDEB" "$UDEB"
echo
echo "目标机器只需:"
echo "  sudo dpkg -i mwv207-oss-dkms_${KVER}_all.deb mwv207-oss-umd_${UVER}_${ARCH}.deb"
echo "  sudo reboot"
