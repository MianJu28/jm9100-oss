# UMD 独立构建 SDK（tools/umd-sdk.sh）

让 `src/mwv207-umd` 在**没有任何 Mesa 源码树、没有 `mesa-host/`、没有 `ref/oh-mesa`、没有 `MESA_HOST`** 的环境下独立编译出 4 个 UMD `.so`，全程约 11 秒。

## 为什么需要它

`src/mwv207-umd` 只有 2.2MB / 56 个参与构建的 `.c`，但它依赖 80+ 个 Mesa 内部头（`pipe/*`、`util/*`、`nir/*`、`tgsi/*`、`vl/*`）和 29 个 Mesa 静态库（含 1266 个 `.o`、23MB Rust `.rlib`）。原本必须把驱动软链进一整棵 Mesa 24.1.2 源码树（154MB）+ 构建树（2.4GB）才能 `meson/ninja` 编译。

SDK 把「Mesa 侧的最小构建面」抽出来打包成 `umd-sdk/`（核心约 121MB，含 `out/` 产物约 190MB；`out/` 可随时删除重编）：

```
umd-sdk/
  src/, include/    Mesa 源码头（只拷 *.h/*.hpp，13+6MB）
  build/            meson 生成头（*.h，7MB），同时作为编译 cwd
  lib/              29 个 thick 静态库 + 6 个 Rust .rlib + 4 个 glue .o
                    （全部 objcopy --strip-debug，去调试信息）
  sources.tsv       56 个源文件与所属静态库
  compile-<组>.flags 每组源文件的精确编译参数（2 组）
  link-<目标>.flags  4 个 .so 的精确链接参数（@SDK_LIB@/@OUT@ 占位）
  sdk.conf          版本戳 / 上游 sha / 来源路径 / 打包时间
  out/              sdk-build 的产出（4 个 .so）
```

`umd-sdk/src/gallium/{drivers,winsys}/mwv207` 两个软链指回本仓库的 `src/mwv207-umd/...`，所以 UMD 源码与头文件永远同步，SDK 只固化 Mesa 那一侧。

## 用法

```bash
# 1) 一次性生成 SDK（需要宿主构建树，即先跑 tools/build-umd.sh build）
tools/umd-sdk.sh pack                 # 或 tools/build-umd.sh sdk-pack

# 2) 之后任意机器/任意目录，只需 SDK + src/mwv207-umd + 两个脚本，无需 Mesa 树
tools/umd-sdk.sh build                # 或 tools/build-umd.sh sdk-build
UMD_SDK=1 tools/build-umd.sh build    # 等价入口

tools/umd-sdk.sh status               # 查看版本戳、上游 sha、目标清单
```

`UMD_SDK_DIR` 可指定 SDK 目录（默认 `umd-sdk/`），`UMD_SDK_OUT` 可指定产物目录（默认 `umd-sdk/out/`）。

## 版本戳约束（关键）

Mesa 把 `24.1.2 (git-<sha>)` 编进 `libmesa.a`；Mesa 加载器会比对 DRI 与 libGL 的戳，不一致就报 `DRI driver not from this Mesa build` 并回退软件渲染。

SDK 的预编译库带着与宿主构建树**完全相同**的版本戳，所以 SDK 编出的 `.so` 与已安装的 libGL/DRI 自洽。`sdk-build` 结束时自检 `libmwv207_dri.so` 的戳必须与 `sdk.conf` 一致；若宿主树有提交变化或换了宿主树（戳不同），必须重新 `pack` 并用同戳的 libGL/libEGL 装配 sim 目录（见 `tools/build-umd.sh sim`）。

## 验证结果（2026-12-29）

- `pack` 7 秒 / 121MB（SDK 核心）；`build` 11 秒，4 个目标：`libmwv207_dri.so`、`libmwv207_drv_video.so`、`libvdpau_mwv207.so.1.0.0`、`libmwv207OpenCL.so.1.0.0`。
- 导出符号与宿主 `ninja` 产物逐个一致（209 / 206 / 200 / 6179 个），`NEEDED`/`RUNPATH` 一致；`.so` 体积约为未 strip 产物的 1/5。
- 用 SDK 产物替换 `/tmp/mwv207-sim` 中对应 `.so` 后，硬件回归全过：FBO PASS、三角形渲染 PASS、VA 8 个 VLD entrypoint、OpenCL 65536 元素向量核 0 mismatch，戳 `24.1.2 (git-b7cf4a5085)` 唯一。
- 把 `umd-sdk/` + `src/mwv207-umd/` + 3 个脚本拷到 `/tmp/sdk-only/`（无 `mesa-host/`、`MESA_HOST=/nonexistent`），`UMD_SDK=1 tools/build-umd.sh build` 成功产出 4 个 `.so`。

## 已知边界

- 只覆盖 UMD 自己的 56 个 `.c` 与 4 个 UMD `.so`；`libGL_mwv207`/`libEGL_mwv207`/`libgbm_mwv207`/`libGLESv2` 等 Mesa 加载器库不在 SDK 内，运行时仍由系统或宿主构建树提供（必须与 SDK 同版本戳）。
- `mwv207_cmdline.c`（`mwv207_compiler`）是上游 `build_by_default=false` 的可选工具，缺 `-I../src/mesa`，不纳入 SDK。
- `pack` 依赖宿主构建树（含 `compile_commands.json` 与 `ninja -t commands`）；`build` 完全不依赖 Mesa 源码树或 `rsync`。
