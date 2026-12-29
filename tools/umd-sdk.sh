#!/bin/bash
# =============================================================================
# umd-sdk.sh —— UMD 独立构建 SDK（不需要任何 Mesa 源码树 / 软链）
#
# 为什么
#   src/mwv207-umd 只有 2.2MB / 57 个 .c，但它依赖 80+ 个 Mesa 内部头
#   （pipe/*, util/*, nir/*, tgsi/*, vl/*）和 22+ 个 Mesa 静态库（thin archive
#   指向 ~900 个 .o）。原本必须把驱动软链进一整棵 Mesa 24.1.2 源码树（约 2.4G）
#   才能 meson 编译。SDK 把 Mesa 侧的最小构建面抽出来：
#
#     umd-sdk/                    (gitignored，tools/umd-sdk.sh pack 的产出)
#       src/, include/            Mesa 源码头（*.h/*.hpp，约 15MB）
#       build/                    meson 生成头（*.h，约 6MB），同时作为编译 cwd
#       lib/                      thick 静态库（objcopy --strip-debug，~30MB）
#       compile.flags             UMD 的公共编译参数（-I 保持相对路径）
#       sources.tsv               57 个源文件的分组与路径
#       link-<目标>.flags         各 .so 的链接参数（@SDK_LIB@ / @OUT@ 占位）
#       sdk.conf                  版本戳 / 上游 sha / 目标清单
#
#   pack 一次后，build 只编 57 个 .c + 链接，几秒完成，不需要 mesa-host/、
#   不需要 ref/oh-mesa、不需要 MESA_HOST，也不动任何软链。
#
# 版本戳约束
#   Mesa 把 "24.1.2 (git-<sha>)" 编进 libmesa.a；SDK 的预编译库带着和宿主构建树
#   完全相同的戳，所以 SDK 编出的 libmwv207_dri.so 与已安装的 libGL/DRI 自洽。
#   换宿主树或宿主有提交变化时，要重新 pack。
#
# 用法
#   tools/umd-sdk.sh pack [-o DIR]    从 tools/mesa-host.sh 的构建树生成 SDK
#   tools/umd-sdk.sh build [-o DIR]   用 SDK 编译 UMD 并链接出所有目标（默认 umd-sdk/out）
#   tools/umd-sdk.sh status
#   tools/build-umd.sh sdk-pack / sdk-build / build(UMD_SDK=1) 亦可调用
# =============================================================================
set -euo pipefail

_SDK_W="$(cd "$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")/.." && pwd)"
_SDK_OURS="$_SDK_W/src/mwv207-umd"
# shellcheck source=tools/mesa-host.sh
. "$_SDK_W/tools/mesa-host.sh"
_SDK_DEFAULT="$_SDK_W/umd-sdk"

sdk_die()  { echo "错误: $*" >&2; exit 1; }
sdk_info() { echo "[ OK ] $*"; }

sdk_dir() { printf '%s\n' "${UMD_SDK_DIR:-$_SDK_DEFAULT}"; }

