# `src/mwv207-umd` — 我们维护的 MWV207 用户态驱动源码

这是 **唯一可改** 的驱动源码位置。以前动的是 `ref/oh-mesa/User_source_code/mesa-24.1.2`
里的同名目录，等于把上游 oh-mesa 仓当工作目录、还往它自己的 git 上提交 —— 那些提交
（`cd90d9f` / `5499360` / `b2ab2c9`）属于我们，不应该长在上游历史里。2026-11-02 已
把驱动源码整体搬到这里，上游树只留两个符号链接指回来。

## 目录

| 路径 | 内容 |
|---|---|
| `drivers/mwv207/` | Gallium 驱动本体：screen/context/resource/surface/format/draw/blend/sampler/vertex/blit/query/cmd/compute + `nir/`（编译器后端）+ `video-codec/`（H.264/HEVC/VP9 硬解、编码框架） + `include/` |
| `winsys/mwv207/` | 命令流与 BO 管理（DRM ioctl 封装、`cmd` 打包、reloc） |

117 个文件 / 约 5 万行（其中 `video-codec/` 约 2.6 万行）。

## 与上游的关系

`drivers/mwv207` 与 `winsys/mwv207` **不是 Mesa 上游代码**，是景美（JingJiaMicro）为
MWV207/JM9100 写的驱动，由 oh-mesa 移植接到 Mesa 24.1.2 上。

驱动没有独立构建系统：必须挂进一棵 Mesa 24.1.2 源码树（下称“宿主树”）的
`src/gallium/{drivers,winsys}/mwv207`（符号链接），meson 才能把它编进
`libGL/libEGL/libmwv207_dri.so`。宿主树的位置不再写死在脚本里，统一由
`tools/mesa-host.sh` 解析（顺序：`MESA_HOST` → `tools/mesa-host.conf` →
`mesa-host/mesa-24.1.2` → `ref/oh-mesa/User_source_code/mesa-24.1.2`）。
`ref/` 是第三方参考材料（`.gitignore` 忽略、随时可清理），推荐在仓库内立一份独立宿主：

```bash
tools/mesa-host.sh status          # 宿主 / 构建树 / 链接 / 版本戳一览
tools/mesa-host.sh adopt --from ref/oh-mesa/User_source_code/mesa-24.1.2
tools/mesa-host.sh setup           # 按旧树反推的参数 meson setup build-full / build-glvnd
ninja -C mesa-host/mesa-24.1.2/build-full && ninja -C mesa-host/mesa-24.1.2/build-glvnd
# 拷的是源码 + .git（约 155MB，排除 build-*）：Mesa 把 "24.1.2 (git-<sha>)" 编进每个库，
# 缺 .git 会退化成纯 "24.1.2"，载荷版本戳自检与 DRI 的 same-build 检查都会失灵。
# 完成后 build-umd.sh / make-payload.sh 自动优先用 mesa-host/，ref/oh-mesa 可以删。
```

## 构建

```bash
# 1) 一条命令：准备宿主 + 校验 + 编译
#    没有独立宿主会先 adopt（源 MESA_HOST → 旧位置 ref/oh-mesa）并 meson setup，
#    已经有 mesa-host/ 时这些步骤是空操作，只跑 ninja。
./tools/build-umd.sh               # = bootstrap + check + ninja（build-full 两遍 + glvnd）

# 只想看链接/源码标记（不编译）：
./tools/build-umd.sh check
./tools/build-umd.sh relink        # 仅在链接丢失时

# 3) 出载荷并部署
./tools/make-payload.sh -v <版本>
sudo ./switch-mwv207.sh umd install
```

验证时注意版本握手：构建树产物的版本戳（`24.1.2 (git-<sha>)`）必须与已安装的
`/usr/local/lib/mwv207-oss/libGL.so.1` 一致，否则 DRI 会拒绝加载
（`DRI driver not from this Mesa build`）。改代码后要一起重建 libGL/libEGL 等，
`tools/make-payload.sh` 已强制校验载荷内版本戳唯一。

## 改动约定

- 我们的修改一律用 `FIX(jm9100-oss):` 注释起头，便于和原始厂商代码区分：
  `grep -rn 'FIX(jm9100-oss)' src/mwv207-umd | wc -l`
- 每项修复同步写进 `docs/UNRESOLVED.md`（未修）或 `docs/api/06-KNOWN-ISSUES.md`（已修），
  并附 `file:line`；`docs/tools/validate_doc_citations.py` 会校验引用不越界。
- 驱动侧寄存器语义对照见 `docs/registers/`，闭源驱动反编译结论见 `docs/reverse/`。
