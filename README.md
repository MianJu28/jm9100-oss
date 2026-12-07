# JM9100 (景美 MWV207) 开源驱动

Deepin 25 aarch64 / Linux `6.6.159-arm64-desktop-hwe` / JM9100 `[0731:9100]` 的
开源内核驱动（KMD）+ Mesa 24.1.2 用户态驱动（UMD），含全功能图形/视频栈、
系统切换脚本与硬件验收套件。

当前版本：**用户态 `oss-24.1.2-fullstack-r62`**（payload-62；DRI
`43d1c092455ac7084ef3b269a5555c08`、VA `14a35251f51a35a9c56a8cafa46bedb8`），
**内核态 `258733717D337A0A5728C14`**。
零环境变量下：GL 4.0（Core/Compat）、GLES 3.2、OpenCL 3.0、VA-API 1.22、VDPAU、
Vulkan 无。

## 能力

| 类别 | 支持 | 说明 |
|---|---|---|
| GL / GLES | 4.0 / 3.2 | 含 GBM/Wayland、DRI3、Present、`GL_EXT_blend_func_extended`（次像素文字用）；glamor blit 快路径 |
| dmabuf | 导出 + 导入往返 | `linear` 与 `VIVANTE_SUPER_TILED` 均可导入（Firefox 的 dmabuf 传递依赖它）；`tests/gl-probe/dmabuf.c` 验收 |
| VA-API 解码 | H.264 ConstrainedBaseline/Main/High、HEVC Main/Main10、VP9 Profile0/Profile2（10-bit） | 全部与软件解码逐字节一致（含跨尺寸参考、`show_existing` 重放帧）；**任意宽度**，含非 128 对齐宽度（PPU 输出 stride 对齐 surface 真实 pitch，§11.63） |
| VA-API 处理 | `VAProfileNone` + `VAEntrypointVideoProc`（VPP/缩放） | 走 Mesa 通用 compositor，无需驱动侧 codec |
| JPEG 硬解 | Baseline（8-bit；实测 4:2:0） | 任意宽度按 MCU 行补零真硬解（§11.43），PSNR 66–74 dB；`MWV207_JPEG_NOPAD=1` 可关 |
| OpenCL | Rusticl 3.0 | 走同一 Mesa 栈 |
| 编码 | 不支持 | 本 SKU 无编码硬件块（`has_enc=0`） |
| VP9 12-bit / H.264 High10/422/444 / AVS/AVS2 | 明确拒绝 | 提交前报错或 `vaSyncSurface` 失败，不挂死、不出脏图 |

## 安装与切换

```bash
sudo ./switch-mwv207.sh status        # 用户态栈 + KMD 身份
sudo ./switch-mwv207.sh umd install   # 安装/切换到开源用户态栈（快照 + 自检）
sudo ./switch-mwv207.sh umd verify    # 安装自检（零 env、只读）
sudo ./switch-mwv207.sh umd rollback  # 回滚到上一份快照
sudo ./switch-mwv207.sh kmd stage     # 自建 KMD 放入 DKMS（需重启生效）
sudo ./switch-mwv207.sh all install   # KMD + UMD 一起装（推荐，别漏 KMD）
sudo ./switch-mwv207.sh stack oss     # 从厂商栈切回（重启）
```

安装后系统级入口为 `/usr/local/sbin/mwv207-oss-switch`；载荷与自检工具放在
`/var/lib/mwv207-oss/`。

> `umd install` 只覆盖用户态（GL/EGL/VA/VDPAU/DDX/glamor/Xorg 核心 + 配置）；
> KMD 模块走 `kmd install`/`kmd stage`，或直接用 `all install`。

## 验收

```bash
tests/verify-installed.sh <srcversion>                      # 24 项：版本/GL/引擎/VAAPI/解码/TDR
DRI_DIR=/usr/local/lib/mwv207-oss tools/gl-regression.sh    # 9 项：GL/GLES + 双源混合 + dmabuf + glmark2
LIBVA_DRIVERS_PATH=/usr/local/lib/mwv207-oss tools/vp9-regression.sh   # 20 个码流逐字节比对
LIBVA_DRIVERS_PATH=/usr/local/lib/mwv207-oss tests/vp9-12bit/run-vp9-12bit.sh  # 12bit 拒绝行为
bash tests/jpeg-width/check.sh                              # 16 宽度 + DRI 段（JPEG 任意宽度）
bash tests/j2d-copy/check.sh                                # 2D fill/copy 4 尺寸（归档，不接入）
```

r62 实测（2026-12-07，payload-62，`admin` + `DISPLAY=:0`）：`verify-installed`
**PASS=21 FAIL=0 SKIP=3**（TDR/dmesg 段需 root，非 root 运行时 SKIP）、
`tests/jpeg-width/check.sh` **全部宽度 PASS**（PSNR 66–74 dB）、
H.264 非 128 对齐宽度扫描 **10/10 与软解逐字节一致**（含 1080×1920、1088×1920）、
VP9 p1080/p360 与 HEVC p1080 **无回归**。