# 从构建树抽取：源文件清单、公共编译参数、链接参数、用到的静态库/ glue .o
_sdk_capture() {
   local build=$1 ours=$2 sdk=$3
   python3 - "$build" "$ours" "$sdk" <<'PY'
import json, os, shlex, subprocess, sys
from collections import Counter

build, ours, sdk = sys.argv[1:4]
ours = os.path.realpath(ours)
db = json.load(open(os.path.join(build, "compile_commands.json")))

ours_entries = []
for e in db:
    src = os.path.realpath(os.path.join(build, e["file"]))
    if src.startswith(ours + os.sep):
        ours_entries.append((src, e))

# 剔除每条命令各自的输出/depfile 参数，留下公共编译参数
def common_tokens(cmd):
    a = shlex.split(cmd)
    out, i = [], 0
    drop_next = False
    while i < len(a):
        t = a[i]
        if drop_next:
            drop_next = False; i += 1; continue
        if t in ("-o", "-MF", "-MQ", "-MT"):
            drop_next = True; i += 1; continue
        if t in ("-MD", "-MMD"):
            i += 1; continue
        if t.startswith(("-MQ", "-MF", "-MT")) and len(t) > 3:
            i += 1; continue
        if t == "-c":
            drop_next = True; i += 1; continue
        out.append(t)
        i += 1
    return out[1:] if out and os.path.basename(out[0]) in ("cc", "gcc", "clang") else out

# 每个源文件归属哪个库/可执行文件（从 -o 的父目录 .p 名反推）
rows = []
group_flags = {}
for src, e in ours_entries:
    out = e["output"]
    parent = os.path.basename(os.path.dirname(out))
    group = parent[:-2] if parent.endswith(".p") else parent
    # mwv207_compiler 是上游 build_by_default=false 的可选工具（缺 -I../src/mesa），不在实际产物中
    if group == "mwv207_compiler":
        continue
    rel = os.path.relpath(src, ours)
    rows.append((group, rel))
    ft = tuple(common_tokens(e["command"]))
    if group in group_flags and group_flags[group] != ft:
        raise SystemExit("组内编译参数不一致: %s" % group)
    group_flags[group] = ft
rows.sort()
with open(os.path.join(sdk, "sources.tsv"), "w") as f:
    for g, r in rows:
        f.write("%s\t%s\n" % (g, r))
for g, ft in sorted(group_flags.items()):
    open(os.path.join(sdk, "compile-%s.flags" % g), "w").write(shlex.join(ft) + "\n")
# 公共参数（仅作参考展示；编译按组取 compile-<group>.flags）
union = []
for ft in group_flags.values():
    for t in ft:
        if t not in union:
            union.append(t)
open(os.path.join(sdk, "compile.flags"), "w").write(shlex.join(union) + "\n")

# 目标清单：UMD 相关的最终 .so（mwv207_compiler 是可选工具，有就带）
targets = [
    ("src/gallium/targets/dri/libmwv207_dri.so", "libmwv207_dri.so"),
    ("src/gallium/targets/va/libmwv207_drv_video.so", "libmwv207_drv_video.so"),
    ("src/gallium/targets/vdpau/libvdpau_mwv207.so.1.0.0", "libvdpau_mwv207.so.1.0.0"),
    ("src/gallium/targets/rusticl/libmwv207OpenCL.so.1.0.0", "libmwv207OpenCL.so.1.0.0"),
]

archives, extra_objs, extra_sos, extra_rlibs, got = set(), set(), set(), set(), []
for ninja_target, name in targets:
    p = subprocess.run(["ninja", "-t", "commands", ninja_target], cwd=build,
                       stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    cmds = [c for c in p.stdout.splitlines() if c.strip()]
    if not cmds:
        continue
    a = shlex.split(cmds[-1])
    out = []
    i = 0
    while i < len(a):
        t = a[i]
        if t == "-o" and i + 1 < len(a):
            out += ["-o", "@OUT@/%s" % os.path.basename(a[i+1])]
            i += 2; continue
        if t.startswith("-Wl,-rpath-link,"):
            rest = t[len("-Wl,-rpath-link,"):]
            # 只重写构建树内的 rpath-link，系统路径（如 /usr/lib/llvm-17/lib）原样保留
            if rest.startswith("/") and not rest.startswith(build + "/"):
                out.append(t)
            else:
                out.append("-Wl,-rpath-link,@SDK_LIB@")
            i += 1; continue
        # 构建树里的 .a / .o / .so（相对于 build 目录的路径；系统绝对路径原样留给链接器）
        if not t.startswith(("-", "/")) and "/" in t:
            if t.endswith(".a"):
                if os.path.isfile(os.path.join(build, t)):
                    archives.add(t)
                    out.append("@SDK_LIB@/%s" % os.path.basename(t))
                    i += 1; continue
            elif t.endswith(".o"):
                if os.path.isfile(os.path.join(build, t)):
                    flat = t.replace("/", "_")
                    extra_objs.add((flat, t))
                    out.append("@SDK_LIB@/%s" % flat)
                    i += 1; continue
            elif t.endswith(".rlib"):
                if os.path.isfile(os.path.join(build, t)):
                    extra_rlibs.add(t)
                    out.append("@SDK_LIB@/%s" % os.path.basename(t))
                    i += 1; continue
            elif ".so" in t:
                if os.path.isfile(os.path.join(build, t)):
                    extra_sos.add(t)
                    out.append("@SDK_LIB@/%s" % os.path.basename(t))
                    i += 1; continue
        out.append(t)
        i += 1
    open(os.path.join(sdk, "link-%s.flags" % name), "w").write(shlex.join(out) + "\n")
    got.append(name)

open(os.path.join(sdk, "archives.txt"), "w").write("\n".join(sorted(archives)) + "\n")
with open(os.path.join(sdk, "extra.txt"), "w") as f:
    for flat, rel in sorted(extra_objs):
        f.write("obj\t%s\t%s\n" % (flat, rel))
    for rel in sorted(extra_sos):
        f.write("so\t%s\t%s\n" % (os.path.basename(rel), rel))
    for rel in sorted(extra_rlibs):
        f.write("rlib\t%s\t%s\n" % (os.path.basename(rel), rel))
open(os.path.join(sdk, "targets.txt"), "w").write("\n".join(got) + "\n")
print("源文件 %d 个、编译参数组 %d 个、链接参数 %d 组、静态库 %d 个、glue .o %d 个"
      % (len(rows), len(group_flags), len(got), len(archives), len(extra_objs)))
PY
}

# 把 thin archive 展开为去调试信息的 thick archive（并拷 glue .o / .so）
_sdk_pack_libs() {
   local build=$1 sdk=$2
   python3 - "$build" "$sdk" <<'PY'
import os, subprocess, sys
from concurrent.futures import ThreadPoolExecutor

build, sdk = sys.argv[1:3]
libdir = os.path.join(sdk, "lib")
tmp = os.path.join(sdk, "tmp")
os.makedirs(tmp, exist_ok=True)

def flat_name(m):
    return m.replace("/", "_").replace("\\", "_")

def strip_one(item):
    dst, src = item
    subprocess.check_call(["objcopy", "--strip-debug", src, dst])
    return dst

# 统一用 `ar p` 抽出成员（对 thin archive 和 thick archive 都有效），
# 再 objcopy --strip-debug → ar rcs 重打包成去调试信息的 thick archive。
archives = [x.strip() for x in open(os.path.join(sdk, "archives.txt")) if x.strip()]
raw = {}
archive_members = {}
for idx, arch in enumerate(archives):
    members = subprocess.check_output(["ar", "t", arch], cwd=build, text=True).split()
    archive_members[arch] = members
    for m in members:
        flat = "%d_%s" % (idx, flat_name(m))
        p = os.path.join(tmp, "raw", flat)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "wb") as out:
            subprocess.check_call(["ar", "p", arch, m], cwd=build, stdout=out)
        raw[flat] = p

for line in open(os.path.join(sdk, "extra.txt")):
    kind, name, rel = line.rstrip("\n").split("\t")
    if kind == "obj":
        raw[name] = os.path.join(build, rel)

os.makedirs(os.path.join(tmp, "stripped"), exist_ok=True)
with ThreadPoolExecutor(max_workers=8) as ex:
    list(ex.map(strip_one, [(os.path.join(tmp, "stripped", k), v) for k, v in raw.items()]))

for arch in archives:
    members = archive_members[arch]
    objs = [os.path.join(tmp, "stripped", "%d_%s" % (idx, flat_name(m)))
            for idx, a in enumerate(archives) if a == arch for m in members]
    dst = os.path.join(libdir, os.path.basename(arch))
    if os.path.exists(dst):
        os.remove(dst)
    if objs:
        subprocess.check_call(["ar", "rcs", dst] + objs)
    else:
        subprocess.check_call(["ar", "rcs", dst])
print("已重打包 %d 个静态库（%d 个 .o）" % (len(archives), len(raw)))

for line in open(os.path.join(sdk, "extra.txt")):
    kind, name, rel = line.rstrip("\n").split("\t")
    if kind == "obj":
        os.replace(os.path.join(tmp, "stripped", name), os.path.join(libdir, name))
    else:
        import shutil
        shutil.copy2(os.path.join(build, rel), os.path.join(libdir, name))
print("打包 %d 个静态库 + %d 个独立 .o（%d 个 .o 已去调试信息）"
      % (len(archives), len([l for l in open(os.path.join(sdk, 'extra.txt')) if l.startswith('obj')]), len(raw)))
PY
   rm -rf "$sdk/tmp"
}

