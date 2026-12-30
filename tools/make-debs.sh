#!/usr/bin/env bash
# ============================================================================
# make-debs.sh —— 将开源 mwv207 KMD (DKMS 源码) 与 UMD (payload-XX) 打包为 .deb
#
# 安全原则: 打包与 dpkg -i 都【不会】切换正在运行的内核模块、不会重启 lightdm、
# 不会覆盖 /usr/local/lib/mwv207-oss。活动栈仍由 switch-mwv207.sh 单独管理，
# 安装后按输出提示手动执行切换命令。
#
# 产物:
#   mwv207-oss-dkms_<kver>_all.deb    -> /usr/src/mwv207-oss-<kver>/ + dkms add
#   mwv207-oss-umd_<uver>_arm64.deb   -> /opt/mwv207-oss/payload-<uver>/
#
# 用法:
#   tools/make-debs.sh [-k 1.0.9] [-u 74] [-o debs]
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

# 默认 KMD 版本取 dkms status 中最大版本号 +1，避免与已装版本冲突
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

# 默认 UMD 载荷号取仓库中最新 payload-*
if [ -z "$UVER" ]; then
   UVER="$(ls -1d "$ROOT"/payload-* 2>/dev/null | sed 's/.*payload-//' | sort -n | tail -1 || true)"
fi
[ -n "$UVER" ] || { echo "找不到 payload-*，请用 -u 指定" >&2; exit 1; }
PAYLOAD="$ROOT/payload-$UVER"
[ -d "$PAYLOAD" ] || { echo "缺少 $PAYLOAD" >&2; exit 1; }
KMD_SRC="$ROOT/src/kernel-6.6"
[ -d "$KMD_SRC" ] || { echo "缺少 $KMD_SRC" >&2; exit 1; }

OUT="${OUT:-$ROOT/debs}"
mkdir -p "$OUT"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

echo "[make-debs] KMD=$KVER (dkms)  UMD=$UVER (payload)  arch=$ARCH"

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
Depends: dkms, make, gcc | clang
Maintainer: jm9100-oss <jm9100-oss@local>
Description: MWV207 open-source DRM kernel module (DKMS source)
 Open-source mwv207 KMD source registered with DKMS for the running and
 future kernels. Installing this package only adds/builds the DKMS source;
 activating the module still requires switch-mwv207.sh and a reboot.
EOF

cat > "$KROOT/DEBIAN/postinst" <<EOF
#!/bin/sh
set -e
if command -v dkms >/dev/null 2>&1; then
   dkms add -m mwv207-oss -v "$KVER" >/dev/null 2>&1 || true
   dkms build -m mwv207-oss -v "$KVER" >/dev/null 2>&1 || true
fi
cat <<'MSG'
[mwv207-oss-dkms] DKMS 源码已注册/预编译，但未替换正在运行的内核模块。
激活请手动执行（会停显示并需重启生效）:
  cd ~/jm9100-oss && echo 666 | sudo -S ./switch-mwv207.sh kmd install
MSG
EOF
cat > "$KROOT/DEBIAN/prerm" <<EOF
#!/bin/sh
set -e
if command -v dkms >/dev/null 2>&1; then
   dkms remove -m mwv207-oss -v "$KVER" --all >/dev/null 2>&1 || true
fi
EOF
chmod 0755 "$KROOT/DEBIAN/postinst" "$KROOT/DEBIAN/prerm"

KDEB="$OUT/mwv207-oss-dkms_${KVER}_all.deb"
dpkg-deb --root-owner-group --build "$KROOT" "$KDEB" >/dev/null

# ---------------------------------------------------------------- UMD (载荷)
UROOT="$WORK/umd"
mkdir -p "$UROOT/DEBIAN" "$UROOT/opt/mwv207-oss/payload-$UVER" \
         "$UROOT/usr/share/doc/mwv207-oss-umd"
cp -a "$PAYLOAD"/. "$UROOT/opt/mwv207-oss/payload-$UVER/"

cat > "$UROOT/DEBIAN/control" <<EOF
Package: mwv207-oss-umd
Version: $UVER
Section: libs
Priority: optional
Architecture: $ARCH
Depends: libc6
Maintainer: jm9100-oss <jm9100-oss@local>
Description: MWV207 open-source Mesa userspace driver payload
 Userspace payload (GL/GLES/EGL/VA-API/VDPAU/OpenCL) staged under
 /opt/mwv207-oss/payload-$UVER. Installing this package does not replace
 the active driver; use switch-mwv207.sh to activate it.
EOF

cat > "$UROOT/usr/share/doc/mwv207-oss-umd/README.md" <<EOF
# mwv207-oss-umd payload-$UVER

deb 只把载荷放在 /opt/mwv207-oss/payload-$UVER，不覆盖 /usr/local/lib/mwv207-oss，
也不会重启显示服务。手动激活：

    cd ~/jm9100-oss
    echo 666 | sudo -S PAYLOAD_SRC=/opt/mwv207-oss/payload-$UVER ./switch-mwv207.sh umd install --no-ddx

回退：

    echo 666 | sudo -S ./switch-mwv207.sh umd rollback
EOF
chmod 0644 "$UROOT/usr/share/doc/mwv207-oss-umd/README.md"

UDEB="$OUT/mwv207-oss-umd_${UVER}_${ARCH}.deb"
dpkg-deb --root-owner-group --build "$UROOT" "$UDEB" >/dev/null

echo "[make-debs] 完成:"
ls -lh "$KDEB" "$UDEB"
echo
echo "安装（仅解包文件，不切换运行中的驱动）:"
echo "  echo 666 | sudo -S dpkg -i '$KDEB' '$UDEB'"
echo "激活 UMD:"
echo "  cd ~/jm9100-oss && echo 666 | sudo -S PAYLOAD_SRC=/opt/mwv207-oss/payload-$UVER ./switch-mwv207.sh umd install --no-ddx"
echo "激活 KMD:"
echo "  cd ~/jm9100-oss && echo 666 | sudo -S ./switch-mwv207.sh kmd install"