## 性能基线（1920×1080 附近、关掉浏览器）

| 项目 | 数值 |
|---|---|
| glmark2（`:duration=2` 全套 / 离屏 `build --off-screen`） | 1361 / 5180 |
| present 300² / 800×600 / 1080p | 0.068 / 0.352 / 1.388 ms |
| 纹理上传 1024² 小块 / 全张 | 0.02 / 1.27 ms |
| `glBufferSubData` 4 MB / `glMapBufferRange` 读 | 0.30 ms（13.2 GB/s）/ 0.26 ms（14.9 GB/s） |
| `glReadPixels` 4 MB | 3.54 ms（受 DMA 引擎约 2 GB/s 限制） |
| 硬件解码 1080p（不下载帧） | VP9 162 / H.264 300 / HEVC 316 fps |
| `scale_vaapi` 1080p→720p | 146 fps |
| JPEG 硬解 200 帧 | 1920×1080 0.17 s（软解 0.95 s）、4096×4096 0.44 s（软解 6.44 s） |

## 已知限制

- **编码**、**Vulkan**、**H.264 Multiview/StereoHigh**、**AVS/AVS2**、
  **VP9 12-bit**：本 SKU 或闭源栈不可达（证据见 `docs/UNRESOLVED.md`）。
- **2D 引擎**：命令编码、提交链路与 fill/copy 生成库均已打通（`tools/j2d/`、
  `tests/j2d-copy/`），但实测 fill 19.1 GB/s（PE 24.8）、copy 写带宽 7.68 对 blit
  8.76 GB/s，并发时抢显存带宽使 PE 掉 60%，**判定不接入** UMD/present；保留为
  能力与取证资产（`docs/HANDOVER-2D.md`）。
- **JPEG 仅 baseline**：8-bit、实测 4:2:0，任意宽度；非 baseline（4:4:4 / 12-bit）未实现。
- **DE 平铺扫描出**：本机镜像不可达，窗口平铺只能靠 UMD 侧“平铺渲染 + 线性影子”。
- **GTT 容量**：硬件 32 位 DMA 寻址使可用 GTT 只有约 1.7 GB（`ZONE_DMA`）；驱动以
  `gtt_spill_mb`（默认 1200）把大 BO 主动分流到 VRAM，避免 GTT 见底后
  `GFP_DMA` direct reclaim 自旋（§11.48/§11.55）。
- **draw 密集场景**与厂商仍有 5–14× 差距，主因是 present 固定拷贝（厂商为
  零拷贝异步翻转）与每帧固定路径；像素密集场景差距 1.2–1.7×，属 ISA 边界。
  窗口态 present 额外固定一份 swap 拷贝（§11.56 定论），全屏一直走 page flip。
- VP9 1080p 解码在不同构建间有 165–220 fps 的波动，尚未完全归因。

## 目录

| 路径 | 内容 |
|---|---|
| `switch-mwv207.sh` | 统一安装/切换/回滚脚本（用户态 + 内核态 + 厂商栈切换） |
| `src/mwv207-umd/` | Mesa 24.1.2 UMD（`drivers/mwv207`、`winsys/mwv207`、视频编解码） |
| `src/kernel-6.6/` | KMD（DKMS 打包，唯一维护内核 6.6.159） |
| `tools/` | 构建（`build-umd.sh`）、载荷（`make-payload.sh`）、回归（`gl/vp9-regression.sh`）、基准（`perf-suite.sh`）、2D（`j2d/`） |
| `tests/` | 硬件验收套件（解码逐字节比对、present/上传/回读基准、健壮性、VAAPI 逐位一致、JPEG 任意宽度、2D） |
| `docs/` | 交付说明 `DELIVERY.md`、未解问题总账 `UNRESOLVED.md`、交接 `HANDOVER.md`、寄存器参考 |
| `reports/` | 各项分析与对照报告 |
| `payload-62/` | 当前载荷（r62） |

补充交接文档：

- [docs/HANDOVER-2D.md](docs/HANDOVER-2D.md)：2D 引擎数据通路的完整交接（协议/寄存器/命令编码/未解缺口/工具）
- [docs/HANDOVER-ZEROCOPY-PRESENT.md](docs/HANDOVER-ZEROCOPY-PRESENT.md)：厂商"零拷贝异步翻转"present 架构的移植方案（对照/证据/三条路线/止损）

## 文档入口

- **[交付说明](docs/DELIVERY.md)** —— 版本校验、安装/回滚、验收矩阵、维护方法
- **[未解问题总账](docs/UNRESOLVED.md)** —— 已修索引、残余问题与边界证据
- **[交接文档](docs/HANDOVER.md)** —— 系统/仓库布局、方法学、历史提交索引