sdk_pack() {
   local sdk="" src_build=""
   while [ $# -gt 0 ]; do
      case "$1" in
         -o|--output) [ $# -ge 2 ] || sdk_die "-o 需要参数"; sdk=$2; shift 2 ;;
         -o=*) sdk=${1#-o=}; shift ;;
         *) sdk_die "pack: 未知参数 $1" ;;
      esac
   done
   [ -n "$sdk" ] || sdk=$(sdk_dir)
   [ -d "$_SDK_OURS/drivers/mwv207" ] || sdk_die "找不到 UMD 源码: $_SDK_OURS"

   local host build stamp sha
   host=$(mh_host)
   build=$(mh_build)
   [ -f "$build/build.ninja" ] || sdk_die "构建树不存在: $build（先 tools/build-umd.sh build）"
   [ -f "$build/compile_commands.json" ] || sdk_die "缺 $build/compile_commands.json"

   sdk_warn_if_missing_rsync
   sdk_info "从宿主构建树生成 SDK：$build"
   rm -rf "$sdk"
   mkdir -p "$sdk/src" "$sdk/include" "$sdk/build" "$sdk/lib"

   # 只拷头文件，保留相对目录，这样 compile.flags 里的 -I 完全不用改写
   rsync -a --include='*/' --include='*.h' --include='*.hpp' --exclude='*' "$host/src/" "$sdk/src/"
   rsync -a --include='*/' --include='*.h' --include='*.hpp' --exclude='*' "$host/include/" "$sdk/include/"
   rsync -a --include='*/' --include='*.h' --include='*.hpp' --exclude='*' "$build/" "$sdk/build/"

   # UMD 自己的两个目录直接指回本仓库，保证头文件和源码永远同步
   for pair in "drivers/mwv207" "winsys/mwv207"; do
      rm -rf "$sdk/src/gallium/$pair"
      local parent; parent=$(dirname "$sdk/src/gallium/$pair")
      ln -sfn "$(realpath --relative-to="$parent" "$_SDK_OURS/$pair")" "$sdk/src/gallium/$pair"
   done

   _sdk_capture "$build" "$_SDK_OURS" "$sdk"
   _sdk_pack_libs "$build" "$sdk"

   stamp=$(strings "$build/src/glx/libGL_mwv207.so.1.2.0" 2>/dev/null \
           | grep -oE '24\.1\.2 \(git-[0-9a-f]+\)' | head -1 || true)
   [ -n "$stamp" ] || sdk_die "从 $build 的 libGL 读不到版本戳，SDK 编出的 DRI 会握手失败"
   sha=$(git -c safe.directory='*' -C "$host" rev-parse --short=10 HEAD 2>/dev/null || echo unknown)
   local packed_at; packed_at=$(date '+%Y-%m-%d %H:%M:%S %z')
   cat > "$sdk/sdk.conf" <<EOF
SDK_VERSION=1
STAMP='$stamp'
MESA_SHA=$sha
SOURCE_HOST='$host'
SOURCE_BUILD='$build'
PACKED_AT='$packed_at'
EOF
   du -sh "$sdk" | sed 's/^/   SDK 大小: /'
   sdk_info "SDK 已生成: $sdk  版本戳: $stamp"
}

sdk_warn_if_missing_rsync() {
   command -v rsync >/dev/null 2>&1 || sdk_die "需要 rsync（用于只拷头文件）"
}

sdk_build() {
   local sdk="" out=""
   while [ $# -gt 0 ]; do
      case "$1" in
         -o|--output) [ $# -ge 2 ] || sdk_die "-o 需要参数"; out=$2; shift 2 ;;
         -o=*) out=${1#-o=}; shift ;;
         *) sdk_die "build: 未知参数 $1" ;;
      esac
   done
   [ -n "$sdk" ] || sdk=$(sdk_dir)
   [ -n "$out" ] || out="${UMD_SDK_OUT:-$sdk/out}"
   [ -f "$sdk/sdk.conf" ] || sdk_die "没有 SDK: $sdk/sdk.conf（先 tools/umd-sdk.sh pack）"
   # shellcheck disable=SC1091
   . "$sdk/sdk.conf"
   [ -d "$sdk/lib" ] && [ -f "$sdk/compile.flags" ] || sdk_die "SDK 不完整（缺 lib/ 或 compile.flags）"

   mkdir -p "$out/obj"
   # 编译 57 个 .c：cwd = sdk/build，-I 相对路径原样生效；按组取编译参数
   python3 - "$sdk" "$_SDK_OURS" "$out" <<'PY'
import os, shlex, subprocess, sys
from concurrent.futures import ThreadPoolExecutor
sdk, ours, out = sys.argv[1:4]
rows = [l.rstrip("\n").split("\t") for l in open(os.path.join(sdk, "sources.tsv")) if l.strip()]
flags = {g: shlex.split(open(os.path.join(sdk, "compile-%s.flags" % g)).read())
         for g in sorted(set(r[0] for r in rows))}
# 补 -MD -MF 以便日后做增量；每次全量也只有 57 个文件、几秒钟
def compile_one(row):
    group, rel = row
    src = os.path.join(ours, rel)
    flat = rel.replace("/", "_")
    obj = os.path.join(out, "obj", flat + ".o")
    cmd = ["cc"] + flags[group] + ["-MD", "-MF", obj + ".d", "-c", src, "-o", obj]
    subprocess.check_call(cmd, cwd=os.path.join(sdk, "build"),
                          stdout=subprocess.DEVNULL)
    return group, obj, src, obj + ".d"

with ThreadPoolExecutor(max_workers=8) as ex:
    results = list(ex.map(compile_one, rows))
with open(os.path.join(out, "objs.tsv"), "w") as f:
    for group, obj, src, dep in results:
        f.write("%s\t%s\t%s\n" % (group, obj, src))
# UMD 自己的两个静态库：先从公共参数中找出归属各组的文件
for group in sorted(set(g for g, _, _, _ in results)):
    if not group.endswith(".a"):
        continue
    objs = [o for g, o, _, _ in results if g == group]
    subprocess.check_call(["ar", "rcs", os.path.join(out, group)] + objs)
print("[ OK ] 已编译 %d 个 UMD 源文件" % len(results))
PY

   # 链接各目标：把 @SDK_LIB@ / @OUT@ 替换成真实绝对路径
   local name lf cmd n=0
   for name in $(cat "$sdk/targets.txt"); do
      lf="$sdk/link-$name.flags"
      [ -f "$lf" ] || continue
      cmd=$(cat "$lf")
      cmd=${cmd//@SDK_LIB@/$sdk\/lib}
      cmd=${cmd//@OUT@/$out}
      ( cd "$sdk/build" && eval "$cmd" ) || sdk_die "链接失败: $name"
      [ -f "$out/$name" ] || sdk_die "链接未产出: $out/$name"
      n=$((n+1))
   done
   [ "$n" -gt 0 ] || sdk_die "SDK 里没有任何链接参数"

   # 版本戳自检：必须与 SDK 记录的宿主戳一致（否则 DRI 握手失败）
   local stamps
   stamps=$(strings "$out/libmwv207_dri.so" | grep -oE '24\.1\.2 \(git-[0-9a-f]+\)' | sort -u || true)
   [ "$stamps" = "$STAMP" ] || sdk_die "版本戳不匹配：SDK=$STAMP，产物=$stamps（重新 pack）"
   sdk_info "产物目录: $out  目标 $n 个  版本戳: $stamps（与宿主一致）"
}

sdk_status() {
   local sdk; sdk=$(sdk_dir)
   if [ -f "$sdk/sdk.conf" ]; then
      # shellcheck disable=SC1091
      . "$sdk/sdk.conf"
      echo "SDK 目录  : $sdk"
      echo "版本戳    : $STAMP"
      echo "上游 sha  : $MESA_SHA"
      echo "生成时间  : $PACKED_AT"
      echo "来源构建树: $SOURCE_BUILD"
      echo "目标      : $(tr '\n' ' ' < "$sdk/targets.txt")"
      du -sh "$sdk" "$sdk/out" 2>/dev/null || true
   else
      echo "SDK 尚未生成: $sdk（tools/umd-sdk.sh pack）"
   fi
}

if [ "${BASH_SOURCE[0]}" = "$0" ]; then
   cmd=${1:-status}
   [ $# -gt 0 ] && shift
   case "$cmd" in
      pack)   sdk_pack "$@" ;;
      build)  sdk_build "$@" ;;
      status) sdk_status ;;
      -h|--help|help) sed -n '2,42p' "$0" | sed 's/^# \{0,1\}//' ;;
      *) sdk_die "未知子命令: $cmd（试 --help）" ;;
   esac
fi
