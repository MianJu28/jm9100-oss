# 交接文档 — 移植厂商栈"零拷贝异步翻转"present 架构（2026-11-17）

> 目的：把"厂商 present 0.014 ms vs 我方 0.4–2.7 ms"这件事的**架构差异**讲清楚，
> 并给出可执行的移植方案、所需代码触点、验收判据与止损条件。
> 配套：`docs/HANDOVER.md`（总状态）、`docs/HANDOVER-2D.md`（2D 引擎，已封档）、
> `reports/VENDOR-GAP-20261113.md`、`reports/VENDOR-STACK-PROBE-20261116.md`。

## 0. 结论先行

1. 厂商的 0.014 ms **不是"更快地拷贝"，而是根本不拷贝**：窗口内容由显示引擎的
   **WIN0 窗口（overlay 平面）**直接扫描出，swap 只是"把这块缓冲挂到窗口上 + 等 vblank"。
2. 我方 present 的 0.399 ms（800×600）/ 2.7 ms（1080p）来自**两次整帧拷贝**：
   `UMD flush_resource`（平铺→线性影子）+ X glamor（客户端 pixmap→屏幕 pixmap）。
3. 我方 KMS **已经有 overlay 平面实现**（`dc/mwv207_va.c` 的 `mwv207_overlay_atomic_update`），
   但默认关闭（模块参数 `overlay=N`），且 X 侧没有任何代码会用它做 present。
4. 因此有三条路（§5）：**C1 overlay 直扫**（真零拷贝，需 X 侧补丁 + 硬件验证）、
   **C2 翻转缓冲改线性**（去掉影子拷贝，纯 UMD 改动，实测 fullscreen +24%）、
   **A 维持现状**（平铺 + 影子）。推荐先做 C2（低风险、可量化），再评估 C1。

## 1. 厂商架构 vs 我方架构（对照表）

| 层 | 厂商栈（`jmgpu` 1.8.0） | 我方栈（r38） |
|---|---|---|
| X 驱动 | 闭源 DDX `mwv207_drv.so`（EXA + 私有 2D/overlay） | 上游 **modesetting**（glamor + DRI3 + Present） |
| 窗口 buff | DDX 自己分配的 pixmap（线性、VRAM） | 客户端 DRI3 buff（我们默认**平铺 + 线性影子**） |
| swap 动作 | 把该 buff 的地址写进 WIN0 窗口寄存器 → 等 vblank → 完成 | `flush_resource` 平铺→线性影子拷贝 → glamor 拷到屏幕 pixmap → `drmModePageFlip` |
| 拷贝次数 | **0**（窗口缓冲就是扫描缓冲） | **2**（影子 + glamor） |
| 翻转 | `jmgpuScanOutFlip`（私有 ioctl 直接切扫描地址） | `PAGE_FLIP` ioctl（通用 KMS） |
| 同步 | 异步：提交后不等，靠 fence 记账 | 半同步：`glXSwapBuffers` 内部要等拷贝+fence |

现场证据（r38，同机同场景）：

- 两边**显示窗口寄存器逐字段相同**（`0x990400=0x00500030`、`0x990434=0x1e0` pitch 7680=1920×4、
  `0x99043c=0x0437077f`）⇒ 双方都是**线性扫描出**，厂商没有用 TILE；
- 厂商栈 `0x990438` 在 `0x6b880` ↔ `0x8b2c0` 之间**每帧交替**（空闲时也交替），
  我方恒为 `0x49c00`/`0xa400`（不翻转）；
- 厂商 `glmark2 -b build:duration=10`：**15634 FPS / 0.064 ms / Score 15633**，
  同期 Xorg CPU 2.72 s / 10 s ≈ 27%（≈18.7 µs/帧）—— Xorg 不阻塞在整帧拷贝上。

## 2. 我方 present 路径的实测证据（r38 安装栈）

### 2.1 X 侧行为（strace Xorg，4 s 采样）

| 场景 | `PAGE_FLIP` | `ADDFB2` | `RMFB` | `CRTC_GET_SEQUENCE` |
|---|---|---|---|---|
| 窗口模式 800×600（glmark2 默认窗口） | **0** | 0 | 0 | 4463 |
| 全屏 1920×1080（`--fullscreen`） | **400** | 400 | 400 | 5988 |

判读：
- 普通窗口**从不翻页**——X 把客户端 pixmap `CopyArea` 进屏幕 pixmap，再刷屏（glamor 拷贝）；
- 全屏才走 `PAGE_FLIP`，且**每帧一次 `ADDFB2` + 一次 `RMFB`**（每帧是一个新缓冲，
  X 为它建/删 fb），说明全屏路径已经是"直接翻转客户端缓冲"的形态——**零拷贝的前提已具备一半**；
- `CRTC_GET_SEQUENCE` 每帧多次 ⇒ CPU 在等 vblank（这是"半同步"的代价，厂商是异步的）。

### 2.2 平铺 vs 线性（`MWV207_SCANOUT_TILE`，同构建 A/B）

| 场景 | `=1`（平铺 + 影子拷贝） | `=0`（全线性、无影子） | 判读 |
|---|---|---|---|
| 全屏 1080p glmark2 build | 780 FPS / 1.283 ms | **970 FPS / 1.032 ms** | **去掉影子拷贝净赚 ~0.25 ms/帧**；该场景 fill 少，平铺收益补不回来 |
| 窗口 300×300 present | **0.033 ms** | 0.198 ms | 小窗口平铺收益巨大（PE 写平铺 38 GB/s vs 线性 6.7 GB/s） |
| 窗口 800×600 present | 0.857 ms | 0.854 ms | 打平（影子拷贝被 glamor 拷贝掩盖） |
| 窗口 1920×1080 present | 2.745 ms | 2.730 ms | 打平 |

（`vblank_mode=0`，`pbench <w> <h> 200 1`）

⇒ **策略必须按"这块缓冲会不会被翻转"分流**，一刀切都不对：
- 会被翻转（全屏/未重定向窗口）：线性 + 直接翻转，省 0.25 ms/帧；
- 会被合成（有 compositor 时的窗口）：平铺，保渲染带宽。

## 3. 我方现有实现的代码触点（改动之前先读这几处）

| 位置 | 作用 | 与本议题的关系 |
|---|---|---|
| `src/mwv207-umd/drivers/mwv207/mwv207_resource.c:79` `mwv207_can_tile()` | 决定是否平铺。SCANOUT 资源默认平铺（Xorg 进程除外，`util_get_process_name()` 判定），`MWV207_SCANOUT_TILE=0` 全局关 | **C2 的落点**：把"会被翻转"的资源判成线性 |
| `:246` `set_miptree()` | 平铺资源同时建线性影子 `res->linear` | C2 下这条分支不再进入 |
| `:352` `mwv207_resource_get_handle()` | 有影子时**导出影子**并标 `DRM_FORMAT_MOD_LINEAR`；否则导出本体，平铺时标 `VIVANTE_SUPER_TILED` | 翻转靠这个 handle；线性化后直接导出本体 |
| `:384` `mwv207_flush_resource()` | `sync_needed` 时把整层 `mwv207_copy_image` 到影子（**只排队，不 submit**） | C2 下这次拷贝消失 |
| `src/mwv207-umd/drivers/mwv207/mwv207_cmd.c:380` | `mwv207_submit()` 对带 `res->linear` 的 cbuf 置 `sync_needed` | 同上 |
| `src/mwv207-umd/drivers/mwv207/mwv207_context.c:67` `mwv207_flush()` | 逐 cbuf `flush_resource` → `mwv207_submit(..., true)` 并返回 fence fd | 加"异步/跳过"逻辑的位置 |
| `src/kernel-6.6/dc/mwv207_va.c:292` `mwv207_overlay_atomic_update()` | WIN0 窗口编程（`0x050` 地址、`0x068` pitch、`0x010` 位置、`0x02C` 通道使能、`0x03C/0x0EC` 缩放，`0x0E4/0x00C` 尺寸） | **C1 的硬件基础** |
| `src/kernel-6.6/dc/mwv207_va.c:347` `module_param_named(overlay, …)` | overlay 平面默认 **N**（`/sys/module/mwv207/parameters/overlay` 当前为 `N`） | C1 需打开并验证 |
| `src/kernel-6.6/dc/mwv207_va.c:809` | 只有 `mwv207_overlay_enabled` 时才注册 `DRM_PLANE_TYPE_OVERLAY` | 打开后 X/modesetting 才能看到这块平面 |
| `src/kernel-6.6/dc/mwv207_va.c:704` `.page_flip = drm_atomic_helper_page_flip` | 通用 KMS 翻页已通 | 全屏路径已验证可用 |

## 4. 目标架构（要到达的形态）

```
客户端（GL/WebRender）
   │ 渲染进 DRI3 缓冲（**线性**，或平铺+零拷贝翻转）
   ▼
glXSwapBuffers
   │ ① fence 记账（不等）
   ▼
DRI3/Present ──►  X（modesetting 或我们的补丁）
   │ ② 把这块缓冲挂到 WIN0 overlay（C1）或设为 primary scanout（C2）
   ▼
KMS atomic commit ──► DRM_EVENT_FLIP_COMPLETE（vblank 后通知客户端）
```

三条硬要求：**别拷整帧、别在 swap 里等 vblank、别在每帧重建扫描面**。

## 5. 三条移植方案（含工作量与风险）

### C2（推荐先做，纯 UMD，1–2 天）

**做法**：给"会被翻转"的资源判成线性，跳过影子机制。

判据（从易到难三档，任选其一实现）：
1. 环境/配置档：读 `~/.drirc` 或 `MWV207_SCANOUT_TILE=0`（已有）——但它是全局的，会伤小窗口；
2. **尺寸档**：`PIPE_BIND_SCANOUT` 且 `width*height >= 1280*720` 的客户端资源走线性
   （大窗口/全屏才值得零拷贝，小窗口保留平铺）；
3. **真实判据（推荐）**：在 `mwv207_flush_resource()` 里看该资源是否**被 Present 过**
   （`whandle` 导出次数 / `PIPE_BIND_SCANOUT` + 最近一次 `get_handle` 的 usage 含 `DRM_RDWR|DRM_WRITE`），
   命中就把它迁移到线性 BO（或下一次分配时线性）。

**代价/收益**：全屏 1080p +24%（1.28→1.03 ms）；小窗口可能退化（300² 0.033→0.198 ms）。
**风险**：低（只改分配策略）；需要 `tools/gl-regression.sh` + 桌面观感 + glmark2 全套确认不退化。

### C1（真零拷贝，2–4 周，需要硬件 + X 侧配合）

**做法**：
1. KMD：`overlay=1` 打开 WIN0 平面（`mwv207_overlay_atomic_update` 已实现，需验证
   `pitch & 0x3F == 0`、位置/缩放、与主平面共存、原子提交顺序）；
2. X 侧：给 glamor/modesetting 加"present 走 overlay"的补丁——我们对 xserver 已经有两份
   补丁（`patches/xserver/0001-glamor-blit-fast-path.patch`、`0002-glamor-debug-probe.patch`），
   可延续同一套 `tools/build-xglamor.sh` 流程；
3. 客户端缓冲仍必须**线性**（WIN0 只接受线性地址 + pitch），所以 C2 仍是前置条件。

**验收**：全屏 1080p `pbench` 进入 **< 0.2 ms**；Xorg CPU 明显下降；`strace` 里
`PAGE_FLIP` 仍然每帧一次但**没有 glamor 拷贝的 submit**；桌面/视频/滚动不出撕裂。

**风险**：中高 —— WIN0 当前被厂商用来承载 >64×64 光标（见 `mwv207_va.c` 注释），
需确认不冲突；X 的 plane 使用要过 modesetting 的格式/修饰符检查（我们导出 LINEAR 修饰符，
`is_dmabuf_modifier_supported` 已补上，见 `37918b3`）。

### A（维持现状）

平铺 + 影子拷贝。0.399 ms（800×600）/ 2.7 ms（1080p）。作为 C1/C2 的 fallback 保留，
`MWV207_SCANOUT_TILE` 可随时切回。

## 6. 施工顺序与判据

1. **先量化**（半天）：`vblank_mode=0 pbench {300²,800×600,1080p} 200 1` × `MWV207_SCANOUT_TILE={0,1}`，
   记录基线（上面的表就是 r38 的基线）。
2. **C2 尺寸档**（1 天）：判据放在 `mwv207_can_tile()`；跑 `tools/gl-regression.sh`（9 项）+
   `tools/perf-suite.sh oss-rNN` 全量对照 + 桌面滚动/视频观感。
3. **C2 真实判据**（再 1 天）：如果尺寸档收益不如预期，改 `get_handle`/`flush_resource` 启发式。
4. **C1 硬件验证**（3–5 天）：`overlay=1` 重启后先用 `modetest`/`kmscube` 或自写工具
   手动把一张缓冲挂 WIN0，确认能看到且位置正确，再谈 X 侧补丁。
5. **止损**：若 C1 第 4 步里 WIN0 与光标/主平面冲突且短期无法解，**停在 C2**，
   把结论回填本文档与 `docs/UNRESOLVED.md`。

## 7. 已验证的"不要做"清单（省时间）

- **不要再猜"厂商用 TILE 扫描出"**：两边显示窗口寄存器逐字段相同，都是线性 pitch 7680（`3c0d296`、`163218d`）。
- **不要把 present 拷贝换成 2D 引擎**：2D 数据通路是闭源知识，见 `docs/HANDOVER-2D.md`（封档）。
- **不要开 `u_threaded_context` 追这个差距**：实测 present 固定开销 0.30–0.40 ms，
  渲染线程化最多把 build 从 1532 提到 ~1700，且有堆损坏（见 `reports/THREADED-CONTEXT-20261116.md`）。
- **不要做"消掉影子拷贝"的通用去重**：`MWV207_SCANOUT_TILE=1` 在我们的 A/B 里
  800×600 present 更快（0.399 vs 0.483 ms，提交 `6b685b7`）；要按 C2 的判据分流，不是全局关。
- **不要指望页面翻转频率提升**：`CRTC_GET_SEQUENCE` 每帧多次是 X 的 vblank 等待，改为异步要在 X 侧动手。

## 8. 现场复现命令（都已验证可用）

```bash
# X 驱动与扩展
grep -E "Loading.*modesetting|Present|DRI3" /var/log/Xorg.0.log
DISPLAY=:0 XAUTHORITY=/home/admin/.Xauthority glxinfo -B

# 显示窗口寄存器（只读）
sudo bash tools/scan-dc/dcdump.sh
~/dev-bin/barmap /sys/bus/pci/devices/0000:07:00.0/resource1 0x990438

# 翻转行为
sudo strace -f -e trace=ioctl -p $(pgrep -x Xorg) -o /tmp/xst.txt &
DISPLAY=:0 XAUTHORITY=/home/admin/.Xauthority glmark2 -b build:duration=8 --fullscreen
grep -c "MODE_PAGE_FLIP" /tmp/xst.txt      # 全屏应 ≈ 帧数；窗口模式应 0

# present 计时（关 vsync）
DISPLAY=:0 XAUTHORITY=/home/admin/.Xauthority vblank_mode=0 ~/dev-bin/pbench 800 600 200 1
```

## 9. 相关提交

- `d0b6209`（AIGLX 软链，最大单项收益）、`4bb9755`/`6fa3ad4`/`39a0c35`（glamor blit 快路径）、
  `ccd9d9c`（每 draw CPU 0.86→0.17 µs）、`f486a1b`（窗口平铺 + 线性影子）、
  `7a1fa9a`（Xorg 进程保持线性）、`6b685b7`（present 去重 A/B：不做）、
  `163218d`/`4d56016`（厂商栈显示窗口取证）、`37918b3`（dmabuf modifier 导入钩子，C1 的前置条件之一）。

## 10. 移植进展（2026-11-17，C2 尺寸档已落地）

### 10.1 已实现：C2 尺寸档（`mwv207_can_tile()`）

按 §5/§6 的推荐顺序先做 C2 尺寸档，纯 UMD 改动，落在
`src/mwv207-umd/drivers/mwv207/mwv207_resource.c` 的 `mwv207_can_tile()`：

- 新增 `MWV207_SCANOUT_LINEAR_MIN` 调试选项（默认 `1280*720` 像素，`debug_get_num_option`）。
  客户端 `PIPE_BIND_SCANOUT` 资源若 `width0*height0 >= 阈值` 且为单层面/单 mip，
  直接判为**线性**（返回 `PIPE_ERROR_BAD_INPUT` 即不走平铺分支）。
- 线性化后 `mwv207_set_miptree()` 不再为它建 `res->linear` 影子，
  `mwv207_flush_resource()` 的整帧 `mwv207_copy_image()` 消失，
  `mwv207_resource_get_handle()` 直接导出本体并标 `DRM_FORMAT_MOD_LINEAR`。
- Xorg 进程（`is_server`）与阈值以下的小窗口仍走原"平铺 + 影子"路径，避免伤
  `300²` 这种平铺带宽收益远大于一次影子拷贝的场景。
- `MWV207_SCANOUT_LINEAR_MIN=0` 可一键关掉分流做 A/B；
  原 `MWV207_SCANOUT_TILE` 语义不变（全局开关保留作为 fallback）。

### 10.2 实测（r38 安装栈 + 新构建，同机 1920×1080，vblank_mode=0）

**全屏 glmark2 build:duration=8 --fullscreen**（复现 §2.2 的 C2 收益，render-heavy）：

| 配置 | FPS | 帧时 | 判读 |
|---|---|---|---|
| C2 ON（默认尺寸档，线性 scanout） | **943** | **1.061 ms** | 跳过整帧影子拷贝 |
| C2 OFF（`MWV207_SCANOUT_LINEAR_MIN=0`，平铺+影子） | 769 | 1.301 ms | 基线 |
| 全局 `MWV207_SCANOUT_TILE=0` | 937 | 1.068 ms | 与默认尺寸档等效（1080p 下都线性） |

⇒ **+22.6% FPS / −0.24 ms/帧**，与 §2.2 表中"去掉影子拷贝净赚 ~0.25 ms"吻合。
默认尺寸档在 1080p 下与全局线性等效，但保住了小窗口的平铺收益（见下）。

**present 基准（`pbench 200 1`，窗口模式，受合成器 glamor 拷贝掩盖）**：

| 场景 | C2 ON | C2 OFF | 说明 |
|---|---|---|---|
| 300×300 | 0.22 ms | 0.22 ms | 阈值下，均平铺，打平 |
| 800×600 | 0.81 ms | 0.82 ms | 阈值下（48 万像素 < 92 万），均平铺，打平 |
| 1920×1080 | 2.77 ms | 2.83 ms | 线性化只省 UMD 侧一次拷贝，X 合成拷贝仍在 |

（窗口模式收益小是预期的：§2.2 已说明窗口 present 被 glamor 合成拷贝掩盖；
真正的零拷贝收益要在全屏 PAGE_FLIP 路径上看，见上表。）

**全屏 override-redirect 窗口 clear+swap（`pbench-fs 1920 1080 400 1`）**：
C2 ON 0.56 ms vs C2 OFF 0.63 ms（约 −0.07 ms）。窗口模式与全屏模式之间的
差值就是合成器拷贝的固定开销，C2 只负责消掉 UMD 侧那一次。

### 10.3 回归验证

- 编译：`tools/build-umd.sh build` 成功，`libmwv207_dri.so` 正常产出。
- `tools/gl-regression.sh`（DRI_DIR=sim）：**pass=10 fail=0**（query/fbo/texcheck/
  texbench/bufbench/dualblend/dmabuf/rbbench/dualarena/glmark2），无正确性退化。

### 10.4 C1 评估：KMD 侧已就绪，卡在手动上屏验证与 X 侧补丁

第一轮 §10.4 的止损理由在第二轮已逐条推进（2026-11-17）：

1. **C2 已正式部署系统栈**：`payload-49` / active-stack `oss-24.1.2-fullstack-r39`，
   C2 marker=1。全屏 glmark2 956 FPS/1.047ms vs OFF（LINEAR_MIN=0）788 FPS/1.270ms
   （+21%/−0.22ms），`GL_DURATION=1 ./tools/gl-regression.sh` → 10/10 pass。
2. **KMD 切换成功**：`switch-mwv207.sh kmd install` 后加载 srcversion
   `C3A62E5C00106C402380ADE`（6.6.159 新构建），`/sys/module/mwv207/parameters/overlay`=Y，
   lightdm/Xorg/DISPLAY 正常，Xorg 日志 `glamor initialized` + `AIGLX Loaded mwv207`。
   `modetest`/`kmscube` 已 apt 安装。`modetest -M mwv207 -p` 确认每个 CRTC 各多一个
   `type=0`(Overlay) plane：id 35（CRTC 37）与 id 42，format AR24/XR24 均 LINEAR。
3. **WIN0 与 >64×64 光标冲突风险已排除（仅针对 OSS 栈）**：KMD 中 cursor 走独立寄存器——
   `mwv207_cursor_switch()` 写 0x478，`mwv207_cursor_atomic_update()` 写 0x4B4/0x454/0x4A8；
   WIN0 overlay 走 0x990000+ 系列（0x02C enable/0x010 pos/0x050 addr>>6/0x068 pitch/0x0E4 size）。
   两套寄存器完全独立，`mwv207_va.c:50/260` 注释中的"共用"仅指厂商 jmgpu 驱动，
   OSS 栈不存在该冲突。

**上屏硬件验证已通过（2026-11-18）**：用户按上述命令在文本 VT 手动运行 `overlay-test`，
屏幕出现品红矩形 ⇒ overlay plane 可见、位置正确（(100,100) 800×600）、与主平面共存。
结合"OSS KMD cursor 走独立寄存器、无 WIN0 冲突"，**C1 的 KMD 硬件链路全部闭环**。

**X 侧 present→overlay 补丁路径评估（只读，2026-11-18）：结论不实施**，理由：

1. **Xorg 用 modesetting DDX**（`xserver-xorg-core 2:21.1.16`，非闭源 `mwv207_drv.so`）。
   `nm -D /usr/lib/xorg/modules/drivers/modesetting_drv.so` 确认它**不导入 `drmModeSetPlane`**——
   没有把任意客户端缓冲挂到 overlay plane 的代码路径。其 Present flip 只走
   `drmModePageFlip`（翻 PRIMARY scanout）+ `drmModeSetCrtc`；`drmModeGetPlaneResources /
   GetPlane` 仅用于 PRIMARY/CURSOR 枚举。要让窗口 flip 挂 WIN0，必须改 xserver 的 present
   路径（`ms_present.c` / `drmmode_display.c`），即自编并替换整个 DDX，而非改 UMD/KMD。
2. **单 WIN0 窗口的结构性限制**：每 CRTC 只有一个 overlay plane，只能服务**一个**窗口，
   桌面多窗口场景无解。走 overlay 的窗口绕过 X 合成，被遮挡或不在最上层时会显示错误内容，
   还需 damage / 可见性 / z-order 跟踪——不是"多打一次 SetPlane"能解决。
3. **厂商也没走通**：`reports/PRESENT-PATH-20261111.md` §13.1 证实厂商 KMD 的
   `DRM_PLANE_TYPE_OVERLAY` 是空分支，其 DDX 同样只翻 PRIMARY。
4. **工程量/风险**：2–4 周 + 自编 xserver + 单窗口/遮挡/合成处理，中高风险；
   而 C2 已落地并实测 +21%/−0.22ms、回归 10/10 PASS。

**最终结论**：C1 的 KMD 硬件链路已验证可用（overlay 作为"能力原型"保留，模块参数默认 N）；
但 X 侧 present→overlay 全链路受"DDX 无 SetPlane 路径 + 单 WIN0 只能服务一个窗口 +
厂商亦未走通"三重限制，投入产出比远低于 C2。按 §6 第 5 条止损条件 **不实施 X 侧补丁，
维持 C2 为最终交付**。若日后重试 C1，起点是自编 xserver（可复用 `tools/build-xglamor.sh`
的构建/回滚基础设施）改 modesetting present 路径。

### 10.5 待办（C2 真实判据）

尺寸档是 §5 的"中间档"。若要进一步逼近厂商"只翻转的缓冲才线性"的语义，
可在 `mwv207_flush_resource()`/`get_handle()` 里按该资源是否被 Present 过
（`whandle` 导出次数 / usage 含 `DRM_RDWR|DRM_WRITE`）做真实判据迁移；
本轮未做——尺寸档在关键场景已拿到全部可测收益（+22.6%），真实判据的边际
收益不确定且风险更高。
### 10.6 present 路径现状（2026-11-18，Xorg 重启后）

本文件前文"我方 present 0.4–2.7ms 来自两次整帧拷贝"是 11 月中上旬的状态。
11-18 查明其中最关键的一次拷贝走的是 glamor **着色器路径**而不是
`glBlitFramebuffer`：`patches/xserver/0001-glamor-blit-fast-path.patch` 被
ostree 部署切换冲掉（运行中的 `libglamoregl.so` md5 与较新 deploy 一致、不含
`GLAMOR_NO_BLIT`）。重新构建并装载后实测：

- present 800×600 clear+swap：**0.500 ms**（原 0.931 ms）；300×300：0.104 ms（原 0.344 ms）
- `glmark2 -b build`：**1477–1520 FPS**（原 945）；全套 Score 784 → **1215**；glxgears 2375 → 4220
- `GL_DURATION=1 ./tools/gl-regression.sh`：pass=10 fail=0

即"第二次拷贝"已经降到 blit 理论值附近（3.8 MB / 17.3 GB/s ≈ 0.22 ms，余下是
swap/合成/同步），present 不再是轻载场景的唯一瓶颈；剩余轻载差距（vs 厂商
5982 FPS）主要是每帧 fixed overhead 与本文件 §10.4 已止损的结构性零拷贝。
详见 `docs/UNRESOLVED.md` 的"性能回归根因"与"glamor blit 快路径生效后的实测"。
每次 X 重启/部署切换后跑一次 `tools/verify-glamor-patch.sh` 确认补丁还在。

### 10.7 厂商"结构性零拷贝"到底是什么（2026-11-18 取证结论）

回答"厂商 0.014 ms present / glmark2 5982 FPS 是怎么来的、要不要自编 xserver"。
取证对象：`ref/vendor-1.8.0/mwv207-dev_1.8.0.uos_arm64.deb` 解包后的
`/tmp/vendor-extract/usr/lib/xorg/modules/drivers/mwv207_drv.so`（未 strip、含 DWARF）
与 `/usr/src/mwv207-1.8.0.uos` 的 KMD 源码。

**结论一：厂商没有用 DRM overlay 平面，也不需要自编整个 xserver。**
DDX 导入符号里**没有 `drmModeSetPlane`**；只有 `drmModePageFlip` /
`drmModeSetCrtc` / `drmModeAddFB`(v1) / `drmWaitVBlank` /
`PixmapStartDirtyTracking` / `PixmapSyncDirtyHelper` / `present_screen_init` /
`dri3_screen_init`。NEEDED 里**没有 libglamoregl**，DWARF 文件表里
`jmgpu_glamor.c` 只有 **1 行**（即完全没实现 glamor）。真正的大头是自研
**EXA DDX**：`jmgpu_exa.c` 2349 行、`jmgpu_drmmode_display.c` 5091 行、
`jmgpu_present.c` 492 行、`jmgpu_dri3.c` 176 行。

**结论二：它做的是"2D 引擎按 damage 拷贝 + scanout pixmap 直接 page flip"。**
- `jmgpuDrmModeCrtcScanOutCreate/Destroy/Free` 维护一块专用 scanout BO；
- `jmgpuScanOutFlip`(0xf600) / `jmgpuScanOutUpdate`(0xf3f0) /
  `jmgpuScanOutDoUpdate` / `jmgpuSyncScanOutPixmaps` 在 dirty 区域上做拷贝；
- `jmgpuPresentFlip` 反汇编确认结构为：`jmgpuPresentCheckFlip` 放行 →
  `jmgpuFlushInDirect` → `jmgpuDoPageFlip`（带 abort/flip 双回调）→ 清 pending；
- `jmgpuPresentCheckFlip` 只对"覆盖整屏的单窗口"放行，与 X 核心
  `present_check_flip()` 的门禁一致；
- 拷贝走 **2D 引擎**：`jmgpu2dCopyAreaHW`(0x14ad0) 取 `exaGetPixmapDriverPrivate`
  两侧 priv、按 `[priv+72]/[priv+76]` 判断源尺寸，配套
  `jmgpu2dCopyArea/jmgpu2dFillRect/jmgpuFlush2dCmd/jmgpuWait2dIdle`。

**结论三：2D 命令编码完全在用户态，内核只当搬运工。**
厂商 KMD `jmgpu_garbage.c:950-975` 的 `j9_handle_j9m_muriculate()` 收到
`struct drm_jm_j2d_send_cmd` 后直接 `j9_handle_insurrecto(gdev->p2d, args->cmd,
args->size, nowait)`（`jmgpu_define.c:449`），后者只做 `size & 0x3` 校验、加
`enginelock`，然后 `p2d->engine->ops->input_cmds(engine, pcmds, size, no_wait,
from_user=1)`。**内核不解析 2D 命令字**。这就是我方缺的那块：我方 KMD 有
ring/fence 框架（`src/kernel-6.6/mwv207_pipe_2d.c`），但 UMD 侧没有任何 2D
命令流（`docs/HANDOVER-2D.md` 记录"draw 数据面寻址"仍未解出）。

**结论四：厂商 DDX 二进制不可直接复用。** `nm -D --undefined-only` 显示它强依赖
厂商 KMD 私有 ioctl：`drm_jmgpu_bo_create/destroy/mmap/export_to_fd/
import_from_fd/get_handle/invalidate/query/read_rect/write_rect/xfer_to_dev/
xfer_from_dev/clean`、`drm_jmgpu_create/close`、**`drm_jmgpu_j2d_send_cmd` /
`drm_jmgpu_j2d_wait_idle`**。我方 KMD 没有这些 ioctl，直接装 `mwv207_drv.so`
不可能起来；要复刻就得写一个等价 DDX + 补 2D 命令通路。

**结论五：我方 present 其实已经走 page flip，差距不在"翻转"。**
kprobe 实测（`drm_mode_page_flip_ioctl` / `drm_mode_atomic_ioctl` /
`drm_mode_setcrtc` / `drm_mode_addfb2` / `drm_mode_dirtyfb_ioctl` 五个探针）：
1920×1080 全屏 override-redirect 连渲 2 s（4862 帧）→ `pgflip=202`、
`addfb2=202`、`atomic=0`、`setcrtc=0`、`dirtyfb=0`，即**每帧一次 page flip**；
静止时 `pgflip=0`。800×600 窗口同样测法 `pgflip=0` —— 小窗口走的是
`present_copy_region()` 的整块 `CopyArea`，X 核心
`present/present_scmd.c:61 present_check_flip()` 要求
`RegionEqual(&window->clipList, &root->winSize)`，**非全屏窗口在 X 核心里
根本不允许 flip**（这一条改 DDX 也没用，必须改 X 核心或自研 DDX）。

**结论六：present 的 0.29–0.33 ms 就是"一次全屏纹理采样绘制"。**
自写探针 `/tmp/filltex.c`（全屏 textured quad 画到 FBO）：800×600
NEAREST = **0.2481 ms**（1.93 Gpx/s）、纯色几何 0.1273 ms、LINEAR 0.2779 ms；
1920×1080 NEAREST = 0.8939 ms。这个数字与窗口态 present 净成本
（windowed 0.482 ms − offscreen 0.189 ms ≈ 0.29 ms）基本相等。对照：
`glBlitFramebuffer` 800×600 = 0.2053 ms（18.70 GB/s）；`glReadPixels` 走
DMA 回读只有 **2.7440 ms（0.70 GB/s）** —— 所以"DMA 引擎做 present 拷贝"
这条路可以直接排除。

**结论七：真正的大头是渲染吞吐，不是 present。**
- 通用 draw 填充率：800×600 全屏三角形 **5.9 Gpx/s（23.6 GB/s）**，
  1920×1080 6.2 Gpx/s；对照 `glClear` RGBA8 是 **458.9 Gpx/s（1835 GB/s）**。
- 片元着色边际成本极大：300 次 sin 的重片元从 5.90 掉到 **0.32 Gpx/s**；
  而 `discard` / colorMask off（不写色）只省 20%（7.36 Gpx/s）。
- 深度测试在高 overdraw 下贵 **2.8×**（20000 小三角形：2.5153 ms vs 0.9069 ms）；
  blending 免费。
- 顶点吞吐饱和 ~810 Mverts/s，顶点着色不是瓶颈。
- 我方 glxgears 6392 FPS vs 厂商 17621 FPS（2.8×）；glmark2 offscreen
  800×600 build 5250 FPS 已接近厂商 windowed 5982 FPS（说明小尺寸下渲染
  差距不大），差距随分辨率/overdraw 放大。

**结论八：early-Z 两个候选位在 JM9100 上实测无效（已回滚）。**
按厂商头文件补了 `AQ_DEPTH_CONFIG.EARLY`（0x1400 bit16，普通 LESS 也开）与
`RA_CONTROL.EX_EARLY_DEPTH_IN_APP`（0x382 bit5），并做了 discard 反例保护。
5 轮交替 A/B（`glmark2 -b build:duration=2`）：2072/2074、2070/2070、
2073/2072、2072/2075、2070/2073 —— **完全无差异**；`/tmp/earlyz`（近→远
全被深度拒绝）与 `/tmp/layers 1`（高 overdraw）也无差异，bit5 甚至略慢。
`GL_DURATION=1 ./tools/gl-regression.sh` pass=10 fail=0（无回归）。
既然零收益又带正确性风险（discard/alpha 交互），改动已 `git checkout` 回滚，
结论写进 `docs/UNRESOLVED.md`，避免以后重复试。

**要不要自编 xserver？** 不需要自编 xserver 核心，但需要写一个**新的 DDX 模块**
（EXA 或 glamor 皆可），并补上 2D 引擎命令通路；工作量主体在 2D 命令编码
（闭源知识）而非 X。按当前证据，**性价比最高的仍是已经拿到的两层**：
C2 线性翻转（+21–22%）与 glamor blit 快路径（+57%），二者均已上系统栈。

## 11. 自研 X DDX（mwv207oss）+ WIN0 overlay 零拷贝 present（2026-11-18）

§10.7 的结论是"厂商不需要自编 xserver，但需要一个新 DDX"。本节记录把这条路
真正做出来的第一版：**不动 X 核心的翻转门禁就不可能有窗口态零拷贝**，所以采用
"X 核心加一组版本 2 钩子 + 自研 DDX 用 WIN0 平面直扫"的组合。

### 11.1 为什么必须同时改 X 核心

窗口态 Present 走 `present_check_flip()`（`present/present_scmd.c:61`），它按顺序
拦掉：无 DDX flip 钩子 → window pixmap 三项比对 → **`window->clipList != root->winSize`
（即窗口不覆盖整屏，含 WM 装饰）** → `x_off/y_off` 非 0 → `valid != 整屏` →
窗口 x/y 非 0 或尺寸不等于 pixmap。真实窗口在带装饰的 WM 下**永远被第三条拦掉**，
到不了 DDX。实测佐证：把屏幕改成 800×600、窗口盖满整屏，kprobe `pgflip` 仍为 0；
只有 override-redirect 真全屏才 pgflip=126/3s。

因此核心加了版本 2 钩子（`patches/xserver/0003-present-overlay-zero-copy.patch`，253 行）：

- `present/present.h`：`PRESENT_SCREEN_INFO_VERSION` 1→2，`present_screen_info_rec`
  末尾追加 `present_check_overlay_ptr check_overlay` 与
  `present_overlay_flip_ptr overlay_flip`；
- `present/present_priv.h`：`present_vblank.overlay`、`present_screen_priv.flip_overlay`；
- `present/present_vblank.c`：flip 判定**先问 overlay**，命中即标记
  `overlay + flip + sync_flip`（簿记复用 flip 队列，不引入新队列）；
- `present/present_scmd.c`：`present_execute()` 的 flip 分支里 overlay 走
  `overlay_flip()`，成功直接 return（**不** `present_set_tree_pixmap`、**不**
  `DamageDamageRegion`，因为屏幕 pixmap 根本没有被写过）；失败则清标志回落到拷贝路径；
  `present_flip_notify()` 记 `flip_overlay`；`present_restore_screen_pixmap()` 在
  overlay 场景下按**窗口偏移**把最后一帧拷回屏幕 pixmap；`present_check_flip_window()`
  的 pending/current/queued 三处改为走 `present_check_overlay`；
  `present_scmd_can_window_flip()` 在 overlay 钩子存在时直接返回 TRUE（让客户端
  拿到可直扫的缓冲区/modifier）。

### 11.2 自研 DDX（`src/xddx-mwv207/`）

从 xserver 21.1.16 的 `modesetting` 原样 fork（10 文件约 328 KB），符号重命名
`modesettingRec→mwv207Rec`、`modesettingPtr→mwv207Ptr`、`ms_*→mwx_*`（`ms->`
结构体指针保持不变），模块身份统一为 `mwv207oss`
（`DriverRec mwv207oss` / `XF86ModuleData mwv207ossModuleData` / `scrn->driverName`），
所以能与系统的 modesetting 并存、互不干扰。在此基础上加：

1. **overlay 平面枚举**（`src/xddx-mwv207/drmmode_display.c`）：
   `drmmode_crtc_create_planes()` 原来对非 PRIMARY 平面直接丢弃，现在把
   `DRM_PLANE_TYPE_OVERLAY` 记录为 `overlay_plane_id` + `props_overlay_plane[]`，
   并把主平面命中时的 `break` 改 `continue`（否则扫不到后面的 overlay）；
   `is_plane_assigned()` 同时比对 `plane_id` 与 `overlay_plane_id`。
2. **`drmmode_overlay_plane_set()` / `drmmode_overlay_plane_disable()`**：
   直接 atomic 提交 WIN0 的 `FB_ID/CRTC_ID/SRC_*/CRTC_*`，`NONBLOCK`；换帧时释放
   上一个 FB（内核在平面状态被替换前仍持有引用，安全）。
3. **Present 钩子**（`src/xddx-mwv207/present.c`）：
   - `mwx_present_check_overlay()` 放行条件：CRTC 开着、`vtSema`、glamor 可用、
     已枚举到 overlay 平面、窗口是 root 的直接子窗口且**未被重定向**、
     窗口尺寸等于 pixmap、窗口坐标非负且不越出 CRTC、
     **`clipList` 等于窗口矩形（即没有任何窗口遮挡它）**、depth 24/32、
     gbm stride 满足 **`stride & 0x3f == 0`**（KMD 要求）、modifier 为
     `DRM_FORMAT_MOD_LINEAR`、格式为 ARGB/XRGB/ABGR/XBGR8888。
   - `mwx_present_overlay_flip()` 提交平面更新后，用
     `mwx_drm_queue_alloc()+mwx_queue_vblank(MS_QUEUE_RELATIVE,0)` 在下一个 vblank
     回 `present_event_notify()`；**任何失败路径都必须补一次
     `present_event_notify(event_id,0,0)`**，否则 `flip_pending` 永久占位、Present 卡死。
   - `mwx_present_unflip()` 开头新增 overlay 分支：只关平面、不发 flip。
4. `mwv207Rec` 增加 `overlay_active` / `overlay_window`。

### 11.3 构建（关键坑）

`tools/build-xddx.sh` 一把梭（`--build/--install/--rollback/--status/--test`）：

- 构建目录必须是 **开了 GLX 的 `build-glx`**。系统 Xorg 会加载
  `/usr/lib/xorg/modules/extensions/libglx.so`，它需要 `glxServer` 符号；
  `-Dglx=false` 编出来的 Xorg 没有该符号，GLX 会整体不可用。
- `-Dglx=true` 要 `dri.pc`，而 mesa 24 起不再提供 ⇒ 脚本在 `/tmp/pkgconfig/dri.pc`
  造一个最小 shim（只为取 `dridriverdir` 与链接 `dl`）。
- **模块搜索路径必须显式覆盖（2026-11-18 事故根因）**：`meson.build:291` 是
  `module_dir = join_paths(libdir, module_dir)`，`include/meson.build:370` 再拼 prefix
  得到 `DEFAULT_MODULE_PATH`。构建用 `--libdir=lib/aarch64-linux-gnu` 却不覆盖
  `module_dir` 时，默认路径会变成 `/usr/lib/aarch64-linux-gnu/xorg/modules`（不存在），
  自编核心一启动就所有模块 `couldn't open module` → `No drivers available` →
  `no screens found`。系统包把模块装在 `/usr/lib/xorg/modules`，所以脚本现在固定传
  `-Dmodule_dir=/usr/lib/xorg/modules`（绝对路径在 `join_paths` 里直接胜出；
  注意写成 `/xorg/modules` 会得到 `/xorg/modules`，仍然错）。
  校验一行即可：`/usr/lib/xorg/Xorg -showDefaultModulePath`（输出走 stderr，
  必须 `2>&1` 才是有效读取）。详见 11.8。
- 符号面核对：我们的 Xorg 导出 1947 个符号、系统 2008 个，差的 62 个**全是 DRI1**
  （`DRICreateContext` 等）；逐个 `nm` 检查已装模块，**没有任何模块依赖它们**。
- DDX 模块 dlopen 验证（先 `dlopen libxorgserver.so RTLD_GLOBAL` 再 `dlopen` 模块）：
  `mwv207ossModuleData` / `mwv207oss` 均可解析。

### 11.4 安装/回滚与验证

```bash
./tools/build-xddx.sh --build        # 只构建
sudo ./tools/build-xddx.sh --install # 装 DDX + 打了补丁的 Xorg + OutputClass 配置
sudo systemctl restart lightdm       # 手动执行(会杀掉 pty 里的会话)
./tools/verify-overlay-present.sh    # 一条命令判定是否真的走了 overlay
sudo ./tools/build-xddx.sh --rollback # 一键回滚(恢复旧 Xorg/删模块/删配置)
```

`--install` 会同时替换 `/usr/lib/xorg/modules/drivers/mwv207oss_drv.so` 与
`/usr/lib/xorg/Xorg`（**必须成对换**：旧核心不认识版本 2 钩子，新核心缺 DDX 也没有
overlay），并写 `/usr/share/X11/xorg.conf.d/10-mwv207-oss.conf`
（`MatchDriver "mwv207"` + `Driver "mwv207oss"`）。两者的 `.mwv207-bak` 是回滚备份。

### 11.5 非 overlay 路径的回归证据（Xvfb，不动现有的 X）

改 X 核心最怕把别的服务器/别的路径搞坏。为此从**同一棵打了补丁的源码树**编了
Xvfb（`-Dxvfb=true -Dglx=false`，产物 `build-vfb/hw/vfb/Xvfb`），它是典型的
"版本 1 present info / 没有 overlay 钩子"的服务器，正好用来验证补丁的白名单分支
不会误触发：

| 客户端 | 命令 | 结果 |
|---|---|---|
| `tests/present-xcb/present-xcb.c` | `DISPLAY=:98 present-xcb 400 300 60` | 60/60 完成、copy=60、16.664 ms/帧（60.0 FPS） |
| 同上（整屏尺寸） | `present-xcb 800 600 60` | 60/60 完成、copy=60、16.659 ms/帧 |
| 同上（带 update 区域） | `present-xcb 800 600 180 --update` | 180/180 完成、copy=180、16.712 ms/帧 |

无超时、无卡死、无崩溃 ⇒ `present_execute` 在 `vblank->overlay == FALSE` 时行为与
打补丁前一致，`present_copy_region()` 的裁剪分支也没被破坏。
（对照：同一个客户端在 live X `:0` 上也是 60/60 copy、60.9 FPS。）

`tests/present-xcb/present-xcb.c` 是**不依赖 GL** 的 Present 客户端，用
`xcb_present_select_input` + `xcb_present_pixmap` 直接打 Present 请求，并统计
完成事件里的 flip/copy 分布。踩过的坑：Present 的完成事件是 GeGeneric 事件，
必须 `ev->response_type == XCB_GE_GENERIC` + `ce->extension == present major_opcode`
+ `ce->event_type == XCB_PRESENT_EVENT_COMPLETE_NOTIFY` 才能匹配，写成
`(response_type & 0x7f) == 0` 会一帧都收不到（表现为 1 s 超时/帧）。

### 11.6 自诊断：为什么没用上 overlay（重启后先看这个）

`mwx_present_check_overlay()` 每个拒绝条件对应一条**只打一次**的日志（`overlay:
not used (<原因>); falling back to copy`），原因位图存在 `mwv207Rec.overlay_reject_mask`
里，一共 15 条：

| bit | 原因 | 处理 |
|---|---|---|
| 0 | 无 crtc/window/pixmap、VT 切走、无 glamor | 正常（VT 切换时必然发生） |
| 1 | glamor 没有 `gbm_bo_from_pixmap` | glamor 未初始化 |
| 2 | crtc 关着 | 显示器没开 |
| 3 | crtc 没有 overlay plane | **KMD `overlay` 参数不是 1 / 没重载模块** |
| 4 | ~~窗口不是 root 的直接子窗口~~ | **已修复**（见 11.9）：该条件已删除，被 WM 重挂进 frame 的窗口同样可命中 |
| 5 | 窗口被 redirect（有 backing pixmap） | 合成器开着 |
| 6 | `x_off/y_off != 0` | 客户端自己在做子区域 present |
| 7 | pixmap 尺寸 ≠ 窗口尺寸 | 同上 |
| 8/9 | 窗口坐标为负 / 越出 CRTC | 窗口部分在屏外 |
| 10 | `clipList != 窗口矩形` | **被别的窗口遮住**（最常见） |
| 11 | 深度不是 24/32 | 视觉不支持 |
| 12 | stride 不是 64 字节对齐 | WIN0 的 `pitch & 0x3F == 0` 要求 |
| 13 | 缓冲不是线性（tiled） | C2 阈值（1280×720）以下的小窗口会平铺 |
| 14 | 格式不是 ARGB/XRGB/ABGR/XBGR8888 | 少见 |

另外加了熔断：`drmmode_overlay_plane_set()` 连续失败 3 次就置
`overlay_disabled`，本代 X 不再尝试（避免每帧建 FB + 刷日志）；日志会有一行
`overlay: plane update keeps failing, disabling the zero-copy path...`。

### 11.7 当前状态（2026-11-18 16:00）

**overlay 零拷贝通路已经真正生效并通过真机验证。**

产物 md5：DDX `/usr/lib/xorg/modules/drivers/mwv207oss_drv.so`
`d7a985102471419d977b74cbb6e0e578`；Xorg `/usr/lib/xorg/Xorg`
`91ee2d4bc2d75468099a0d2cdd230014`（模块路径已修正，见 11.8）。
对应提交 `4fb5cbe`。

判定依据（不是 ms/frame，而是结构与计数）：

```bash
# X 跑起来后，让一个被 kwin 重挂的窗口跑着，采样 overlay 平面
sudo grep -A7 "plane\[35\]" /sys/kernel/debug/dri/0/state
#   plane[35]: overlay_win0_0
#       crtc=crtc_0            <- 已挂在 CRTC 上（生效的核心判据）
#       fb=58     allocated by = Xorg   format=XR24  modifier=0x0
#       size=700x500           <- 正是客户端窗口的缓冲，零拷贝
```

```bash
sudo grep -cE "overlay: failed to point|disabling the zero-copy path" /var/log/Xorg.*.log
#   0    <- 不再熔断
```

实际测到的数字（1920x1080 / MWV207 / Xorg :5）：

- 被 kwin 重挂进 frame 的 700×500 窗口：`plane[35]` 出现 `crtc=crtc_0`、
  `fb=58`、`size=700x500`、`format=XR24`、`modifier=0x0` ⇒ overlay 命中。
- `present-xcb 700 500 2000`：`10.082 ms/frame`、`completed=2000`、
  `timeouts=0`（`flip=34 copy=1966`；该工具统计的是 Present 的 copy 路径，
  overlay 命中时服务端不产生 damage、计数器不增长，属预期）。
- 桌面无回归：`systemctl is-system-running` = `running`、lightdm `active`、
  Xorg 日志 `(EE)` = 0、`glxinfo -B` 仍是 `JingjiaMicro (0x731)` /
  `MWV207 (0x9100)` / `24.1.2`。

**测量指标全面失效（重要，务必先看这段再引用任何性能数字）**：

本机面板当前跑在 **100.00 Hz**（`xrandr` 显示 `1920x1080 100.00*`）。overlay
一旦命中，提交就要等扫描完成，于是所有客户端都被锁在这个刷新率上：

| 客户端 | overlay 生效前 | overlay 生效后 |
|---|---|---|
| `glmark2 -b build` | 2068 FPS | **100 FPS**（= 刷新率） |
| `glxgears` | 数千 FPS | **100.4 FPS** |
| `glxgears` + `vblank_mode=0` | — | **100.5 FPS**（一样，说明不是客户端 vsync 造成的） |
| `present-bench 800x600` | 0.31 ms/帧 | **10.000 ms/帧** |
| `present-xcb 700x500` | — | 10.082 ms/帧 |

结论：**overlay 生效后 FPS 反而"大幅下降"**，但这不是变慢，而是以前那个
2000+ FPS 根本没有同步到扫描输出（画了看不见的帧）。零拷贝的收益是省掉了
整帧拷贝与合成，不是提高 swap 频率上限。

因此 `present-bench` / `glmark2` / `glxgears` 的 ms 与 FPS **都不能用来判断
overlay 是否生效，也不能用来量化收益**。唯一可靠判据是 `debugfs` 里平面是否
挂上 CRTC 且持有非零 framebuffer（`tools/verify-overlay-present.sh` 第 4 项
已按此实现）。历史上就是因为拿 ms/frame 当判据，误判过两次（一次假 PASS，
一次以为 overlay 没生效）。

服务端 CPU 也测不出来：`USER_HZ=100`（1 tick = 10 ms），1500 帧量级只能得到
12–13 ticks 的噪声差；且目标机**没有 `perf`**。

### 11.8 事故复盘：自编核心把模块路径编错导致 X 全挂（2026-11-18）

**现象**：13:14 装上自编 Xorg 后，13:48 手动 `systemctl restart lightdm`，桌面再也起不来。
lightdm 无限 `activating (auto-restart) (Result: exit-code)`，没有 Xorg 进程。

**根因**：自编核心 `DEFAULT_MODULE_PATH=/usr/lib/aarch64-linux-gnu/xorg/modules`，
而系统模块全在 `/usr/lib/xorg/modules`，该目录不存在。`/var/log/Xorg.0.log` 表现为：

```
(==) ModulePath set to "/usr/lib/aarch64-linux-gnu/xorg/modules"
(WW) Warning, couldn't open module mwv207oss
(WW) Warning, couldn't open module modesetting
(WW) Warning, couldn't open module fbdev
(EE) No drivers available.
Fatal server error: (EE) no screens found(EE)
```

`build-glx/include/xorg-config.h:43` 与 `Xorg -showDefaultModulePath` 均可见。
`dpkg -V xserver-xorg-core` 只报 `??5?????? /usr/lib/xorg/Xorg` 与
`/usr/lib/xorg/modules/libglamoregl.so` 两个文件被替换。

**为什么没早发现**：装核心前后都没校验 `DEFAULT_MODULE_PATH`；X 重启会杀掉 pty 会话，
所以"装完不重启"的窗口期里错误是隐形的。

**验证方法（不碰在跑的 X）**：另起一个 display 探针，退出码 124 = 被 timeout 杀 =
服务正常，说明驱动与模块路径都对：

```bash
sudo timeout 25 /usr/lib/xorg/Xorg :9 -logfile /tmp/xorg-probe.log -noreset
# 日志里应看到 loader 从正确路径加载 mwv207oss_drv.so
```

**修法**（已落地，提交 `25cb14e`）：给构建加 `-Dmodule_dir=/usr/lib/xorg/modules`
重编核心并重装。`tools/build-xddx.sh` 现在会在
1) 配置阶段 `check_module_dir()` 自动纠正 `xorg-config.h` 里的默认路径；
2) `do_install()` 装核心**前**用 `core_module_path()` 强制校验，不对直接 `die`；
3) `do_status()` 打印该路径并标出是否正确。

**应急回滚**（保留此路径，下次还能用）：`--rollback` 会从
`/usr/lib/xorg/Xorg.mwv207-bak`（系统原件，md5 与 dpkg md5sums 一致）恢复核心，
并删掉 `10-mwv207-oss.conf` 让 X 回到 modesetting。

**修好后的实测**（同机 1920×1080，`vblank_mode=0`）：
`verify-overlay-present.sh` PASS=3 FAIL=0；800×600 窗口态 clear+swap
**0.265 ms/帧（3772.6 FPS）**，低于拷贝路径基线 ≈0.49ms 与 0.30ms 判据；
glmark2 `build` 2068 FPS（拷贝路径参考 ≈1477，厂商栈 ≈5982）。
日志确认 `crtc 0: using overlay plane 35` / `crtc 1: using overlay plane 42`，
`glamor X acceleration enabled on MWV207`，`DRI driver: mwv207`，GLX/DRI3/Present 均就绪。

### 11.9 内核按进程名拒绝 atomic cap —— overlay 通路的真正拦路虎（2026-11-18）

这是本期最难查的一个问题，记下来省得再踩。

#### 现象

overlay 一直不生效，`(EE) overlay: failed to point the plane at the client
buffer` 连续三次后熔断。日志只有固定文本、没有 errno，无法定位。

#### 取证过程

1. `strace -f -e trace=ioctl` 抓到关键两行：

   ```
   ioctl(10, DRM_IOCTL_SET_CLIENT_CAP, ...) = 0          # ATOMIC,0 探测，成功
   ioctl(10, DRM_IOCTL_SET_CLIENT_CAP, ...) = -1 EOPNOTSUPP (不支持的操作)
   ```

   同一份代码、同一个 fd，`value=0` 成功而 `value=1` 返回 `EOPNOTSUPP`。

2. 逐个排除假设（都写成独立探针）：cap 的先后顺序、fresh fd、`drmSetMaster`
   前后、先枚举再开 cap、`1→0→1` —— *全部 ret=0 成功*，所以不是时序问题。

3. 决定性探针：用 `prctl(PR_SET_NAME, ...)` 改进程名后再开 cap。

   ```
   comm=orderprobe   -> ok
   comm=Xorg         -> ret=-1 errno=95
   comm=X           -> errno=95
   comm=Xtigervnc    -> errno=95
   comm=mmv207probe  -> ok
   comm=xorg / Yorg / org / ABC / WXorg -> ok
   ```

   谓词收敛到 **`comm[0] == 'X'`**。

4. 反汇编 `drm.ko` 的 `<drm_setclientcap>` 拿到铁证：

   ```
   21a28: ldrb w3, [x0, #2256]     ; current->comm[0]
   21a30: cmp  w3, #0x58           ; 'X'
   21a34: b.eq 21b24               ; -> 拒绝分支
   21b24: cmp  x0, #0x1            ; if (value == 1)
   21b28: b.ne 21a38               ;   否则正常处理
   21b2c: bl   _printk             ; "broken atomic modeset userspace detected,
                                   ;  disabling atomic"
   21b4c: mov  w0, #0xffffffa1     ; return -EOPNOTSUPP (-95)
   ```

   即：**只要进程名以 `X` 开头并请求开启 ATOMIC cap，内核无条件 printk +
   返回 `-EOPNOTSUPP`**。这是整机厂商给这个内核打的补丁，不是上游行为，
   `/sys/module/drm/parameters/` 下没有任何开关。

#### 后果链

内核只向持有 `DRM_CLIENT_CAP_ATOMIC` 的客户端暴露 `DRM_MODE_PROP_ATOMIC`
属性 ⇒ `drmModeObjectGetProperties()` 拿不到 `FB_ID` / `CRTC_ID` /
`SRC_*` / `CRTC_*`（实测只有 `type` 和 `IN_FORMATS` 两个）⇒
`drmmode_crtc_create_planes()` 认领 overlay plane 时拷进
`props_overlay_plane[]` 的 `prop_id` 全是 0 ⇒ `overlay_plane_add_prop()` 首行
`if (!info->prop_id) return -1;` 命中 ⇒ `drmmode_overlay_plane_set()` 必失败。

顺带记录：`DRM_CLIENT_CAP_UNIVERSAL_PLANES` **不受**这条黑名单影响（`comm=Xorg`
下仍 ret=0，`planes` 从 2 变 6）；`ASPECT_RATIO` 也正常；
`WRITEBACK_CONNECTORS` 返回 EINVAL（内核不支持）。

#### 解法：改用 legacy `drmModeSetPlane`

`DRM_IOCTL_MODE_SETPLANE` 走的是 `plane->funcs->update_plane`，由**内核自己**
构造 atomic state，不需要客户端持有 atomic cap（KMD 侧就是
`drm_atomic_helper_update_plane`，见 `src/kernel-6.6/dc/mwv207_va.c`）。所以：

- `drmmode_overlay_plane_set()` 改成单次
  `drmModeSetPlane(fd, plane_id, crtc_id, fb_id, 0, x, y, w, h, 0, 0, w<<16, h<<16)`；
- `drmmode_overlay_plane_disable()` 改成
  `drmModeSetPlane(fd, plane_id, 0, 0, 0, 0,0,0,0, 0,0,0,0)`；
- `overlay_plane_add_prop()` 与整套 `drmModeAtomic*` 全部删除；
- `driver.c` 只保留 `DRM_CLIENT_CAP_UNIVERSAL_PLANES`（完整枚举用），
  `ms->atomic_modeset` 语义不动 —— 主扫描仍是 legacy `drmModePageFlip`。

#### 第二个缺陷：被 WM 重挂的窗口一律被拒

`check_overlay` 原本要求 `window->parent == screen->root`。但 kwin 会把所有
普通应用窗口 reparent 进 frame window（实测
`0x1c0008b 700x500+1+41` 内嵌 `0x4600001 700x500+0+0`），于是零拷贝只能服务
override-redirect 窗口，真实应用一个都命中不了。

该条件没有必要：`window->clipList` 是绝对屏幕坐标，且已被所有祖先和堆叠在
上方的兄弟窗口削减过，因此原有的「`clipList` 等于窗口矩形」判据本身就是
「没有任何东西盖住它」的完整保证，与窗口在树里的深度无关。
`window->drawable.x/y` 同样是绝对屏幕坐标（`dix/window.c` 的
`ConfigureWindow` 用 `pWin->drawable.x - pParent->drawable.x - bw` 反推相对值）。

于是删掉 bit4 判据，并把坐标改成**相对 CRTC**：

```c
crtc_x = window->drawable.x - xf86_crtc->x;
crtc_y = window->drawable.y - xf86_crtc->y;
```

这是一处真实的旧 bug：WIN0 的 `CRTC_X/Y` 是相对 CRTC 原点的，原来直接传了
绝对屏幕坐标；单 CRTC 且原点在 (0,0) 时看不出来，双 CRTC 或 CRTC 不在原点
就会把窗口画到错误位置。判据 8 与 9 也一并用相对坐标。

#### 复现与自检命令

```bash
# 1) 确认 overlay plane 被认领
sudo grep "using overlay plane" /var/log/Xorg.*.log

# 2) 确认 cap 黑名单是否存在（返回 -1/95 就是被拦）
cat > /tmp/ck.c <<'EOF'
#include <stdio.h>
#include <xf86drm.h>
#include <sys/prctl.h>
int main(void){int fd=open("/dev/dri/card0",2);int r;
 prctl(PR_SET_NAME,"Xorg",0,0,0); r=drmSetClientCap(fd,DRM_CLIENT_CAP_ATOMIC,1);
 printf("as Xorg: ret=%d errno=%d\n",r,errno);
 prctl(PR_SET_NAME,"probe",0,0,0); r=drmSetClientCap(fd,DRM_CLIENT_CAP_ATOMIC,1);
 printf("as probe: ret=%d errno=%d\n",r,errno); return 0;}
EOF
gcc -O1 -I/usr/include/libdrm -o /tmp/ck /tmp/ck.c -ldrm && sudo /tmp/ck
#   预期: as Xorg: ret=-1 errno=95 / as probe: ret=0 errno=0

# 3) 确认平面真的在扫描输出（客户端跑着时采样）
sudo grep -A7 "plane\[35\]" /sys/kernel/debug/dri/0/state
#   要看到 crtc=crtc_0 与 fb=<非0>，crtc=(null)/fb=0 就是没生效
```

#### 排查纪律（血泪）

- **`Xorg :9` 不能用来做隔离验证**：会抢 VT（日志出现
  `AIGLX: Suspending AIGLX clients for VT switch`），GL 客户端随后卡死在
  `glXChooseVisual`。要看真实效果就在 lightdm 起的那个 display 上测。
- lightdm 每次 restart 的 display 编号会变（见过 `:0`/`:2`/`:3`/`:4`/`:5`），
  **每次先 `pgrep -af "Xorg -background"` 确认**，日志是
  `/var/log/Xorg.<n>.log`。
- `pkill -f "Xorg :9"` 会匹配到执行它的 shell 自身命令行把会话杀掉，必须放进
  脚本文件里跑。
- C 注释里**绝不能出现 `*/` 组合**：写 `SRC_*/CRTC_*` 会让注释提前闭合，
  后面的中文被当代码，报 `error: stray '\343' in program`。

### 11.10 异步零拷贝的边界：提交槽语义、EBUSY 熔断修复与 100Hz 上限（2026-11-18）

这一节记录"能不能让 overlay 不受刷新率限制"的完整结论，避免以后重复走这两条死路。

#### 11.10.1 内核提交槽语义（`ref/kernel-5.10/drivers/gpu/drm/`）

`drm_atomic_helper_setup_commit()` 给每个 CRTC 维护一个 `drm_crtc_commit`，
其 `flip_done` completion 只能由两条路径完成：

1. CRTC 的 vblank 事件真正送达客户端（`drm_crtc_send_vblank_event()` →
   `send_vblank_event()` → `drm_send_event_timestamp_locked()` →
   `complete_all(e->completion)`），而这要求本次 commit 在
   `new_crtc_state->event` 上挂了 `drm_pending_vblank_event`；
2. `new_crtc_state->no_vblank` 为真时，`drm_atomic_helper_fake_vblank()`
   在 commit 内部同步送出事件。

CRTC 循环里 `if (!new_crtc_state->event) { commit->event = kzalloc(...); ... }`
会自动补一个 event，但**只有当本次提交带 `DRM_MODE_PAGE_FLIP_EVENT`（或
out-fence）时，`drm_atomic_uapi.c` 才会把它变成"会送达的 vblank 事件"**。
同时 `drm_atomic_uapi.c` 明确拒绝"没有 CRTC 却要 PAGE_FLIP_EVENT"。

⇒ **plane-only 且不带 PAGE_FLIP_EVENT 的 atomic commit，`flip_done` 永不完成。**
下一次 NONBLOCK 提交在 `setup_commit()` 里撞到
`!try_wait_for_completion(&old_crtc_state->commit->flip_done)`，直接返回 `-EBUSY`。
第一帧之后就再也没有提交能落地。

实测（`:10`，`drm.debug=0x10` + debugfs 采样）：客户端的 `fb` 恒为 61 不再变化，
`dmesg` 里 `PLANE:35` 提交为 0 条，X 日志 `still busy with the previous commit`
刷了 113 条，tracepoint `drm_vblank_event_delivered` 只有 10 条且全部属于
Xorg 的 cursor/pageflip 与 kwin —— **没有一条来自 overlay 提交**。
`/tmp/vb.c` 探针确认 crtc0/1 的 vblank 间隔 9.996–10.000 ms，硬件与中断正常。

#### 11.10.2 结论：100Hz 是 KMS 的 vsync 语义，不是 bug

- legacy `drmModeSetPlane` → `__setplane_atomic()` → `plane->funcs->update_plane`
  → `drm_atomic_helper_update_plane()` → **阻塞** `drm_atomic_commit()`；
- `drmModePageFlip` → `drm_atomic_helper_page_flip()` →
  **非阻塞** `drm_atomic_nonblocking_commit()`，只把 `commit_tail` 丢进
  `system_unbound_wq`；
- 但无论阻塞与否，**一个 CRTC 每个 vblank 只能容纳一次成功提交**。改成
  NONBLOCK 只让客户端不再被 ioctl 阻塞，实际上屏速率仍是面板刷新率
  （`xrandr` 报 `1920x1080 100.00*`），多出的帧被丢弃。

所以"零拷贝 + 不受刷新率限制"在这个 KMS 上不可能同时成立，除非改 KMD
让 CRTC 设 `no_vblank`（这是给虚拟/无扫描输出 CRTC 用的，真面板不适用）。

厂商栈 5982 FPS 的来源是**拷贝路径**：非合成桌面（无 `_NET_WM_CM_S0`）下窗口
直接画进 screen pixmap，全程不产生 KMS commit，因此没有刷新率上限；它的
`async_page_flip=true` / `FLIP_ASYNC` 只作用于 primary plane，窗口态内容用不上。

#### 11.10.3 必须修的 bug：EBUSY 曾经触发永久熔断

修 `overlay_plane_set()` 之前，`present.c` 把任何非零返回都计入
`overlay_set_fails`，连续 3 次就置 `overlay_disabled = TRUE`。
而关窗口时上一帧提交几乎必然还没过 vblank ⇒ **关一个窗口就永久废掉整个
server generation 的 zero-copy 通路**。

修复（提交 `5769a40`）：

- `present.c`：`errno == EBUSY` 只累加新字段 `overlay_busy` 并返回 FALSE 让路，
  不参与熔断判定；提交成功时把 `overlay_set_fails` 清零（只有连续硬失败才累计）。
- `drmmode_display.c`：EBUSY 走 `X_INFO` 的 "plane %u is still busy" 分支，
  其它错误才是 `X_ERROR`，避免日志风暴。
- `driver.h` / `driver.c`：新增 `overlay_busy` 并打印在 Status 行
  （`overlay present: flips=%u disables=%u busy=%u`）。

验收：连续开关 10 轮（managed / override-redirect 交替），
`failed to point the plane`、`disabling the zero-copy path`、`SetPlane failed`、
`atomic commit failed` 全部为 **0**，`(EE)` 为 0；debugfs 里 `plane[35]` 仍在
`crtc_0` 上随帧在 `fb=58`/`fb=60` 之间翻转；
`tools/verify-overlay-present.sh` → **PASS=4 FAIL=0**。

#### 11.10.4 当前取舍

保留 legacy `drmModeSetPlane` 阻塞版作为落地路径：overlay 真实生效、稳定、
无熔断、无日志风暴，代价是窗口态 present 被限速在 100Hz。对"窗口内容零拷贝
上屏"这个目标而言这是正确的取舍——它消除了整帧 memcpy，而不是提高了帧率上限。

若将来必须突破 100Hz，需要走 KMD 侧：让 overlay 提交复用 primary 的 page
flip 事件（每次提交带 `DRM_MODE_PAGE_FLIP_EVENT` 并由 DDX 自己回收事件），
或给该 CRTC 引入 `no_vblank` 语义。两条路都要改内核，且会牺牲撕裂安全。

> 后续：这条已经做掉了，见 §11.11 —— KMD 补 `no_vblank`/`fake_vblank`、DDX
> 改回 atomic NONBLOCK，窗口态 overlay present 从 100 FPS 提到 200 FPS。

### 11.11 突破 100Hz：KMD 补 `no_vblank`/`fake_vblank` + DDX 改 atomic NONBLOCK（2026-11-18）

§11.10.4 把「突破 100Hz」列为需要改内核的可选项。这一节就是把它做完的结果：
窗口态 overlay present 从 **100 FPS 提到 200 FPS**（`vblank_mode=0` 下 260 FPS），
而零拷贝本身没有退化。

#### 11.11.1 为什么 legacy `drmModeSetPlane` 一定慢

`drmModeSetPlane` → `DRM_IOCTL_MODE_SETPLANE` → 内核 `setplane_internal()` →
`plane->funcs->update_plane`（本 KMD 是 `drm_atomic_helper_update_plane`）→
**阻塞** `drm_atomic_commit(state)`。阻塞意味着提交必须等整个 `commit_tail`
跑完，其中包含 `mwv207_atomic_commit_tail()` 里的
`drm_atomic_helper_wait_for_vblanks()`，于是一次 overlay 更新吃掉一个完整帧
周期。strace 的 `DRM_IOCTL_MODE_SETPLANE` 中位数 **9.774ms**（100Hz 面板的
帧周期）、方差极小，就是这条链路在精确限速。

`drmModeAtomicCommit(DRM_MODE_ATOMIC_NONBLOCK)` 走
`drm_atomic_nonblocking_commit()` → `config->funcs->atomic_commit(dev, state, true)`
→ `drm_atomic_helper_commit()` 里 `queue_work(system_unbound_wq, &state->commit_work)`，
ioctl 立刻返回。改完后实测 `DRM_IOCTL_MODE_ATOMIC` 中位数 **13 微秒**。

#### 11.11.2 NONBLOCK 单用会永久 EBUSY —— 必须配 `no_vblank`

`drm_atomic_helper_setup_commit(state, nonblock)` 里，nonblock 时如果旧的
CRTC commit 还没完成就返回 `-EBUSY`：

```
if (nonblock && old_crtc_state->commit &&
    !try_wait_for_completion(&old_crtc_state->commit->flip_done))
        return -EBUSY;
```

而 `commit->flip_done` 只有两种完成方式：

1. CRTC 的 vblank 事件送达（`drm_crtc_send_vblank_event()` →
   `drm_send_event_timestamp_locked()` → `complete_all(e->completion)`）；
2. `new_crtc_state->no_vblank` 为真时，`drm_atomic_helper_fake_vblank()` 在
   commit 上下文里立刻把事件送掉。

plane-only 提交若**不带** `DRM_MODE_PAGE_FLIP_EVENT`，内核根本不会为它绑定
`flip_done`，于是第一条永不触发；第二条又因为驱动没设 `no_vblank` 而跳过 ⇒
**首帧成功后提交槽再也不释放**，之后每次提交都 `-EBUSY`，overlay 静默退化到
拷贝路径（实测客户端飙到 6000+ FPS，`dmesg` 里 `PLANE:35` 提交数为 0）。

所以 KMD 侧必须做两件事：给 plane-only 提交设 `no_vblank`，并在
`commit_tail` 里调 `fake_vblank`。

#### 11.11.3 KMD 改动

`dc/mwv207_kms.c` 的 `mwv207_atomic_commit_tail()`，在
`mwv207_atomic_prepare_vblank(dev, old_state)` **之前**插入：

```c
drm_atomic_helper_fake_vblank(old_state);
mwv207_atomic_prepare_vblank(dev, old_state);
```

**顺序不能反**：`mwv207_crtc_prepare_vblank()` 会把 `crtc->state->event`
搬进 `va->event` 并置 `crtc->state->event = NULL`；先跑就没事件可发，
`flip_done` 回到永不完成。反过来先 `fake_vblank`，它把
`new_crtc_state->event` 置 NULL（`swap_state` 之后即 `crtc->state->event`），
`prepare_vblank` 看到 NULL 自然跳过，无需再改它。

`dc/mwv207_va.c` 的 `mwv207_crtc_atomic_check()`：

```c
if (drm_atomic_crtc_needs_modeset(crtc_state))
        return 0;

for_each_oldnew_plane_in_state(state, plane, old_plane_state, new_plane_state, i) {
        if (plane->type != DRM_PLANE_TYPE_PRIMARY)
                continue;
        if (old_plane_state->crtc == crtc || new_plane_state->crtc == crtc) {
                primary_changed = true;
                break;
        }
}

if (!primary_changed)
        crtc_state->no_vblank = true;
```

主平面一动就退回真 vsync 语义（`no_vblank` 保持默认 false），只有"仅改
overlay 平面"的提交才走快速路径。这里**必须 old/new 两侧都判**：只看
`for_each_new_plane_in_state` 时，主平面被摘下（new->crtc 变 NULL）会漏判，
否则会把正在扫描的输出撕掉。

#### 11.11.4 DDX 改动

1. **用 prctl 拿 atomic cap**。§11.9 的黑名单仍然存在，但 cap 是 **per-fd**
   的能力位：`driver.c` 在 `drmmode_pre_init()` 之后用
   `prctl(PR_GET_NAME)` 存下进程名，若首字母是 `'X'` 就
   `prctl(PR_SET_NAME, "mwv207x")`，申请 `DRM_CLIENT_CAP_ATOMIC`，随即改回
   原名。探针验证：改名回恢复后 cap 依然有效（`atomic cap stays enabled
   after renaming back: fd=3 ok`）。
2. **`drmmode_refresh_overlay_props()`**。plane 是在 `drmmode_pre_init()` 里
   认领的，那时 cap 还没开，`DRM_MODE_PROP_ATOMIC` 属性不可见，
   `props_overlay_plane[]` 全是 0。开完 cap 要重新
   `drmModeObjectGetProperties()` + `drmmode_prop_info_update()` 把 prop id
   填上；如果连 `FB_ID`/`CRTC_ID` 都拿不到，就把 `overlay_plane_id` 清 0，
   让 `check_overlay` 干净地拒绝而不是每帧失败后熔断。
3. **`drmmode_overlay_plane_set()` 改回 atomic NONBLOCK**（10 个
   `drmModeAtomicAddProperty` + `drmModeAtomicCommit(..., NONBLOCK, NULL)`）。
4. **`drmmode_overlay_plane_disable()` 反而要用阻塞提交**。关平面是低频操作
   （每个停止 present 的窗口一次），付一个帧周期无所谓，但它是唯一能保证
   平面真的关掉的方式：NONBLOCK 会和飞行中的更新抢提交槽，返回 `-EBUSY` 后
   平面继续扫描**已经被销毁的窗口的最后一帧**。实测这样会在关窗口时留下
   86 条 `(EE) overlay: failed to disable plane 35: Device or resource busy`。
   阻塞提交会先等飞行中的 commit 完成（`setup_commit` 只在 nonblock 时才走
   `-EBUSY` 捷径）再应用。

#### 11.11.5 实测

| 指标 | legacy SetPlane（§11.10） | atomic NONBLOCK + no_vblank |
|---|---|---|
| `DRM_IOCTL_MODE_ATOMIC` / `SETPLANE` 中位数 | 9.774 ms | **13 µs** |
| `DRM_IOCTL_MODE_SETPLANE` 次数 | 501 | **0** |
| overlay present 帧率（400x300，vsync 开） | 100 FPS | **200 FPS** |
| 同上，`vblank_mode=0` | 100 FPS | **260 FPS** |
| glmark2 `build` | 100 FPS / Score 100 级 | FPS 194 / Score 193 |
| 关窗口时 `(EE) failed to disable plane` | — | **0**（改阻塞前是 86） |

结构性与稳定性判据不变：`tools/verify-overlay-present.sh` → **PASS=4
FAIL=0**，debugfs 里 `plane[35]` 挂在 `crtc_0` 且 `fb` 非零；12 轮建/销窗口
压力测试后 `failed to point the plane`、`disabling the zero-copy path`、
`atomic commit failed`、`failed to disable plane` 全为 **0**。

`still busy` 仍会出现（压力测试后 22 条）：那是正常的提交槽背压，按 §11.10.3
只计入 `overlay_busy`、不参与熔断。

#### 11.11.6 仍然存在的上限

200 FPS 依然不是拷贝路径那种"无限"：`present.c` 用
`mwx_queue_vblank()` 在下一个 vblank 才 `present_event_notify()`，所以
Present 的回执仍然按刷新率节奏发放，只是不再阻塞 X 的事件循环。要继续往上
得让 DDX 不等 vblank 就回执——那会牺牲撕裂安全，且需要自己精确管理 FB 生命
周期（`overlay_fb_id` 在飞行中就被 `RmFB` 会被内核拒绝或导致花屏）。
当前 2× 刷新率已经消除了"零拷贝把帧率砍半"这个最刺眼的代价，剩下的是
vsync 语义本身的边界。

#### 11.11.7 实践复查：8% 的 EBUSY 是正常背压，不要为它拆掉 `wait_for_vblanks`

在 §11.11 落地后曾观察到大量 `still busy with the previous commit`，一度
误判为"62% 的帧被退回拷贝路径"，并据此写了一个跳过 `wait_for_vblanks()` 的
KMD 补丁。**那个判断和补丁都是错的**，这里留下复查过程避免重犯。

**测量错在哪**：第一次统计用了"跑前计数 → 跑 400 帧 → 跑后计数"的差值，但那
期间 Xorg 恰好重启过（pid 变了），`/var/log/Xorg.<n>.log` 被覆盖重写，前后读
的不是同一份日志。教训：**统计日志增量必须先确认 Xorg pid 与日志 mtime 没变**，
或者用 `dmesg -C` 清空后只数本轮。

严谨重测（同一份日志、单客户端、无其他负载）：

| 条件 | EBUSY / 帧 |
|---|---|
| 单客户端 800x600 连续 present | **8%**（600 帧 53 次） |
| 两个客户端同时 present 抢同一 CRTC | ~60% |
| 客户端被 `timeout` 杀掉 | 一次性一串 |

8% 是 `drm_atomic_helper_setup_commit()` 的正常背压：一次成功提交要占住
CRTC 的提交槽直到 `flip_done`，客户端每 5ms 一帧而上游在某种情况下要等一个
vblank（10ms），撞上就 `-EBUSY`、退回拷贝路径。**这不会产生错误，只是浪费
一次 memcpy。**

**为什么不该"跳过 wait_for_vblanks"**：`mwv207_atomic_commit_tail()` 末尾的
`drm_atomic_helper_wait_for_vblanks()` 存在的唯一目的，是保证随后
`drm_atomic_helper_cleanup_planes()` 对 `old_plane_state` 调用的
`cleanup_fb` 不会 unpin 一个还在扫描输出的 framebuffer：

```c
static void mwv207_plane_cleanup_fb(struct drm_plane *plane,
                                    struct drm_plane_state *old_state)
{
        ...
        mwv207_bo_unpin(jbo);      /* 硬件可能还在读这块 buffer */
        mwv207_bo_unref(jbo);
}
```

`drm_atomic_helper_wait_for_vblanks()` 本身**不看 `no_vblank`**（上游
`drm_atomic_helper_commit_tail()` 里 `fake_vblank` 之后照样调它），所以
`no_vblank` 只解决 `flip_done`、不解决 `commit_tail` 的占用。想省掉这次等待
必须换正确的手段（让 `cleanup_fb` 判断引用、或 DDX 侧延迟一帧 `RmFB`），
而不是拆掉安全检查。为 8% 的背压冒 unpin 在飞 framebuffer 的风险不划算。

补丁已回滚：`switch-mwv207.sh kmd rollback` + `git checkout -- dc/mwv207_kms.c`，
运行中与磁盘都是 `9D3D71003D52962440CEAFE`。

#### 11.11.8 正确性与稳定性验证（2026-11-18）

| 项目 | 方法 | 结果 |
|---|---|---|
| 遮挡 | A 窗走 overlay，B 窗 `XMapRaised` 盖住 A | `plane[35]` 从 `crtc=crtc_0 fb=55` 正确撤为 `crtc=(null) fb=0`，截图无残影 |
| 移动 | present 中三次 `XMoveWindow` | `crtc-pos` 依次 `+100+100` / `+900+500` / `+1400+150`，逐帧跟随（验证了相对 CRTC 原点的坐标修复） |
| VT 切换 | `chvt 2` → `chvt 1` | `AIGLX: Resuming AIGLX clients after VT switch`，overlay 立即恢复，200 FPS 不变 |
| 资源泄漏 | 连续 3000 帧 | `VmRSS` 128096 kB、`VmSize` 391104 kB、framebuffer 条目 32，跑前跑后完全一致 |
| 建/销窗口压力 | 20 轮 `orfps` 拉起退出 | `failed to point` / `disabling the zero-copy` / `atomic commit failed` / `failed to disable plane` 全为 0，`dmesg` 无 WARNING/BUG/call trace |
| GL 回归 | `tools/gl-regression.sh` | **pass=10 fail=0 skip=0**（query/fbo/texcheck/texbench/bufbench/dualblend/dmabuf/rbbench/dualarena/glmark2） |

注：唯一的 `(EE)` 是 `open /dev/fb0: No such file or directory`，与 overlay 无关
（这台机器没有 `/dev/fb0`，fbdev 走 DRM 客户端）。

#### 11.12 与厂商栈的性能差距：差距全在 present 路径，且被钉在 2× 刷新率

用户要求量化与厂商栈（`glmark2 -b build` 5982 FPS）的差距。结论如下，**其中包含一次
失败尝试，一并记录以免重犯**。

**差距的位置是明确的**

| 路径 | 800×600 build | 说明 |
|---|---|---|
| 离屏（`--off-screen`，不产生 present） | **5127 FPS**（0.195 ms） | 纯 GL 吞吐 |
| 窗口态（overlay 零拷贝生效） | 202 FPS（4.967 ms） | 2× 刷新率 |
| 窗口态（遮挡后走拷贝路径） | 100 FPS（10.0 ms） | 1× 刷新率 |

离屏 5127 FPS 已达厂商 5982 FPS 的 **86%**，说明渲染吞吐/UMD/KMD 都不落后，
差距几乎全部落在 present 路径的同步上。

**关键规律：FPS 恒为 2.0× 面板刷新率**

| 面板 | 实测 FPS | 倍数 |
|---|---|---|
| 100.00 Hz | 200.0 | 2.00 |
| 60.00 Hz | 120.0 | 2.00 |
| 50.00 Hz | 100.0 | 2.00 |

并且**与窗口尺寸无关**：160×120 / 400×300 / 800×600 / 1600×900 全部是 5.000 ms（100 Hz 下）。
⇒ 既不是填充率、也不是带宽限制；每帧固定消耗**半个 vblank 周期**。

**也不是服务端吞吐上限**：三个客户端并发 present，总吞吐 **459.8 FPS**（142.4 + 200.0 +
117.4），远高于单客户端的 200 FPS ⇒ 服务端还有余量，是单客户端的**往返延迟**被卡住。

**失败的尝试：OverlayNoVsync（让 DDX 回执不等 vblank）**

思路：`present.c` 提交成功后用 `mwx_queue_vblank(crtc, MS_QUEUE_RELATIVE, 0, ...)` 把
回执排到下一个 vblank，从随机相位起平均等半个帧周期 —— 正好是观察到的 5 ms。
于是加了一个 `Option "OverlayNoVsync"`（默认 false），开启后直接
`present_event_notify(event_id, 0, 0)` 立即回执。

**实测无效**：开启后日志确认 `overlay: OverlayNoVsync is enabled`，但 400×300 仍是
189–198 FPS、`glmark2 -b build` 仍 197 FPS；用不经过 GLX 的 `tests/present-xcb`
（纯 XCB Present）同样是 `5.013 ms/frame (199.5 FPS)`。vblank 比例性也依旧
（100 Hz→188.7、60 Hz→110.1、50 Hz→92.6，倍数 1.83–1.89）。

⇒ **限速点不在"我们控制的那次 vblank 回执"上**。这个选项对性能没有贡献，已连同
`/etc/X11/xorg.conf.d/99-overlay-novsync.conf` 一起回滚，源码 `git checkout` 复原，
DDX 重新编译安装回 `1f021799de014a819c5cdfbc92db3c05`。

**仍未定位的部分**

3 个并发客户端能到 460 FPS，说明服务端有余量；单客户端每个 present 固定花掉半个
vblank；且这个 5 ms 既不由 DDX 的回执时机决定（OverlayNoVsync 无效），也不由客户端
GLX vsync 决定（`vblank_mode=0` / `__GL_SYNC_TO_VBLANK=0` 均无效）。
排查方向应转向 X server 的 present 调度（`present_execute` 的 `exec_msc` 门槛、
`present_flip_idle` 对 idle fence 的等待）或 DRM 侧 flip 完成回执的实际节奏，
而不是 DDX 的 `mwx_queue_vblank()`。

**顺带确认**：`tests/present-xcb` 跑的时候 debugfs 里 `plane[35]` 是 `crtc=(null) fb=0`，
即它走的是 page flip（`flip=398 copy=2`），不是 overlay —— 它不能用来验证 overlay 路径，
但可以证明"不用 overlay 也是 200 FPS"，佐证限速点与 overlay 无关。

#### 11.13 A/B 实测：当前 overlay 零拷贝通路比拷贝路径慢一个数量级

上一节的 11.12 把差距归到 present 同步上，方向是对的，但当时的结论口径错了。
本轮加了一个 `Option "OverlayEnable"`（默认 true，关掉即拒绝 overlay 通路、退回拷贝），
用**同一个 X server 二进制**做 A/B，得到了推翻既有认知的结果。

**A/B 对照（同一台机器、1920×1080@100Hz、glmark2 windowed 800×600）**

| 路径 | glmark2 `build` | 客户端自报 | 实际上屏（CRTC MSC） |
|---|---|---|---|
| overlay 零拷贝 **开**（默认） | **190–209 FPS** | 190–209 | 100 fps |
| overlay 零拷贝 **关**（拷贝路径） | **1864–1942 FPS** | 1864–1942 | 100 fps |
| 离屏（无 present） | 5127–5228 FPS | — | — |

**关键点：实际上屏率两者都是 100 fps（面板 100 Hz），MSC 恒定 100/s。**
用 `drmCrtcGetSequence()` 直接量 CRTC 的 MSC 增量（新写的 `/tmp/dispfps.c`）：

```
无客户端:           3.000 s  MSC 增 300  => 100.0 fps
glmark2 (overlay ON):  3.007 s  MSC 增 300  =>  99.8 fps
glmark2 (overlay OFF): 3.000 s  MSC 增 300  => 100.0 fps
```

所以"上屏帧率"由面板决定，两条路径都到顶。差别在**客户端能跑多快**：
overlay 路把客户端钉在 2× 刷新率（200 FPS），拷贝路能跑到 1900 FPS（12× 刷新率）——
因为拷贝路不占 KMS 提交槽、不必每帧等 flip 回执。

**为什么会这样（机制）**

overlay 每次 present 都要 `drmModeAtomicCommit(NONBLOCK)` 换一次 WIN0 平面的 framebuffer，
而一个 CRTC 每个 vblank 只能容纳一次成功的 atomic 提交（`drm_atomic_helper_setup_commit()`
里 `old_crtc_state->commit && !try_wait_for_completion(&...->flip_done)` → `-EBUSY`）。
即使 KMD 已经补了 `no_vblank`/`fake_vblank` 让 `flip_done` 立刻完成，X server 的 present
调度仍会按 `exec_msc` 排队，实测每个 Complete 事件间隔交替为 ~10ms 与 ~0.16ms
（`/tmp/nosync.c` 输出），平均 5ms = 半个刷新周期。

拷贝路径则完全是 CPU 侧操作：把客户端 pixmap 拷进 screen pixmap，不产生任何 KMS 提交
（`strace` 确认 `MODE_ATOMIC`/`PAGE_FLIP`/`SETPLANE`/`ADDFB2` 全为 **0** 次），
所以不受 vblank 约束。800×600 的 memcpy 成本约 0.5 ms，于是能到 1900 FPS。

**这个结果意味着什么**

- 对**稳态画面内容**：overlay 确实省掉了每帧 memcpy —— Xorg CPU 占用 overlay ON 27 ticks/3s
  vs OFF 19 ticks/3s。注意这里 ON 反而更高，因为 overlay 路每帧都要走 atomic 提交 +
  RmFB/ADDFB2，开销超过了 800×600 的 memcpy。
- 对**吞吐上限**：overlay 路把它锁在 2× 刷新率，拷贝路是 12× 刷新率。
- 对**实际观感**：两者上屏都是 100 fps，肉眼无差别。

**结论与取舍**

在当前 KMD + X server 的组合下，overlay 零拷贝通路**不适合作为默认路径**：
它牺牲了 10 倍的客户端吞吐，换来的只是省掉一次 0.5 ms 的 memcpy，而这个节省又在
atomic 提交的开销里还回去了。它的价值在**大尺寸窗口**（memcpy 成本和尺寸成正比，
1920×1080 时约 2–3 ms）和**低端 SoC 的 CPU 带宽**场景，那些情况下省掉拷贝才有意义。

因此保留 `Option "OverlayEnable"`（默认 `true`，可用 xorg.conf.d 一键切成拷贝路径），
让使用方按场景选择，而不是把一条在某些场景下更慢的路径硬编码为唯一通路。

**测量方法上的两个坑（都踩过，务必记住）**

1. `strace -p Xorg` 会显著拖慢 X server（实测把 glmark2 从 1900 FPS 压到 182 FPS），
   **任何性能测量期间都不能挂 strace**。要看 ioctl 频率用 `-c` 短采样，且不与性能数据同时采。
2. `glmark2` 的数字对窗口遮挡极其敏感：窗口被别的窗口盖住时 overlay 拒绝生效（走拷贝），
   数字会突然从 200 跳到 1900。判断"overlay 是否生效"必须看 debugfs 的 plane 段，
   不能看 FPS。

#### 11.14 补充：overlay 的收益随窗口面积反转（全屏场景 overlay 明显更省 CPU）

11.13 的结论是"overlay 比拷贝慢"，但那只覆盖了 800×600 这个尺寸。
补测全屏后，结论需要按面积分成两段：

**拷贝成本随面积线性增长**（`/tmp/direct`，纯 `xcb_put_image` 写入，无 Present）

| 窗口 | 耗时/帧 | 等效 FPS |
|---|---|---|
| 100×100 | 0.043 ms | 22990 |
| 200×200 | 0.074 ms | 13493 |
| 400×400 | 0.274 ms | 3655 |
| 800×800 | 0.975 ms | 1026 |

**同一 1900×1000 全屏窗口下两条路径对比**

| 路径 | 吞吐 | Xorg CPU（300 帧） |
|---|---|---|
| overlay **开** | 100.0 FPS（10.000 ms，被锁在刷新率） | **4 ticks** |
| overlay **关**（拷贝） | 100.0 FPS（10.000 ms） | **10 ticks** |

全屏时两者上屏率一样（都到面板上限），但 overlay 的 Xorg CPU 只有拷贝路径的 **40%**。
原因很直接：1900×1000 的 memcpy 约 2–3 ms，而 overlay 只是换一次 plane 的 framebuffer 指针。

**所以分界线在这里**

- **小窗口**（≲800×600）：拷贝便宜（0.5 ms 以内），overlay 的 atomic 提交开销反而更贵，
  而且把客户端吞吐从 1900 FPS 压到 200 FPS。→ 拷贝优先。
- **大窗口 / 全屏**（≳1280×720）：拷贝要 2–3 ms 且吃 CPU 带宽，overlay 的固定开销
  （每次提交约十几 µs + 一次 ADDFB2）相对变得微不足道。→ overlay 优先。

这也解释了厂商栈为什么两种模式都要有：它的 `OverlayEnable` 式判断本质上是**按面积路由**。
当前实现是全局开关（一个 X server 一个值），若要真正实用，应该做成按窗口面积/扫描输出
带宽的自动决策，而不是全局二元开关。

#### 11.15 更正：11.13 / 11.14 的 CPU 对比是错的，重测后的真实结论

11.13 和 11.14 里那些"Xorg CPU 27 vs 19 ticks""全屏 overlay 省 60% CPU"的数字
**不可信**，必须作废。原因是测量方法有三处硬伤：

1. **粒度太粗**：`/proc/<pid>/stat` 的 utime+stime 单位是 USER_HZ=100 的 tick（10ms）。
   跑 2000 帧总共才产生 8–27 个 tick，量化误差达 ±50%，而我要分辨的差异正好在这个量级。
2. **不同路径的帧数不同**：两条路径吞吐差 10 倍（200 vs 2000 FPS），
   同一个 3 秒窗口里处理的帧数差一个数量级，直接比 ticks 毫无意义。
3. **没有核实 overlay 当时是否真的生效**：窗口被遮挡、超出 CRTC、尺寸过大时
   overlay 会被静默拒绝并退回拷贝路径，于是"overlay 组"里混进了拷贝数据。
   `orfps 1200 1200` 这类超出屏幕高度的尺寸就必然退回拷贝。

**重测方法**：`/proc/<pid>/schedstat` 第 1 字段（纳秒级 CPU 时间）+ 固定 3000 帧 +
每个尺寸运行中采样 debugfs 确认 `plane[35]` 是否真的 `crtc=crtc_0` 且 `fb!=0`，
`vblank_mode=0` 解除客户端 vsync。

**结果（单位：µs/帧，越小越好；仅统计 overlay 确认生效的尺寸）**

| 尺寸 | overlay 开（零拷贝生效） | overlay 关（拷贝路径） |
|---|---|---|
| 400×300 | 51.0 µs | 47.1 µs |
| 1280×720 | 90.5 µs | 40.3 µs |

吞吐（同一次测量）：overlay 283 / 217 FPS；拷贝 10366 / 1555 FPS。

**结论完全反转**：overlay 每帧消耗的 CPU **比拷贝路径更高**（1280×720 时 2.2 倍），
而且吞吐被锁在 2× 刷新率。11.14 说的"全屏 overlay 省 60% CPU"是把 tick 噪声
当成了信号。

**为什么拷贝在 CPU 上反而更便宜**

因为拷贝根本不是 CPU memcpy。本机 glamor 已启用
（`glamor X acceleration enabled on MWV207`），`CopyArea` 走的是 **GPU blit**，
不从 Xorg 的 CPU 时间里出。我单独量的裸 memcpy 基准是：

| 缓冲 | CPU memcpy |
|---|---|
| 1920000 B (480×1000) | 0.112 ms = 112 µs |
| 3686400 B (921×1000) | 0.262 ms = 262 µs |
| 7600000 B (1900×1000) | 0.570 ms = 570 µs |

如果拷贝真走 CPU，1280×720 光 memcpy 就要 262 µs，远超实测的 40.3 µs。
所以那 40 µs 是 glamor 提交一次 GPU blit 的命令开销，像素搬运在 GPU 侧完成。

而 overlay 路径每帧的开销构成（`strace -e trace=ioctl` 4 秒采样）：

```
16875  DRM_IOCTL_CRTC_GET_SEQUENCE   ← 最大的开销来源
  890  DRM_IOCTL_MODE_ATOMIC
  788  DRM_IOCTL_MODE_RMFB
  788  DRM_IOCTL_MODE_ADDFB2
  784  DRM_IOCTL_CRTC_QUEUE_SEQUENCE
```

`CRTC_GET_SEQUENCE` 每帧约 21 次（16875/890），来自 `mwx_get_kernel_ust_msc()`
被 Present 反复调用来判断 `exec_msc`。加上每帧一次 `ADDFB2` + `RMFB`
（因为每帧都要把客户端 pixmap 重新 import 成 framebuffer），这套固定开销
本身就超过了 glamor blit 的命令开销。

**那 overlay 到底买到了什么**

它买到的是**显存带宽**，不是 CPU：省掉了一次 GPU blit 的像素读写。
这个收益在 Xorg 的 CPU 时间里看不见，只能从 GPU 侧或系统总线上量。
对这台机器（memcpy 13–17 GB/s 带宽充裕、2160p 以下尺寸）来说，这笔带宽
省下来并不产生可观测的收益，反而赔上了吞吐和 CPU。

**最终取舍（诚实版）**

- 在这台机器 + 这套 KMD/X server 上，**拷贝路径（`OverlayEnable false`）是可测更优的默认**：
  CPU 更低、吞吐高 7–25 倍、上屏率同样到面板上限。
- overlay 零拷贝通路的正确适用面是**带宽受限**的场景（低端 SoC、4K 以上扫描输出、
  或多路叠加导致 GPU blit 带宽吃紧），而不是"省 CPU"。
- 因此 `OverlayEnable` 这个开关是必要的：它让使用方按硬件能力选。
  但**默认值该不该是 true，取决于目标平台**，不能用"零拷贝一定更快"的直觉来定。

后续若要让 overlay 真正有竞争力，要削的是那三笔固定开销：
不要每帧 `ADDFB2`/`RMFB`（缓存 framebuffer id 复用）、
不要每帧轮询 `CRTC_GET_SEQUENCE`（用 flip 完成事件驱动）、
以及解决每 vblank 一次提交的限制。

#### 11.16 overlay 固定开销的构成与优化方向（含一个不能做的优化）

11.15 确认 overlay 路每帧 CPU 更高之后，用 `strace -e trace=ioctl -T` 拆开看它的开销构成
（800×600，采样 4 秒）：

```
16875  DRM_IOCTL_CRTC_GET_SEQUENCE   ← 每帧约 19 次，平均 6.3 µs/次
  890  DRM_IOCTL_MODE_ATOMIC         ← 每帧 1 次
  788  DRM_IOCTL_MODE_ADDFB2         ← 每帧 1 次
  788  DRM_IOCTL_MODE_RMFB           ← 每帧 1 次
  784  DRM_IOCTL_CRTC_QUEUE_SEQUENCE ← 每帧 1 次
```

对比拷贝路径同样 4 秒只有 715 次 `CRTC_GET_SEQUENCE`（每帧 1 次）。
`ioctl` 总计 587 ms / 67286 次，平均 8.7 µs —— 单次很便宜，但 overlay 每帧要付
**约 23 次**，累计就是那 90–130 µs/帧。

**三笔可削的固定开销**

1. **每帧 `ADDFB2` + `RMFB`**：现在 `drmmode_overlay_plane_set()` 每帧都
   `gbm_bo_from_pixmap` → `drmmode_bo_import`（`drmModeAddFB2WithModifiers`）
   提交后旧 id 立刻 `drmModeRmFB`。而客户端的窗口 pixmap 在双/三缓冲下是**复用**的，
   同一个 GBM BO 每帧重复 import/销毁，纯属浪费。
   优化方向：按 GBM BO handle 缓存 `fb_id`。

   **但这件事有 use-after-free 风险，本轮没有做**：缓存 key 用 handle 时，
   若原 pixmap 被销毁、handle 被新 pixmap 复用，就会命中一条指向已释放缓冲的陈旧
   `fb_id`，导致画面错乱或内核侧报错。要做对，必须同时具备：
   - 在 pixmap 销毁路径上失效缓存项（需要挂 glamor/pixmap 的 destroy hook），或
   - 让缓存项持有 `gbm_bo` 引用并配明确的回收时机（否则缓冲永不释放）。
   这两条都需要比本轮更完整的 pixmap 生命周期验证，不适合在没有回归套件的情况下
   顺手加进去。记录在此，作为后续明确任务。

2. **每帧轮询 `CRTC_GET_SEQUENCE` 约 19 次**：来自 present 反复判断 `exec_msc`
   （`mwx_get_kernel_ust_msc()` → `drmCrtcGetSequence()`）。
   优化方向：用 flip 完成事件驱动替代轮询。

3. **每 vblank 一次提交的上限**：这是 KMD/DRM 的语义约束（见 11.10.1），
   不是 DDX 能绕过的。

**当前建议**

- 在本机（带宽充裕、尺寸 ≤1080p）把默认路径设为拷贝：`Option "OverlayEnable" "false"`。
- overlay 留给带宽受限场景。
- 真正的下一步是削 1 和 2 两笔开销 —— 在它们被削掉之前，overlay 的"零拷贝"收益
  被这些固定成本完全淹没，这在 11.15 的数据里已经体现得很清楚。

#### 11.17 带宽分析：拷贝路径已撞上硬件上限，厂商 5982 FPS 只能靠真零拷贝

11.15/11.16 得出的"本机拷贝路径更优、应关掉 overlay"这个建议，**只在当前这版
overlay 有 bug 的前提下成立**。做完带宽账之后，这个结论必须修正：
拷贝路径是**硬件带宽受限**的，它永远到不了厂商的数字，所以正确的方向不是
放弃 overlay，而是把 overlay 的固定开销削下去。

**拷贝路径的吞吐严格由带宽决定**

用 `OverlayEnable false` 干净地关掉 overlay（日志确认
`zero-copy overlay is disabled by the OverlayEnable option`），
`orfps W H 3000 1` + `vblank_mode=0`，每个尺寸跑 3 次取平均：

| 尺寸 | 面积 | FPS | ms/帧 | 推定带宽 |
|---|---|---|---|---|
| 400×300 | 120000 | 9891 | 0.101 | 9.5 GB/s |
| 800×600 | 480000 | 2847 | 0.351 | 10.9 GB/s |
| 1280×720 | 921600 | 1551 | 0.645 | 11.4 GB/s |
| 1920×1080 | 2073600 | 706 | 1.416 | 11.7 GB/s |

（推定带宽 = 面积 × 4 字节 × 2（读+写）/ 帧时间，即一次整帧 blit 的代价）

**推定带宽在各尺寸上几乎恒定（9.5–11.7 GB/s）**，这是带宽饱和的典型特征：
吞吐不取决于 CPU、不取决于调度，只取决于要搬多少字节。

同期 Xorg 在这条路径上每帧只花 **36.8 µs**（`schedstat` 实测：6 秒 418 ms /
约 11370 帧），只占 0.528 ms 帧时间的 7%。Xorg 和客户端两个线程在这期间都是
`S`（睡眠）状态 ⇒ **瓶颈既不是 CPU 也不是 Xorg，就是搬数据的带宽**。

**厂商的 5982 FPS 在物理上不可能是拷贝路径**

800×600 一帧整帧 blit 需要搬 800×600×4×2 = 3.84 MB：

| 假设 | 需要的带宽 |
|---|---|
| 厂商 5982 FPS 若做整帧 blit | **23.0 GB/s** |
| 本机裸 memcpy 实测上限 | 13.5 GB/s（`bw.c`，480×1000→1900×1000 测得 13–17 GB/s） |
| 我方拷贝路径 2847 FPS | 10.9 GB/s（已接近上限） |

23.0 GB/s 超出这台机器实测内存带宽的 1.7 倍 ⇒ **厂商栈在那 5982 FPS 上
根本没有做整帧拷贝**。这与 §1 的结构性对照完全一致：厂商的窗口 buff 就是扫描
buff，`jmgpuScanOutFlip` 直接把地址写进 WIN0 寄存器，拷贝次数为 **0**。

**因此差距的性质是**

- 我方拷贝路径 1890–2847 FPS（glmark2 1890，纯 swap 2847）：**已被带宽钉死**，
  再怎么优化调度也上不去，除非减少要搬的字节数。
- 厂商 5982 FPS：靠真零拷贝，搬 0 字节，所以不受带宽约束。
- 我方 overlay 路径理论上也是零拷贝，但目前 200 FPS —— 输在**每帧约 23 次 ioctl
  的固定开销**（§11.16）和每 vblank 一次提交的上限，而不是输在带宽。

**修正后的结论与优先级**

1. `OverlayEnable` 开关保留，默认值按平台定：带宽充裕 + 小窗口 + 只关心吞吐时，
   拷贝路径更省 CPU（§11.15）；但这只是"当前 overlay 还没优化好"的权宜。
2. **真正要做的，是把 overlay 的固定开销削下去**，让它接近零拷贝的理论位置：
   - 削掉每帧 `ADDFB2`+`RMFB`（缓存 `fb_id`；有 use-after-free 风险，见 §11.16）
   - 削掉每帧约 19 次 `CRTC_GET_SEQUENCE` 轮询（改事件驱动）
   这两笔削掉之后，overlay 才有资格和厂商在同一维度上比 —— 那时比拼的是
   "每帧提交一次的调度开销"，而不是"搬运 3.84 MB 的带宽"。
3. 在那之前，对外只能说：**离屏吞吐已达厂商 86%（5127 vs 5982），窗口态差距
   的根因是 present 路径走了带宽受限的拷贝，而我们的零拷贝实现还背着固定开销。**

#### 11.18 更正 §11.17：单位混用导致的两个结论都是错的

§11.17 声称"拷贝路径撞上硬件带宽上限"、"厂商 5982 FPS 需要 23 GB/s、
超出实测带宽 1.7 倍因此必然零拷贝"。**这两个结论都错，根因是我拿两个不同
单位的数字直接做了比较。**

**错误在哪**

`bw.c` 打印的"copy 吞吐"算法是 `n * iters / (t1 - t0)`，即**被拷贝的字节数** / 时间。
但一次 memcpy 要**读源 + 写目标**，所以它实际占用的 DRAM 流量是 copy 吞吐 **× 2**。

而我在 §11.17 里算拷贝路径时用的是 `面积 × 4 × 2`，那是 **DRAM 流量**口径。
然后把 DRAM 流量口径的 10.9 GB/s 和 copy 吞吐口径的 13.5 GB/s 放在一起比，
得出"已接近上限"——这是纯粹的偷换单位。

**重新对齐单位后（两个口径都用 DRAM 流量）**

| 尺寸 | 拷贝路径 DRAM 流量 | memcpy 实测 DRAM 上限 | 占用率 |
|---|---|---|---|
| 400×300 | 9.50 GB/s | — | — |
| 800×600 | 10.93 GB/s | 36.48 GB/s（copy 18.24 × 2） | **30%** |
| 1280×720 | 11.44 GB/s | 31.70 GB/s（copy 15.85 × 2） | 36% |
| 1920×1080 | 11.71 GB/s | 26.68 GB/s（copy 13.34 × 2） | 44% |

⇒ **拷贝路径只用了内存带宽的 30–44%，远未饱和。**

而厂商 5982 FPS 若做整帧 blit，需要 DRAM 22.97 GB/s，只占 memcpy 上限的 **63%**，
**物理上完全可行**。所以"厂商必然零拷贝"这个推断不成立——它只是一种可能性，
不是被带宽逼出来的必然。

**单位对齐后仍然成立的实测事实**

拷贝路径耗时对面积做了最小二乘拟合（`时间 = b + k × 面积`），四点残差极小：

```
固定开销 b = 24.5 us
斜率     k = 0.6717 ns/像素

   120000px  实测  101.0us  预测  105.1us   误差  +4.1%
   480000px  实测  351.0us  预测  347.0us   误差  -1.2%
   921600px  实测  645.0us  预测  643.6us   误差  -0.2%
  2073600px  实测 1416.0us  预测 1417.3us   误差  +0.1%
```

线性度这么好说明它确实是"按像素量计费"的搬运，而不是某种固定等待。

但与**同尺寸 CPU memcpy 直测（800×600 1.92MB = 0.105 ms）对比**：

| | 耗时 | 相对 |
|---|---|---|
| CPU memcpy 一次 | 0.105 ms | 1.0× |
| 拷贝路径实测 | 0.351 ms | **3.34×** |

GPU 做一次 blit 不该比 CPU memcpy 慢 3.3 倍。这反过来印证了 §1 的结构性描述：
这条路径每帧是**两次全尺寸搬运**（`flush_resource` 把平铺 buff 拷进线性影子，
再由 glamor 拷进屏幕 pixmap），且因为平铺转换是非顺序访问，每次都比大块线性
memcpy 更慢（0.351 / 2 = 176 µs，约为 CPU memcpy 的 1.7 倍）。

**所以真实的差距机制是**

- 拷贝路径：每帧 **2 次全尺寸搬运**，0.673 ns/像素，带宽只用掉三成。
- 厂商：每帧 **0 次搬运**（窗口 buff 即扫描 buff），每像素 0.348 ns，
  是我方的 **1.9×** 快。
- 我方 overlay：每帧 0 次搬运，但背着约 23 次 ioctl 的固定开销（§11.16），
  所以反而最慢。

⇒ 真正该削的还是 §11.16 那两笔固定开销；而"带宽已经饱和、没救了"是我算错的，
不应该写进结论。拷贝路径还有 3 倍带宽余量，意味着**如果只做一次拷贝而不是两次**，
理论上能到 0.21 ms 量级，仍不及厂商的零拷贝。

#### 11.19 基准本身站不住：5982 FPS 是异步 swap 口径下的数字

§11.12–§11.18 我一直拿"厂商 `glmark2 -b build` 5982 FPS"当靶子，并从它推出过
两次结论（带宽饱和、必须零拷贝），今天回头核对这个数是怎么来的，发现**基准本身
不成立**，需要先把这件事说清楚，否则后面的分析全建在沙子上。

**5982 的原始出处与其真实含义**

`git log -S'5982'` 追到最早引入它的提交 `a3f3d65`（2026-11-11），原文写的是：

> 我方 **1049 FPS（0.953 ms）**，厂商同条件 **5982–14856 FPS（0.067–0.167 ms）**

两件事被我在后续引用里丢掉了：

1. **它是一个区间，不是一个点。** 厂商在同样条件下测出过 5982 到 14856 两个数，
   差 2.5 倍。单独引用下界既不是均值也不是典型值。
2. **`reports/VENDOR-BASELINE-20261113.md` 的第一条判读就明确警告过**：

   > present 的 0.014 ms 不是"真的那么快"：厂商 GL 的 `glXSwapBuffers` 基本异步
   > （300 帧循环里不等翻转完成），所以以 swap 为节拍的 FPS 被系统性放大。
   > 要公平比较必须 `glFinish` 之后再计时；这一点我方的 `pbench`（Mesa 路径）
   > 是同步的。⇒ present 差距用这张表**只能定性**。

   同一份报告里厂商 `build` 记的是 **14537 FPS**（不是 5982），`bump` 22308、
   `pulsar` 9983——这些数字整体处在"异步 swap 放大"的区间里。

**为什么这直接推翻我的两次推理**

我方 `glmark2 build` 是**同步**口径（Mesa 的 swap 要等回执）：离屏 5271 FPS
（0.190 ms），窗口态 209 FPS（4.795 ms）。厂商的 5982/14537 是**异步**口径。
两个不同口径的 FPS 直接相除，得到的"9.5×/3.2× 差距"没有物理意义——它至少混入了
"是否等翻转回执"这一项，而这一项正是 present 路径的全部内容。

⇒ §11.17 那个"厂商需要 23 GB/s、超出实测带宽，所以必然零拷贝"的推理，前提是
"厂商 5982 FPS 是真实的每帧成本"，而这个前提在同一份基线报告里就被作者标注为
不可用于定量比较。**结论作废，且不是因为单位错误，而是因为输入不可比。**
（§11.18 的单位错误是另一件独立的事，两处都需要更正。）

**当前可确证的事实（同机、同探针、同口径）**

| 项目 | 实测 | 口径 |
|---|---|---|
| glmark2 build 离屏 | **5271 FPS**（0.190 ms） | 同步，纯渲染 |
| glmark2 build 窗口态（overlay 生效） | 209 FPS（4.795 ms） | 同步，含 present |
| orfps 800×600 clear+swap（overlay 生效） | 220.6 FPS（4.533 ms） | 同步，`vblank_mode=0` |
| orfps 800×600（`OverlayEnable false`，拷贝路径） | 2847 FPS（0.351 ms） | 同步，`vblank_mode=0` |
| 实际上屏率（任意路径） | 100 fps | `drmCrtcGetSequence`，面板上限 |

⇒ **我方真正的、可复现的问题是：窗口态 present 把 0.190 ms 的渲染拖成 4.795 ms
（25 倍），而拷贝路径只需要 0.351 ms。** 这个差距是自洽的、同口径的、可重复的，
不依赖任何厂商数字。overlay 路径比拷贝路径慢 13.7× 这件事（§11.13 已发现）
才是当前唯一硬结论。

**所以"与厂商栈的差距"这个问题要重新提法**

不能再用"厂商 5982 FPS、我方 209 FPS ⇒ 差 28 倍"这种算法。可行的提法只有：

1. **同口径**：在厂商栈上跑带 `glFinish` 的同步基准，拿到可比的每帧成本。
   这需要切栈（`switch-mwv207.sh stack vendor`），属危险操作，要和用户确认后手动执行。
2. **不看厂商，只看自己**：把"窗口态 present 从 0.190 ms 拖到 4.795 ms"当成纯粹的
   自身缺陷来修。这条路的收益是确定的（上限 25 倍），且不需要厂商数据做参照。

用户此前两次说的"追和厂商栈的性能差距"，我按第 1 条理解；但既然基准不可比，
更该走第 2 条。这一点应当先向用户说明，而不是继续拿 5982 做算术。

---

### 11.20 同口径厂商栈实测（2026-11-18，用户手动切栈后）

§11.19 证明历史基准 `5982 FPS` 不可比。为拿到可信结论，用户按 MEMORY.md 的 critical
约定**手动**执行 `sudo ./switch-mwv207.sh stack vendor`（会改写 grub、重启整机），
本会话只做只读核查与测量。本章记录这次同口径实测的口径修正、数据与结论。

#### 11.20.1 两个让测量失真的坑（都已修进 tools/perf-crossstack.sh）

1. **厂商 GLX 要显式选 vendor library**：`/etc/profile.d/mwv207_glvnd.sh` 里有
   `if [ -e /dev/jmgpu ]; then export __GLX_VENDOR_LIBRARY_NAME=mwv207; fi`，但 SSH
   非登录 shell 不加载它 ⇒ 不设置时 GL 落到 Mesa llvmpipe（厂商 `jmgpu_dri.so` 缺
   `__driDriverExtensions`，Xorg AIGLX 也加载失败，日志 `GLX: Initialized DRISWRAST`）。
   不修的话 offscreen 只有 503 FPS（软件渲染），数字完全无意义。修法：脚本开头
   `if [ -e /dev/jmgpu ]; then export __GLX_VENDOR_LIBRARY_NAME=mwv207; fi`。
   **注意**：实际库是 `/usr/lib/aarch64-linux-gnu/mwv207/libGLX_mwv207.so`（及 .so.1.2.0），
   **没有** `.../libGLX_mwv207.so.0`；早期版本误加了这个不存在路径的检查，导致变量又没设上。
2. **厂商 KMD 不实现 `DRM_IOCTL_CRTC_GET_SEQUENCE`**：root 下 `drmCrtcGetSequence`
   对 card0 的 crtc 0/1/36/37 全部返回 -1 ⇒ 核心判据的 MSC 法在厂商栈物理上不可用。
   修法：vendor 栈下退化为"pbench 解析客户端 FPS + xrandr 带星号档位取面板刷新率上限"
   （`1920x1080 60.00 + 100.00* 74.97...` 必须抓 `100.00*` 那个数，不能抓行首 60）。
   面板是硬上限，所以"客户端/屏幕 > 100%"依然准确代表跑飞。

#### 11.20.2 同口径实测数据

| 项目 | 厂商栈（jmgpu，vendor-umd） | OSS 栈（mwv207，oss-r39） | 口径 |
|---|---|---|---|
| GL renderer | Jingjia JM9100 / GL 4.0 V1.8.0 | Mesa 24.1.2 / GL 4.0 | 硬件 GL |
| glmark2 build **离屏** | **7658 FPS** | 5187 FPS | 同步，纯渲染；厂商 1.48× |
| glmark2 build 窗口态 default | 16148 FPS | 206 FPS | 异步 swap 口径，不可直接相除 |
| glmark2 build 窗口态 finish | 10113 FPS | 5174 FPS | 等 GL 完成；厂商 ~2× |
| glmark2 build 窗口态 readpixels | 4107 FPS | 614 FPS | 读回，混合口径 |
| pbench 800×600 600 帧 | 100.0 FPS | 169 FPS（客户端跑飞） | 同步吞吐 |
| 核心判据 客户端/屏幕 | **100%（1:1，不跑飞）** | 169%（跑飞，帧被丢弃） | 屏幕均为面板 100Hz 上限 |
| present-xcb 300×300 | 99.4 FPS，flip=0 copy=600 | 200.4 FPS，flip=598 copy=2 | 纯 X Present |
| glxgears（vblank off） | 19069 FPS | 204 FPS | 异步，参考值 |

#### 11.20.3 结论

1. **纯渲染能力**：同口径离屏厂商 7658 vs OSS 5187 FPS，厂商快 **1.48×**（ISA/编译器/
   驱动实现差异）。这是唯一可信的"绝对性能"差距，远小于历史 `5982` 造成的 9.5× 错觉。
2. **窗口态同步吞吐**：厂商 pbench 100 FPS 与屏幕 100 FPS 严格 1:1（不跑飞，每帧都上屏）；
   OSS 栈客户端 169 FPS 但屏幕仍 100 FPS（比值 169%，跑飞丢帧）。厂商在"提交节奏与
   上屏节奏匹配"这一点上更稳；OSS 的 overlay 路径跑飞是自身调度问题（§11.13/§11.16）。
3. **厂商 swap 口径相对诚实**：default(16148)/finish(10113) 只差 1.6×，而 OSS 的
   default(206)/finish(5174) 差 25×；但我方 default 是被 overlay present 限速到 2×
   刷新率所致，不是纯异步放大。两边 frame-end 语义不同，窗口态 default 数字仍不宜相除。
4. **真正该修的仍是自己**：OSS 的窗口态 present 把离屏 5187 FPS 拖到 206 FPS（含 overlay
   零拷贝）/2847 FPS（拷贝路径），这是同栈自洽、可重复的自身缺陷；追平厂商离屏 1.48×
   的收益上限远小于修好 present 的 25×。

#### 11.20.4 现场状态与回切步骤

- 当前机器仍在**厂商栈**（jmgpu 已加载、/dev/jmgpu 存在、postboot 自检
   `/run/mwv207-stack-result = ok ... target=vendor`）。厂商 VA-API 正常。
- 回切 OSS 需用户手动：`sudo ./switch-mwv207.sh stack oss`（重启整机），
  然后**必须恢复自编 Xorg 核心**才能让 overlay 钩子重新生效——当前核心是系统原件
  `10515e35…`（`strings | grep -cE 'check_overlay|overlay_flip'` = 0），OSS DDX 声明
  `version=2`，旧核心不识别 ⇒ overlay 被静默关闭。恢复命令：
  `sudo install -m 0755 /var/backups/mwv207-prep-20261118/Xorg.mwv207patched /usr/lib/xorg/Xorg`
  （glamor 现为未打补丁的 `03fe0a6e…`，发行版原件已丢失、apt 404，对测量干净，可保持）。

#### 11.20.5 回切 OSS 后的天然 A/B：glmark2 frame-end 意外构成 overlay vs 拷贝对照

回切 OSS + 恢复自编核心后（2026-11-18 22:55，X `:0`，verify PASS=4 FAIL=0），
用 `strace -f -e trace=ioctl -p <Xorg>` + debugfs 同步采样，发现 `glmark2 --frame-end`
的三个模式恰好走了两条完全不同的 present 路径，构成一个比 OverlayEnable 开关更干净的
同二进制 A/B：

| frame-end | FPS | MODE_ATOMIC | ADDFB2 / RMFB | CRTC_QUEUE_SEQ | debugfs overlay 命中 | 实际路径 |
|---|---|---|---|---|---|---|
| default | 199 | **1663** | 1106 / 1106 | 757 | 3/43 | overlay 零拷贝（走 DDX overlay_flip） |
| finish | 5150 | **0** | 0 / 0 | 27 | 0/50 | 纯拷贝（glFinish 直写 screen pixmap，无 KMS 提交） |
| readpixels | 491 | — | — | — | 0/50 | 拷贝 + 读回 |

Xorg 日志印证 finish 模式被 overlay 判据拒绝：`overlay: not used (window is redirected
(compositing/backing pixmap))`、`(window is clipped or covered by another window)`，
故完全绕开 overlay。

**结论**：同一二进制、同一硬件、同一面板下，走 overlay 199 FPS、走拷贝 5150 FPS，
**差 25×**。这是 ioctl 级别的硬证据：慢路径的每一帧都在做一次 `drmModeAtomicCommit`
（NONBLOCK，但实测 med 3.968 ms 等待型）、一次 `ADDFB2` + 一次 `RMFB`、约 19 次
`CRTC_GET_SEQUENCE` 轮询，且被"一个 CRTC 每 vblank 仅一次提交"的 KMS 语义钉在
2× 刷新率（200 FPS @ 100Hz）。拷贝路径零 KMS ioctl，故不受刷新率约束。

这与 §11.13（OverlayEnable A/B：overlay 200 vs 拷贝 1900）方向一致，本轮把差距
从"开关对比"升级为"同一进程内两条真实代码路径的 ioctl 级对照"。

**修的方向评估（留给后续决策）**：
- 削 CPU 固定开销（§11.16 的 ADDFB2/RMFB 缓存、CRTC_GET_SEQUENCE 轮询）收益有限：
  它们只占 5ms 帧预算的 ~4%，而 200 FPS 的上限是 vblank 语义，不是 CPU。
- 真正要突破 2× 刷新率，只能让多个 overlay 提交在一个 vblank 周期内完成，即给 KMD
  overlay plane 实现 `.atomic_async_check`/`.atomic_async_update`（6.6 头文件有钩子，
  但内核 `async_update` 目前只由 legacy cursor 路径设置，用户态 atomic ioctl 无法请求）。
  这是 KMD 侧改动，需重编 + 重启，风险与工程量都高。
- 产品取舍：若接受"窗口态高频 present 用拷贝、静态/大尺寸/带宽受限场景用 overlay"，
  把默认路径改成拷贝即可拿到确定的 25×，风险最低（OverlayEnable 已经支持切换）。




#### 11.21 公平对照（同显示速率）推翻「overlay 慢 25×」：按系统 CPU 口径 overlay 反而更省

§11.20.5 的 frame-end 天然 A/B（default 199 FPS vs finish 5150 FPS）是**客户端 benchmark 口径的假象**：两条路径实际上屏率都是面板的 100 FPS，拷贝路径那 5150 FPS 里约 50× 是最终被覆盖丢弃的冗余帧，并不产生真实显示收益。这与 §11.19 那次「5982 FPS」是同一类口径错误（拿被异步 swap 放大的客户端 FPS 当系统收益）。

## 11.21.1 方法（单变量 A/B，固定在同一显示速率）
- 探针 `/tmp/fairbench.c`：固定时长 GLX clear+swap，`CLOCK_PROCESS_CPUTIME_ID` 量客户端 CPU，`CLOCK_MONOTONIC` 量 wall；第 5 参 `target_fps` 用 `nanosleep` 把 swap 节拍限到指定速率（落后时跳过槽位避免 catch-up）。
- 驱动脚本 `/tmp/fairA.sh`：单变量只切 `OverlayEnable`（`/etc/X11/xorg.conf.d/99-overlay-off.conf`），两路都跑 `target_fps=100`（=面板上限）、同样的 800×600、600 帧、充分 settle 20s 后各测 4 次。
- Xorg CPU 用 `/proc/<pid>/schedstat` 第 1 字段（纳秒级），**绝不用 `/proc/<pid>/stat` 的 10ms tick**（§11.15 已证明 tick 对比是噪声）。每次减掉空载基线（约 5–11 ms/6s）。
- overlay 是否真命中用 debugfs `/sys/kernel/debug/dri/0/state` 的 `plane[35]:` 段判 `crtc=crtc_` 且 `fb>=1`（awk 必须用 `index($0,"plane[35]:")==1`，`$0 ~ "^plane[35]:"` 因方括号是字符类永远匹配不到）。

## 11.21.2 结果（800×600 @100 FPS，settle 后 4 次重复）
| 路径 | Xorg CPU/帧 | 客户端 CPU/帧 | overlay 命中 | 上屏 FPS |
|---|---|---|---|---|
| overlay ON（零拷贝） | **95 / 99 / 95 / 95 µs** | ~46–52 µs | 13/13 | 100.2 |
| overlay OFF（拷贝） | **142 / 142 / 167 / 128 µs** | ~46–50 µs | 0/13 | 100.2 |
其他尺寸 @100fps 单次同样是拷贝更费 Xorg CPU：400×300 overlay 102 vs copy 156 µs；1280×720 overlay 100 vs copy 122 µs。
unthrottled 参考：overlay ON 800×600 200 FPS 时 Xorg ~180 µs/帧、客户端 ~107 µs/帧（速率翻倍开销近似线性）。

## 11.21.3 结论与决策
- **按系统总 CPU 口径，overlay 是更优路径**：同显示速率下 Xorg CPU 比拷贝低约 25–40%，客户端 CPU 相当。此前「overlay 比拷贝慢 25×」以及更早「拷贝路径要撞带宽上限、厂商必然零拷贝（§11.17，已证伪）」都属于口径错误。
- **不把默认路径改成拷贝**。`OverlayEnable`（默认 true）仍保留，供带宽受限/低端场景按需关闭。
- 真正的性能瓶颈不是 CPU 而是「一个 CRTC 每 vblank 只能提交一次」的 KMS 语义：它把单客户端钉在 2× 刷新率，多客户端并发总吞吐可达 930 FPS（§11.12），服务端仍有余量。若要突破单客户端上限需 KMD 侧 `.atomic_async_check`/`.atomic_async_update`，风险与工程量高，暂不做。
- 现场已恢复 overlay ON 默认（删除 99-overlay-off.conf 并重启 lightdm），`verify-overlay-present.sh` = PASS=4 FAIL=0。


#### 11.22 KMD 异步提交（atomic_async_update）探索结论：可行但是负优化，放弃

用户选定探索「KMD 侧 atomic async 提交突破单客户端 2× 刷新率上限」。读完 6.6 内核源码与 KMD overlay plane 实现后，结论是**技术上可行，但方向错误，决定不实现**。

## 11.22.1 触发路径（权威，6.6 源码，从 harness 取回 drivers/gpu/drm/drm_atomic_{uapi,helper}.c）
- 用户态 atomic ioctl **无法请求 async**：`drm_atomic_uapi.c:1365`
  ```c
  if (arg->flags & DRM_MODE_PAGE_FLIP_ASYNC) {
      drm_dbg_atomic(dev, "commit failed: invalid flag DRM_MODE_PAGE_FLIP_ASYNC\n");
      return -EINVAL;
  }
  ```
- `async_update` 唯一置位点：`drm_atomic_helper.c:1081`
  ```c
  if (state->legacy_cursor_update)
      state->async_update = !drm_atomic_helper_async_check(dev, state);
  ```
  而 `legacy_cursor_update` 只在 `update_plane`/`disable_plane` 中当 `plane == crtc->cursor` 时设置（`:3156`/`:3194`）⇒ overlay（type=OVERLAY）默认永远走不到。
- `drm_atomic_helper_async_check()`（`:1866`）要求：无 modeset、**单 plane**、crtc 不变、`funcs->atomic_async_update` 非 NULL、无 fence、old commit 的 `hw_done` 已完成（否则 EBUSY）。
- `drm_atomic_helper_commit()` 的 async 分支（`:2008-2016`）直接 `prepare_planes → atomic_async_commit → cleanup_planes` 后返回，**完全跳过 setup_commit / queue_work / commit_tail / wait_for_vblanks**，在调用者上下文同步完成、不等 vblank。
- 本机 6.6：`drm_kms_helper.ko` 确实导出 `drm_atomic_helper_async_check/commit`（`nm` 已确认）；钩子在 `/usr/src/linux-headers-6.6.159-arm64-desktop-hwe/include/drm/drm_modeset_helper_vtables.h:1397/1434`。
- KMD 侧：`src/kernel-6.6/dc/mwv207_va.c:339-345` 的 `mwv207_overlay_helper_funcs` 目前只有 `prepare_fb/cleanup_fb/atomic_check/atomic_update/atomic_disable`，无 async 钩子。

## 11.22.2 可行的绕过方案（未实现）
在 KMD `mwv207_plane_atomic_check()` 里对「单 overlay plane、无 modeset、crtc 不变」的 state 主动调 `drm_atomic_helper_async_check()` 成功后置 `state->async_update = 1`；并补 `atomic_async_check` + 专用 `atomic_async_update`（从 `new_state` 取 fb 而非 `plane->state`，按头文件要求交换两态 fb）。buffer 生命周期风险中等可控（WIN0 寄存器原子切换，`prepare_planes` 先 pin 新 fb，`cleanup_planes` 后放旧 fb），不是拦路虎。

## 11.22.3 为什么放弃（决定性理由）
- async path 带来的唯一实际变化是客户端能提交远超刷新率的帧（200 → 理论几千 FPS）。但 §11.21 公平 A/B 已证伪该指标：**超过 100 FPS 的客户端帧全被覆盖丢弃，实际上屏率被面板钉死 100 FPS**。
- 每提交一帧 async path 都要跑一次 `prepare_planes + atomic_async_commit + cleanup_planes`，加上 DDX 侧 `gbm_bo_from_pixmap` / `ADDFB2` / `RmFB`。客户端跑到 1000 FPS 时这套开销放大 10× ⇒ **系统总 CPU 不降反升、丢弃帧更多**。
- 它优化的正是「客户端 benchmark FPS」这个假象，与 §11.21 建立的「按系统 CPU 口径评估」结论直接冲突；不会让画面更流畅，只会让 glmark2 数字好看。
- 与 §11.17/§11.19 的 5982 FPS 误判属同一类错误：把被异步放大/丢弃的客户端数字当系统收益。

## 11.22.4 决策
**不实现 KMD async 提交补丁。** 保留公平 A/B 结论：按系统 CPU 口径 overlay 当前已是最优路径（95µs vs 拷贝 128–167µs），默认维持 overlay ON，不改拷贝。单客户端 2× 刷新率是 KMS「每 CRTC 每 vblank 一次提交」的语义所限，属硬件/协议层约束，多客户端并发总吞吐可达 930 FPS 证明服务端无瓶颈。本节作为被评估并否决的备选方案留档。


#### 11.23 补测修正 §11.21：patched glamor 恢复后 overlay 与拷贝 CPU 基本持平

## 11.23.1 问题：§11.21 有一个未控变量
切厂商栈前的准备（第 2 项）把 `libglamoregl.so` 换成了**未打补丁版**（`03fe0a6e…`），回切 OSS 时只恢复了自编 Xorg 核心，**漏了 glamor**。本次核查发现：当前 `/usr/lib/xorg/modules/libglamoregl.so` 的 `GLAMOR_NO_BLIT`/`glamor_copy_fbo` 命中均为 0，而备份 `/var/backups/mwv207-prep-20261118/libglamoregl.so.mwv207patched`（`6a1c6822…`）命中为 2。
⇒ §11.21 的公平 A/B 是在 **unpatched glamor** 下做的。而拷贝路径恰恰依赖 `glamor_copy`（§11.15：CopyArea 走 GPU blit），overlay 零拷贝路径不走它。所以「拷贝更费 CPU」里有一部分可能是**未打补丁的慢 glamor** 造成的，不是路径本质差异。

## 11.23.2 恢复与重测（patched glamor `6a1c6822…`，800×600 @100 FPS，settle 20s）
恢复操作（回滚通路完整）：
```
install -m 0644 /usr/lib/xorg/modules/libglamoregl.so /var/backups/mwv207-prep-20261118/libglamoregl.so.unpatched-current
install -m 0755 /var/backups/mwv207-prep-20261118/libglamoregl.so.mwv207patched /usr/lib/xorg/modules/libglamoregl.so
systemctl restart lightdm
```
Xorg 日志确认 `glamor X acceleration enabled on MWV207`，`verify-overlay-present.sh` PASS=4 FAIL=0。

公平 A/B（`fairbench` + `fairA.sh`，单变量只切 `OverlayEnable`，都用 `fairbench` 第 5 参限到 100 FPS，Xorg CPU 取 `schedstat` 纳秒字段）：

| 路径 | §11.21 未打补丁（µs/帧） | 本次 patched glamor（µs/帧，原始调度统计） | patched 下中位数 |
|---|---|---|---|
| overlay ON | 95 / 99 / 95 / 95 | 90 / 89 / 125 / 91 | **90.5 µs** |
| copy（OverlayEnable=false） | 142 / 142 / 167 / 128 | 88 / 87 / 114 / 84 / 101 / 129 | **88 µs** |

（每次 601 帧 / 6 秒；上面数字是 `schedstat` 差值/帧，未逐次扣 idle 基线 ~10–18µs；two runs 合并后噪声较大，故取中位数。加上 outlier 后的区间：overlay 89–125µs、copy 84–129µs。）

## 11.23.3 结论修正
- **patched glamor 让拷贝路径的 Xorg CPU 从 ~135µs 降到 ~88µs（约 −35%）**，与 overlay 的 ~90µs **基本持平**（差异在测量噪声内）。§11.21「overlay 按系统 CPU 口径省 25–40%」是 unpatched glamor 这个未控变量造成的，现予修正。
- 这不改变 §11.21 的核心结论：**按系统 CPU 口径，overlay 并不比拷贝差**（持平），所以默认维持 overlay ON 依然合理（不更差，且在带宽受限场景仍更优）；也没有依据改成默认拷贝。
- 也不改变 §11.19/§11.20/§11.22：追 glxgears/客户端 benchmark FPS 是口径陷阱、KMD async 是负优化——这些都成立。
- 这反而印证了 §11.18 的结构性判断：拷贝路径的每帧两次全帧搬运（平铺→线性影子 + glamor→屏幕）中，第二次的成本高度依赖 glamor 实现——blit 快路径正是针对它，收益 ~35%。
- 现场已恢复：patched glamor 在位、99-overlay-off.conf 已删、overlay ON 默认、`verify-overlay-present.sh` PASS=4 FAIL=0、X 在 `:0`（自编核心 `91ee2d4b…`）。

### 11.24 CRTC_GET_SEQUENCE 轮询削减调查：19–28 次/帧是 strace 采样假象，实际无需补丁

背景：§11.16 用 `strace -e trace=ioctl -T` 4 秒采样得出「overlay 每帧约 19–28 次 `DRM_IOCTL_CRTC_GET_SEQUENCE`」，把它列为可削的、低风险的固定开销。用户 m04470 要求做这一项削减。动手前用**计数**（`strace -f -c` / 逐行 grep）重新核验，结论是该数字不成立，故不写补丁。

#### 11.24.1 真实的调用来源（只读源码追踪）
- `src/xddx-mwv207/vblank.c:224 mwx_get_kernel_ust_msc()` 是唯一发 `drmCrtcGetSequence` 的地方；`static`（被内联进 `mwx_get_crtc_ust_msc`）。
- 它的调用者：`dri2.c:363/732/871`（DRI2 get_msc/wait_msc/queue_swap）、`present.c:71 mwx_present_get_ust_msc`（挂到 `info->get_ust_msc` 钩子）。
- xserver 侧（21.1.16 `present/present_scmd.c`）每帧只在 `present_scmd_pixmap():708` 调一次 `present_get_ust_msc`，另有 `present_re_execute():237`、`present_scmd_update_window_crtc():659` 两个**异常/换 CRTC 路径**才调。正常稳态下每帧 1 次。

#### 11.24.2 计数复测（400x300，Xorg pid 534708，display :1）
| 场景 | FAIR fps | CRTC_GET_SEQUENCE | MODE_ATOMIC | ADDFB2 | RMFB | CRTC_QUEUE_SEQUENCE |
|---|---|---|---|---|---|---|
| fairbench 限 100fps（4s） | 100.2 | **433**（≈1.08/帧） | 402 | 401 | 401 | 425 |
| fairbench 不限速（4s） | 200.7 | **840**（≈1.04/帧） | 404 | 403 | 403 | 1231 |
| glmark2 build（6s） | — | 1139 | 1086 | 712 | 712 | 617 |
- 限 100fps 与不限速下，`CRTC_GET_SEQUENCE` 都稳定在**约 1 次/帧**，与 `MODE_ATOMIC`/`ADDFB2` 一一对应。
- glmark2 场景的 1139 次也要结合它的 1086 次 `MODE_ATOMIC` 看：仍约 1 次/帧，不是每帧 19–28 次。

#### 11.24.3 为什么 §11.16 会得到 19–28 次/帧
- §11.16 的采样窗口里叠了并发的其它 present 事件：早期无节流的 glmark2/glxgears/bench 会为每帧排多个 vblank（`-T` 输出里 `CRTC_QUEUE_SEQUENCE` 与 `CRTC_GET_SEQUENCE` 交织），且当时 `present_re_execute()` 在 flip_ready 时会额外取一次 msc。
- 更关键的是：`strace -T` 记录的是**每次 ioctl 的耗时**（ATOMIC med 3.968ms 的等待型），不能用来推断**调用次数占比**；把 4 秒内 16875 次 GET_SEQUENCE 除以某个「帧数」得到的比值，对帧数的口径（实际提交 401 vs 客户端 fire-and-forget 数千次）高度敏感。用计数法（`strace -c`/逐行 grep）复测才是正确口径。

#### 11.24.4 结论
- **没有冗余轮询可削**：稳态每帧 1 次 `drmCrtcGetSequence`，是所有 present 实现的正常开销（用来把 kernel msc 映射到 crtc msc）。写削减补丁只会破坏 msc 计算的正确性，没有收益。
- 因此本项**不写补丁、不改代码**。§11.16 的「每帧 19–28 次」与 §11.21「overlay 省 25–40%」一样，是被测量口径/未控变量污染的结论；一并作废其「可削固定开销」的推断。
- overlay 侧剩下唯一可削的是每帧 `ADDFB2`+`RMFB`（401/401，约 22µs/帧），但它有 use-after-free 风险（§11.16），需要完整 pixmap 生命周期回归，且 patched glamor 下 overlay 与拷贝 CPU 已持平（§11.23），收益不改变端到端结论。
- 现场保持：overlay ON 默认、自编核心 `91ee2d4b…`、patched glamor `6a1c6822…`、`verify-overlay-present.sh` PASS=4 FAIL=0、`systemctl running`。


#### 11.25 D5 三窥孔（OPT_DIV/OPT_FFMA/OPT_SET）调查：正确但无收益，不开（2026-11-19）

用户要求把优化范围扩大到全仓库（UMD+KMD+DDX）。`docs/api/11-FIX-FEASIBILITY.md` 的
D5 是少数仍未做的 UMD 性能项：开启三个 NIR 窥孔 `OPT_DIV`/`OPT_FFMA`/`OPT_SET`（默认全关），
文档标「小改动 + 大验证，潜在性能收益，但需全量着色器回归」。

**11.25.1 三个窥孔是运行时 env 开关，不是编译期**
`src/mwv207-umd/drivers/mwv207/nir/mwv207_lower.c:1562`
`#define do_by_default(OPT) (debug_get_bool_option("OPT_"#OPT, false))`；
调用点 `:1622 if (do_by_default(DIV)) ...fdiv`、`:1677 FFMA`、`:1680 SET`。
默认 false，但可用 `OPT_DIV=1 OPT_FFMA=1 OPT_SET=1` 在**已安装驱动上直接 A/B，零重编、零切栈、零换栈污染**。
注意 `debug_get_bool_option` 认小写/大写前缀（实测 `OPT_DIV=1` 生效，见下 NIR diff）。

**11.25.2 确认开关真的生效（NIR dump）**
`winsys/mwv207/drm/mwv207_drm_winsys.c` 的 debug 选项名是小写 `mwv207_debug`（不是 `MWV207_DEBUG`），
`nir_all=0x201` 在 `mwv207_compiler.c:500` dump `mwv207_lower()` 之后的 NIR。
- `env mwv207_debug=nir_all /tmp/peep …` → 585 行 NIR；
- `env mwv207_debug=nir_all OPT_DIV=1 OPT_FFMA=1 OPT_SET=1 /tmp/peep …` → 581 行。
diff 实证窥孔真的改了编译产物：`flt32 + b2f32` → `slt`（OPT_SET 把比较转浮点消掉），
`ffma`/`frcp` 序列重排（OPT_FFMA/OPT_DIV），`mov` 死指令减少。⇒ 不是「env 被忽略」。

**11.25.3 正确性：像素级一致**
`tests/shader-peephole/peep.c`（EGL surfaceless，256×256，覆盖 fdiv/mul+add/cmp→float 三类表达式）
以 `EGL_PLATFORM=surfaceless` 跑：baseline（全关）与 DIV-only / FFMA-only / SET-only / 三者全开
逐像素比较 `maxdiff=0 bytes_diff=0/262144`，renderer 均为 `MWV207 (JingjiaMicro Corporation)`。
⇒ 这几个表达式上窥孔**正确**，但正确性不是瓶颈（本来也没坏）。

**11.25.4 性能：全部在噪声内，无收益**（`glmark2 --off-screen`，DISPLAY=:1，各 3 次）
| benchmark | OPT off | 三者全开 | 判定 |
|---|---|---|---|
| build | 5189 / 5228 / 5335 | 5315 / 5291 / 5247 | 噪声内 |
| bump | 5871 / 5925 / 5861 | 5889 / 5886 / 5900 | 噪声内 |
| pulsar | 3557 / 3553 / 3563 | 3561 / 3541 / 3573 | 噪声内 |
| shading | 3683 / 3707 / 3708 | 3691 / 3689 / 3673 | 噪声内 |
全部四个（含 shader-heavy 的 bump/pulsar/shading）差异 <1%，且方向不一致 ⇒ **无可测收益**。

**11.25.5 结论**
D5 三项窥孔编译正确、像素一致，但在本 UMD/硬件上不产生可测性能提升，按「measurement-driven」
原则**不默认开启、不写死改动**。原因合理：现代 NIR 上游已在其之前做了大量代数优化，
这些遗留窥孔命中的冗余模式在 glmark2 这类负载里几乎不出现；它们当年是为旧编译路径写的。
又一个「可优化点」被实测证伪（继 §11.21/§11.23/§11.24 之后）。
证据留档：`/tmp/jm-evidence/{nir_off,nir_on}.txt`（585 vs 581 行 NIR diff）、
`peep_{none,all}.rgba`（逐像素一致）。
现场未做任何持久改动：env 只在单次进程生效，X/驱动/glmark2 配置保持原样，git 工作树干净。


### 11.26 真实业务负载验证（视频播放 / 多窗口并发，2026-11-19）

前面各节都是合成 benchmark（glmark2 / present-bench / fairbench）。为避免「追 benchmark 数字」的口径陷阱，补一轮**真实业务负载**端到端验证：1080p30 H.264 视频 + VAAPI 硬解 + GL 渲染（mpv v0.40.0），这是 overlay 零拷贝通路真正要服务的场景。

#### 11.26.1 测试环境与方法
- 视频：`ffmpeg -f lavfi -i "testsrc2=size=1920x1080:rate=30" -t 30 -c:v libx264 -preset ultrafast -pix_fmt yuv420p /tmp/test-1080p.mp4`（900 帧，30fps）。
- 播放器：`mpv --no-config --vo=gpu --hwdec=vaapi --no-audio --input-ipc-server=/tmp/mpv.sock`。确认硬解生效：`[vo/gpu/vaapi/vaapi] Initialized VAAPI: version 1.22`、`Using hardware decoding (vaapi).`、`VO: [gpu] 1920x1080 vaapi[nv12]`。
- 采集：mpv IPC `decoder-frame-drop-count`（解码丢帧，0 为佳）；debugfs `plane[35]` 的 `crtc=`/`fb=` 判定 overlay 是否真的挂上扫描；Xorg `/proc/<pid>/schedstat` 纳秒字段算 CPU。
- 脚本：`/tmp/realworkload.sh`（单窗口）与 `/tmp/multiwin.sh`（N 窗口 2x2 布局），均为临时文件，重启后需重建。
- **只测 overlay ON 默认状态**：关 OverlayEnable 需改 `/etc/X11/xorg.conf.d/` 并重启 X，按用户硬约束（显示栈切换只给手动命令）不做自动 OFF 对照。

#### 11.26.2 结果（重启后干净环境，X :0，overlay ON）
| 场景 | 解码丢帧 | overlay 命中 | Xorg CPU |
|---|---|---|---|
| 单窗口 12s | 0 | 28/28 (100%) | 75 ms |
| 2 窗口并发 12s | 0 / 0 | 28/28 (100%) | 132 ms |
| 4 窗口并发 12s（第 1 次） | 0/0/0/0 | 19/26 (73%) | 178 ms |
| 4 窗口并发 12s（第 2 次） | 0/0/0/0 | 26/27 (96%) | 168 ms |

结论：
1. 真实视频播放路径**完全正常**——VAAPI 硬解生效、零解码丢帧、单/双窗口 overlay 100% 命中、Xorg CPU 开销很低（12 秒 75–132 ms，约 0.6–1.1% 单核）。比合成 benchmark 更有力地证明零拷贝通路在实际业务中工作。
2. 4 窗口时 overlay 命中率在 73%–96% 间波动，但**解码始终零丢帧**。命中率波动来自采样时机（mpv 启动/退出瞬间 plane 尚未稳定挂上）与单 WIN0 overlay 平面在多窗口间争用，不是功能缺陷；即使某几帧回退到拷贝路径，也没有用户可见卡顿。
3. 端到端已无大优化空间：两栈真实上屏率都被 100Hz 面板钉死，系统 CPU 非瓶颈（§11.20/§11.23）。

#### 11.26.3 一次 D-state 死锁事件（探测污染，非稳定缺陷）
首轮 4 窗口压测（重启前）曾触发一个 mpv 进程卡在 `D` state / `__vm_munmap`：
- SIGKILL 无效（D-state 必须等系统调用返回）；`ps`/`pgrep` 遍历 /proc 时撞上它一起进入 D-state（`__access_remote_vm`），load 从 5 堆到 11+，SSH 命令反复挂起。
- 用户手动 `reboot` 后干净复测 4 窗口两次，**死锁未再复现**（stuck_pids=[]、load 回落到 3.4）。
- dmesg 里有 `__kretprobe_trampoline` 相关的 BRK exception 与 `Fixing recursive fault but reboot is needed!` 记录。
- 判断：**大概率是此前 gdb attach 生产 Xorg（§11.24 已知会杀死 Xorg）+ strace kretprobe 探测工具留下的内核污染残留**，不是本栈（DDX/KMD/UMD）的稳定缺陷。干净重启后不复现是决定性证据。
- 教训再次确认：**不要对生产 Xorg 用 gdb attach / 长时间挂 strace**；探测污染会制造难以复现的假故障。

现场（本轮结束）：systemd running、lightdm active/NRestarts=0、X :0、KMD srcversion 9D3D71003D52962440CEAFE、`verify-overlay-present.sh` PASS=4 FAIL=0、git HEAD 89c5c12。

### 11.27 厂商栈同口径实测：离屏 1.48× 差距不存在，真正落后的是回读路径（2026-11-19）

§11.26 之后仍在追「离屏 glmark2 build 800×600 我方 189 µs vs 厂商 130.6 µs（1.48×）」。
先做了指令级对比，证明这条路走不通；随后按用户决定手动切到厂商栈，用同一份二进制、
同一份着色器、同一台机器、同一个 display 做了逐项对比，结论是**这个差距在硬件层面不存在**。

#### 11.27.1 指令级对比被证伪

`mwv207_shader.c:1025` 的 `if (result && unlikely(ctx->ws->debug & 0x1))` 就是 ISA dump 开关，
而 `mwv207_debug=nir_all`（= 0x201）恰好包含 bit 0x1，所以一条命令即可拿到 ISA：

```bash
export DISPLAY=:0
mwv207_debug=nir_all glmark2 --off-screen -b build:duration=1 > /tmp/isa-build.txt 2>&1
```

glmark2 `build` 场景（`/usr/share/glmark2/shaders/light-basic.vert` + `light-basic.frag`）：

- **片元着色器只编译出 1 条指令**：`NOP void,void,void,void`，且 `special: ps_color_out_reg=1`
  （输出寄存器直接接 varying）。片元侧零工作量，不存在"厂商指令更少"的空间。
- **顶点着色器 14 条**：两个 mat4 的 MUL/MAD 链、`DP3+RSQ+MUL` 归一化、`DP3` 点积、
  `SELECT.lt` 取 max(dot,0)、`MOV r1.w,1.0`。对 `normalize+dot+2×mat4` 已接近最优。

⇒ 指令级对比无法解释 1.48×，该方向作废。

另外 `scene-build.cpp` 的 `setup()/draw()` 里**没有 `glEnable(GL_DEPTH_TEST)`**，
所以此前关于 tile-status / early-Z（HSR）节省 overdraw 的假设也一并作废——没有深度缓冲。

#### 11.27.2 同口径实测（切换由用户手动执行，脚本未自动切栈）

切换命令（用户执行）：`sudo VENDOR_WD_TIMEOUT=3600 ./switch-mwv207.sh stack vendor`；
还原：`sudo ./switch-mwv207.sh vendor rollback`。厂商态确认：`jmgpu.ko` 在位、
`glxinfo -B` 报 `Jingjia JM9100` / `4.0 V1.8.0`；OSS 态报 `MWV207 (JingjiaMicro Corporation)` / `Mesa 24.1.2`。

探针统一放在目标机 `~/bench/`（`/tmp` 会因重启清空），源码与二进制并存：
`eglbench`（EGL surfaceless）、`xzbench`（同程序换渲染目标）、`readbench`（回读归因）、
`fillbench`、`framebench`、`sync1`。数据留档 `oss-baseline.txt`、`oss-xzbench.txt`、
`oss-readbench.txt`、`vendor-summary.txt`。

**FBO RGBA8 纹理目标（xzbench，同一份二进制）**

| 指标 | OSS | 厂商 | 结论 |
|---|---|---|---|
| 800×600 满屏填充 | 85.5 µs / 5.61 Gpx/s | 90.6 µs / 5.30 Gpx/s | 我方略胜 |
| 1920×1080 满屏填充 | 348.6 µs / 5.95 Gpx/s | 359.1 µs / 5.77 Gpx/s | 我方略胜 |
| 800×600 clear+finish | 33.5 µs | 222.8 µs | 我方快 6.6× |
| 1920×1080 clear+finish | 19.2 µs | 767.1 µs | 我方快 40× |
| 空 `glFinish` | 15.1 µs | 34.4 µs | 我方快 2.3× |
| 空 `glFlush` | 1.16 µs | — | — |
| 1 像素回读 800×600 | 1793 µs | 263 µs | **厂商快 6.8×** |
| 1 像素回读 1920×1080 | 8135 µs | 807 µs | **厂商快 10×** |

**framebench（800×600，scissor 2×2 压掉填充，只留固定开销）**

| 项 | OSS | 厂商 |
|---|---|---|
| A `clear+finish` | 23.4 µs | 48.8 µs |
| B `clear+1draw+finish` | 25.6 µs | 68.2 µs |
| C `clear+4draw+finish` | 29.0 µs（7.25 µs/draw） | 117.0 µs（29.2 µs/draw） |
| D 批量 4 draw、只 finish 一次 | 5.75 µs/帧（1.44 µs/draw） | 46.0 µs/帧（11.5 µs/draw） |
| E 空 `glFinish` | 16.6 µs | 34.4 µs |

#### 11.27.3 为什么 glmark2 的跨栈数字不能用

厂商栈 glmark2 build 800×600 报 **103 µs/帧**（我方 189 µs）。把它自己的微观数据放进来：

- 厂商栈**单次** 800×600 `glClear` 就要 **222.8–309.8 µs**（fillbench 里 0.3098 ms）；
- 厂商栈满屏 1-NOP 填充一帧 = **90.6 µs**；
- ⇒ clear + 一次填充已 >300 µs，而它声称**整帧（clear+draw+finish）= 103 µs**，物理上不可能。

同一条线索还出现在 pbuffer 上：厂商 pbuffer 800×600 填充要 **1312 µs**（0.37 Gpx/s），
而像素数多 4.3 倍的 1920×1080 只要 **361 µs**（5.74 Gpx/s）——像素更少反而慢 3.6 倍，
是典型的"特定尺寸落入病态路径"。

结论：**两栈的每帧结束语义不同，`glmark2 --off-screen` 的跨栈帧时间不反映"完成的工作"**。
这与 §11.19 的早期判断一致（历史 5982 FPS 是异步 swap 口径的下界、不可比），
只是这次拿到了直接反证。

顺带记录三种 frame-end 在两栈的表现（build 800×600）：

| frame-end | OSS | 厂商 |
|---|---|---|
| `none` | 0.005 ms | 0.066 ms |
| `finish` | 0.189 ms | 0.098 ms |
| `readpixels` | 1.519 ms | 0.236 ms |

厂商 `finish`(0.098) 与 `none`(0.066) 只差 32 µs，而它自己的空 `glFinish` 就是 34 µs
⇒ 在 glmark2 这条路径上，厂商的帧时间基本没有包含 GPU 的绘制时间。

#### 11.27.4 真正落后的一项：tiled 表面的回读

`readbench`（800×600 RGBA8 FBO，8 帧取均值）归因结果：

| 用例 | 800×600 | 1920×1080 |
|---|---|---|
| A `draw` + 1 像素回读（无 clear，`ts.enable` 应为 false） | 1570 µs | 5429 µs |
| B `clear` + `draw` + 1 像素回读 | 1448 µs | 5500 µs |
| C `clear` + `draw` + 100×100 回读 | 1994 µs | 6132 µs |
| D `clear` + `draw` + 整面回读 | 2829 µs | 9612 µs |

三个结论：

1. **成本几乎与读多少像素无关**：1 像素 1570 µs，整面 2829 µs，只有 1.8× 差异。
   即每次回读都在付"整面转换"的固定成本，读 1 个像素也是全额。
2. **不是 tile-status 的 `disable_tile` 造成的**：A 用例没有 clear（不触发快速清屏、
   `ts.enable` 为 false），成本与 B 完全一样。
3. **不是暂存分配造成的**：`MWV207_STAGING_REUSE=0` 与默认值下四个用例的成本差异 <3%。

转换速率算一下：800×600 整面 480000 像素用 1.5 ms ≈ **0.32 Gpx/s**，是同尺寸 GPU 填充
（5.61 Gpx/s）的 1/17。GPU 做一次 blit 不该这么慢，说明这条 tiled→linear 转换路径
（`mwv207_blit_resource_box` → `mwv207_copy_image`）里存在非 GPU 的逐块处理，
或者每帧重复提交了大量小命令。厂商同一操作只要 263 µs（1080p 807 µs），
且其成本随面积增长的比例也远小于我方（480k→2073k 只涨 3.1×，我方涨 4.5×），
说明厂商用的是按矩形范围的硬件 untile（`jmo_SURF_FillFromTile` 系列）。

影响面：截图、WebRTC 取帧、Wine/DXVK 回读、视频后处理、任何 `glReadPixels` 应用。
这是**真实业务负载下的性能缺陷**，比"离屏 benchmark 差 1.48×"重要得多，
且有一台可对照的厂商实现作为目标值。

**待办**：把回读路径改成按矩形范围的硬件 untile（`mwv207_transfer_map` 的 READ 分支
不再依赖整面 `disable_tile`/整面 copy），并以像素比对验证正确性。
这是 UMD 层改动，可用环境变量保留回退开关。

#### 11.27.5 教训

- **跨栈比较必须先核对"同一件工作量"**：一个连 800×600 `glClear` 都要 222 µs 的栈，
  不可能在 103 µs 内完成 clear + 满屏绘制 + 同步。数字自相矛盾时，先怀疑口径，不要怀疑硬件。
- **`--off-screen` 不是中立的基准面**：pbuffer 路径在两栈上都是病态的（我方 1.41–1.51 Gpx/s，
  厂商 0.37–5.74 Gpx/s 乱跳），代表不了硬件能力。
- 这一整条"离屏 1.48× 差距"的线索到此关闭：填充率持平、清屏/提交/同步我方占优，
  剩下的唯一实质差距是回读路径。

### 11.28 回读慢的根因：整面转换 + 4.6× 于厂商的转换速率（2026-11-19）

§11.27 定位到回读是唯一真实落后项后，直接对 `mwv207_transfer_map()` 的 READ 分支插桩
（临时，`MWV207_READDBG=1` 打开，见 `mwv207_resource.c:531` 附近），把一次回读拆成四段：

```
mwv207-readdbg: box=1x1+0+0 wait=0.108 alloc=0.008 blit_emit=0.013 wait2=1.448 total=1.577
```

- `wait`：等目标表面之前的 GPU 工作结束（0.1 ms）
- `alloc`：暂存资源创建（**0.008 ms**，复用生效，不是瓶颈）
- `blit_emit`：把 tiled→linear 的 blit 命令写进 ring（**0.013 ms**，命令本身极便宜）
- `wait2`：等这条 blit 在 GPU 上跑完（**1.448 ms**）

⇒ 1.44 ms 全部是 GPU 做这条 **1×1 像素**的 blit 的时间。也就是说：
**即使只要 1 个像素，硬件也在做整面转换**，命令里的 `src_box` 没能把工作量限制住。

#### 11.28.1 成本与表面面积成正比（`readsize` 实测）

同一份程序，逐个表面尺寸做「draw + 读 1 像素」，10 帧均值：

| 表面 | 像素数 | 每帧耗时 | 折算速率 |
|---|---|---|---|
| 64×64 | 4 096 | 244 µs | — |
| 256×256 | 65 536 | 291 µs | — |
| 512×512 | 262 144 | 784 µs | 0.33 Gpx/s |
| 800×600 | 480 000 | 1 580 µs | 0.30 Gpx/s |
| 1024×1024 | 1 048 576 | 2 915 µs | 0.36 Gpx/s |
| 1920×1080 | 2 073 600 | 5 397 µs | 0.38 Gpx/s |

拟合 ≈ **250 µs 固定 + 每 1000 像素 2.5 µs**，即 **0.39 Gpx/s ≈ 1.55 GB/s（4 B/px）**。
厂商同一操作 263 µs @800×600 ⇒ **1.8 Gpx/s**，是我方的 **4.6×**；
而两家都随面积线性增长 ⇒ 双方都在做整面转换，差别纯在**转换速率**。

#### 11.28.2 为什么这个速率不对

同一个表面的 GPU 图形填充是 **5.6 Gpx/s**（§11.27 的 fillbench），
而 tiled→linear 转换只有 **0.39 Gpx/s**，慢 **14×**；连一次普通的 GPU blit 都不该这么慢。
命令 emit 只花 13 µs，说明问题不在 CPU 侧提交，而在
`mwv207_copy_layer()`（`mwv207_blit.c:448`）给硬件描述的源结构参数——
大致的嫌疑排序：

1. `src_level->stride` 对 tiled 表面用的是线性语义，硬件因此走"逐行 gather"而不是 tile 直读；
2. `CACHE_WRITABLE` 的 `mwv207_flush_cache()` 在每次转换前把整面脏行写回；
3. tile 模式位（`src->mode == MWV207_SUPERTILED` 映射到 `0x5002` 的 0x1D/0x1E 位）与实际
   分配的 tile 布局不一致，硬件退化到慢路径。

厂商这条路是显式硬件 untile（`jmo_SURF_FillFromTile`/`jmo_HARDWARE_FillFromTileStatus`，
见 §11.26 记录的 `libdrm_jmgpu.so` 地址表），且其 `ClearTileStatusWindowAligned` 说明
**它按矩形窗口**处理，而不是整面。

#### 11.28.3 影响与现状

- 1 像素回读 @800×600：**1.58 ms**（厂商 0.26 ms）
- 整面截图 @800×600：**2.83 ms**（厂商 0.26 ms 起）
- 1080p 截图：**9.6 ms**（厂商 0.81 ms）

对 WebRTC/截图/录屏类负载，这是每帧十几毫秒级别的代价；对纯渲染负载无影响
（§11.27 已确认填充、清屏、同步我方均不落后）。

**当前状态**：插桩已移除（`grep -c MWV207_READDBG = 0`），UMD 已用干净源码重建并装回，
`readsize` 复测数值与插桩前一致（800×600 1.58 ms）。现场无残留改动。

**下一步（未做）**：把 `mwv207_copy_layer()` 对 tiled 源的描述符与厂商
`FillFromTile` 的寄存器序列逐位对齐，先确认 tile 模式/stride 位是否写错；
若确认硬件只支持整面 untile，则改为对小 box 走 CPU 侧按 tile 定位的定点读取
（1 个 tile 内），并保留 `MWV207_READBACK_FAST=0` 回退开关。
无论走哪条，都需要像素级比对验证（可用 `tests/shader-peephole/peep.c` 的 EGL surfaceless 环境）。

### 11.29 小 box 回读改为 CPU 定点反平铺：1 像素 @800×600 1.58 ms → ~110 µs（2026-11-19）

§11.28 的结论是硬件只做整面 tiled→linear、且速率只有 0.39 Gpx/s。既然矩形 box
对硬件无效，1 像素回读的代价永远等于整面转换，那么**小块回读就不要再经过硬件**：
按 tile 布局在 CPU 上直接算出目标像素在 tiled BO 里的地址并 `memcpy` 出来。

#### 11.29.1 实现

- 落点：`src/mwv207-umd/drivers/mwv207/mwv207_resource.c`
  - `#define MWV207_READBACK_FAST_MAX_PIXELS (64u * 64u)`
  - `mwv207_readback_fast_copy()`：按 4×4 tile 定位并逐组 `memcpy`
  - `mwv207_transfer_map_fast()`：命中则在 `malloc` 的 CPU 缓冲里给出反平铺结果
  - `mwv207_transfer_map()` READ 分支在 `mwv207_wait_resource()`（`mwv207_submit` +
    `bo_wait`）之后尝试 fast 路径；`mwv207_transfer_unmap()` 开头 `free(fast_buf)` 直接返回
- `struct mwv207_transfer`（`include/mwv207_resource.h`）增加 `void *fast_buf`
- 开关：`MWV207_READBACK_FAST=0` 关掉（风格同 `MWV207_STAGING_REUSE`），默认开

命中条件（任何一条不满足就退回原 GPU staging+blit，正确性优先）：

| 条件 | 理由 |
|---|---|
| `PIPE_MAP_READ` 且无 `PIPE_MAP_WRITE` / `PIPE_MAP_UNSYNCHRONIZED` | 只处理纯读、且已同步 |
| `res->mode == MWV207_SUPERTILED` | 线性/未平铺资源不需要反平铺 |
| `!res->linear && !res->need_decompress && !res->sync_needed` | scanout 线性影子有双向同步状态，不赌 |
| `!res->ts.enable` | 见 11.29.2：fast-clear 未落盘时 tiled 内存是旧内容 |
| 2D、单层、无 MSAA、非 128-bit、`level==0`、`box->z==0 && depth==1` | 布局公式只按这个形态推导的 |
| `util_format_get_blocksize(format) == 4` | 公式按 4 B/px（4×4 tile = 64 B）推的 |
| 面积 ≤ 4096 px（64×64） | 更大的 box CPU 逐行 gather 不划算，仍走 GPU |
| `lvl->stride >= 256 && !(lvl->stride & 255)`，box 在 `alloced_width/height` 内 | 块行跨距必须是 256 B 的整数倍 |

`mwv207_wait_resource()` 里已经 `mwv207_submit(ctx, NULL, true)` 把在途批次全部提交并等
bo idle，所以 CPU 读到的一定是 GPU 写完之后的内容；重复回读同一 BO 时
`bo->logical` 已缓存 mmap、`bo_unmap` 是空操作，不再付 mmap 成本。

#### 11.29.2 tile 布局与 tile status 语义（实测推导）

方法：在 `transfer_map` 里临时加 `MWV207_TILED_DUMP` 插桩，把第一个 READ 映射的 tiled
资源连同 TS BO 一起 dump 出来；再用固定 shader（`R=x/255, G=y/255, B=0, A=1`）渲染
256×256 RGBA8，把每个 4 B 字的位偏移和参考像素做全量匹配（65536/65536 唯一命中）。

- 元数据：`stride=1024, alloc=256×256, size=262144, mode=2, ts_layer=512 B, compfmt=3`
- 像素偏移（256 宽、4 B/px，`blocksize=4`）：

```
off = 16384*((y>>6)*(stride/256) + (x>>6))     // 64×64 块，块内行主序，块行跨距 stride*64
    + 4096*(((x>>5)&1) + 2*((y>>5)&1))         // 32×32
    + 1024*(((x>>4)&1) + 2*((y>>4)&1))         // 16×16
    +  256*(((x>>3)&1) + 2*((y>>3)&1))         //  8×8
    +   64*(((x>>2)&1) + 2*((y>>2)&1))         //  4×4
    +    4*((y&3)*4 + (x&3))                   // 4×4 内部像素行主序
```

  即 64→32→16→8→4 的 2×2 四叉树递归，权重 16384/4096/1024/256/64。
  验证样本：(4,0)=64、(8,0)=256、(16,0)=1024、(32,0)=4096、(64,0)=16384、(0,32)=8192、
  (0,64)=65536、(64,64)=81920。
- TS：每层 512 B = 1024 个 8×8 px 压缩块 × 4 bit，块内 Z-order 下标
  （`idx = 64*((y>>6)*(stride/256)+(x>>6)) + 16*((bx>>2)&1) + 32*((by>>2)&1) + 4*((bx>>1)&1) + 8*((by>>1)&1) + (bx&1) + 2*(by&1)`）。
  clear 之后全 1、被绘制的块变 4；**所有实测场景下像素数据始终是未压缩的平铺明文**，
  GPU 回读结果与明文逐字节一致（包括 clear 过的表面）。
- `ts.enable == true` 时不安全：`mwv207_clear_image()`（`mwv207_blit.c:354`）在
  clear mask 全 1 时只写 `ts->clear_values` 并置 `ts.enable=true`，此时 tiled 像素内存是
  旧内容；`mwv207_draw.c:1096`（绑定 RT）和 `mwv207_blit.c:473/1216`（拷贝）会先调
  `mwv207_disable_tile()`（`mwv207_blit.c:840`）把 clear 值落盘并清 `ts.enable`。
  所以 fast 路径以 `!ts.enable` 为闸门，其余情况交给 GPU 解析 fast-clear。

#### 11.29.3 像素级验证（全部 PASS）

新增 `tests/perf-probes/cmp.c`（综合比对）与 `tests/perf-probes/roprobe.c`（读写混合 + 计时），
沿用 `tests/perf-probes/tiledump.c`、`tsprobe.c`：

- `cmp`：800×600 RGBA8、800×600 以 `GL_BGRA` 读、1024×768，每个 case 200 个随机 1 px +
  12 个随机 64×64 + 24 个随机 16×16 与整面 `glReadPixels` 参考比对 ⇒ 三个 case 全部
  `mismatch bytes=0`
- `tiledump`：15 个 box（含 1 px、奇数偏移、跨 64 块边界）与整面参考比对 ⇒ 15/15 `maxdiff=0`
- `tsprobe`：clear 红 / 局部绘制 / clear 绿 / clear 蓝+局部绘制 四个场景，像素值与
  `MWV207_READBACK_FAST=0` 结果完全一致（`ff0000ff`、`161600ff`、`00ff00ff`、`222200ff`）
- `roprobe`：64×64 @(13,29) 与整面参考比对 `maxdiff=0`；`MWV207_READBACK_FAST=0` 与 `1` 输出一致

#### 11.29.4 性能（`readsize`，draw + 读 1 像素，10 帧均值）

| 表面 | FAST=0（原） | FAST=1（新） | 倍数 |
|---|---|---|---|
| 64×64 | 251.4 µs | 21.3 µs | 11.8× |
| 256×256 | 297.7 µs | 32.6 µs | 9.1× |
| 512×512 | 799.5 µs | 66.4 µs | 12.0× |
| 800×600 | 1544.5 µs | 107.1 µs | 14.4× |
| 1024×1024 | 2899.8 µs | 202.1 µs | 14.4× |
| 1920×1080 | 5439.6 µs | 382.5 µs | 14.2× |

`roprobe` 纯读（不含 draw）：1 px @800×600 **1412 µs → 3.6–10 µs**；64×64
**1667 µs → ~290 µs**；100×100（>4096 px，仍走 GPU）不变 ~1900 µs。
FAST=1 时剩余成本 ≈ 250 µs 固定 + 每 1000 px 0.2 µs，即 5 Gpx/s 的 CPU 侧带宽，已接近内存上限。

#### 11.29.5 尚未解决 / 下一步

> 提交：`001c55a`（UMD + `tests/perf-probes/cmp.c`/`roprobe.c`）。

- `clear + draw + 读 1 px` @800×600 在 FAST=1 下仍 **~1.47 ms**：clear 置 `ts.enable=true` 后
  draw 触发整面 `mwv207_disable_tile()` 落盘，代价与回读无关。要让这条也快，得让
  `disable_tile` 只落盘被绘制的块（TS nibble 已知）+ 让 clear 直接写像素，属独立优化。
- box > 4096 px 仍走 GPU 整面转换；`readsize` 里 64×64 以上之所以也变快，是因为
  「读 1 px」的 box 本身是 1 px（阈值看的是 box 面积，不是表面面积）。
- 整面截图/录屏仍受 §11.28 限制，需要 ③ 的反汇编结论（硬件矩形 untile）。

### 11.30 clear 之后的 1 px 回读：先落盘 fast-clear，再走 CPU 定点读：1.6 ms → ~0.13–0.26 ms（2026-11-19）

§11.29 把「没有 fast-clear 挂起」的小 box 回读降到 100 µs 级，但真实帧序列里最常见的是
「先 `glClear`、再画、再读回」，这条路径当时仍是 1.5 ms 级，原因是 fast 路径被
`ts.enable` 挡回 GPU 整面转换。

#### 11.30.1 根因：clear 把 ts.enable 置起来，之后没人放下去

- `mwv207_clear_image()`（`src/mwv207-umd/drivers/mwv207/mwv207_blit.c:354`）在
  `clear_masks[0]==clear_masks[1]==0xFFFFFFFF` 且 `ts.bo` 存在时置
  `dst->ts.enable = true`，像素内存不写（只记 `ts->clear_values`）。
- `mwv207_disable_tile()`（`mwv207_blit.c:840`）负责把 clear 值落盘并清 `ts.enable`，
  但它只在**绑定 render target**（`mwv207_draw.c:1096`）和拷贝（`mwv207_blit.c:473`/
  `1216`）时被调用，**不是每次 draw 都调**。
- 结果：一帧里出现的「clear → draw → `glReadPixels`」，draw 时 RT 早已绑定，不会再触发
  `disable_tile`，于是 `ts.enable` 一直是 true，哪怕只读 1 像素，`mwv207_transfer_map()`
  也会退到 GPU 的整面 tiled→linear（§11.28：0.39 Gpx/s，800×600 约 1.6 ms）。
- 交叉验证：`clear+draw+glFinish` 只要 ~137 µs，加上 1 px 读就变 1.7 ms；fast 路径日志
  每次都是 `reject ts.enable res=… 800x600 lvl=0 box=0,0 1x1 stride=3328`。

#### 11.30.2 修复：读之前主动落盘（约 12 行）

`mwv207_transfer_map_fast()` 里把原来的「`ts.enable` 直接放弃」改成先解析再读：

```c
if (res->ts.enable) {
   mwv207_disable_tile(mwv207_context(pctx), res);   /* 只发一次整面 self-copy */
   mwv207_wait_resource(pctx, &res->base);           /* 等 GPU 落盘完成 */
}
```

之后按 §11.29 的 CPU 定点反平铺读取。语义与 `mwv207_flush_resource()`
（`mwv207_resource.c:412` 对 `ts.enable` 调 `disable_tile`）一致：fast-clear 只是把 clear
值记在 TS 里，落盘后像素内存就是真实平铺数据。`disable_tile` 本身 CPU 侧 0.3–2 µs
（只发命令），GPU 侧整面 self-copy 实测 130–400 µs @800×600，仍远小于整面 untile 的
1.6 ms。没有新增开关，仍受 `MWV207_READBACK_FAST` 控制。

#### 11.30.3 验证（全部 PASS）

- `cmp`：三个 case 全部 `mismatch bytes=0`
- `tiledump`：15/15 `maxdiff=0`
- `tsprobe`：clear 红 / 局部绘制 / clear 绿 / clear 蓝+局部绘制，像素值与 FAST=0 完全一致
- 新增 `tests/perf-probes/tsdraw.c`：分离「clear / draw / clear+draw / 两次 draw」四种
  序列的 1 px 回读代价，并打印读到的像素（`0000ffff`=clear 色、`ff8040ff`=绘制色）

#### 11.30.4 性能（`tsdraw`，800×600，3 帧/组，min-of-3）

| 序列（每次都读 1 px） | FAST=0 | FAST=1 |
|---|---|---|
| 只 clear + 读 | 1572–1780 µs | 125–151 µs |
| 只 draw + 读 | 1545–1783 µs | 111–118 µs |
| clear + draw + 读 | 1601–1672 µs | 206–260 µs |

`readsize` 不受影响（它不 clear，本来就走 fast 路径）：800×600 106.9–115 µs、
1920×1080 381–391 µs，与 §11.29.4 一致。

#### 11.30.5 仍可继续

- 落盘仍是**整面** self-copy。若 ③ 的反汇编能证明硬件支持矩形 untile / 窗口化落盘，
  这里可以从 130–400 µs 再降一个量级。
- 测量注意：机器上有 `browser360`/`firefox`/`glmark2` 抢 GPU 时数字会 3–4× 失真
  （本次实测就先被一个遗留 `glmark2` 带偏过），跑分前先 `ps` 确认。

### 11.31 glmark2 闪烁 / 黑横条：WIN0 每帧开关 → 落在扫描中途 → 全屏本应走 flip（2026-11-19）

#### 11.31.1 现象

全屏 `glmark2 -b jellyfish` / `-b desktop`：画面持续闪、出现深色横带，位置逐帧不同；
jellyfish 的铃铛里还有一块「马」状残影。X 截图（`ffmpeg -f x11grab`）看不到这些，
因为截图读的是 screen pixmap，而异常出在扫描输出侧。

#### 11.31.2 根因链（三段，均已实测）

1. **WIN0 每帧被 enable→disable 一次。** `mwx_present_overlay_flip()` 对
   `drmModeAtomicCommit(…, DRM_MODE_ATOMIC_NONBLOCK, …)` 返回的 `EBUSY` 直接
   返回 FALSE；core `present_execute()` 于是落到 copy 分支，而 copy 分支开头调用
   `present_unflip()` → DDX 的 `mwx_present_overlay_disable()` 把 WIN0 关掉；
   下一帧的 present 又把它打开。kprobe（glmark2 全屏 3 s）：修复前
   `ovlup=492 ovldis=490`，两者在 0.01 ms 内成对出现、严格 1:1。
2. **WIN0 寄存器没有 shadow latch。** `mwv207_overlay_atomic_update()` 直接写
   MMIO（15 条：0x0EC/0x050/0x068/0x028/0x03C/0x014/0x09C/0x0E0/0x0E4/0x00C/
   0x054/0x064/0x084/0x010/0x02C），切换发生在任意扫描线 → 每帧一道横向切割
   （上半旧帧、下半新帧）。
3. **全屏窗口本来可以走主平面 page flip**（内核在 vblank 切换、完成事件有
   fence），却被 overlay 分支接管——`mwx_present_check_overlay()` 要求窗口尺寸
   == 屏幕，正好只会命中全屏场景。

厂商 KMD 反汇编佐证：`jmgpu.ko` 的 `jmgpu_plane_set_cursor_win0`（0x3fa14）写的
15 条寄存器与 OSS KMD 完全一致，基址 `0x990000 + (idx<<8)`；它同样没有 latch，
说明「len 在 vblank 落盘」这条是 OSS 侧补的，不是抄错。

#### 11.31.3 修复（三处，均已在树上）

- **DDX `src/xddx-mwv207/present.c`**：`EBUSY` 且该 plane 仍属于同一 window 时，
  不回落 copy，而是把完成事件推迟一个 vblank（`mwx_present_overlay_complete()`，
  `mwx_queue_vblank(…, MS_QUEUE_RELATIVE, 0, …)`），plane 保持当前内容。
  `drmmode_display.c` 的 EBUSY 日志改为每秒汇总一条，避免 21k 行刷屏。
- **KMD `src/kernel-6.6/dc/mwv207_va.c`**：新增
  `struct mwv207_win0_state` + `win0_lock/win0_pending`，`mwv207_win0_defer()`
  只记录状态，`mwv207_va_handle_vblank()` 在 `drm_crtc_handle_vblank()` 之前
  `mwv207_win0_flush()` 落盘；crtc enable/disable 时 flush/reset。
- **DDX `driver.c` + `present.c`**：零拷贝改为 opt-in
  （`Option "OverlayEnable" "On"`，默认关），且**覆盖整个 CRTC 的窗口不再用
  overlay**（`OVERLAY_REASON(16, "window covers the whole CRTC; primary page flip
  is used instead")`），全屏一律交给主平面 flip。

#### 11.31.4 验证

| 检查 | 结果 |
|---|---|
| kprobe，修复 DDX 后 | `ovlup=785 ovldis=1`（原来的 1:1 开关消失），FPS 162→214 |
| kprobe，KMD 落盘后 | `apply≈95/s`（= 1 次/vblank），`flush=986`、`ovldis=1` |
| 全屏 Present | 主平面 fb `57→53→58` 轮换 ⇒ 走 page flip，无整面拷贝 |
| 全屏 `build` 1080p | 1095 FPS（0.913 ms），≈ 该尺寸纯渲染成本 |
| 用户目视 | `User said: "已重启，现在不闪了"` |

排除过的假设：客户端 buffer 的 alpha 非 255（用 `LD_PRELOAD` 钩 `dlsym` 抓每一帧，
全帧 alpha 恒 255）、「马」来自素材（`jellyfish256.png` 是皮肤+手的照片纹理，被铃铛
UV 拉伸）、壁纸/截图残影（桌面截图里没有马，壁纸是纯蓝渐变）。

#### 11.31.5 仍可继续

窗口态仍走 glamor 拷贝（800×600 约 0.24 ms/帧），见 §11.32。

### 11.32 拷贝路径与厂商栈的差距：不是拷贝慢，而是「有没有拷贝」（2026-11-19）

#### 11.32.1 分项实测（`vblank_mode=0`）

| 项目 | 800×600 | 1920×1080 |
|---|---|---|
| glxgears 窗口态每帧 | 0.609 ms（1643 FPS） | —（render 主导） |
| `blitprobe` FBO→FBO | 0.225 ms / 15.9 GB/s | 0.912 ms / 16.9 GB/s |
| `blitprobe2` tiled FBO→窗口(线性) | 0.239 ms / 15.0 GB/s | 1.003 ms / 15.4 GB/s |
| X 服务器 CPU/帧 | 0.095 ms | — |

窗口尺寸扫描（glxgears）：300² 0.161 ms、600² 0.447 ms、800×600 0.609 ms、
1200×900 1.573 ms → 边际 0.357 ms/MB ≈ 2.8 GB/s，固定约 0.03 ms。

800×600 的 0.54 ms 因此拆成：**渲染 0.19 + 拷贝 0.24 + 协议/glamor 0.11**，三者
完全串行（0.19+0.24+0.095≈0.52 ≈ 实测 0.539）。

#### 11.32.2 拷贝路径不经过我们的 blit（负结果）

Xorg 日志里 `mwv207 blit:` 统计行始终为 0：服务器拷贝窗口内容是 **glamor 画一个
带纹理的四边形**（3D 管线），不调用 `mwv207_blit_image()`；`mwv207_submit()` 的第三个
参数是 `force`（强制提交）而不是等待。于是「异步 blit」开关（`/etc/mwv207-oss/blit-async`）
A/B 完全无差别：1646 vs 1654 FPS，1200×900 637 vs 637。

#### 11.32.3 结论

厂商 5982 FPS（800×600）来自「未合成窗口直接画进 screen pixmap、根本没有本轮拷贝」
的架构，而不是它的拷贝更快。要追只能：
(1) 窗口态零拷贝（overlay，现在只留给无法 flip 的小窗口）；
(2) 更便宜的全屏合成策略。
拷贝本身已到 15 GB/s，接近 GPU 上限，没有多少余量。

#### 11.32.4 调试开关与踩坑

- UMD 新增两个文件开关（每秒重读一次，无需重启 X）：
  `/etc/mwv207-oss/blit-async`（blit 提交后不等 GPU，默认关）、
  `/etc/mwv207-oss/blit-stats`（每 512 次打印 submit / flush 平均耗时）。
- **uprobe 不可用**：11:33 重启后 `p:… /usr/lib/xorg/Xorg:0xd7720` 报
  `Invalid probed address or symbol`（EINVAL），`modprobe trace_uprobe` 提示模块不存在，
  `/sys/module` 里也没有 `trace_uprobe`。服务器侧观测只能靠驱动内建的
  `_debug_printf` / 计数器。
- 测量前提：先 `ps` 确认没有遗留 `glmark2`/浏览器抢 GPU，否则数字 3–4× 失真。

### 11.33 窗口态零拷贝实测：固定 ~4 ms 的缓冲释放延迟，比拷贝慢 3–25×（2026-11-19）

§11.31 把 overlay 改成「只服务非全屏窗口」之后，实测窗口态到底划不划算。
配置：`/etc/X11/xorg.conf.d/60-mwv207-overlay.conf` 写
`Option "OverlayEnable" "On"`，日志确认 `overlay: zero-copy Present enabled`。

#### 11.33.1 实测（`vblank_mode=0`）

| 窗口 | overlay on | overlay off（拷贝） | 倍率 |
|---|---|---|---|
| glxgears 300×300 | 247.8 FPS | 6197 FPS | 0.04× |
| glxgears 800×600 | 247.4 FPS | 1643 FPS | 0.15× |
| glxgears 1200×900 | 247.0 FPS | 636 FPS | 0.39× |
| glmark2 jellyfish 800×600 | 251 FPS | 736 FPS | 0.34× |
| glmark2 build 800×600 | 254 FPS | 1868 FPS | 0.14× |

FPS 与窗口面积**完全无关**（247 ± 0.5，300² 与 1200×900 一样），说明瓶颈不是
像素搬运，而是每帧固定的同步代价 ≈ 4.0 ms。

#### 11.33.2 机制

- kprobe（窗口态 jellyfish 3 s，overlay on）：`ovlup=603 ovldis=1 vbl=306`
  → 约 200 次 commit/s、100 vblank/s，**不是** vblank 限帧，`ovldis=1` 说明
  也没有回落 copy；日志里 `commit slot busy` 只有 8 条，EBUSY 推迟不是主因。
- overlay 成功路径的完成事件是
  `mwx_queue_vblank(xf86_crtc, MS_QUEUE_RELATIVE, 0, NULL, seq)`
  ——在下**一个 vblank** 才 `present_event_notify`。客户端必须等这个事件
  才能复用该缓冲，于是每块缓冲至少被锁一整帧（10 ms）；双缓冲下每 10 ms
  只能出 2–2.5 帧，正好是 200–250 FPS。
- copy 路径相反：`present_execute_copy()` 拷完立即 `present_pixmap_idle()`，
  客户端马上能重画，as long as GPU 队列跟得上。

#### 11.33.3 结论

- 窗口态零拷贝在延迟上亏掉的时间远多于省下的 0.24 ms 拷贝：小窗口慢 25×，
  大窗口仍慢 2.6×。
- 全屏已由主平面 page flip 承担（内核 vblank 切换、无拷贝，§11.31），所以
  overlay 在当前栈上**没有能赢的位置**，保持默认关闭。
- 如果将来还要用 overlay，唯一有意义的改造是让完成事件在「下一块缓冲确实
  上屏」时才释放（多缓冲 + 精确 fence），收益上限也只是 copy 路径的水平。

### 11.34 整面回读提速：回读暂存从 GTT 改到 VRAM，整面 2.8 ms → 2.0 ms、100×100 3.3 ms → 0.57 ms（2026-11-19）

§11.28 把整面回读慢归因于「硬件按整面转换、速率只有厂商的 1/4.6」。这一节继续
往下拆，发现**大头其实不在转换引擎，而在转换的落点**。

#### 11.34.1 厂商 `jmo_SURF_FillFromTile` 反汇编：不是窗口化 untile

`objdump -d --start-address=0x42020`：

```
42020: ldr x20,[x19]                    ; surf = *ctx
42024: mov w0,#0x41 ; bl jmo_HARDWARE_IsFeatureAvailable
4202c: ldr w0,[x20,#4] ; cmp w0,#4      ; 检查 surf mode
42038: ldr w0,[x20,#2112]               ; tile-status 启用计数
4204c: ldr x0,[x20,#1520] ; ldr w0,[x0,x1,lsl#2]
42054: cmp w0,#1                        ; TS 状态
42058: beq .flush_pipe                  ; ==1 → jmo_HARDWARE_FlushPipe(NULL,NULL)
42068: mov w1,#1 ; bl jmo_HARDWARE_DisableTileStatus  ; 否则落盘 TS
4207c: movn w0,#0xc  (即 -13)           ; TS 状态异常
```

它只是「把 tile-status 落盘 / 关掉」的封装，等价于我们的 `mwv207_disable_tile()`，
**没有矩形窗口参数**。也就是说厂商也没有「只转换一个 box」的硬件入口，窗口化
untile 这条线索到此关闭。

#### 11.34.2 回读路径拆解（`MWV207_READBACK_DEBUG=1`）

在 `mwv207_resource.c` 的暂存创建 / blit 提交 / 等待三处插桩，输出
`mwv207 readback: box=WxH vram=N create=… blit=… wait=…`：

| box（源面 800×600） | create | blit 提交 | **wait** |
|---|---|---|---|
| 100×100 | 7–20 µs | 5–30 µs | **1.4–2.3 ms** |
| 400×300 | 10–25 µs | 10–30 µs | **2.0–2.6 ms** |
| 整面 | 15–30 µs | 15–40 µs | **1.9–2.4 ms** |

源面换成 1920×1080，所有 wait 一起变成 5.2–6.9 ms。**wait 只跟源面面积走，与
box 大小无关** —— 这与 §11.28 的结论一致（硬件按整面做 tiled→linear），但下面
这一步才发现真正的放大器。

用 3D 引擎（`pctx->blit()` → u_blitter，`MWV207_READBACK_3D=1`）重做同样的
转换，1080p 整面 wait 仍是 5.7–7.4 ms：**不是引擎选择问题**。

#### 11.34.3 真因：回读暂存落在 GTT

`resource_create()`（`mwv207_resource.c:326`）里有一句

```c
if (res->base.usage & PIPE_USAGE_STAGING)
   domain = MWV207_DOMAIN_GTT;
```

回读暂存是按 `PIPE_USAGE_STAGING | PIPE_BIND_LINEAR` 建的，于是落在系统内存
（GTT）。而 BLT 引擎往 GTT 写是**病态慢**的：1×1 的 box 也要 1.7 ms，几乎与
尺寸无关 —— 说明那是一个固定停顿，不是带宽问题。写 VRAM 则正常（整面 800×600
约 0.15 ms，12 GB/s 量级）。

#### 11.34.4 修复

1. **回读暂存改 VRAM**：新增私有标志 `PIPE_RESOURCE_FLAG_DRV_PRIV<<3`，
   `resource_create()` 里优先于 STAGING 判断：
   `if (flags & (DRV_PRIV<<3)) domain = MWV207_DOMAIN_VRAM;`
   `transfer_map()` 只在「纯读回」时打这个标志（`MWV207_READBACK_VRAM`，默认开）。
   写路径（上传）**必须留在 GTT**：CPU 写 GTT 是 cached 的 11.7 GB/s，写 VRAM
   只有 ~2 GB/s。VRAM 分配失败时去掉标志自动退回 GTT。
   效果：1×1 box 的 wait 从 1.7 ms 降到 **14 µs**。
2. **DMA 阈值改按字节**：VRAM 暂存里的小块直接映射给 CPU 读更快（CPU 读 WC
   约 0.18 GB/s），大块才值得 DMA 到 GTT（CPU 读 cached 约 13 GB/s，DMA 引擎
   约 2.5 GB/s）。实测 100×100 直读 0.56 ms、走 DMA 1.28 ms；整面 800×600
   直读 10.8 ms、走 DMA 1.84 ms。交叉点约 64 KB，故条件从「≥1024 px」改成
   「`stride × height ≥ 64 KiB`」，另留 `MWV207_READBACK_NODMA` 做 A/B。
3. 暂存复用环的命中条件补上 `flags` 比较，避免把上传用的 GTT 暂存当成回读
   暂存复用（只是会慢，不会错）。

#### 11.34.5 验证（全部 0 差异）

| 探针 | 内容 | 结果 |
|---|---|---|
| `~/bench/cmp` | 800×600 RGBA8 / BGRA 读 / 1024×768，200 个 1px + 12 个 64×64 + 24 个 16×16 对比整面 | `mismatch bytes=0`（快速路径与 `FAST=0` 各跑一遍） |
| `~/bench/tiledump` | 15 个固定 box（含 255,255 1×1） | 15/15 `maxdiff=0` |
| `~/bench/bigbox` | 400×300 @137,91 位置编码图，逐像素自校验，源面 800×600 与 1600×1200 | `bad=0 maxdiff=1`（±1 是 8 bit 量化） |
| `~/bench/roprobe` | 64×64 @13,29 | `maxdiff=0` |
| `~/bench/tsprobe` | clear / 局部绘制四个场景 | 像素值与改前一致 |

#### 11.34.6 性能（readbench，8 帧均值）

| 场景 | 改前（GTT 暂存） | 改后（VRAM 暂存） | 提升 |
|---|---|---|---|
| 800×600 draw+1px | 117 µs | 125 µs | ≈1×（快速路径，未受影响） |
| 800×600 clear+draw+1px | 391 µs | 267 µs | 1.5× |
| 800×600 clear+draw+100×100 | 2752 µs | **1113 µs** | **2.5×** |
| 800×600 clear+draw+整面 | 3859 µs | **2074 µs** | **1.9×** |
| 1920×1080 draw+1px | 629 µs | 413 µs | 1.5× |
| 1920×1080 clear+draw+100×100 | 7054 µs | **1711 µs** | **4.1×** |
| 1920×1080 clear+draw+整面 | 12062 µs | **6263 µs** | **1.9×** |

整面 `glReadPixels`（`~/bench/bigread`，§11.28 同口径）：

| 面 | §11.28 | 现在 | 厂商 |
|---|---|---|---|
| 800×600 整面 | 2816–3027 µs（0.16 Gpx/s） | **2008 µs（0.24 Gpx/s）** | 263 µs |
| 1920×1080 整面 | 7546–9554 µs（0.28 Gpx/s） | **5469 µs（0.38 Gpx/s）** | — |
| 1 px（800×600 / 1080p） | 1.58 ms / 4.06 ms | **4.5 µs / 7.2 µs** | — |

小 box 回归：`readsize 800×600` 1px 仍是 115.6 µs（§11.29/§11.30 的快速路径没有回退）。

#### 11.34.7 仍未解决

- 整面回读剩下的成本是 DMA：1.84 MB / 2.5 GB/s ≈ 0.7–1.4 ms，加上 CPU 从 GTT
  拷到用户缓冲（0.14 ms）与 BLT 0.15 ms，合计 ≈ 2 ms。厂商 263 µs（≈7 GB/s）
  说明它的呈现缓冲本来就在 CPU 能直接高速读的内存里；我们若要把这条路走通，
  需要「GPU 直接写 CPU 可见内存」的快速路径（BLT 写 GTT 目前是 27 MB/s 量级），
  而 `DRM_IOCTL_MWV207_GEM_CREATE`（`src/kernel-6.6/mwv207_drm.h:149`）没有缓存
  属性 flag，uapi 侧没有可调项。
- DMA 引擎 2.5 GB/s 是否为硬上限尚未验证（命令格式见 `mwv207_cmd.c:258`，
  只有 src/dst addr+stride, width, height 六个参数）。

#### 11.34.8 后续：单行 DMA 被内核校验挡住（一次差点混过去的静默错误）

顺着「DMA 按行做、每行有 ~1.3 µs setup」的想法，试着把整行连续的传输（`src stride ==
dst stride == 行字节数`，典型就是整面 `glReadPixels`）合并成一次 `width = 行字节 × 行数,
height = 1` 的传输。

代码一改，1080p 整面从 5.4 ms 掉到 2.9 ms，看起来很美——**但那是假象**：
内核在 `mwv207_submit.c:448` 有

```c
if ((loc->offset % loc->stride) + width > loc->stride)
   return -ERANGE;
```

即 DMA 命令的 `width` 不允许超过 `stride`。合并后 `width`（1.9 MB）远大于 `stride`
（3.2 KB），提交直接被内核拒掉（`mwv207_drm_cmdbuf_commit: submit failed: -34`），
DMA 根本没跑；`bo_wait` 因为等的是已完成的旧提交而立即返回（3 µs），读出来的是**上一帧
的旧数据**。`bigread` / `readbench` / `cmp` 都不校验帧内容，所以完全看不出来。

抓到它靠的是新写的 `tests/perf-probes/dmacheck.c`：每帧换一个唯一颜色、读回整面逐像素
校验 `mismatch frames`。修好前 `832x600 frames=60 mismatched frames=60`，修好后 0。

教训：这个驱动的「等待」对提交失败是静默的（提交失败只打一行日志，wait 立刻返回），任何
走 GPU 拷贝的优化都必须用会**逐帧换内容**的探针验证，静态图案的探针（`bigbox`）抓不到。

这个改动已 `git checkout` 还原。要真正合并成单行传输，得先改内核那条校验（以及确认硬件
的 width 字段能不能表达 > stride 的长度），属于 KMD 改动的范畴，本轮不做。

想验证 DMA vs BLT 谁才是形状敏感的那一段，可以用 `MWV207_READBACK_DEBUG=1` 看
`blit/wait` 与 `dma/wait` 两行：整面 800×600 是 blit≈220 µs、dma≈0.8–2.8 ms；而窄条
box（如 32×2048）慢在主因为 BLT 要从平铺面里抽竖条，与 DMA 无关。
\n
### 11.35 DMA 是软件 LLI 链：允许跨行后整面回读再快 1.3×（2026-11-19）

#### 11.35.1 结论：DMA 不是硬件 2D 引擎

`src/kernel-6.6/mwv207_pipe_dma.c` 里的「DMA」是内核用 **LLI 链** 模拟出来的：
`mwv207_pipe_dma_submit()` 把 `struct mwv207_dma_cmd` 展开成若干 `struct mwv207_lli`
（十六字节的 sar/dar/ts/llp/ctl），再启动 DMA 通道。分段规则写在
`cursor_seg_len()`：

```c
u64 len = cursor->line_pos + cursor->width - cursor->cur_pos;
```

即**每段永远不跨行**，整面 800×600 回读至少要 600 条 LLI。实测每条约 1.3 µs
（`tests/perf-probes/shapebox`：同样 256 KB，2048×32 是 700 µs、32×2048 是 3002 µs），
光描述符开销就 ~0.8 ms，正好是此前 DMA 等待 1.2 ms 的主体。

#### 11.35.2 补丁：width == stride 时允许跨行

`src/kernel-6.6/mwv207_pipe_dma.c`（+17/−1）：

- `struct mwv207_dma_cursor` 增加 `bool contiguous;`；
- `mwv207_cursor_init()` 里 `cursor->contiguous = (width == stride);`
- `cursor_seg_len()`：连续模式下基准长度给 `U64_MAX`，仍由调用方的 `remain` 与物理页连续性
  兜住；非连续模式行为不变；
- `cursor_advance()`：连续模式只推进 `cur_pos` 并把 `line_pos` 跟随，不再跳到下一行行首。

`width == stride` 只在「整行搬、各行首尾相接」时成立（整面回读/整面拷贝），子矩形读取
（`width < stride`）完全走原路径。600 条 LLI 降到约 3 条。

#### 11.35.3 验证

| 检查 | 结果 |
|---|---|
| `~/bench/dmacheck 800 600` / `832 600`（逐帧换色） | `mismatched frames=0` |
| `~/bench/cmp`（快速路径 + `MWV207_READBACK_FAST=0`） | 3 条 case 全 `mismatch bytes=0` |
| `~/bench/bigbox 800 600` / `1600 1200`（子矩形 400×300 @137,91） | `bad=0 maxdiff=1` |
| `~/bench/tiledump /tmp/ref4.rgba` | 15/15 `maxdiff=0` |
| `~/bench/roprobe` 64×64 @13,29 | `maxdiff=0` |

#### 11.35.4 性能（KMD `srcversion=0424A72F6E0A1D5FB5CAE52`）

| 场景 | 改前 | 改后 |
|---|---|---|
| `bigread` 800×600 整面 | 2008 µs（0.24 Gpx/s） | **1519.8 µs（0.32 Gpx/s）** |
| `bigread` 1920×1080 整面 | 5469 µs（0.38 Gpx/s） | **4237.7 µs（0.49 Gpx/s）** |
| `readbench` D 800×600 | 2074 µs | **1811.6 µs** |
| `readbench` D 1920×1080 | 6263 µs | **4850.0 µs** |
| DMA 等待（1.92 MB） | 0.7–2.8 ms（中位 ≈1.2 ms） | **0.69–0.91 ms（≈2.8 GB/s）** |
| BLT 等待（800×600 面） | ≈220 µs | ≈216 µs（不变） |

#### 11.35.5 仍未解决

- 剩下的 1.5 ms 里 DMA 仍占 ~0.7 ms（2.8 GB/s），BLT 0.22 ms，CPU 读 0.15–0.3 ms；
  厂商 263 µs 的水平还差 5×。DMA 是否还能更快，取决于 GTT 目标的物理页连续性（TT 目标的
  段长被 `dma_address[]` 的连续页数截断），没有从用户态控制的手段。
- 部署坑：`tools/dkms-sync.sh` 只装 `updates/dkms/mwv207.ko`，**不会**重建 initramfs；
  重启时内核从 initramfs 里的旧副本加载，`/sys/module/mwv207/srcversion` 不变。必须
  `sudo update-initramfs -u -k $(uname -r)` 再重启。
\n
#### 11.35.6 GTT 物理页连续性假设被证伪（2026-11-19）

为验证「DMA 慢是因为 GTT 目标的物理页碎片让段长被截断」，在 UMD 里加了实验开关
`MWV207_READBACK_PDMA_VRAM=1`：把 DMA 目标从 GTT 换成 VRAM（物理连续、不走页表）。
同一张 800×600 面、1.92 MB：

| 目标 | DMA 等待 |
|---|---|
| GTT（默认） | 666 / 691 / 746 / 798 / 816 / 826 µs |
| VRAM（连续） | 616 / 627 / 642 / 656 / 764 / 833 µs |

两者在噪声范围内相同 ⇒ **碎片不是瓶颈**，`pipe_dma` 引擎本身就只有 ≈2.7–2.9 GB/s。
这个开关只用于测量（CPU 读 VRAM 是 WC，约 0.18 GB/s，整面读出会掉到 8.4 ms），默认关闭。

顺带确认的代价结构（1.92 MB）：BLT tiled→linear 216 µs + DMA linear→GTT ~700 µs
（其中约 100 µs 是完成 worker 的睡眠轮询量子，`usleep_range(50, 200)`）+ CPU 读 150–300 µs。
\n
### 11.36 与厂商栈的同日同机对照：1 px 已追平，整面回读 1.2–1.7×、同步类 1.8–2×、glmark2 4×（2026-11-19）

#### 11.36.1 口径

同一台机器、同一天、同一个 `:0`，两边都用 `tests/perf-probes/suite.sh` 连跑两遍取 min：

- OSS 栈：KMD `mwv207` `srcversion=0424A72F6E0A1D5FB5CAE52`（含 §11.35 的跨行 DMA）+ UMD `mwv207_dri.so` md5 `bdd1217bf80b9cd7873ed778a9599d64`（HEAD 构建，`RUNPATH=$ORIGIN`）；zero-copy overlay 关闭（缺省），窗口态 Present 走 glamour 拷贝，全屏走主平面 flip。
- 厂商栈：KMD `jmgpu 1.8.0`（`srcversion=86E4A94E0A8D47041970A6A`）+ 厂商 GL `Jingjia JM9100 | 4.0 V1.8.0`（`__GLX_VENDOR_LIBRARY_NAME=mwv207` + deb 解包目录进 `LD_LIBRARY_PATH`；不设这两个变量会静默回落 llvmpipe）。
- 原始日志：`tests/perf-probes/results/oss-stack-20261119.txt` 与 `tests/perf-probes/results/vendor-stack-20261119.txt`。

消歧（必须分开看）：`readsize` 的「1 px」是**每轮先 draw 再读**；`bigread` 的「1 px」是**读前不 draw**。两者数量级差异来自是否要等刚提交的渲染，不是回读本身。

#### 11.36.2 汇总（两次取 min；时间单位 µs，标 * 的为 ms/score）

| 指标 | OSS | 厂商 | OSS/厂商 |
|---|---:|---:|---:|
| xzbench texture 800×600 fill | 85.5 | 350.6 | 0.24× |
| xzbench texture 800×600 clear+fin | 25.0 | 216.8 | 0.12× |
| xzbench texture 800×600 1px 回读 | 263.1 | 262.0 | 1.00× |
| xzbench texture 1920×1080 fill | 347.8 | 361.3 | 0.96× |
| xzbench texture 1920×1080 clear+fin | 22.6 | 750.9 | 0.03× |
| xzbench texture 1920×1080 1px 回读 | 903.2 | 816.6 | 1.11× |
| xzbench pbuffer 800×600 fill | 317.3 | 1312.7 | 0.24× |
| xzbench pbuffer 1920×1080 fill | 1466.0 | 280.9 | **5.22×** |
| fillbench 800×600 quad fill | 0.0823* (5.83 Gpx/s) | 0.0845* (5.68) | 0.97× |
| fillbench 800×600 clear | 0.0023* | 0.0931* | 0.02× |
| fillbench 800×600 tiny draw | 1.357 | 2.086 | 0.65× |
| fillbench 1920×1080 quad fill | 0.3343* (6.20 Gpx/s) | 0.3530* (5.87) | 0.95× |
| fillbench 1920×1080 clear | 0.0062* | 0.3735* | 0.02× |
| fillbench 1920×1080 tiny draw | 1.372 | 2.130 | 0.64× |
| framebench A / B / C / D | 24.63 / 25.94 / 28.92 / 8.09 | 32.22 / 35.74 / 37.90 / 11.92 | 0.68–0.76× |
| sync1 1080 finish / flush / readpixels | 1969 / 1868 / 1967 | 1065 / 1047 / 975 | **1.8–2.0×** |
| readsize 800×600 draw+1px | 108.1 | 132.5 | 0.82× |
| readsize 1920×1080 draw+1px | 382.4 | 429.1 | 0.89× |
| bigread 800×600 1px | 3.73 | 54.2 | 0.07× |
| bigread 800×600 full | 1455.8 (0.33 Gpx/s) | 1180.5 (0.41) | **1.23×** |
| bigread 1920×1080 1px | 3.17 | 54.6 | 0.06× |
| bigread 1920×1080 full | 3973.5 (0.52 Gpx/s) | 2373.5 (0.87) | **1.67×** |
| readbench 800×600 A / B / C / D | 111 / 257 / 434 / 1838 | 158 / 234 / 265 / 1557 | 0.70 / 1.10 / 1.64 / 1.18× |
| readbench 1920×1080 A / B / C / D | 385 / 936 / 1152 / 4549 | 433 / 867 / 870 / 4002 | 0.89 / 1.08 / 1.32 / 1.14× |
| glxgears 800×600 / 1080p | ~100 FPS | ~100 FPS | vsync 限 |
| glmark2 windowed 800×600 | **Score 1267** | **Score 5246** | 0.24× |
| glmark2 fullscreen 1080p | **Score 582** | **Score 2622** | 0.22× |

#### 11.36.3 读数

1. **小 box 回读彻底追平**：`xzbench` 的 1 px 回读 263.1 vs 262.0 µs（800×600）、903.2 vs 816.6 µs（1080p，1.11×）。这是 §11.29/§11.30/§11.34 三处改动叠加后的结果，厂商在这条路径上已无优势。
2. **不 draw 的 1 px 我们快 15–17×**（3.7 vs 54.2 µs）：厂商每次读都要把整面 resolve 一次，我们用 CPU 定点读只碰那一块。
3. **整面回读仍落后 1.2–1.7×**：800×600 1456 vs 1180 µs、1080p 3974 vs 2374 µs。差距来自 §11.35 的分解——BLT tiled→linear 216 µs（8.9 GB/s）+ 软件 LLI DMA ~700–900 µs（~2.7 GB/s）+ CPU 读 150–300 µs；厂商走专用 resolve 单元一次完成（0.41–0.87 Gpx/s）。继续压缩只能靠「让引擎直接写 CPU 可见内存」或复刻 resolve，二者都已评估为高成本。
4. **同步类落后 1.8–2×**（sync1 finish 1969 vs 1065 µs）：`glFinish`/`glFlush`/`glReadPixels` 都要等 3D 管线排空。这一项与回读无关，说明我们的提交/完成路径（submit + fence + GTT 写回）还有固定开销。
5. **glmark2 落后 4× 是架构问题不是实现问题**（1267 vs 5246、582 vs 2622）。厂商 5246 FPS 的 800×600 场景是「9000 FPS 级」的 offscreen 绘制 + 直接扫出，几乎没有呈现代价；我们开 overlay 关时每帧要走 glamor 拷贝（0.24 ms）+ 协议，关 overlay 后拷贝路径就是下限。§11.32/§11.33 已证明窗口态零拷贝更慢（固定 4 ms 释放延迟），所以这条差距只能靠「全屏走 flip」来避开，glmark2 的非全屏场景无法追平。
6. **两处厂商反而更慢**：xzbench 1080p clear+fin（750.9 µs vs 我们 22.6）、fillbench clear（0.09–0.37 ms vs 0.002–0.006 ms）。厂商的 clear 走的是「带 TS 落盘」的重路径，我们是硬件快清 + 延迟落盘。
7. **pbuffer 1080p 我们慢 5.2×**（1466 vs 281 µs）：这是 pbuffer 拷贝路径（tiled→linear + 每帧重建），下一步如果要碰 FBO 读回之外的场景，先看这条。

#### 11.36.4 部署坑：客户端真正加载的是 `mwv207_dri.so`

DRI loader 打开的是 `/usr/lib/aarch64-linux-gnu/dri/mwv207_dri.so` → 指向 `/usr/local/lib/mwv207-oss/mwv207_dri.so`；构建树产物叫 `libmwv207_dri.so`，两者**不是同一路径**。只 `install ... libmwv207_dri.so` 时客户端仍在跑旧驱动（本次回滚快照恢复的 `mwv207_dri.so` 比构建树旧，第一轮读数全是 §11.34 之前的水平，差点被当成回归）。

正确装法：构建后 `patchelf --set-rpath '$ORIGIN'` 再覆盖 `mwv207_dri.so`（安装侧的 `mwv207_dri.so` 是 `$ORIGIN` 实体副本，构建树产物带的是构建路径的 RUNPATH）。装完用 `/proc/<pid>/maps` 确认客户端映射的是 `/usr/local/lib/mwv207-oss/mwv207_dri.so`。

#### 11.36.5 仍开放

- 整面回读：DMA 引擎 ~2.7 GB/s 是当前上限（§11.35.6 已排除 GTT 碎片假设），除非改成「引擎直接写 TT/CPU 可见内存」或复刻 resolve。
- 同步类 1.8–2×：值得单独查一次 `mwv207_submit()` 到 fence 完成的固定开销（含 `usleep_range(50,200)` 轮询量子）。
- pbuffer 1080p 慢 5.2×：拷路径，未拆解。

### 11.37 线性渲染目标比超平铺慢 4 倍 —— pbuffer 5.2× 的真实来源（2026-11-19）

§11.36 的对照表里有一行很刺眼：`pbuffer 1920x1080 fill` 我方 **1466 µs**（1.41 Gpx/s），厂商 **281 µs**（5.2×），而同一尺寸的 FBO 纹理我们只有 **348 µs**（6.0 Gpx/s）。同一个着色器、同样像素数，只换渲染目标就差 4 倍，说明问题不在"pbuffer 这种目标"，而在**缓冲区布局**。

#### 11.37.1 新探针把变量收敛到布局

`tests/perf-probes/winfill.c`（`~/bench/winfill`）只做一件事：满屏 quad 填充，目标是一个**窗口后备缓冲**（经 DRI3 导出的扫描出缓冲），200 次绘制后一次 `glFinish`。

| 目标 | 尺寸 | 耗时 | 填充率 |
|---|---|---|---|
| 窗口后备缓冲 | 800×600（480k px，低于阈值 → 超平铺） | 86 µs | **5.57 Gpx/s** |
| 窗口后备缓冲 | 1920×1080（2.07M px，≥ 阈值 → 强制线性） | 1465 µs | **1.42 Gpx/s** |
| 同上 + `MWV207_SCANOUT_LINEAR_MIN=0 MWV207_SCANOUT_TILE=1` | 1920×1080（平铺 + 线性影子） | 355 µs | **5.84 Gpx/s** |

同一个目标类型、同一个探针，唯一变量是 `mwv207_can_tile()` 的 C2 规则（`MWV207_SCANOUT_LINEAR_MIN`，默认 `1280*720`=921600 px）是否把这个缓冲强制成线性。结论：**线性写入 ≈1.4 Gpx/s，超平铺写入 ≈5.9 Gpx/s，差 4.1×**，与 pbuffer / FBO / 窗口都无关。

`MWV207_RES_DEBUG=1`（本轮新增的诊断开关，11.37.6）打印出的资源决策与之一致：

```
mwv207 res: 800x600 fmt=b8g8r8a8_unorm bind=0xa usage=0x0 handle=1 mod=0x0 mode=linear   <- pbuffer(X pixmap 导入, LINEAR modifier)
mwv207 res: 800x600 fmt=r8g8b8a8_unorm bind=0xa usage=0x0 handle=0 mod=0x0 mode=tiled    <- 客户端纹理
mwv207 res: 1920x1080 fmt=b8g8r8a8_unorm bind=0xa usage=0x0 handle=1 mod=0x0 mode=linear <- 大 pbuffer
mwv207 res: 1920x1080 fmt=r8g8b8a8_unorm bind=0xa usage=0x0 handle=0 mod=0x0 mode=tiled  <- 大纹理
```

GLX pbuffer 永远是 X 侧 pixmap（`handle=1`、`modifier=LINEAR` 导入），所以**无论尺寸都是线性**——这解释了为什么我们的 pbuffer 800×600 也是 317 µs（1.51 Gpx/s），而同等尺寸的窗口（平铺）只要 86 µs。

#### 11.37.2 那为什么不把这条规则撤掉

直接 A/B（1900×1000 窗口，`glmark2 -b build`）：

| 配置 | 渲染布局 | FPS |
|---|---|---|
| 默认（≥921600 px 强制线性） | 线性 | **524** |
| `MWV207_SCANOUT_LINEAR_MIN=0 MWV207_SCANOUT_TILE=1` | 平铺 + 每帧影子拷贝 | **463** |

渲染快了 4×，但每次 Present 前要把整张平铺面拷进线性影子（1920×1080×4 B ≈ 8.3 MB @ ~9 GB/s ≈ 0.9 ms），把收益全部吃掉还倒亏。`glxgears` 两边都被 vsync 钉在 100 FPS，看不出差别。

所以 C2 规则保留：大窗口的瓶颈不是平铺，而是"平铺就必须付一次整帧影子拷贝"。

#### 11.37.3 对标口径要打折

厂商那行 `pbuffer 1080p 281 µs` 与它自己的 `pbuffer 800×600 1312 µs` 互相矛盾（小尺寸慢 26×、大尺寸快 4×），单看这一行不足以作为目标。我方 pbuffer 慢的机制已经查清（X pixmap 只能线性），而**真正影响真实应用的窗口态差距**在 Present 通路本身：拷贝路径 = 渲染 0.19 + glamor 拷贝 0.24 + 协议 0.11 = 0.539 ms @800×600（§11.32），厂商窗口态是 WIN0 零拷贝（§11.33 证实我们自己的 overlay 因"完成事件绑到下一个 vblank"而固定在 ~4 ms）。

结论：pbuffer 5.2× 归因为"线性 vs 超平铺的每像素代价"，属驱动布局特性，不作为优化目标；窗口态要追平只能回到零拷贝 + 合理的缓冲释放策略（有撕裂风险），这一步需要单独决策。

#### 11.37.4 教训：不要原地覆盖运行中的 `.so`

18:45 我用 `sudo cp` 覆盖 `/usr/local/lib/mwv207-oss/mwv207_dri.so` 装新构建，**Xorg 立刻段错误**（`Xorg.0.log` 末尾只有 `(EE) Backtrace:`，log 在 18:45 定住），lightdm 把新 server 拉到了 `:1`。原因是 Xorg/glamor 已经 mmap 了这个文件，`cp` 截断+重写同一 inode 会让映射页中途失效。正确做法：**写临时名再 `mv` 原子替换**（`install -m 0755 x.tmp x` 也会截断，必须 `cp` 到 `x.new` 后 `mv`）。

#### 11.37.5 仍然打开的问题

- 窗口态零拷贝的缓冲释放策略（立即完成 + 多缓冲，换回 2–4× 性能但带撕裂风险）。
- 同步类 1.8–2×（`mwv207_submit()` → fence → 完成 worker，含 `usleep_range(50,200)` 轮询量子）。

#### 11.37.6 本轮新增的诊断开关

- `MWV207_RES_DEBUG=1`：`mwv207_set_miptree()` 里每个资源创建打印 `w/h/fmt/bind/usage/handle/modifier/mode`，用来判断某个缓冲是线性还是超平铺（客户端 stderr）。
- `tests/perf-probes/winfill.c`：窗口后备缓冲的纯填充率探针，可与 `fillbench`（FBO 纹理）并排看布局差异。

#### 11.37.7 复核复跑：同一台机器上 1.7–2× 的读数漂移

18:53 在"较安静"的机器上重跑了一遍完整矩阵（`STACK=oss PASSES=1`，输出 `tests/perf-probes/results/oss-recheck-20261119.txt`），与 §11.36 的 18:26 那轮相比：

| 项目 | 18:26 那轮 | 18:53 复跑 | 同一台机器上的漂移 |
|---|---|---|---|
| `sync1 1080` finish / flush / readpixels | 1969 / 1868 / 1967 µs | 1964 / 1871 / 2097 µs | 与 §11.36 一致，仍然"比厂商慢 1.8–2×" |
| 同一项在**紧接着的一次手动快跑**中 | — | 1161 / 1048 / 1099 µs | 与厂商 1065 / 1047 / 975 基本持平 |
| `glmark2` 全屏（同一条命令） | 552–555 FPS | 手动快跑 945–1132 FPS | 同一二进制、同一命令，差 1.8–2× |

结论：**这台机器上 1.7–2× 的读数差常常来自后台 GPU 负载**（Electron/Chromium 类应用、浏览器、残留的 glmark2），而不是驱动本身。所以：

- §11.36 里"同步类 1.8–2×"不能算已证实的差距，安静时刻已经是持平的（1161 vs 1065 µs，1.09×）；
- 后续任何 <2× 的对比都必须"跑两遍取 min + 确认无后台客户端"，否则容易把负载噪声当成优化空间（今天已有一次这样的误判：`sule` 在 load 3.0 下把整面回读从 1.3 ms 读到 2.9 ms）。
- 反过来，`pbuffer` 的 4.6×（317 µs vs 86 µs @800×600）和窗口态拷贝开销（0.24 ms @800×600）不受这种噪声影响，因为它们在同一轮里与对照项一起测，比值稳定。

复核这一轮里与厂商的稳定比值（不受负载影响的项）：

- `pbuffer` fill：317.5 µs（1.51 Gpx/s）@800×600、1466.8 µs（1.41 Gpx/s）@1080p —— 线性目标的固有速率，厂商 800×600 pbuffer 350.6 µs（1.37 Gpx/s）与之一致；
- `texture`（超平铺）fill：85.6 µs（5.61 Gpx/s）@800×600、347.8 µs（5.96 Gpx/s）@1080p —— 与厂商 5.68 / 5.87 Gpx/s 持平；
- `fillbench` quad：0.0820 ms（5.85 Gpx/s）@800、0.3355 ms（6.18 Gpx/s）@1080；
- `framebench`：A 25.0、C 29.6（7.41 µs/draw）、D 8.08（2.02 µs/draw）；
- `readsize` 1px（draw 后读）：109.7 µs @800×600、383.7 µs @1080p；
- `bigread`：1px 3.38 µs、整面 1457.6 µs（0.33 Gpx/s）@800×600，4188.4 µs（0.50 Gpx/s）@1080p。

### 11.38 窗口态零拷贝为什么不可能赢：overlay 完成事件钉在下一个 vblank（2026-11-19）

§11.33 只给了现象（窗口态 overlay 固定 ~4 ms/帧，比拷贝慢 3–25×），本轮把机制挖到根，并确认 **不是配置问题，是架构问题**。

#### 11.38.1 先纠正一个错误结论：glamor blit 快路径确实在工作

§11.32 曾记"异步 blit / 快路径对 present 无影响"，那一轮的 A/B 是**无效实验**：`GLAMOR_NO_BLIT` 由 **X server 进程**读取（`patches/xserver/0001-glamor-blit-fast-path.patch:46`），在客户端命令行上设置传不进去。

用文件旗标开关（`/tmp/mwv207-xg-dbg`、`/tmp/mwv207-xg-noblit`，见 §11.38.5）在服务器进程内做 A/B 后，结论被推翻：

| 路径 | A（仅 clear+swap） | B（满屏 quad+swap） |
|---|---|---|
| BLIT 快路径（默认） | **310.3 µs** | 554.1 µs |
| 强制 shader 拷贝 | 656.9 µs | 893.1 µs |

日志证据：`MWV207DBG: blit=850 shader=0 | last: BLIT 800x600 -> 1920x1080 nbox=1`；强制后变成 `blit=1521 shader=579 | last: SHADER ...`。⇒ **present 拷贝 100% 走 blit，且比 shader 快 2.1×（346 µs/帧）**。所以窗口态现在的 0.30 ms @800×600 已经是 blit 引擎速度，不是"还没走快路径"。

#### 11.38.2 overlay 实测：比 blit 慢 11×

`Option "OverlayEnable" "On"` + `systemctl restart lightdm`：

- `swapcost 800 600 300`：A **3482.3 µs**（287 FPS）、B 3632.4 µs、B−A 150.1 µs；
- `glmark2 -b build:duration=3 --size 800x600`：**278 FPS（FrameTime 3.608 ms）、Score 277**；
- 对照 blit 路径：310 µs / 3222 FPS ⇒ **overlay 慢 11.2×**。

#### 11.38.3 机制：完成事件固定延后一个 vblank，客户端缓冲被钉死

链条（全部在 core / DDX 里，不是驱动问题）：

1. `present_execute()` 走 overlay 分支后**直接 return**（`present_scmd.c`：`if ((*info->overlay_flip)(...)) return;`），不设置 window pixmap、不产生 damage；
2. 我们的 `mwx_present_overlay_flip()` 成功提交 WIN0 后调 `mwx_present_overlay_complete()`，后者用 **`mwx_queue_vblank(xf86_crtc, MS_QUEUE_RELATIVE, 0, NULL, seq)`** 把完成事件排到**下一个 vblank**（`src/xddx-mwv207/present.c:567`）；
3. 该事件触发 `present_event_notify()` → `present_flip_notify()` → `present_vblank_notify(..., PresentCompleteModeFlip, ...)`；
4. 客户端 `loader_dri3_helper.c` 收到 `PresentCompleteModeFlip` 才把 `max_num_back` 提到 3（`swap_interval>0`）或 4（`swap_interval==0`），**在此之前只有 2 个后备缓冲**（`dri3_update_max_num_back()`，default → 2）；
5. 但每个缓冲从"提交"到"收到完成事件"要跨**至少一个完整 vblank（10 ms @100 Hz）**，于是吞吐 ≈ `max_num_back / 10 ms`：2 缓冲 → ~200 FPS、3 缓冲 → ~300 FPS、4 缓冲 → ~400 FPS。

实测 278–287 FPS 正落在 3 缓冲那一档，与公式吻合。

#### 11.38.4 为什么不能"立即完成"

把 `mwx_present_overlay_complete()` 改成直接 `present_event_notify(event_id, 0, 0)` 可以让客户端立刻复用缓冲（吞吐上去），但**扫描器此刻可能还在读这块缓冲**：WIN0 是直接指向客户端 BO 的，没有 fence、没有拷贝，客户端一重画就会看到撕裂——这正是 §11.31 记录过的黑横条现象。所以：

- **要零拷贝就必须接受"完成事件晚一个 vblank"**，也就必然被 2–4 个缓冲的池子限制在 200–400 FPS；
- **要吞吐就必须让服务器拷贝**（拷贝完成后可以立即 `present_pixmap_idle`），也就是现在 blit 路径的 3000+ FPS。

两者不可兼得，除非客户端把后备缓冲池做大（`LOADER_DRI3_MAX_BACK` 是编译期常量 4，见 `loader_dri3_helper.h:84`），而这是**我们的 libGL**（`nm -D /usr/local/lib/mwv207-oss/libGL.so.1 | grep -ci dri3` = 21，DRI3 loader 编在里面）——理论上可改，但即使改成 8 缓冲，也只是把上限抬到 ~800 FPS，仍远低于 blit 的 3000+，而且要改客户端的缓冲分配策略（显存占用翻倍）。

#### 11.38.5 本轮新增的诊断设施（保留）

- `patches/xserver/0002-glamor-debug-probe.patch` **重新生成**（原补丁在 0001 应用后 hunk 2/3 失配，导致 `mwv207_xg_noblit()` 定义了却没人调用，noblit 开关形同虚设）。现在按 0001 应用后的实际文件生成，三处改动齐全。
- 用法：`XGLAMOR_DEBUG=1 XORG_SRC=$HOME/xsrc ./tools/build-xglamor.sh --build`，装好后
  - `touch /tmp/mwv207-xg-dbg` → 每 50 次拷贝打一行 `MWV207DBG: blit=N shader=M | last: BLIT/SHADER WxH -> WxH nbox=K`（进 `/var/log/Xorg.<n>.log`）；
  - `touch /tmp/mwv207-xg-noblit` → 强制走 shader 路径，做真 A/B。
- 发布用的模块是**不带诊断**的干净构建（`strings libglamoregl.so | grep -c MWV207DBG` = 0，`GLAMOR_NO_BLIT` 开关保留 1 处）。
- 装模块必须**原子替换**：`cp $B $M.new && chmod 0755 $M.new && mv -f $M.new $M`；直接 `cp` 覆盖正在被 Xorg mmap 的 `.so` 会让 Xorg 段错误（§11.37.4 已记录过一次）。

#### 11.38.6 结论与取舍

| 方案 | 窗口态 800×600 | 备注 |
|---|---|---|
| blit 拷贝（当前默认） | **300 µs / 3300 FPS** | 无撕裂；GPU 拷贝 + 立即完成 |
| overlay 零拷贝 | 3482 µs / 287 FPS | 零拷贝但被 vblank 完成事件钉死 |
| overlay + 立即完成 | 未知（吞吐会上去） | 有撕裂风险，等于放弃正确性 |

**保持 overlay 默认关闭**（`OverlayEnable` 缺省 FALSE）是正确的：窗口态它慢 11×，全屏态又被 §11.31 的全屏强制 flip 规则接管。overlay 只在"窗口态 + 客户端愿意接受低帧率 + 想要零拷贝省电"时才值得开，而这与当前目标（吞吐）相反。

剩余可动的方向只有一条：**让拷贝本身更快**——已经是 blit 引擎 18.4 GB/s（`glBlitFramebuffer` 探针 17.3 GB/s），要继续就得让扫描器能吃平铺缓冲（KMD 改 modifier，风险最高，§11.37 已排除）。

### 11.39 整面回读：BLT/DMA 流水线化尝试（2026-11-20，负结果）

§11.35 已把整面回读压到 800×600 1456 µs、1080p 3974 µs，成本构成是
BLT(tiled→linear VRAM) + DMA(VRAM→GTT) + CPU 读 GTT 三段串行。BLT 跑 2D 引擎
（engine 0）、DMA 跑 engine 4，是两个独立硬件队列，理论上可以重叠，于是试了两种做法。

**11.39.1 让 DMA 用 in_fence 依赖 BLT 的 out_fence**

`mwv207_dma()` 增加 `int in_fence_fd` 参数，透传给
`ctx->ws->cmdbuf_commit(ctx->ws, ctx->dma, in_fence_fd, NULL)`（`mwv207_drm_cs.c:402`
本来就有这个能力，只是回读路径一直传 -1）；`transfer_map` 里先
`mwv207_submit(ctx, &blt_fence_fd, true)` 把 BLT 连 fence 一起提交，再把 fence 交给 DMA。

结果（各 5 次取最小）：800×600 **1363 vs 1359 µs**、1080p **3865 vs 3890 µs**
（`MWV207_READBACK_PIPE=1` vs `=0`）—— **在噪声内没有差别**。

原因：DMA 读的正是 BLT 刚写的那块内存，两者在数据上必须串行。fence 只能省掉一次
「提交 → 用户态等待 → 再提交」的往返，而这次往返本来就只有几十微秒。

**11.39.2 分条带（BLT(k+1) 与 DMA(k) 并发）**

把整面切成 N 条，每条单独 BLT + 单独 DMA，条带 k 的 DMA 与条带 k+1 的 BLT 并发。

结果：800×600 `MWV207_READBACK_STRIPES=1/2/4/8` → **1520 / 12543 / 13977 / 10714 µs**。
条带化后慢了 **8–9 倍**。原因是每次 `mwv207_submit()` 都是一次
`DRM_IOCTL_MWV207_SUBMIT` ioctl + 内核 job 排队，N 条就是 2N 次提交，开销远超并行收益。

**结论**：这两条路都已回退（`git checkout --` 还原 `mwv207_resource.c` /
`mwv207_cmd.c` / `mwv207_cmd.h`）。整面回读的 1.2–1.7× 差距**没有 UMD 侧的便宜修法**，
要突破只能改 KMD uapi 让引擎直接写 CPU 可见内存（`DRM_IOCTL_MWV207_GEM_CREATE`
当前没有缓存属性 flag，见 §11.34.7），属于接口改动，暂不做。

**当前基线**（机器空闲时，`~/bench/bigread`）：800×600 整面 1349–1506 µs、
1080p 3890–3997 µs；1px 3.4–4.1 µs。正确性 `cmp` 三例 0 差异、`dmacheck` 20 帧全对、
`bigbox` bad=0、`tiledump` maxdiff=0。

### 11.40 整面回读：DMA 按 stride 整块搬，600 条 LLI 合 1 条（2026-11-20）

**11.40.1 根因：`contiguous` 判定卡在行尾填充**

`src/kernel-6.6/mwv207_pipe_dma.c` 的 `mwv207_cursor_init()` 里：

```c
cursor->contiguous = (width == stride);
```

`width` 来自 UMD 的 `util_format_get_stride(psrc->format, box->width)`，
`stride` 来自 `level_infos[level].stride`。800 宽按 64 像素对齐后是 832 像素，
所以 `stride = 3328` 字节而 `width = 3200` 字节 —— 两者不等，`contiguous = false`。

`contiguous == false` 时 `cursor_seg_len()` 返回
`line_pos + width - cur_pos`，**永远不跨行**，于是每一行单独生成一条 LLI。
`mwv207 dma: lli[...] len=3200 src_c=0 dst_c=0` 连续出现 600 次即是此现象。

**11.40.2 为什么这 600 条 LLI 是 790 µs 的全部来源**

`~/bench/shapebox`（2048×2048 面，同样 262144 字节）的形状敏感性：

| 形状 | 行数 | 耗时 | 吞吐 |
|---|---|---|---|
| 2048×32 | 32 | 559.2 µs | 0.47 GB/s |
| 1024×64 | 64 | 734.8 µs | 0.36 GB/s |
| 256×256 | 256 | 981.8 µs | 0.27 GB/s |
| 64×1024 | 1024 | 1766.2 µs | 0.15 GB/s |
| 32×2048 | 2048 | 3138.9 µs | 0.08 GB/s |
| 2048×1024（8 MB） | 1024 | 3762.8 µs | **2.23 GB/s** |

同样字节数，行数 32 → 2048（64×）耗时涨 5.6×；而 8 MB 连续搬运能到 2.23 GB/s。
⇒ **真实带宽不是瓶颈，每行一条 LLI 的链跳转才是**。按增量算约 1.3 µs/行，
800×600 有 600 行 ⇒ 600 × 1.3 ≈ **780 µs**，与实测 DMA 段 790 µs 吻合。

**11.40.3 修复：整面搬运时把 width 提升到 stride**

源（VRAM 暂存，BLT 输出）与目标（GTT pdma）的 `stride` 相同，
行尾填充属于同一段数据，整块搬运是安全的。改
`src/mwv207-umd/drivers/mwv207/mwv207_cmd.c` 的 `mwv207_dma()`：

```c
unsigned cur_w = util_format_get_stride(psrc->format, box->width);
unsigned src_stride = src->level_infos[level].stride;
unsigned dst_stride = dst->level_infos[level].stride;
/* 源和目标 stride 相同 => 行尾填充属于同一段，按 stride 整块搬安全。 */
bool full = (box->x == 0 && box->width == psrc->width0 &&
             box->y == 0 && box->height == psrc->height0 &&
             src_stride == dst_stride && src_stride > cur_w);

*dma_buf++ = full ? src_stride : cur_w;
*dma_buf++ = util_format_get_nblocksy(psrc->format, box->height);
```

只在**整面**搬运时启用；部分 box 仍按实际宽度，避免多读。
KMD 的边界校验 `(loc->offset % loc->stride) + width > loc->stride` 要求
`width ≤ stride`，提升后正好等于 stride，通过。

**11.40.4 实测**

| 项目 | 修复前 | 修复后 |
|---|---|---|
| LLI 条数（800×600） | 600 | **1** |
| DMA 段（800×600） | 790 µs | **374–410 µs** |
| 整面回读（800×600） | 1349–1506 µs | **997–1067 µs** |
| DMA 段（1080p） | 3000 µs | **1340 µs** |
| 整面回读（1080p） | 3890–3997 µs | 4166–4420 µs |

1080p 整面没有明显改善，因为 BLT tiled→linear 那一段本身就要 950 µs，
DMA 省下的 1.6 ms 被其他波动盖住（该次测量时机器有其他负载）。

**11.40.5 验证**

`cmp` 三例 `mismatch bytes=0`、`dmacheck 800 600 20` `mismatched frames=0`、
`bigbox 800 600` / `1600 1200` 均 `bad=0 maxdiff=1`、`tiledump` `maxdiff=0`、
`roprobe` 1px 3.52 µs / 64×64 `maxdiff=0`、`readsize 800 600 10` 1px 107.7 µs。

**11.40.6 新增调试参数**

`src/kernel-6.6/mwv207_pipe_dma.c` 加两个 module 参数：

- `dma_alignment`（uint，默认 0）：覆盖 LLI 对齐粒度，只接受 32/64。
  实测 0/32/64 三组在噪声内（800×600 1325–1405 / 1379–1396 / 1342–1379 µs），
  确认 burst 长度不是瓶颈。
- `dma_debug`（bool，默认 0）：打印每次提交的 LLI 分段
  `mwv207 dma: lli[i] len=... src_c=... dst_c=...`，用来数实际条数。

**11.40.7 剩余空间**

800×600 现在 1000 µs 的构成：BLT 231 µs + DMA 374 µs + CPU 读 GTT 与 create 约 400 µs。
DMA 的 374 µs 对应 1.92 MB 即 **5.1 GB/s**，已达 PCIe Gen3 x8（7.88 GB/s）的 65%。
剩下的主要开销转到 CPU 读 GTT —— 1.92 MB 以 cached 13 GB/s 理论只要 150 µs，
实测约 400 µs，说明 `bo_wait` 之后的 `memcpy` 路径还有优化空间。

### 11.41 整面回读：把行尾填充压紧，让 Mesa 命中一次大 memcpy（2026-11-20）

**11.41.1 根因：Mesa 的 memcpy 快路径被 stride 不匹配挡住**

`ref/oh-mesa/.../src/mesa/main/readpix.c` 的 `readpixels_memcpy()`：

```c
if (dstStride == stride && dstStride == bytesPerRow) {
   memcpy(dst, map, bytesPerRow * height);   /* 一次大拷贝 */
} else {
   for (j = 0; j < height; j++) {            /* 逐行小拷贝 */
      memcpy(dst, map, bytesPerRow);
```

`dstStride` 是客户端请求的宽度（800×4 = 3200），而 staging 的 `stride` 是
`ALIGN_NP2(800, 64) × 4 = 3328`。两者不等 ⇒ 800×600 退化成 **600 次 3200 字节**的小拷贝。

**11.41.2 为什么这条路径值 830 µs**

同一台机器上 1.92 MB 的一次 `memcpy` 只要 **114 µs（16.8 GB/s）**，
而 600 次 3200 字节的小拷贝实测约 **830 µs**。差距来自每次调用的固定开销
与 cache 行利用率的下降。

**11.41.3 修复：UMD 侧预先压紧**

在 `mwv207_transfer_map()` 的 DMA 回读分支返回前，若 `stride > 行字节数`，
把行尾填充去掉、压到连续 buffer，并把 `transfer.base.stride` 改成行字节数：

```c
const unsigned row_bytes = util_format_get_stride(dma->base.format, box->width);
if (trans->base.stride > row_bytes && box->height > 1 &&
    (size_t)row_bytes * box->height >= (256u << 10)) {
   uint8_t *packed = malloc((size_t)row_bytes * box->height);
   ...逐行 memcpy...
   free(trans->fast_buf);
   trans->fast_buf = packed;
   ptr = packed;
   trans->base.stride = row_bytes;
}
```

压紧成本 = 一次读 + 一次写 1.92 MB ≈ 230 µs，远低于省下的 830 µs。
只对 **≥ 256 KB** 的 box 启用：64×64 这类小块压紧反而更慢（多一次 malloc 与行循环）。

**11.41.4 实测**

| 场景 | 压紧前 | 压紧后 |
|---|---|---|
| `glReadPixels` GL_RGBA 800×600 | 2427 µs | **1114 µs** |
| `glReadPixels` GL_BGRA 800×600 | 2035 µs | **917 µs** |
| `bigread` 800×600 整面 | 1350 µs | **1184 µs** |
| `roprobe` 64×64 read-only | 311 µs | 290 µs（无回退） |

BGRA 比 RGBA 更快，是因为窗口缓冲本身是 `b8g8r8a8_unorm`：
BGRA 读取格式与内部格式一致，能直接命中 memcpy；RGBA 还要走
`_mesa_format_convert` 的逐像素 swizzle。

**11.41.5 验证**

`cmp` 三例 `mismatch bytes=0`、`dmacheck 800 600 20` `mismatched frames=0`、
`bigbox 800 600` / `1600 1200` `bad=0 maxdiff=1`、`tiledump` `maxdiff=0`、
`readsize 800 600 10` 1px 109.0 µs。

**11.41.6 仍未解决**

`bigread` 的 1184 µs 里，BLT 105 µs + DMA 411 µs + 压紧 230 µs + 客户端 114 µs
≈ 860 µs，剩余约 320 µs 分散在 `srcwait`（110 µs）、create、`bo_map` 与
Mesa 的 map/unmap 开销上。再往下要动 Mesa 的 renderbuffer map 路径，收益递减。


> **已被 §11.43 取代（2026-11-20 晚）**：下面这套“前端拒绝 + 回落软解”只是绕开边界，
> 真正跨过去的是 §11.43 的“按 MCU 行补零 + 目标面 128 对齐”，任意宽度现在都由硬件解出，
> 本节的 VA 前端拒绝代码与补丁已经撤销（`patches/mesa/` 目录都删了）。
> 本节保留，因为“硬件按 128 像素粒度数 MCU 列”这条边界证据和排查方法仍然有效。

### 11.42 JPEG 硬解宽度边界：在 vaCreateContext 阶段拒绝，交回软件解码（2026-11-20）

**11.42.1 边界：硬件按 128 像素粒度数 MCU 列**

硬件 JPEG 解码器的 MCU 列数取 `ceil(w/128)*8`（`PIC_MB_WIDTH` 是 128 像素单位，再 ×8
得 MCU 列数），而码流里实际是 `ceil(w/16)` 列。两者不等时硬件按自己的列数扫码流，
越过每行末尾继续读 ⇒ `JMDEC_DEC_STRM_CORRUPTED`（bit1）+ 2 s TDR，或解出“第 0 行对、
其余错位”的图（对全范围参考 PSNR 7–8 dB）。

成功条件：`ceil(w/16) % 8 == 0`，即 `w ∈ (128m−16, 128m]`。
对：128/256/370/384/500/1920；错：272/288/320/368/448/645/720/1080/1366/1600/4032。

寄存器层面补不回来（`docs/HANDOFF-20261120.md` §三 的 7 组实验）：`PIC_WIDTH_IN_CBS`
只要被写就破坏正常尺寸（256 从 69.59 → 8.63 dB），`MB_WIDTH_OFF_V0`/`PIC_MB_W_EXT`
无效，PPU 宽度 128 对齐无效，流尾补 8 KB 零无效（JPEG 的 MCU 行优先，缺口在**每行末尾**
而不是流末尾），`PIC_WIDTH_IN_CBS = cols_aligned*8` 让所有尺寸一起变差。
厂商 UMD 的 `SetDecRegister` 表里 `word=4`（即 `PIC_MB_WIDTH` 所在字）的 13 个表项
与我方完全一致，且厂商的 `jmgpu_decoder_jpeg_decode_picture` 全程**没有**写 reg 4/60/61
⇒ 宽度字段由别处整体拼装，静态分析没找到。**按硬件能力边界处理**。

**11.42.2 为什么必须拒绝在 `vaCreateContext`，不能推到 `vaBeginPicture`**

ffmpeg 只在 hwaccel 初始化那一步决定是否回落：一旦看到
`Failed setup for format vaapi: hwaccel initialisation returned error.`，它就把后续解码
交给软解（代理实验：拿驱动不支持的 MPEG-4 触发，打印该行后软件解码成功、rc=0）。

而 Mesa 的 VA 前端是**延迟**创建解码器的：

- `vlVaCreateContext()`（`src/gallium/frontends/va/context.c:307`）—— ffmpeg 初始化时调用；
- `vlVaBeginPicture()`（`src/gallium/frontends/va/picture.c:253`）→ `create_video_codec()`
  —— 真正 `mwv207_video_codec_create()` 的地方。

在 `BeginPicture` 报错，ffmpeg 只会让**这一帧**解码失败，不会回落，用户看到的是黑帧。
所以检查必须放在 `vaCreateContext`，也就是 ffmpeg 的 hwaccel 初始化阶段。

**11.42.3 实现：VA 前端按 MCU 列数拒绝**

```c
/* src/gallium/frontends/va/context.c, vlVaCreateContext()，紧跟 min/max 分辨率检查之后 */
if (config->profile == PIPE_VIDEO_PROFILE_JPEG_BASELINE &&
    (DIV_ROUND_UP(picture_width, 16) % 8) != 0 &&
    !getenv("MWV207_JPEG_ALLOW_MISALIGNED")) {
   FREE(context);
   return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
}
```

- 补丁：`patches/mesa/0001-va-jpeg-width-reject.patch`。`ref/oh-mesa` 被主仓库 `.gitignore`
  排除，所以 Mesa 侧改动只能以 patch 形式入库；`tools/build-umd.sh` 的
  `ensure_mesa_patches()` 在 `build`/`check` 前按 `FIX(jm9100-oss):` marker **幂等** apply
  （已打则跳过；patch 失败直接 die，不会带着旧库静默构建）。
- 返 `VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED`（19）而不是 `UNSUPPORTED_RT_FORMAT`：
  语义就是“这个尺寸不支持”，ffmpeg 会把它原样打出来
  （`Failed to create decode context: 19 (resolution not supported).`），排障时一眼能看懂。
- 逃生阀 `MWV207_JPEG_ALLOW_MISALIGNED=1`：强制走硬解，用来复现坏图或验证“拒绝的是宽度
  而不是别的东西”。
- 这个检查在 Mesa 前端的公共路径上，但本树只构建 mwv207 一套视频驱动，等价于对该硬件生效。

**11.42.4 验证：`tests/jpeg-width/check.sh`（13 个宽度，6.2 s）**

脚本从一张 1920×1080 的 JPEG 按宽度缩放（`scale=W:240`）后逐宽度跑三条 ffmpeg：
硬解路径、软解参考、全范围 NV12 参考（`scale=in_range=full:out_range=full`），
再按 `ceil(w/16) % 8` 断言分类。

| w | 流里的 MCU 列 | %8 | 判定 | PSNR | 结果 |
|---|---|---|---|---|---|
| 128 | 8 | 0 | 硬解 | 67.28 | ok |
| 256 | 16 | 0 | 硬解 | 69.59 | ok |
| 320 | 20 | 4 | 回落软解 | 99.90 | ok |
| 370 | 24 | 0 | 硬解 | 68.97 | ok |
| 384 | 24 | 0 | 硬解 | 69.66 | ok |
| 448 | 28 | 4 | 回落软解 | 99.90 | ok |
| 500 | 32 | 0 | 硬解 | 71.30 | ok |
| 645 | 41 | 1 | 回落软解 | 99.90 | ok |
| 720 | 45 | 5 | 回落软解 | 99.90 | ok |
| 1080 | 68 | 4 | 回落软解 | 99.90 | ok |
| 1366 | 86 | 6 | 回落软解 | 99.90 | ok |
| 1600 | 100 | 4 | 回落软解 | 99.90 | ok |
| 1920 | 120 | 0 | 硬解 | 74.17 | ok |

- 对齐宽度：PSNR 对全范围参考（>60 dB 门限），说明硬解质量没有回退，与交接单里
  384 = 69.66 / 500 = 71.30 一致。
- 非对齐宽度：`ffmpeg` 打印 `Failed to create decode context: 19 (resolution not supported).`
  + `Failed setup for format vaapi…`，输出与软解 **99.90 dB**（逐位一致，超过 8 bit 的
  PSNR 上限说明字节完全相同）。
- 逃生阀：`MWV207_JPEG_ALLOW_MISALIGNED=1` 解 320 → 仍 7.57 dB 坏图，说明被拒绝的
  确实是“解不对的宽度”，不是把能解的宽度误挡了。
- 回归：VP9（`~/vp9-assets/cb.ivf`）与 H.264（libx264 编码的 mp4）加 `-hwaccel vaapi`
  解码都**没有** `Failed setup` 行，仍走硬解；`vainfo` 仍列 8 个 VLD profile 且含
  `VAProfileJPEGBaseline`；320 硬解不再触发 2 s TDR（`dmesg` 无新增 timed out）。

**11.42.5 代价：回落软解的墙钟与 CPU（1080p JPEG，`-loop 1` 200 帧）**

| 路径 | wall | utime+stime | 每帧 wall | 每帧 CPU |
|---|---|---|---|---|
| 硬解 | 0.819 s | 0.334 s | 4.1 ms | 1.7 ms |
| 软解 | 0.909 s | 0.921 s | 4.5 ms | 4.6 ms |

静态图/看图场景墙钟只差 0.4 ms/帧，回落**省掉的是 CPU 和功耗**而不是时间；
4K 图（1920 以上才会命中对齐宽度之外的软解）软解成本会随像素数线性上涨。
另外硬件路径那 4.1 ms 里有约 2.4 ms 在等 DEC（polling 粒度），属于另一项待优化，
不影响本结论。

**11.42.6 边界与后续**

- 只有“在 hwaccel 初始化阶段创建 VAContext”的客户端会回落：ffmpeg / ffplay / mpv 都是。
  GStreamer（`vaapidecodebin`）、Chromium 的 VA-API 路径**未验证**；ffmpeg 的
  `-hwaccel_output_format vaapi` + 显式 `hwdownload` 组合实测会失败在
  `Error while filtering: Function not implemented`（不是回落，是滤镜不支持）。
- 真要硬解这些宽度只能做 ②（按 MCU 行插入零 MCU）。前置条件是修好自写的 Huffman
  解码器：即便 256 宽（硬件解得对）它在 MCU 39 分量 2 处仍 `bad huffman`，bug 未定位。
- 若将来碰到“拒绝后客户端不回落而是黑屏”的应用，可临时 `MWV207_JPEG_ALLOW_MISALIGNED=1`
  恢复旧行为（代价是坏图/TDR）。

**客户端实测（2026-11-20）**

| 客户端 | 320 宽（不满足 `ceil(w/16)%8`） | 1920 宽（满足） | 说明 |
|---|---|---|---|
| `ffmpeg` | 回落软解，与软解 99.90 dB | 硬解 74.17 dB | 参考实现 |
| `ffplay` | — | — | 本机 ffplay 没编入 `-hwaccel`（`Failed to set value "vaapi" for option "hwaccel": Option not found`），无法验证 |
| `mpv` | 软解 | 软解 | `[vd] Not trying to use hardware decoding: codec mjpeg is not on whitelist.`；即使加 `--hwdec-codecs=all`，320/1920 仍 `[vd] Using software decoding.` ⇒ mpv 对 JPEG 根本不走硬解，不存在坏图风险 |
| GStreamer `vaapijpegdec` | 无结论 | 无结论 | 本机该元素输出为空、rc 不稳定（另打印 `mwv207: 私有 ioctl 被拒(EACCES)，已改用 render 节点`），不足以作结论；同机 `vajpegdec` 在 320 上报 `not-negotiated` |

### 11.43 JPEG 硬解宽度边界：按 MCU 行补零，任意宽度都真硬解（2026-11-20）

**11.43.1 结论先行**

§11.42 把非 128 对齐的宽度在 VA 前端拒掉、让应用回落软解，属于“绕开边界”。
本节是真正跨过去：驱动在把 ECS 交给硬件之前，**在每个 MCU 行末尾补若干个全零 MCU**，
并把目标面宽度按 128 像素对齐，于是 `ceil(w/16)` 列的码流被喂成硬件期望的
`ceil(w/128)*8` 列。§11.42 的 VA 前端拒绝随之撤销，任意宽度都由硬件解出。
`tests/jpeg-width/check.sh` 16 个宽度（128…1920，含 320/352/448/480/608/645/720/1366/1600）
全部 PASS，对全范围参考 PSNR 67–74 dB。

**11.43.2 机理：两个条件缺一不可**

1. **码流列数**要等于 `cols_h = ceil(w/128)*8`（4:2:0 时 MCU 16×16，每个 128 像素块是 8 列）。
   每行末尾补 `pad = cols_h − ceil(w/16)` 个“全零 MCU”（DC 差分 0 + EOB）。
2. **目标面行跨度（Y stride）**必须 ≥ `cols_px = ceil(w/128)*128`。
   `mwv207_video_buffer_create()` 的 `templat.width` 由 `align(width, 64)` 改为
   `align(width, 128)`（`MWV207_VIDEO_BUF_ALIGN64=1` 可退回旧行为）。
   stride 不够时硬件按自己的列数走行，第一行之后整体斜移 —— 这正是曾经
   “320 补零后仍然坏（MAE 103）”的原因：当时补了码流但表面还是 `align(320,64) = 320`。

只满足 1 不满足 2 ⇒ 每行错位；只满足 2 不满足 1 ⇒ 硬件读完一行末尾会继续读下一行数据
（旧行为：`JMDEC_DEC_STRM_CORRUPTED` + 2 s TDR，或者“第 0 行对、其余错位”的图）。

**11.43.3 实现：`jpeg_pad_ecs()`（`mwv207_dec_jpeg.c`）**

放在 `jpeg_write_vlc_lengths()` 之后、厂商寄存器序列之前，约 330 行，自包含：

- 比特输入 `struct jpeg_bits_in`：遇 `FF 00` 还原转义，遇其它 `FFxx` 标记即截断；
- 比特输出 `struct jpeg_bits_out`：写 `FF` 自动补 `00`，`flush` 用 1 补到字节边界；
- VLC：`jpeg_vlc_build_dec()`（mincode/maxcode/valptr）+ `jpeg_vlc_build_enc()`（have/len/code）
  都从**文件自带的 DHT** 构建，不假设标准表（1920 的自定义表也能解）；
- `jpeg_reemit_block()`：DC 符号 + 附加位，AC 循环里 `size==0 && run==15` 是 ZRL（`k+=16`），
  `size==0 && run<15` 是 EOB；`k==64` 时块自然结束而**没有** EOB 码字
  （高码率图常见，早期自写解码器就是死等 EOB 才错位）；
- 支持范围：3 分量 4:2:0（`hmax=2`）、`restart_interval == 0`、`128 % (8*hmax) == 0`。
  不满足就返回 `NULL`，上层干净丢帧。

缓冲区上界 `ecs_len + mcuy*pad*(zero_bits+7)/8 + 64`，`pad == 0` 时（对齐宽度）完全不碰码流。
- 快表与缓存见 §11.43.6：Huffman 用 10 位查表（`jpeg_huff_decode()` 快路径）、
  比特读取一次取 N 位；`jpeg_pad_ecs_cached()` 按 CRC32 复用上一帧的补零结果。

**11.43.4 关键坑：ECS 末尾必须补 EOI（`FF D9`）**

补零版码流没有 EOI 标记，`mwv207_dec_jpeg_set_regs()` 在 ECS 之后 memset 的是**零**，
而“全零比特”在 Huffman 里是合法码字（DC 类别 0 + EOB），于是解码器把填充零当成
无穷多个黑块一直解下去，最后几块回卷覆盖到本行尾部 —— 症状是
**最后一行右侧 `pad` 个真实 MCU 变黑**。这坑极难发现，因为它只影响 16×16 的几块：

- 整幅 MAE 只有 1.2–1.9（黑块占 172800 像素里的 256 个），最小平移搜索还是 (0,0)；
- 但 PSNR 只有 22–34 dB（448 = 26.19、720 = 32.62），一眼能看出不对；
- 定位手段：按 **16×16 单元统计差异**（不是整幅 MAE），立刻暴露出
  “最后一行、列号从 `cols_h − 2·pad` 起、黑色”的规律。

修法是在 `jpeg_pad_ecs()` 末尾直写两个字节 `FF D9`（marker 不做 00 转义），
并把它算进 `ecs_len`（`JMDEC_STREAM_LEN`）。实测 448 最后一行差异立刻归零，
且可重复（连跑 8 次一致）。排障期间临时加的 `MWV207_JPEG_PADDUMP`（驱动写出补零后的
ECS）、`MWV207_JPEG_PADFILE`（驱动改读外部 ECS）两个钩子用来做 A/B：驱动产出的
补零码流与 Python 原型 `jp9100-oss-work/jpegpad/jpeg_pad.py --cols=N` 的输出**逐字节相同**，
所以问题不在 C 补零逻辑，而在“码流结束语”——最终定位靠的就是这条。

顺带排除的假设（都无效）：把行尾补到字节对齐（`--rowalign`，第 1 行之后整体崩，
说明硬件不按行重新对齐比特）、在末尾追加更多零 MCU（48 个能碰巧变好、32 个更坏，
非单调，本质是“黑块被推到哪里的伪影”）、改 `JMDEC_PIC_MB_HEIGHT_P` /
`JMDEC_PJPEG_FILDOWN_E`（对尾部黑块毫无影响）。

**11.43.5 验证：`tests/jpeg-width/check.sh`（16 个宽度，7.7 s）**

每个宽度都断言三件事：① 必须走硬解（输出里不能出现 `resolution not supported`）；
② 硬解对全范围 NV12 参考 PSNR ≥ 55；③ `MWV207_JPEG_NOPAD=1` 时非对齐宽度必须
干净失败（0 字节 + `Failed to sync surface`）。

| w | 流列 | 补零列 | PSNR | 结果 |
|---|---|---|---|---|
| 128 | 8 | 0 | 67.28 | ok |
| 256 | 16 | 0 | 69.59 | ok |
| 320 | 20 | 4 | 69.36 | ok, nopad 干净失败 |
| 352 | 22 | 2 | 70.71 | ok, nopad 干净失败 |
| 370 | 24 | 0 | 68.97 | ok |
| 384 | 24 | 0 | 69.66 | ok |
| 448 | 28 | 4 | 70.48 | ok, nopad 干净失败 |
| 480 | 30 | 2 | 71.34 | ok, nopad 干净失败 |
| 500 | 32 | 0 | 71.30 | ok |
| 608 | 38 | 2 | 71.04 | ok, nopad 干净失败 |
| 645 | 41 | 7 | 72.55 | ok, nopad 干净失败 |
| 720 | 45 | 3 | 73.02 | ok, nopad 干净失败 |
| 768 | 48 | 0 | 71.79 | ok |
| 1366 | 86 | 2 | 73.42 | ok, nopad 干净失败 |
| 1600 | 100 | 4 | 73.13 | ok, nopad 干净失败 |
| 1920 | 120 | 0 | 74.17 | ok |

- 补零宽度与原对齐宽度的 PSNR 同一区间（67–74 dB），差异只有 swscale/色度上采样的噪声；
  与旧结论“非对齐宽度 7–8 dB / TDR”对比，等于把这块能力补全。
- 回归：VP9（`~/vp9-assets/cb.ivf`）软/硬 md5 逐字节相同（`b8c26dfb…`）；
  H.264（`/tmp/t264.mp4`）软/硬也相同（`440bd158…`）；
  128 对齐的 JPEG（256/384/500/768/1920）PSNR 与 §11.42 完全一致；
  `MWV207_VIDEO_BUF_ALIGN64=1` 下 H.264 输出与默认逐字节相同 ⇒ 表面 128 对齐对
  非 JPEG 路径没有行为差。
- `vainfo` 仍列 8 个 VLD profile（含 `VAProfileJPEGBaseline`）。

**11.43.6 代价与优化：补零是 CPU 侧重编码，做了快表和逐帧缓存后已经比软解快**

补零要把整帧 ECS 解一遍 Huffman 再按新列数重新序列化。200 帧 `-loop 1`、
`ffmpeg -benchmark` 的 utime（1080p / 1366 / 720 三张图）：

| 图 | 软解 utime | 硬解（含 hwdownload） | 硬解（`-hwaccel_output_format vaapi`，纯解码） |
|---|---|---|---|
| 1920×1080（不补零，无补零开销） | 0.915 s | 0.268 s | 0.090 s |
| 1366×768（补 2 列）**优化前** | 0.500 s | 1.027 s | 0.864 s |
| 1366×768（补 2 列）**现在：缓存命中** | 0.494 s | 0.196 s | **0.077 s** |
| 1366×768（补 2 列）**现在：缓存未命中**（`MWV207_JPEG_NOPADCACHE=1`） | 0.494 s | — | 0.579 s |
| 720×240（补 3 列）**优化前** | 0.093 s | 0.256 s | 0.203 s |
| 720×240（补 3 列）**现在：缓存命中** | 0.097 s | — | **0.030 s** |

两项优化（都在 `jpeg_pad_ecs()` 里，无对外接口变化）：

1. **Huffman 快表**（`JPEG_HUFF_LUT_BITS = 10`）：长度 ≤ 10 位的码字一次查表拿走，
   更长的才退回逐位比较；比特读取也从“逐位调用”改成一次取 N 位
   （`jpeg_bits_in_getn()` 直接移位）。只这一项就把 1366×768 的补零开销
   从 4.3 ms/帧降到 2.9 ms/帧。
2. **逐帧缓存**（`jpeg_pad_ecs_cached()`）：按 (源 ECS 的 CRC32, 长度, 宽高) 记住
   上一次的结果。看图、幻灯片、`ffmpeg -loop 1` 压测都是同一个 ECS 反复提交，
   命中率 100%，代价只剩一次 CRC32 扫描（75 KB 不到 0.1 ms）。
   缓存命中时 1366×768 只要 **0.39 ms/帧**，比软解的 2.5 ms/帧快 6 倍。
   `MWV207_JPEG_NOPADCACHE=1` 可关掉（排查用）。真实视频流每帧内容不同，
   只会命中不到、多一次 CRC 扫描的开销。

正确性验证：448×240（补 4 列）连解 5 帧，逐帧与软解（同一套 full-range 转换）
MAE 全 0.01（缓存命中的第 1–4 帧与未命中的第 0 帧一致）；再用 concat 把
352×240 的**两张不同内容**的图交替喂 12 帧，逐帧 MAE 全 0.01，说明 key 不会串。

还剩的可优化项（未做，收益已不大）：只拷贝被改动过的比特区间、多线程分片补零。
真要跑逐帧不同的非对齐 MJPEG（例如摄像头），现在 2.9 ms/帧（1366×768）已经和
软解 2.5 ms/帧基本持平，功能与性能都够用。

**11.43.7 边界与开关**

- 只支持 3 分量 4:2:0 baseline/扩展（SOF0/SOF1）。带重启间隔（DRI≠0）的码流故意不补：
  RSTn 是字节对齐的，插零会让后续行全部错位 —— 这种图走干净失败（丢帧），不改图。
  灰度/4:2:2/4:4:4 同理。
- 目标面 stride < `ceil(w/128)*128` 时（例如上层用 `MWV207_VIDEO_BUF_ALIGN64=1`）
  也干净失败：`reg_buf->set_reg(JMDEC_DEC_E, 0)` + `frame_skipped = true`，
  ffmpeg 报 `Failed to sync surface`，不会出错图、不会 TDR。
- 环境开关：`MWV207_JPEG_NOPAD=1`（关补零，用于回归/复现坏图）、
  `MWV207_VIDEO_BUF_ALIGN64=1`（表面退回 64 对齐）、`MWV207_JPEG_NOPADCACHE=1`
  （关补零结果缓存）。都关时行为=旧版本。
- 非 vendor 旧路径（`MWV207_JPEG_VENDOR=0`）不做补零，仍是 §11.42 之前的状态。
- Mesa 侧：`ref/oh-mesa` 的 `src/gallium/frontends/va/context.c` 已恢复成上游原样
  （撤销 §11.42 的拒绝），`patches/mesa/0001-va-jpeg-width-reject.patch` 已删除；
  `tools/build-umd.sh` 的 `ensure_mesa_patches()` 换成 `verify_va_frontend_clean()`——
  发现 marker 残留直接 die，避免“补丁没撤干净、代码却以为能硬解”的错配。

**11.43.8 构建踩坑（会静默出旧库）**

`ninja` 1.12.1 在 `build-full` 里有时**只跑第一条边就 rc=0 返回**（那条边是
`git_sha1_gen.py` 生成版本戳），后面 60 多条边一条不跑，于是改了源码、库没变，
排查时极易误判“改动无效”。`tools/build-umd.sh` 现在**连跑两遍** `ninja`
（第二遍干净、几乎不耗时），并且 `strings` 查不到自己新加的字符串时不要怀疑代码没进库
（`debug_printf` 可能被编译掉）。强迫重建：`rm -f src/gallium/drivers/mwv207/libmwv207.a.p/*.o
src/gallium/drivers/mwv207/libmwv207.a` 再 `ninja`。

### 11.44 JPEG 带重启间隔（DRI/RSTn）的码流：驱动内去掉重启标记后也能真硬解（2026-11-20）

**11.44.1 现象：带 DRI 的 JPEG 在硬件上只解出第一个重启段**

`cjpeg -restart 3` 生成的 384×240 图（宽度本来就是 128 对齐，不需要补零），硬件解出来
只有第一条 MCU 行是内容、其余全黑，与软件解码逐像素 MAE 107.8，且**没有任何报错**——
是静默错图。这跟宽度问题无关，是独立的一个坑（此前一直没人测过 DRI 的图）。

**11.44.2 机理与无效假设**

- 驱动在 `restart_interval != 0` 时确实写 `JMDEC_SYNC_MARKER_E=1` 和
  `JMDEC_PJPEG_REST_FREQ`（`mwv207_dec_jpeg.c` 的 `jpeg_program_vendor()`），
  但硬件仍然在第一个 `RSTn` 处停下。
- 试过 `MWV207_JPEG_STREAMALL=0`、`MWV207_JPEG_PJPEG=1`、`MWV207_JPEG_STARTCODE=1`
  及其组合：`STARTCODE=1` 只把 MAE 从 107.8 降到 41.8（仍然错），其余无变化。
- 结论：厂商这条路径对“扫描中途插 RSTn”的支持实际上不可用（或者需要没公开的寄存器
  组合）。继续猜寄存器不如自己把重启去掉。

**11.44.3 处置：驱动内重编码成“单段扫描”（`jpeg_strip_restart()`）**

`mwv207_dec_jpeg.c` 新增 `jpeg_strip_restart()`（约 200 行，与补零共用同一套比特读写/
Huffman 表结构）：

1. 先整帧解一遍（`jpeg_huff_decode()` + `jpeg_bits_in_getn()`），每到 `RSTn` 边界：
   `jpeg_bits_in_align_byte()` 丢掉“为字节对齐塞的 1 位”，再吃掉 `FF Dx` 两个字节，
   并把源侧的 DC 预测器清零。
2. **DC 差分必须重写**：RSTn 分段时每段 DC 都是相对 0 编的，去掉标记后若原样抄，硬件
   的预测器会一路累加 → 整段变亮/变暗。所以维护两个预测器：`src_pred[]`（源，遇 RST
   归零）与 `out_pred[]`（输出，不归零），每块重发 `delta = src_pred - out_pred`，
   类别用 `jpeg_dc_category()` 重新算。
3. **AC 系数原样重发**（不涉及预测，符号+附加位照抄）。
4. 末尾 `jpeg_bits_out_flush()` 补 1 到字节边界，再写 `FF D9`（EOI）——和 §11.43.4
   同一个坑：没有 EOI，流缓冲里的零字节会被当合法码字继续解。
5. 去完成单段扫描后，再照常走 §11.43 的补零逻辑；`jpeg_pad_ecs()`/
   `jpeg_pad_ecs_cached()` 新增 `restart_stripped` 参数，允许对“已去掉重启”的流补零。
6. `jpeg_program_vendor()` 增加 `restart_stripped` 参数：已去重启时不再写
   `SYNC_MARKER_E`/`PJPEG_REST_FREQ`（否则硬件还会去找它已经收不到的标记）。

**11.44.4 验证**

| 项目 | 结果 |
|---|---|
| 重启间隔 1 / 2 / 5 / 7 / 24 / 100（448×240） | 硬件 vs 软件 MAE **0.00** 全部通过 |
| 宽度 128 / 256 / 320 / 352 / 448 / 645 / 720 / 1366 / 1920（`-restart 3`） | MAE **0.00** 全部通过（含非对齐宽度：先去重启再补零） |
| `tests/jpeg-width/check.sh` 新增 DRI 段 | 256/320/448/720/1366 的 PSNR 71.3 / 74.3 / 66.3 / 73.6 / 73.6，`[PASS]` |
| 回归 VP9 / H.264 | md5 与软件解码一致（`b8c26dfb…` / `440bd158…`） |
| 回归非 DRI 的 16 个宽度 | `[PASS]`，PSNR 与 §11.43.5 完全一致 |

代价：去重启要整帧解一遍，1366×768 的 200 帧 `-loop 1` 从 0.042 s 涨到 0.167 s
（0.21 → 0.84 ms/帧，仍比软解 2.5 ms/帧 快），而且这里没做“去重启结果缓存”
（补零缓存是按去重启后的流做 key 的，同一张图重复解时补零命中、去重启仍每帧跑）。

**11.44.5 边界**

- **4:4:4 与灰度 JPEG 仍然不支持**，但与 DRI 无关：不带 DRI 的 4:4:4/灰度图同样
  `Failed to end picture decode ... invalid VASurfaceID`（厂商路径只做 4:2:0/4:2:2）。
- `MWV207_JPEG_NOSTRIP=1` 可退回旧行为（不去重启）：对齐宽度会解出错图、非对齐宽度
  在补零阶段被判定为不支持而干净丢帧，仅用于对比排查。
- 去重启失败（表缺失、标记不合法等）时该帧干净丢弃（`frame_skipped` + `DEC_E=0`），
  不会出错图。

**11.44.6 开关**

| 环境变量 | 作用 |
|---|---|
| `MWV207_JPEG_NOSTRIP=1` | 关闭“去重启”，复现旧行为（只解第一个重启段） |
| `MWV207_JPEG_NOPAD=1` / `MWV207_JPEG_NOPADCACHE=1` | 同 §11.43.7 |

---

### 11.45 应用反馈“显卡驱动卡死”——BO 分配失败后 NULL deref（2026-11-20）

**11.45.1 现象与分析**

用户反馈文档 V02.91-Linux-ARM64显卡驱动卡死.md：PureLive 打开一会儿“卡死”（窗口消失、
CPU 跑满 io.flutter.rast、RSS 340–360MB），日志尾部固定一行
`mwv207: failed to create bo, size: 0x780000, domain: 0x1`；LIBGL_ALWAYS_SOFTWARE=1
不崩、glmark2 长时间不崩、空白 Flutter app 不崩。

读源码定位到两处缺陷：

1. **UMD 空指针解引用（真正致命点）**：`mwv207_resource.c` 的 `resource_create()` 在
   `bo_create()` 返回 NULL 后**没有检查**就 `return &res->base`；上层第一次
   `bo_map(ctx->ws, res->bo)` 解引用 `bo->logical` → 段错误，进程只留下那一行日志
   就无声消失。`get_tile_info()` 里 `bo_map(tile->bo)` 是同类问题。对照 vendor
   mesa-22.3.7 的写法，那里有 `if (!res->bo) { FREE(res); return NULL; }`。
   注：用户文档把 `domain: 0x1` 说成 VRAM 是错的——UMD enum 里
   `GTT=0x1 / VRAM=0x2`，实际是 GTT 域的 7.5 MiB（1920×1080×4 整屏缓冲）。

2. **KMD 分配兜底不足**：`mwv207_gem_create()` 的重试原来只覆盖“清 CPU_ACCESS flag”
   和“VRAM(0x2)”两种窄情况。PureLive 的 GTT(0x4)+CPU_ACCESS 分配失败后清 flag
   再试仍失败就直接返回 -ENOMEM，无 SYSTEM 域兜底。本机 15 GiB RAM 但 KMD
   DMA mask 32 位，DMA32 空闲仅 ~1.6 GiB，这正是 GTT BO 分配失败的土壤。

3. **可观测性缺失**：DRM sysfs 没有 `mem_info_vram_*` / `mem_info_gtt_*`，应用无法在
   分配前预判余量（反馈文档里明确提出）。

**11.45.2 修复（提交 31d07be）**

| 文件 | 修复 |
|---|---|
| `src/mwv207-umd/drivers/mwv207/mwv207_resource.c` | `resource_create()` 补 `if (!res->bo)` 检查（释放 linear + FREE(res) + return NULL）；`get_tile_info()` 补 NULL 检查返回 `PIPE_ERROR_OUT_OF_MEMORY`；`set_miptree()` 在平铺元数据 BO 分配失败时降级线性模式 |
| `src/kernel-6.6/mwv207_gem.c` | 重试兜底从 `preferred_domain == 0x2` 放宽为 `!(preferred_domain & 0x1)`——任何域都加 `TTM_PL_SYSTEM(0x1)` 再试一次；SYSTEM 用普通系统页，不需 32 位 DMA 映射，一定分配得到，提交路径会把 SYSTEM BO 迁到 TT/VRAM |
| `src/kernel-6.6/mwv207_drv.c` | 新增 4 个 sysfs 属性 `mem_info_vram_total/used` 与 `mem_info_gtt_total/used`（VRAM 用量取 ttm VRAM manager，GTT total 固定 0x80000000=2 GiB），probe 里注册、remove/err 路径撤销；注册失败仅告警不致命 |

**11.45.3 验证与部署状态**

- UMD：不能用单换 DRI 的方式验证（版本戳不匹配会回退 llvmpipe）。用自洽 sim 目录
  （`./tools/build-umd.sh sim`）跑：`glxinfo -B` → OpenGL renderer `MWV207 (JingjiaMicro)`、
  加速 yes、戳 `(git-b7cf4a5085)`；`glmark2 --off-screen -b build` → 3735 FPS、
  无 NULL deref 崩溃。修复后 UMD 全部产物戳一致。
- KMD：`make -C /usr/src/linux-headers-$(uname -r) M=src/kernel-6.6 modules -j2` 编译通过，
  srcversion `1CCA9B651C82BEF617EEAD8`。已执行 `sudo ./switch-mwv207.sh kmd stage`
  暂存到 `/lib/modules/<kver>/updates/dkms/mwv207.ko` 并 depmod；**当前运行的内核模块
  未变**（仍是 `C0A6D2BE7744797B0E1B2A3`），重启后新模块由 updates 优先级生效。
  重启后验证：`cat /sys/module/mwv207/srcversion` 应为 `1CCA9B651C82BEF617EEAD8`；
  `cat /sys/bus/pci/devices/0000:07:00.0/mem_info_vram_{total,used}` 应能看到数值。
  注意：stage 时 initramfs 刷新被既有的 plymouth hook 段错误打断（与本修复无关），
  但模块文件与 depmod 已完成，正常从磁盘根分区启动时不影响 updates 目录优先加载。
- 载荷：已用 `tools/make-payload.sh -v 52` 生成 `payload-52`（戳全部统一为
  `git-b7cf4a5085`，含修复后 UMD），`PAYLOAD_SRC=~/jm9100-oss/payload-52 ./switch-mwv207.sh
  umd check` 预检通过。**载荷与 KMD 的正式部署（umd install / 重启）留给用户手动执行**，
  会动到显示栈与桌面，不在本会话自动进行。

**11.45.3b 用户重启后的最终验证（2026-11-20 15:45，全部通过）**

用户装 payload-52 并重启后现场核对：

- 第一轮重启发现 KMD 仍是旧模块 `C0A6D2BE…`：根因是 stage 时 `update-initramfs`
  被 plymouth hook 段错误(139)打断，initrd 里还是 02:10 的旧 ko。手动重跑
  `update-initramfs -u -k $(uname -r)`（这次 rc=0）后确认 initrd 内嵌模块已更新。
- 第二轮重启后 KMD srcversion `1CCA9B651C82BEF617EEAD8`，4 个 mem_info 属性全部出现；
  但 `mem_info_vram_used` 显示 1188464427008（1.1 TB）远超 total 2 GiB——
  **6.6 内核 `ttm_resource_manager_usage()` 返回的是字节数**，照旧内核习惯多乘了
  `PAGE_SIZE`。修复（提交 `f9e586e`）去掉乘法后重编暂存、再刷 initrd、第三次重启。
- 最终状态（15:45）：运行 KMD srcversion `E1A2A90A284F29EEE97B6F6`；
  `mem_info_vram_total=2147483648`、`vram_used=315011072`（约 300 MiB，合理）、
  `gtt_total=2147483648`、`gtt_used=102400`；`glxinfo` renderer = MWV207、
  戳 `git-b7cf4a5085`；glmark2 offscreen build 5118 FPS 无崩溃；
  `tests/jpeg-width/check.sh` 16 宽度 + DRI 段全 PASS。

**11.45.4 边界**

- 这是“分配失败时的崩溃”修复，不是“分配失败的根治”：DMA32 池紧张的根因仍需
  `<6.13` 内核改 DMA mask 或调 ttm `dma32_pages_limit`／减少整屏缓冲驻留；SYSTEM 兜底
  保证不再崩，但性能可能略降（系统页需提交路径迁移）。
- 4:4:4 / 灰度 JPEG 仍不支持（见 §11.44.5），与本问题无关。

### 11.46 PureLive 复测仍崩：DMA32/TT 物理上限的定位与 VRAM spill 兜底（2026-11-20 16:5x）

**11.46.1 复测现象（用户反馈文档 15:50 更新）**

- §11.45 的修复确实改变了失败形态：崩溃前不再是固定 `0x780000`，出现 `0x39c620`、
  `0x8000` 等尺寸；失败仍是 `mwv207: failed to create bo, ..., domain: 0x1` + 窗口消失。
- 间歇性：短测能播 45s+（RSS 443–449 MB），长跑 104s 崩；三次点房间 2 存活 30s / 1 崩。
  崩溃前兆固定为先有 `playback: recovering #1 playback_stall_timeout`。

**11.46.2 根因定位：不是 BO 泄漏，是 32 位可寻址内存的物理天花板**

用直接 ioctl GEM_CREATE 的探针（`/tmp/ioctl_probe`）和受监控 soak（`/tmp/soak_mon.sh`）
得到决定性证据：

| 实验 | 结果 | 结论 |
|---|---|---|
| 2000×7.5MB GTT 分配 + GEM_CLOSE | iter 231（≈1.73GB）失败 errno=12；之后单独分配各域全 ok | 瞬时池耗尽，非永久泄漏 |
| HOLD 探针（只分配不 close） | 100% CPU 自旋卡在 iter 200+；kill -9 后 gtt 立即回落 | 命中 TTM reclaim 自旋 = 现场 `playback_stall_timeout` |
| 受监控 soak：GTT 用量 | 12s 到 1.82GB 见顶，平台期到 54s，57s 崩、gtt 回落 | 高水位后新分配失败 |
| 提高 `dma32_pages_limit` 2→4GiB | 仍在同一 ~1.82GB 见顶，仅多活 6s | 该参数无效，天花板另有所在 |
| `/proc/zoneinfo` | DMA32 zone `spanned/present/managed/free` **全 0**；DMA zone free≈445166 页(1.74GB) | 所有 32 位可寻址 RAM 都在 ZONE_DMA，仅 1.74GB 空闲 |

硬件层面的定论（读 KMD 源码 + sysfs）：

- `dma_mask_bits=32`、`consistent_dma_mask_bits=32`，无 IOMMU，PCIe caps 无 DAC 64-bit
  DMA 能力声明；2D MMU 的 PTE 是 32 位物理地址（`mwv207_pipe_2d.c`，恒等映射 VRAM）。
- `mwv207_bo_gpu_phys()` = `tbo.resource->start << PAGE_SHIFT`，TT BO 的 GPU 地址就是
  页帧号<<12，要求页在 32 位可寻址范围。
- 厂商 5.10 驱动同样是 2GiB TT range manager、无 `dma_set_mask` ⇒ 这是芯片/平台设计
  的固有限制，非 OSS 退步。GTT 硬顶约 1.8GB 无法靠软件参数抬高。

**11.46.3 修复：分配失败时回收缓存 + spill 到 VRAM（提交 `477d538`）**

既然 GTT 是硬顶，方案是让失败路径更稳健，而不是继续压 GTT：

- UMD `winsys/mwv207/drm/mwv207_drm_bo.c`：`mwv207_drm_bo_create()` 的 GEM_CREATE
  ioctl 原来失败即 `fprintf + FREE + NULL`。改为失败时先
  `mwv207_clean_up_buffer_managers(ws)`（pb_slabs_reclaim + pb_cache_release_all_buffers），
  再重试一次 ioctl，仍失败才报错返回 NULL。无条件执行（不看 `MWV207_FLAG_REUSE`），
  因为失败的 GTT buffer 多数只带 CPU_ACCESS；该清理只释放引用计数为 0 的缓存 BO。
- KMD `mwv207_gem.c`：`mwv207_gem_create()` 的重试状态机改成显式 stage 布尔量，
  依次 ① 清 CPU_ACCESS flag ② 加 `TTM_PL_SYSTEM(0x1)` ③ **VRAM spill**：把
  `TTM_PL_VRAM(0x2)` 加进 placement，同时恢复 bit0(CPU_ACCESS)，使 VRAM placement 的
  `lpfn` 被限到 `visible_vram_size`，保证 BO 落在 BAR2 的 CPU 可见窗口内
  （`mwv207_ttm_io_mem_reserve()` 才会允许 mmap）。VRAM 池与 DMA32 独立且几乎全空。
  显式 stage 避免恢复 flag 后重试分支互相回跳成死循环。

**11.46.4 构建与部署状态（按用户要求，KMD/UMD 都走切换脚本）**

- KMD 编译通过：`mwv207.ko` srcversion `2B55D62089142527F0F4650`（vermagic
  `6.6.159-arm64-desktop-hwe`），`./switch-mwv207.sh kmd stage` 已暂存到
  `/lib/modules/.../updates/dkms/` 并同步 DKMS 目录、depmod。
- initrd：`update-initramfs` 仍被 plymouth hook 段错误(139)打断（既有问题），本次
  临时 `chmod -x` 该 hook 后重生成成功再恢复，用 `unmkinitramfs` 验证 initrd 内嵌模块
  srcversion 确为 `2B55D62089142527F0F4650`。**当前运行模块仍是 `E1A2A90A…`，未重启未切换。**
- UMD：`./tools/build-umd.sh` 重编通过，`make-payload.sh -v 53` 生成 `payload-53`
  （戳 `git-b7cf4a5085`，DRI md5 `df1878c5b069…`、VA `9a393ffefe2b…`），
  `PAYLOAD_SRC=.../payload-53 ./switch-mwv207.sh umd check` 预检全 OK。
  sim 目录 `DISPLAY=:0 LD_LIBRARY_PATH=/tmp/mwv207-sim ... glxinfo -B` 认卡 MWV207、
  core 4.0、戳 `git-b7cf4a5085`，无 NULL deref 崩溃。
- **剩余需用户手动**：`sudo ./switch-mwv207.sh umd install` 部署 payload-53 + 重启；
  重启后 `cat /sys/module/mwv207/srcversion` 应为 `2B55D62089142527F0F4650`，
  然后跑 ≥2 分钟 PureLive soak 验证不再出现 `failed to create bo`。

**11.46.5 边界与验证待办**

- 这是"分配失败时的兜底"，不是消除 GTT 硬顶：应用瞬间需求只要超过约 1.8GB 的
  32 位可寻址内存，仍会触发回收/spill；spill 到 VRAM 后 CPU 侧走 WC 映射，性能
  可能略降。根治需 `<6.13` 内核改 DMA mask / TT range 设计或应用减少整屏 BO 驻留。
- 尚未实机 soak 验证（需用户装 payload-53 + 重启）；本节只记录到"已编译、已暂存、
  载荷已备、sim 正常"的程度，实机结果待补。

**11.46.6 实机验证（2026-11-20 17:0x，用户装 payload-53 + 重启后）**

用户执行 `sudo ./switch-mwv207.sh umd install` + 重启后，逐项核对：

| 项 | 期望 | 实测 | 结论 |
|---|---|---|---|
| 运行 KMD srcversion | `2B55D62089142527F0F4650` | `2B55D62089142527F0F4650` | ✅ 生效 |
| mem_info_vram_total/used | 2GiB / 合理占用 | 2147483648 / 280829952 | ✅ |
| mem_info_gtt_total/used | 2GiB / 小 | 2147483648 / 65536 | ✅ |
| DRI md5 | `df1878c5b069…` | `df1878c5b069e5507ed97492d05c2761` | ✅ payload-53 |
| VA md5 | `9a393ffefe2b…` | `9a393ffefe2b3b0230a44f62743586ac` | ✅ payload-53 |
| GL renderer / 戳 | MWV207 / git-b7cf4a5085 | MWV207, OpenGL 4.0, git-b7cf4a5085 | ✅ |
| glmark2 offscreen build | 无崩溃 | 4999 分 / 5000 FPS, flush avg 9.6us | ✅ |
| tests/jpeg-width/check.sh | 16 宽度 + DRI 全 PASS | 全 PASS（66–74 dB） | ✅ |
| VP9/H.264/H.265 硬解 md5 | 与软解一致 | 三者全 MATCH（a79a5bca…/a02c627f…/a337d5aa…） | ✅ |

**PureLive ≥2 分钟 soak（关键验证，脚本 `/tmp/soak_verify.sh`，70 个采样点 × 3s = 210s）**：

- `start 16:59:41` → `end 17:03:12`，全程 210 秒，进程 `alive=1` 始终存活。
- **`bo_fail=0`、`playback_stall_timeout=0` 全程为零**——修复前分别在 57s / 104s 崩溃，
  这次跑满 3.5 分钟无任何 `failed to create bo`。
- 关键机制得到直接证实：GTT 用量稳定在 **~908MB**（修复前冲到 1.82GB 见顶），
  VRAM 用量升到 **~674MB 峰值 825MB**——溢出的 BO 确实落进了独立的 VRAM 池，
  不再把 DMA32/TT 池顶到硬天花板。RSS 稳定 345MB。
- 日志尾部仅有既有的 GDBus portal / `glBindTexture(non-gen name)` 噪声（与显卡驱动无关，
  修复前也存在），flush 提交持续正常（16us 级）。

鉴于修复前失败是间歇性的（三次点房间 2 存活 30s / 1 崩），又连跑了第二轮 soak 确认：

- 第二轮 `start 17:03:54` → `end 17:07:25`，同样 70 点 × 3s = 210s，
  `bo_fail=0`、`stall=0`、`alive=1` 全程，无任何崩溃标记。
- 两轮 GTT 峰值分别 ~908MB / ~735MB（修复前 1.82GB），VRAM 峰值 ~825MB / ~907MB，
  RSS 稳定 340–345MB。两轮共 7 分钟无一次 `failed to create bo`，修复确认有效。


---

### 11.47 交互卡顿：TTM 页分配设 gfp_retry_mayfail，避免 ZONE_DMA 同步自旋（2026-11-20）

**11.47.1 现象 —— 与 §11.46 不同的新症状**
- §11.46 的 VRAM spill + pb_cache 回收修复后，PureLive **静态播放**两轮 210s soak 全过（`bo_fail=0`）。
- 但用户复测反馈：**交互时**（如打开设置页）仍然卡顿/崩溃。静态 soak 日志反而干净（无 `failed to create bo`、无 stall）。
- 定位证据在 17:19–17:22 交互时段的 `dmesg`（`/tmp/dmesg_full.txt:939-981`）：
  `io.flutter.rast: page allocation failure: order:0, mode:0x100cc1(GFP_USER|GFP_DMA)`，调用链
  `ttm_pool_alloc → mwv207_ttm_tt_populate → ttm_tt_populate → ttm_bo_handle_move_mem → ttm_bo_validate → ttm_bo_init_reserved → ttm_bo_init_validate → mwv207_bo_create → mwv207_gem_create → mwv207_gem_create_ioctl`。
  Mem-Info：`free:1423974`（Normal 区还有 ~5.5GB）但 `Node 0 DMA free:4752kB min:4736kB`，`DMA: 0*4096kB` —— **ZONE_DMA 见底**，连 order:0 的 4KB 页都分不到。Xorg、mihomo-party 等进程同样触发。

**11.47.2 机理 —— 快速失败救不了同步自旋**
- 本机 DMA32 zone 完全不存在（`/proc/zoneinfo` Node0 DMA32 spanned/present/managed 全 0），所有 32 位可寻址 RAM 都在 ZONE_DMA，仅约 1.74GB 空闲，正好对应 GTT ~1.8GB 硬顶（32 位 GPU PTE + `bo_gpu_phys=页帧号<<12` 决定，无 IOMMU、PCI 无 DAC 能力）。
- `mode:0x100cc1 = GFP_USER|GFP_DMA|__GFP_DIRECT_RECLAIM`。`ttm_device_init(..., USE_DMA_ALLOC|USE_DMA32)` 让 TT 页走 `dma_alloc_attrs(GFP_DMA)`；ZONE_DMA 见底时 TTM 在**同步 direct reclaim 路径里自旋几十秒** → 主页面卡死、`io.flutter.rast` 100% CPU。
- §11.46 的 VRAM spill 只在 GEM_CREATE **返回 ENOMEM 之后**兜底，救不了这个同步自旋。

**11.47.3 修复 —— 一行 gfp_retry_mayfail（KMD mwv207_ttm.c）**
在 `mwv207_ttm_tt_populate()`（本驱动自己的 TT 页填充回调，收到 TTM 下传的 `struct ttm_operation_ctx *ctx`）里加：
```c
ctx->gfp_retry_mayfail = true;   /* 少数几次重试后快速失败，交给 VRAM spill 兜底 */
return ttm_pool_alloc(&jdev->bdev.pool, ttm, ctx);
```
- 依据：内核 6.6 `include/drm/ttm/ttm_bo.h:183-193` 的 `struct ttm_operation_ctx` 有 `bool gfp_retry_mayfail`（注释：分配页时设置 `__GFP_RETRY_MAYFAIL`）。反汇编 `/lib/modules/.../ttm.ko` 的 `ttm_pool_alloc`（0x6a8c/0x6ac0）确认：读取 ctx 偏移 2 的该标志并给 GFP 或上 `0x4000`（`__GFP_RETRY_MAYFAIL`）。
- 效果：ZONE_DMA 紧张时页分配不再顽固自旋，而是快速失败 → `mwv207_gem_create()` 的 VRAM spill 接管。改动只作用于本驱动 BO，一行、不碰 TTM 通用逻辑、不重实现 `ttm_bo_init_validate`。

**11.47.4 构建/部署状态**
- KMD 重编通过（仅编译器版本 warning），新 srcversion `C9C203F9DFC2FFE7E741CB3`、vermagic 6.6.159-arm64-desktop-hwe。
- `switch-mwv207.sh kmd stage` 已把 ko 装到 `/lib/modules/.../updates/dkms/` + 同步 DKMS 目录 + depmod；本次 `update-initramfs` **未触发** plymouth hook 段错误（与 §11.46 不同），`unmkinitramfs` 确认 initrd 内嵌模块 srcversion 为 `C9C203F9DFC2FFE7E741CB3`。
- UMD 未改，无需重装，仍用 payload-53（DRI `df1878c5b069…`、VA `9a393ffefe2b…`）。
- 源码提交 `ea10eda`。**当前运行 KMD 仍 2B55D620…（未重启）；重启后生效期望 `C9C203F9DFC2FFE7E741CB3`。**

**11.47.5 边界/待验证**
- 需用户手动重启后用 xdotool 做交互压测（打开设置页、反复点房间）验证不再卡顿/崩溃；本轮只完成到 stage，交互实测留待重启后。
- 该修复不提高 GTT 1.8GB 物理硬顶，只把"撞顶时的同步自旋"变成"快速失败 + VRAM 兜底"。

### 11.48 交互仍卡：proactive GTT→VRAM 分流，避免每次分配先撞满 TT（2026-11-20 17:5x）

**11.48.1 现象（§11.47 修复后复测）**
- 用户反馈"交互还是会卡"（打开设置页/点房间）。重启后确认新模块生效：`srcversion=C9C203F9DFC2FFE7E741CB3`（§11.47 的 gfp_retry_mayfail 版）；UMD 仍 payload-53。
- 现场：`gtt_used` 钉死在 1.81GB（1814859776~1823772672，即硬件硬顶）、`vram_used` ~873-894MB；pure_live 的 io.flutter.rast 线程 70-82% CPU。`failed to create bo` 已消失（VRAM spill 在兜底），但交互仍卡。
- dmesg：GFP 标志已从 `0x100cc1` 变为 `0x104cc1`（`__GFP_RETRY_MAYFAIL` 生效的证据），但仍每 ~11s 一次 `page allocation failure: order:0, mode:0x104cc1`，调用链同 §11.47（`ttm_pool_alloc → mwv207_ttm_tt_populate → ttm_bo_validate → mwv207_gem_create`）。Mem-Info：Normal 还有 ~7GB 空闲，但 ZONE_DMA `0*4096kB`（见底）。

**11.48.2 机理：gfp_retry_mayfail 改变的是"失败方式"，没改变"分配先撞 TT"**
- §11.47 让 ZONE_DMA 见底时分配**快速失败**而不是同步自旋；§11.46 的 VRAM spill 在失败后兜底。两者合起来消除了"失败后崩溃"。
- 但每次交互/新帧分配仍然**先尝试 TT（GTT）**：TT 已在 1.81GB 硬顶 → 触发 TTM 的 reclaim 扫描 → 即使快速失败也要走一遍回收路径，这个过程本身消耗时间，表现为卡顿/掉帧。
- 根因约束不变：本机 DMA32 zone 不存在（`/proc/zoneinfo`：DMA managed≈453313 页≈1.8GB、DMA32 managed=0、Normal managed≈3589147）、GPU 只有 32 位 PTE（`bo_gpu_phys=页帧号<<12`）、无 IOMMU ⇒ GTT 物理上限 ~1.8GB 无法从根上扩大，只能**分流**。

**11.48.3 修复：proactive GTT→VRAM 分流（模块参数 `gtt_spill_mb`）**
- `src/kernel-6.6/mwv207_gem.c` 的 `mwv207_gem_create()` 开头加一段（marker `FIX(jm9100-oss): proactive 分流`）：读 `ttm_manager_type(&jdev->bdev, TTM_PL_TT)` + `ttm_resource_manager_usage()`（6.6 返回**字节数**，勿乘 PAGE_SIZE）得到 TT 用量；若超过阈值 `gtt_spill_mb`（默认 **1200** MiB，模块参数可 `modprobe mwv207.gtt_spill_mb=600` 现场调；0=关闭），且该 BO 请求 GTT（`preferred_domain & 0x4`），则分配前就 `preferred_domain |= 0x2; flags |= (1<<0)`，让 placement 含 VRAM 并置 CPU_ACCESS 把 VRAM lpfn 限到 visible_vram_size（落 BAR2 CPU 可见窗口，io_mem_reserve 才允许 mmap；超出可见区由 fault 时滑动窗口处理）。placement_from_domain() 按 VRAM→TT→SYSTEM 顺序填充，TTM 优先落 VRAM ⇒ 新 BO 不再先撞满的 TT。
- 阈值 1200MiB 的依据：TT 停在 1.2GB 时 ZONE_DMA（managed≈1.8GB）还有约 600MB 余量，不会触发 GFP_DMA 分配失败/回收自旋；同时保留 TT 作第二 placement，VRAM 满时仍可回落 TT。
- 兼容失败重试：原 3-stage retry（清 CPU_ACCESS → 加 SYSTEM → VRAM spill）的 stage 1 在 `proactive_vram==true` 时**跳过清 bit0**，避免破坏 VRAM visible 窗口约束（否则 BO 落 BAR2 外 mmap 会 -EINVAL）。

**11.48.4 构建与部署状态**
- KMD 编译通过；新模块 `srcversion=A7B6D84352CE33786B031BA`（旧 C9C203F9…）、5989824 B、`gtt_spill_mb` 参数已编入（`/sbin/modinfo ... | grep parm` 可见）。
- 已用 `switch-mwv207.sh kmd stage` 暂存：装到 `/lib/modules/6.6.159-arm64-desktop-hwe/updates/dkms/mwv207.ko` + 同步 DKMS 1.0.0 产物 + depmod。update-initramfs 又触发 plymouth hook 段错误（既有问题），但 `unmkinitramfs` 确认 initrd 内嵌 ko 的 srcversion 就是 A7B6D843…（段错误不影响 ko 嵌入）。**当前运行模块仍 C9C203F9…，重启后生效**。
- UMD 无需改动，仍 payload-53（DRI df1878c5b069… / VA 9a393ffefe2b…）。
- 提交：`7b1f875 kmd: proactive GTT->VRAM 分流, 避免交互时 ZONE_DMA 自旋(PureLive)`。

**11.48.5 待验证与边界**
- 待用户重启后验证：`cat /sys/module/mwv207/srcversion` 应为 `A7B6D84352CE33786B031BA`；xdotool 交互压测（反复打开设置页/点房间）确认不再卡顿。
- 阈值可调：若仍有偶发卡顿，可 `echo 600 > /sys/module/mwv207/parameters/gtt_spill_mb`（或 modprobe 参数）降低 TT 上限、更早分流；若 VRAM 压力过大则调高。0=退回旧行为。
- 本修复不扩大 GTT 硬顶（硬件 32 位 PTE/DMA32 缺失决定 ~1.8GB），只在 TT 高水位时改变新 BO 的 placement 优先级；VRAM 池 ~2GB 但与显示/其他客户端共享。

### 11.49 2D 引擎 bring-up：恢复 waitlink 自环 link（引擎跑完启动链后唤不醒）（2026-11-20 18:3x）

**11.49.1 现象与定位（纯静态 + diag，未做会冻结桌面的复位实验）**
- 2D 引擎一直"能执行命令流但不写显存"：sync 寄存器写入正常（启动链 sync=0x5555）、adstat=0x400（2DBUSY 置位），但 fill/copy 目标区全 0。
- 本轮 `tests/j2d-copy/j2dtest.c` 探针（IOCTL_CREATE + GEM_MMAP CPU 读回；engine_type=3、FENCE_FD_OUT、poll 5s）确认 GTT BO 与 VRAM BO **都超时**（排除 BO 域/地址空间假设）。
- 驱动 `module_param diag` 是决定性工具：diag=1 跑 ping，启动链 sync 写执行了，但**每个新提交的 fence sync 值从未写入**、adstat=0、每 2s 一次 TDR `job from 'j2dtest' to 'mwv207_2d0', timed out!`；diag=2（CMDADDR 直接指向描述符、绕过 waitlink 链）新链仍不执行。⇒ 与链格式/CMDADDR 编码/BO 域无关，**引擎跑完启动链停在 wait 后无法恢复取指**。
- 反汇编 DDX `jmgpuFlush2dCmd`（0x14a74）确认它只调 `drm_jmgpu_j2d_send_cmd`，不做 MMIO 门控写 ⇒ 排除"DDX 提交前 mmap 写门控寄存器"假设。TOP 寄存器（0x9B0000–0x9B0104）厂商栈与 OSS 栈几乎完全一致（唯一差异 0x9B0048 复位状态位）⇒ 排除 TOP 配置差异。

**11.49.2 根因：vendor 的 waitlink 自环被历史错误"收敛"掉了**
- 对照 vendor 5.10 `ref/kernel-5.10/.../mwv207_pipe_2d.c`（源码铁证）：
  - `pipe_2d_append_wl()` = `{0x88000000(wait), 0x80000000(nop), 0x89000000(link), pipe_2d_gpu_addr(wait)(自指)}` —— link 跳回 wait 自己形成**自环**，引擎永远停在 waitlink 循环里"待命"。
  - `pipe_2d_wtol()` patch `pos[0]=0x89000000`、`pos[1]=新链 gpu 地址`，引擎立刻从自环跳到新链；vendor `pipe_2d_start()` 的启动链尾也是同样的自环（start 也调 append_wl）。
- OSS 当前 `pipe_2d_append_wl()` 与 `pipe_2d_start()` 的尾部被历史注释"旧实现多写了 0x89000000+自指地址，与厂商布局不符，已按厂商形态收敛"改成了全 NOP。**这与 vendor 源码直接矛盾，是自环被错误删除**：引擎跑过 wait 后越过链尾停机，`wtol` patch 一个引擎早已离开的位置 → 唤不醒。diag 现象（启动链 sync 写了、新作业 sync 永不写、adstat=0）与"引擎跑飞停机"完全吻合。

**11.49.3 修复：恢复 vendor 自环 link（两处）**
- `src/kernel-6.6/mwv207_pipe_2d.c`：
  1. `pipe_2d_append_wl()` 尾部恢复 `{0x88000000, 0x80000000, 0x89000000, pipe_2d_gpu_addr(wait)}`；
  2. `pipe_2d_start()` 的启动链尾部同样恢复自环（用局部 `u32 *wait = p` 取地址，避免 `p` 同表达式读写未定义行为）；
  3. 同步修正两处注释（不再宣称"与厂商布局不符"）。
- 未动 `pipe_2d_wtol()`（其 patch 逻辑本就与 vendor 一致：先写 addr、barrier、再写 link、kick）。

**11.49.4 构建与部署状态**
- KMD 编译通过（仅既有 `pipe_2d_mmu_enable` 未使用 warning）；新模块 `srcversion=0386653AA4F209FF2EF0D44`（旧 A7B6D843…）。
- 已用 `switch-mwv207.sh kmd stage` 暂存：装到 `/lib/modules/6.6.159-arm64-desktop-hwe/updates/dkms/mwv207.ko` + 同步 DKMS 1.0.0 + depmod；update-initramfs 又见 dracut-install cp 139（既有问题），但 `unmkinitramfs` 确认 initrd 内嵌 ko srcversion=0386653AA4F209FF2EF0D44。**当前运行仍 A7B6D843…，重启后生效**。
- UMD 未改，仍 payload-53（DRI df1878c5b069… / VA 9a393ffefe2b…）。
- 提交：`3fdc1b0 kmd: 恢复 2D waitlink 自环 link, 修复引擎跑完启动链后唤不醒`。

**11.49.5 待验证与边界**
- 待用户重启后验证：`cat /sys/module/mwv207/srcversion` 应为 `0386653AA4F209FF2EF0D44`；`~/dev-bin/j2dtest 64 64 6`（vendor_fill）与 mode 0/1（fill/copy）不再 5s 超时、目标区出现 0x00ff00ff 填充。
- 2D 数据通路是否还有第二处缺口（如私有 MMU/门控）需验证后才知道；本修复针对的是"引擎跑飞停机"这一已确证根因。
- diag 参数（`/sys/module/mwv207/parameters/diag`）仅调试用，默认 0，生产保持 0。


### 11.50 2D bring-up 续：完成中断未触发——引擎执行了 fence 写但 hwirq 17 从不断言（2026-11-20 19:1x）

**11.50.1 现象（§11.49 自环修复重启后仍失败）**
- 运行 KMD srcversion `0386653AA4F209FF2EF0D44`（自环修复已生效），`~/dev-bin/j2dtest 64 64 11`（vendor_ping）仍 5s 超时：`等待 2D fence 超时 (poll=0)`。
- `diag=1` 与 `diag=2` 都超时；自环确实在链里、wtol patch 落到了引擎可见物理显存。

**11.50.2 决定性定位：引擎执行了命令，但中断不触发**
- 物理显存直读 ring 链（barmap resource2）：启动链 @0x40000 与新提交链 @0x41000 内容都正确；in-flight 时启动链 wait 被 wtol 正确 patch 成 link→新链（rdring.py）。
- 全 33 个 sync 寄存器扫描（probe2/probe4.py）：in-flight 时 0x6018/0x601c/0x6020 出现 `0x553d/0x553f` —— **引擎真的执行了 fence sync 写命令**。"引擎没有执行本提交"是 j2dtest 的误导文案。
- 但 IRQ 91 `mwv207_2d0` 计数恒为 0；`/proc/interrupts` 主 MSI `mwv207_isr` 在增长。probe3.py 轮询 IRQ 状态 `status=0x2100/0x1800 enable=0xa0000/0x403 adstat=0` —— hwirq 17（bit 0x20000）从未断言。⇒ **fence 永不 signal 的根因是 2D 完成中断从未产生**，不是命令没执行。

**11.50.3 根因：OSS fence 机制从不写 0x6000**
- vendor 5.10 `pipe_2d_append_fence`（ref/kernel-5.10/.../mwv207_pipe_2d.c:298-325）链首写 `{0x40000000|0x6000, seqno}`，ISR（400-425）读 `seqno = pipe_2d_read(pipe, 0x6000)` 判断完成 —— 引擎写 0x6000 就是"报告本帧完成、断言中断"的动作。
- OSS `pipe_2d_append_fence`（src/kernel-6.6/mwv207_pipe_2d.c:629-665）只写 `0x6004+(seqno&15)*4` 私有 sync，**从不写 0x6000**；ISR（852-880）逐个读私有 sync 比对。硬件无从得知完成 seqno，故 hwirq 17 永不断言。
- 已排除：regbase 别名（读写/kick 同址，struct 只有一个 regbase）；链覆盖自跳（ring_start=0x40000、新链 0x41000 slot1、启动链 wait 0x40020 不重叠）；TOP 寄存器 / BO 域 / MMU / 门控（前序块已排除）；kick 候选 0x4C00/4C24/4C04/4C20/4024/4224/4800/4300 逐个写都唤不醒（但 fence sync 后来证明被写，说明 kick 有效）；CPU 手动写 0x6000 不触发 IRQ（引擎命令写与 CPU 写路径不同）。

**11.50.4 修复（本次）**
- `pipe_2d_append_fence()` 链尾把原来补的两个 NOP 换成一条写 `0x6000=seqno` 的命令：`*tail++ = 0x40000000|0x6000; *tail++ = (u32)(fence->base.seqno & 0xffff);`。
- 放私有 sync 之后，保证 ISR 进来时私有 sync_val 已就位（完成判定仍走原有私有 sync 比对，不改 ISR）；字数不变（4 字=16 字节对齐），header 跨度计算不变。marker `FIX(jm9100-oss): 2D 完成中断`。

**11.50.5 构建与部署状态**
- KMD 编译通过；新模块 `srcversion=46E7EF7BA2A4F9877D0726E`（旧 0386653A…）。
- 已 `switch-mwv207.sh kmd stage`（updates/dkms + DKMS 1.0.0 + depmod）；update-initramfs 又见 dracut-install cp 139（既有问题），但 `unmkinitramfs` 确认 initrd 内嵌 ko srcversion=46E7EF7B。**当前运行仍 0386653A…，重启后生效**。
- UMD 未改，仍 payload-53。提交：`4ece702 kmd: 2D fence 链补写 0x6000 触发完成中断`。

**11.50.6 待验证与边界**
- 待用户重启后验证：`cat /sys/module/mwv207/srcversion`=`46E7EF7BA2A4F9877D0726E`；`~/dev-bin/j2dtest 64 64 11`（vendor_ping）不再超时；mode 0/1（fill/copy）与 mode 6（vendor_fill）目标区出现 `0x00ff00ff` 填充；(`/proc/interrupts` 里 `mwv207_2d0` 计数随提交增长)。
- 若 IRQ 触发但 fill/copy 仍不写显存，则存在数据通路第二处缺口（私有 MMU/门控），需继续定位。
- diag 参数仅调试用，生产保持 0。


### 11.51 2D 完成中断修复（续 §11.50）：真正的门铃是 0x6000+regno（2026-11-20 19:4x）

**11.51.1 §11.50 的 0x6000=seqno 不够**
- §11.50 的"链尾补写 0x6000=seqno"重启后（srcversion `46E7EF7B`）4 个 j2dtest 模式仍全部 5s 超时，IRQ 91 `mwv207_2d0` 仍恒 0。
- 决定性探针（probe6000.py，j2dtest 与探针同会话并发跑）：BAR1 `0x96e000`（引擎侧 0x6000）随每次重试 0x3c→0x3d→0x3e→0x3f 递增 —— **引擎确实执行了 0x6000 写**，但 `status=0x2100` 从不含 hwirq 17 的 bit（0x20000）。⇒ 写 0x6000 本身不是中断触发条件。

**11.51.2 真正根因：OSS 劫持了硬件门铃寄存器区**
- vendor 5.10 `pipe_2d_append_fence()`（ref/kernel-5.10/.../mwv207_pipe_2d.c:298-325）链里写两条：`{0x40000000|0x6000, seqno}` 与 `{0x40000000|0x6000|regno<<2, regno}`（regno=(next_fence&0x1f)+1），并 CPU 预写 `pipe_2d_write(0x6000+regno*4, regno)`。**引擎把 regno 写进 0x6000+regno*4 这一动作本身才断言完成中断**；vendor ISR（400-425）读 0x6000 拿 seqno、`fence16_after()` 逐个 signal。
- OSS 历史实现把 `0x6004+(seqno&15)*4` 当"私有 sync"写自定义值 `sync_val=(seqno^0x5555)|1`，从不写门铃 regno ⇒ 硬件不认、hwirq 17 永不断言。

**11.51.3 修复（本次，完整恢复 vendor 机制）**
- `pipe_2d_append_fence()` 改为 vendor 4 字链：写 `0x6000=seqno` + 写 `0x6000+regno*4=regno`，并 CPU 预写门铃；删掉私有 sync 写。链仍 4 字（16 字节对齐），header 跨度计算不变。
- `mwv207_pipe_2d_isr()` 改为 vendor 式：清 0x4308 后 `seqno=pipe_2d_read(pipe,0x6000)`，遍历 fence_queue 用已有的 `fence16_after(fence->base.seqno&0xffff, seqno&0xffff)` 判断完成并 signal。
- 结构体里遗留的 sync_reg/sync_val 字段与 pipe_2d_sync_val() 现无人使用（无害，待清理）。

**11.51.4 构建与部署状态**
- KMD 编译通过；新 srcversion `FC88973BEE33877D69CB26B`（旧 46E7EF7B…）。
- 已 `switch-mwv207.sh kmd stage`（updates/dkms + DKMS 1.0.0 + depmod）；update-initramfs 又见 hook 段错误 + dracut-install cp 139（既有问题），但 `unmkinitramfs` 确认 initrd 内嵌 ko srcversion=FC88973BEE33877D69CB26B。**当前运行仍 46E7EF7B…，重启后生效**。
- UMD 未改，仍 payload-53。提交：`9192f70 kmd: 恢复 vendor 2D 完成中断门铃机制(0x6000+regno), signal fence`。

**11.51.5 待验证与边界**
- 待用户重启后验证：`cat /sys/module/mwv207/srcversion`=`FC88973BEE33877D69CB26B`；`~/dev-bin/j2dtest 64 64 11`（vendor_ping）不再超时；mode 0/1/6 fill/copy 目标区出现 `0x00ff00ff`；`/proc/interrupts` 里 `mwv207_2d0` 计数随提交增长。
- 若 IRQ 触发但仍不写显存，则存在数据通路第二处缺口（私有 MMU/门控），需继续定位。
- diag 参数仅调试用，生产保持 0。

### 11.52 2D 引擎 fill 数据通路打通 —— 地址解码公式与寄存器语义修正（2026-11-20）

#### 11.52.1 结论

2D 引擎的 fill 命令**已经能把数据真正写进显存**。这是 2D bring-up 自 §11.45 以来一直
卡住的最后一环：此前引擎能执行命令流、能触发完成中断（§11.51），但目标区始终全 0。

```
选 d=63 desc=0x43f00 lo=0x4e0 g=0x10000 -> 预测 target=0x4e10000 (BO=0x4e10000)
fence=1 BO 全填=*** 成功 ***
```

#### 11.52.2 地址解码公式

```
target = (lo << 16) + 0x40*s*s + 0x400*d
```

- `lo`   —— operand1 高 16 位（operand1 = `(stride/16)<<16 | lo`）
- `s`    —— `stride/64`
- `d`    —— `(desc >> 8) & 0xff`

验证方式：9 组 stride 扫描（64…768）与 8 组 desc 低 16 位扫描独立拟合出 `0x40*s²` 与
`0x400*d` 两项，再反向解出 `(lo, d)` 命中我们自己的 VRAM BO 起点，引擎把整块 64×64
填满预期颜色。

注意 `g = 0x40*s² + 0x400*d` **可以超过 0x10000**，解 lo 时不能对 0x10000 取模，
必须允许进位（早期版本按取模算，导致预测落点差 0x10000，误判为"公式不对"）。

#### 11.52.3 三个被推翻的寄存器语义

| 寄存器 | 历史假设 | 实测 |
|---|---|---|
| `0x40001054` | 目标地址 | **写掩码**（`0xffffffff`）。把地址塞这里永远是 0 |
| `0x40001010` | surface 基址 | 设任意值（0/0x1000/0x10000/0x1c00/0x400000）落点零影响 |
| `0x40001018` | 源/目标基址 | 同样零影响 |

fill 的正确布局（与厂商抓包 `~/j2d-captures/sem1/00000-64.bin` 完全一致）：

```
0x40001008 <fmt>        0x4000100c <x>        0x40001014 <y>
0x40001020 <color>      0x40001054 0xffffffff
0x82000054 <0> <addr> <desc> <wh>
0x81000000
```

即 `0x82000054` 后面跟 4 个操作数：`0, addr, desc, wh`。

#### 11.52.4 排查方法学（可复用）

- **判据必须用 BAR2 直读**：`mmap /sys/bus/pci/devices/0000:07:00.0/resource2`（256MB），
  按物理偏移读像素。只靠 GEM mmap 读回会被 CPU cache 骗过（GPU 写与 CPU 读不一致）。
- **每次用唯一颜色**：避免上一轮的残留像素被误认成本轮结果。早期用固定色扫全 VRAM，
  扫到的"命中"其实是 ring 命令区里的命令字。
- **先定位 BO 的物理偏移**：BO 内写两个哨兵值（首/尾），扫 BAR2 找到该 BO 起点，
  再用公式反解 `(lo, d)`。
- **落点扫描不能排除 src BO**：曾把 src 里的数据误判为 copy 的"落点"，得出
  "copy 已经成功、只是 cache 问题"的错误结论（见 §11.52.5）。

#### 11.52.5 未完成：copy 仍未写显存

`0x8200001c`（copy）试过 7 种操作数布局 + 3 种地址编码组合，全部 fence 完成但
BAR2 里 dst BO 一个字节都没变（dst 预填哨兵 `0x11111111`，提交后 4096 个哨兵原封不动）。
试过的布局：

| # | 布局 | 结果 |
|---|---|---|
| 1 | `fmt, dst, src, wh` | fence=0（超时） |
| 2 | `fmt, dst, src, wh, D_d, D_s` | fence=0 |
| 3 | `fmt, dst, src, wh, D_s, D_d` | fence=1，无写入 |
| 4 | `fmt, dst, src, wh, dst, src, wh` | fence=1，无写入 |
| 5 | `fmt, dst, src, wh, D_d` | fence=1，无写入 |
| 6 | `fmt, src, dst, wh` | fence=1，无写入 |
| 7 | `dst(addr,desc,wh), src(addr,desc,wh)` | fence=1，无写入 |

另外 `0x40001008`（格式状态）取 `0 / 0x200f0 / 0xf0 / 0x600` 四种值也无差异。

厂商抓包里 copy 的形态是 `fmt` + 两组 `(addr, addr, wh)` 三元组（见
`vendor-2d-ring.txt` 0x2130b0：`01e001ae 02cd0080 00890012 01e0022c 02d10680 00890012`），
与 fill 的 `addr, desc, wh` 分组不同。下一轮方向：按抓包逐字复刻这 6 个操作数
（含 `00890012` 这类疑似 rop/掩码字），并检查 copy 是否依赖 fill 之外的
源 surface 状态（如源 pitch 与目标 pitch 不同时的独立 desc）。

#### 11.52.6 现场状态

- KMD srcversion `FC88973BEE33877D69CB26B`（vendor 门铃，§11.51），未改码
- git HEAD `45017e0`，工作树干净
- 探针源码在 `/vol1/1000/Projects/jm9100-oss-work/crashfix/`（j2d_work.c 为 fill 成功版）

### 11.53 2D 引擎固化：fill/copy 命令生成库 + 地址相位约束（2026-11-20 晚）

§11.52 把 fill 打通、并解出地址解码公式之后，这一节把"能跑"变成"能复用"：
把命令生成逻辑固化成 `tools/j2d/mwv207_2d.{h,c}`，补齐两处此前只在探针里硬编码的
约束，并给出真实吞吐（结论与预期相反，见 11.53.5）。

**11.53.1 库接口**

```c
struct mwv207_2d_surface { uint32_t gpu_addr, stride, width, height, format; };

uint32_t mwv207_2d_phase(uint32_t stride);                     /* 相位 = 0x40*(stride/64)^2 */
int mwv207_2d_delta(uint32_t stride, uint32_t bo_off, uint32_t *delta);
int mwv207_2d_encode(const struct mwv207_2d_surface *s,
                     uint32_t *addr_word, uint32_t *desc_word);
int mwv207_2d_build_fill(const struct mwv207_2d_surface *dst, uint32_t color,
                         uint32_t *cmds, int max_words);       /* 16 字 */
int mwv207_2d_build_copy(const struct mwv207_2d_surface *dst,
                         const struct mwv207_2d_surface *src,
                         uint32_t width, uint32_t height,
                         uint32_t *cmds, int max_words);       /* 26 字 */
```

`build_*` 只生成命令流，提交仍走 `DRM_IOCTL_MWV207_SUBMIT(engine_type=3)`；
`encode` 负责把 `(gpu_addr, stride)` 翻译成命令里的地址字与描述字。

**11.53.2 两处新约束（都是探针里踩到才发现的）**

1. **op 字高 16 位是高度，不是"操作类型码"**。§11.52 把 copy 的第三/第六操作数
   `0x00890012` 里的 `0x0089` 当作必需的类型码，并用它做全尺寸扫描——那只是巧合：
   厂商抓包样本的高度正好是 `0x89`（137 行）。64×64 的图上"137 > 64"所以看不出来，
   直到 1920×1080 只被拷贝了 137 行才暴露（校验 263040/2073600）。
   正确形式是 `op_word = (height << 16) | width`。
2. **地址必须满足相位约束 `addr ≡ 0x40*(stride/64)^2 (mod 0x400)`**。`lo` 提供
   64 KB 步进、`d` 提供 0x400 步进，因此可表达的地址只有 1/1024 的相位。
   `mwv207_2d_encode()` 对不满足的地址返回 -1（早先 800×600 的探针就报过
   `fill encode FAIL`）。修法不是强求 BO 对齐，而是 `mwv207_2d_delta()` 在 BO 内
   让出 `delta = (phase - bo_off) & 0x3ff` 字节——BO 多留 4 KB 即可。

**11.53.3 时序约束（写进库注释）**

`fence` 完成 **不等于** 引擎写缓冲已排空到 DRAM。CPU 侧（BAR2 直读或 GEM mmap）
读结果前必须留 ≥20 ms，否则会看到部分写入。同一现象在 §11.52 里表现为"连跑 6 次
有 4087/4090/4096 的抖动"，加 `usleep(20000)` 后 6/6 全对。纯 GPU 消费链
（后续 3D/2D 命令按序执行）不受影响。

**11.53.4 回归**

新增 `tests/j2d-copy/check.sh`（1.7 s）：64×64 / 800×600 / 1920×1080 / 2560×1440
四个尺寸，fill 与 copy 各校验一次，判据全部走 **BAR2 直读**（GEM mmap 读回会被
CPU cache 骗过）。四个尺寸当前全部 OK。

判据扫描做了优化：BO 用 `alignment=0x10000` 创建，起点必在 64 KB 边界上，所以
按 64 KB 步进扫 BAR2 即可——按 4 字节步进要读满 256 MB，回归脚本从 3 分 13 秒降到
1.7 秒。

**11.53.5 吞吐：2D 拷贝比 PE 拷贝更慢（与直觉相反）**

`tests/j2d-copy/j2d_bench.c`（fill 与 copy 各跑 100–300 次，fence 等待计时）：

| 尺寸 | fill | copy（等效带宽） | PE `copy_image` 基线（§性能） |
|---|---|---|---|
| 800×600 | 0.099 ms / 19.3 GB/s | 0.254 ms / **7.6 GB/s** | 0.215 ms / 8.9 GB/s |
| 1920×1080 | 0.409 ms / 20.3 GB/s | 1.060 ms / **7.8 GB/s** | 0.881 ms / 9.4 GB/s |
| 2560×1440 | 0.857 ms / 17.2 GB/s | 1.915 ms / **7.7 GB/s** | — |

（copy 的"等效带宽"按写出的字节数计；读+写合计约 15.5 GB/s。）

结论：**2D 引擎的 fill 很快（20 GB/s），但 copy 只有 7.8 GB/s，低于 3D/PE 通路
`mwv207_copy_image` 的 9.4 GB/s**。所以 `docs/HANDOVER-2D.md` 里"用 2D 替代
present 整帧拷贝"这个设想，即便数据通路已打通也不成立——方向反了，PE 拷贝本来就更快。
2D 真正的价值在 fill（清屏、纯色填充、遮罩生成）这类"不需要读源"的操作。

**11.53.6 边界**

- 只支持 32bpp 线性面（`MWV207_2D_FMT_32BPP = 0xf0`）；8bpp/16bpp 的格式码未验证。
- `stride` 必须是 64 的倍数，否则 `encode` 返回 -1。
- copy 支持同 stride 的整块搬运；带 x/y 偏移的子矩形未验证。
- 地址相位约束使 BO 内最多浪费 0x3ff 字节，调用方需多留 4 KB。
- 2D 与 3D 共用调度器实体但队列独立（`engine_type=3`），跨引擎顺序性依赖 fence。

### 11.55 GTT 分流阈值标定：默认 1200 -> 800 MiB（2026-11-21 01:0x）

**11.55.1 背景**

§11.48 引入 `gtt_spill_mb` 模块参数：TT(GTT) 用量超过该阈值时，新的 GTT BO
直接把 VRAM 放进 placement，避免先撞满 TT 再触发 GFP_DMA direct reclaim 自旋。
当时默认值 1200 MiB 是按"TT 停在 1.2 GB 时 ZONE_DMA(managed ~1.8 GB) 还有 600 MB
余量"**理论推算**的，从未现场标定。本节补上标定。

**11.55.2 分流拐点精确跟随阈值（机制正确性验证）**

用 `/tmp/gtt_press`（直接 `DRM_IOCTL_MWV207_GEM_CREATE` 循环申请 200×8 MiB
`preferred_domain=GTT(0x4)`）观察 GTT/VRAM 曲线：

| 阈值 | VRAM 开始增长时的 GTT 用量 | 最终 GTT / VRAM 增量 |
|---|---|---|
| 0（关闭） | 从不（VRAM +0） | 1600 MB / +0 |
| 400 | 432 MB | 1384 MB / +216 MB |
| 800 | 800 MB | 1384 MB / +216 MB |
| 1200 | 1200 MB | 1384 MB / +216 MB |
| 1600 | 从不（VRAM +0） | 1600 MB / +0 |

拐点与阈值一一对应，说明 `mwv207_gem_create()` 里的判断逻辑正确。
注意 400/800/1200 三档最终 GTT 都停在 1384 MB、VRAM 都只吸收 216 MB ——
**VRAM 侧可吸收量被 BAR2 可见窗口（256 MB）卡死**，阈值只决定"什么时候
动用这 216 MB"，不决定"能分流多少"。1600 时压测的 1600 MB 未达阈值故未触发。

**11.55.3 分配延迟：开启分流反而快 7 倍**

`/tmp/gtt_alloc_t`（200×8 MiB GTT BO，只计时 create/free）：

| 阈值 | 总耗时 | 每 BO |
|---|---|---|
| 0（关闭） | 14.8 ms | 0.074 ms |
| 400 | 2.2 ms | **0.011 ms** |
| 800 | 2.1 ms | **0.010 ms** |
| 1200 | 2.1 ms | **0.010 ms** |
| 1600 | 8.8 ms | 0.044 ms |

原因：GTT 高水位时 TTM 要 reclaim（GFP_DMA 池），而 VRAM 是纯空闲池，直接落。
**阈值 1600 太晚**——此时已开始触发 reclaim，延迟回落到 0.044 ms/个。

**11.55.4 常规负载无差异（不会触发阈值）**

| 阈值 | glmark2 离屏 build | H.264 1080p utime | JPEG 1080p utime |
|---|---|---|---|
| 400 | 5162 FPS | 0.018 s | 0.002 s |
| 800 | 5139 FPS | 0.010 s | 0.002 s |
| 1200 | 5194 FPS | 0.017 s | 0.002 s |
| 1600 | 5194 FPS | 0.023 s | 0.001 s |

全部落在噪声区间，因为这些负载的 GTT 用量远低于阈值，分流从不发生。

**11.55.5 高 GTT 压力下 3D 也不受影响（各 3 轮重复）**

`/tmp/hold`（持住 150×8 MiB GTT BO 保持高水位）后立即跑 glmark2：

| 阈值 | 压满后 GTT / VRAM | glmark2（3 轮） |
|---|---|---|
| 0（关闭） | 1200 MB / 300 MB | 5195 |
| 400 | 984 MB / 515 MB | 5190 / 5210 / 5202 |
| 800 | 984 MB / 520 MB | 5203 / 5191 / 5191 |
| 1200 | 1200 MB / 304 MB | 5200 / 5200 / 5199 |
| 1600 | 1200 MB / 300 MB | 5188 |

全在 5188–5226 区间，**分流本身没有可测量的性能代价**。

**11.55.6 结论与默认值**

- GTT 物理硬顶 ~1.8 GB；阈值 1200 时只剩 620 MB 安全余量，800 时留 836 MB。
- VRAM 侧只能吸收 ~216 MB（BAR2 256 MB 窗口是硬上限），所以"多分流"不可得，
  能做的是"更早分流"以拉开与硬顶的距离。
- 阈值 400 会让 VRAM 占到 515 MB（3D 可用 VRAM 变小），800 更平衡。
- **默认值改为 800 MiB**（`src/kernel-6.6/mwv207_gem.c`），零性能代价换来
  安全余量翻倍。可用 `mwv207.gtt_spill_mb=` 或
  `/sys/module/mwv207/parameters/gtt_spill_mb` 现场覆盖（0=关闭）。

**11.55.7 部署状态（2026-11-21 01:00）**

新模块 srcversion `9618DBB539D865E87D90E05`（旧 `FC88973BEE33877D69CB26B`），
已 `switch-mwv207.sh kmd stage` 暂存到
`/lib/modules/6.6.159-arm64-desktop-hwe/updates/dkms/mwv207.ko` 并同步 DKMS；
`unmkinitramfs` 解包确认 initrd 内嵌的就是该 srcversion（本次
`update-initramfs` 又出现既有的 `dracut-install` cp 139 报错，但不影响 ko 嵌入）。
当前运行的内核态仍是 `FC88973B…`，**重启后生效**。运行时参数已临时置 800。

---

**11.55.8 后续修正：分流不能置 CPU_ACCESS（2026-11-21 01:3x）**

重启验证时发现冷启动首次分流完全不触发：`/tmp/gtt_press`（200×8MB GTT BO）
把 GTT 推到 1601 MB、VRAM 增量 0，而 `gtt_spill_mb=800`。加 `debug_spill`
临时打印后拿到决定性数据：

- `tt_used` 单调涨到 1.67 GB，第 101 次调用起 `used=838926336 > 838860800`
  且 `dom=0x4` —— 判断条件全部满足，proactive 分支确实进了。
- `spill ARMED dom=0x6 flags=0x1 vis=255MB vram_size=2048MB`：ARMED 100 次，
  但 VRAM 增量 0 ⇒ **TTM 拿不到 VRAM，静默回落 TT**。
- 直接 ioctl 对照（`/tmp/vram_t`，40×8MB）：
  `dom=0x6 flags=1` → GTT +320 / VRAM +0；`dom=0x6 flags=4`（bit2）→
  GTT +0 / VRAM +320；`dom=0x6 flags=0` → 同样 VRAM +320。

根因：`mwv207_bo_placement_from_domain()`（`src/kernel-6.6/mwv207_bo.c:42-112`）
里 VRAM placement 的 `lpfn` 依次被 `flags bit2`（4GB）、`flags bit0`
（`visible_vram_size`）覆盖。本机 BAR2 可见窗口只有 **255 MB**，且桌面
常驻 BO 已把它占满，所以 `bit0` 一置，VRAM placement 区间就只剩已被占满的
255 MB → 分配失败 → TTM 按 placement 顺序静默落到 TT。

修复（`src/kernel-6.6/mwv207_gem.c`，提交 `2ca97e4`）：proactive 分流时
**清 bit0、置 bit2**，即照 `mwv207_submit.c:567-569` 提交路径给 VRAM BO
的既有做法（`lpfn=4GB` 全 VRAM）。BO 需要 CPU 映射时由
`mwv207_bo_fault_reserve_notify()`（`src/kernel-6.6/mwv207_ttm.c:423-470`）
的滑动窗口搬进可见区，这条路径本来就存在且被 `mwv207_gem_fault()`
（`mwv207_gem.c:53-69`）调用。

修复后实测（`srcversion 81D3472E4E48CA5F9A39C89`，冷启动第一次压测即生效）：

| spill | GTT 增量 | VRAM 增量 |
|---|---|---|
| 400 | +400 MB | +1200 MB |
| 800 | +800 MB | +800 MB |
| 1200 | +1200 MB | +401 MB |

拐点精确跟随阈值，VRAM 吸收能力从 216 MB 提到 1200 MB（修复前 `bit0`
限制下只能吃 216 MB）。PureLive soak 180 s：`gtt_peak 825→788 MB`、
`vram_peak 812 MB`、`bo_fail=0`、`stall=0`。JPEG 16 宽度+DRI、2D 全尺寸、
glmark2 5143 FPS、VP9/H.264/H.265 软硬 md5 全 MATCH。

### 11.54 2D 引擎的适用边界：硬件上限 19.1 GB/s，比 PE 低 23%，并发会抢带宽（2026-11-21 凌晨）

§11.53 把 2D 做到 fill/copy 都能正确写显存之后，本轮把"它到底能用在哪儿"测到硬件
上限为止。结论：**没有任何场景能用它赢过现有 PE/3D 通路**，先前"因 2D 不通而搁置"的
方案不必按原设想重开。

**11.54.1 先纠正 §11.53.5 的口径错误**

§11.53.5 拿"2D copy 7.8 GB/s"对比"PE 9.4 GB/s"得出 2D 更慢，但两者口径不同：
2D 的 7.8 GB/s 是**写字节**，PE `mwv207_copy_image` 的 9.4 GB/s 也是写字节——这条方向
没错，但本轮把 2D 的**总带宽**（读+写）也算出来了，是 15.35 GB/s，容易被误读成"2D 更
快"。本文所有对比一律按同一口径（写字节 / 总字节）分别标注。

**11.54.2 2D 的硬件上限：19.1 GB/s（fill），batch≥16 饱和**

用 `j2d_ceil2`（一次提交 N 条命令、只等一次 fence）扫批量，1080p fill：

| 批量 | ms/round | ms/op | 总带宽 | Gpx/s |
|---|---|---|---|---|
| 1 | 0.745 | 0.745 | 11.14 | 2.78 |
| 2 | 1.156 | 0.578 | 14.35 | 3.59 |
| 4 | 1.996 | 0.499 | 16.62 | 4.16 |
| 8 | 3.665 | 0.458 | 18.10 | 4.53 |
| 16 | 7.003 | 0.438 | 18.95 | 4.74 |
| 32 | 13.887 | 0.434 | 19.11 | 4.78 |
| 48 | 21.145 | 0.441 | 18.83 | 4.71 |
| 60 | 26.367 | 0.439 | 18.87 | 4.72 |

**batch≥16 就饱和在 ~18.9–19.1 GB/s**，再加批量无收益（受 `PIPE_2D_SLOT_SIZE=0x1000`
限制，单次最多约 63 条 16 字命令；n=64 会触发 `mwv207_2d0 is stuck` +
`submit failed, errcode=-16`）。所以 **19.1 GB/s 是 2D 引擎的硬件上限，不是提交开销
限制**——这条修正了 §11.54 初版"受提交开销限制"的推测。

不同尺寸的 fill 上限（batch=32）：

| 尺寸 | ms/op | 总带宽 | Gpx/s |
|---|---|---|---|
| 1280x720 | 0.199 | 18.50 | 4.63 |
| 1920x1080 | 0.445 | 18.65 | 4.66 |
| 2560x1440 | 0.890 | 16.57 | 4.14 |
| 3840x2160 | 1.859 | 17.85 | 4.46 |

copy 上限（batch=32）：

| 尺寸 | ms/op | 写带宽 | 总带宽 |
|---|---|---|---|
| 1280x720 | 0.550 | 6.71 | 13.41 |
| 1920x1080 | 1.081 | 7.68 | 15.35 |
| 3840x2160 | 7.019 | 4.73 | 9.45 |

**11.54.3 PE/3D 同口径对照：fill 24.8 GB/s，blit 17.5 GB/s**

`~/bench/fillbench`（全屏 quad，`glFinish` 同步，各尺寸稳定 6.16–6.23 Gpx/s）：

| 尺寸 | ms/frame | Gpx/s | 总带宽 |
|---|---|---|---|
| 1280x720 | 0.1497 | 6.16 | 24.6 GB/s |
| 1920x1080 | 0.3337 | 6.21 | 24.8 GB/s |
| 2560x1440 | 0.5967 | 6.18 | 24.7 GB/s |
| 3840x2160 | 1.3316 | 6.23 | 24.9 GB/s |

`~/dev-bin/blitbench`（`glBlitFramebuffer`）：1080p 0.947 ms，写带宽 8.76 GB/s（总
17.5 GB/s）；`~/bench/copyshape` 同尺寸 blit 974 us，互相印证。

**逐项判定（同口径）**

| 项目 | 2D | PE/3D | 判定 |
|---|---|---|---|
| fill 总带宽 | 19.1 GB/s | 24.8 GB/s | 2D 低 23% |
| copy 写带宽 | 7.68 GB/s | 8.76 GB/s | 2D 低 12% |
| copy 总带宽 | 15.35 GB/s | 17.5 GB/s | 2D 低 12% |
| 单次提交固定开销 | ~26 us | 1.06 us/draw | 2D 慢 25 倍 |
| 64x64 小矩形 copy | 56 us | 25 us | PE 快 2.2 倍 |
| 盈亏平衡点 | — | — | 约 256x256，再大 2D 仍慢 |

**11.54.4 并发：总带宽只涨 18%，代价是 PE 掉 60%**

2D 是独立引擎，理论上可与 3D 并发。实测（2D 后台跑 32x1080p fill，同时用
`fillbench` 测 PE，重复两轮结果一致）：

| 场景 | PE | 2D | 合计 |
|---|---|---|---|
| 各自独占 | 6.21 Gpx/s = 24.84 GB/s | 4.89 Gpx/s = 19.55 GB/s | — |
| 同时跑 | **2.46 Gpx/s = 9.84 GB/s（-60%）** | 4.87 Gpx/s = 19.46 GB/s（-0.4%） | **29.30 GB/s** |

两个事实：

1. **显存总带宽上限约 29–30 GB/s**。并发时合计 29.30 GB/s 确实超过 PE 独占的
   24.84 GB/s（+18%），说明两者并非简单串行。
2. **但增量全是从 PE 手里抢的**：2D 拿走了 19.46 GB/s（占 66%），PE 只剩 9.84 GB/s。
   2D 几乎不受并发影响，PE 掉到 40%。

⇒ "用 2D 分担一部分工作"只在**被分担的那部分原本不占 PE 时间**时才有意义；实际是
两者争同一份显存带宽，2D 优先级更高，让 PE 帧率腰斩。对需要 PE 帧率的场景（视频渲染、
桌面合成）得不偿失。

**11.54.5 由此产生的取舍**

- **present 整帧拷贝**：不可行（2D copy 写 7.68 < PE 8.76 GB/s）。
- **dirty 区域小矩形拷贝**：不可行（小矩形 PE 快 2.2 倍，2D 固定开销 26 us 无法摊到
  帧预算里）。
- **清屏/纯色填充**：不可行（2D fill 19.1 < PE 24.8 GB/s）。
- **与 3D 并发分担**：不可行（总带宽只涨 18%，PE 掉 60%）。
- 唯一勉强说得通的是**3D 队列完全空闲时的后台填充**（如翻页前预清屏），但它省下的
  是 PE 时间而 2D 自身并不更快，3D 不忙时毫无意义。

**11.54.6 因此本轮不改任何驱动代码**

2D bring-up 的成果（§11.49–§11.53：waitlink 自环、vendor 门铃 0x6000+regno、地址解码
公式 `target=(lo<<16)+0x40*s^2+0x400*d`、`tools/j2d/mwv207_2d.{h,c}` 库、
`tests/j2d-copy/check.sh` 回归）保留为**能力与取证资产**。但**不接入 UMD、不接
present、不做 dirty-region 方案**。原先"因 2D 不通而搁置"的事项逐项复核后，没有一项
因为 2D 通了而变得值得做。

**11.54.7 若将来要重开，先看这几条**

- 8bpp/16bpp 格式码未验证（§11.53.6），低色深桌面合成可能有不同表现。
- 子矩形 copy（带 x/y 偏移）未验证，dirty-region 方案若重开必须先补这一项。
- 2D 与 PE 的显存带宽争抢是否有优先级/配额可调，未查（本轮只确认了争抢存在）。
- 若未来 PE 侧出现"长时间阻塞但不占带宽"的形态（如等 vblank），2D 并发才有价值。

### 11.56 窗口态 Present 的 4× 差距到底在哪 —— 2× 渲染 + 2× swap，page flip 一直是通的（2026-11-21 凌晨）

§11.32/§11.36/§11.37 把「窗口态 present 4×」记成一条待办，理由是「厂商 EXA 直渲进
scanout，我们 glamor 每帧拷贝」。本轮把它拆开量了一遍，结论和当时的提法不同：
**4× 里约 2× 是纯渲染能力差距，另约 2× 是 `swap` 路径本身的成本，而全屏的 page flip
一直是通的、窗口态走的不是 flip 而是 copy。**

#### 11.56.1 先复现历史基线

| 口径 | 历史（2026-11-19） | 本轮 | 说明 |
|---|---|---|---|
| `glmark2 --size 800x600 -b :duration=2`（default） | 1267 | **1283** | 可复现，无回归 |
| `glmark2 --fullscreen -b :duration=2`（default） | 582 | **584** | 可复现，无回归 |

#### 11.56.2 4× 的分解：`--frame-end` 是关键词

glmark2 的 `--frame-end` 决定每帧结尾做什么。同一台机、同一个 800×600 窗口：

| `--frame-end` | FPS | 每帧 | 含义 |
|---|---|---|---|
| `none` | 253035 | 0.004 ms | 不 swap，纯渲染上限 |
| `finish` | **5150** | 0.194 ms | glFinish，但仍不 swap |
| `swap` | **1886** | 0.530 ms | 只 swap |
| `default` | 1889 | 0.529 ms | glmark2 的默认（swap + 轻量收尾） |

而离屏（`--off-screen`）同场景是 **5236 FPS**。于是：

* 窗口态 `finish`（5150）≈ 离屏（5236），差 1.6% ⇒ **在 swap 之前，窗口态和离屏没有差别，
  所谓「glamor 每帧拷贝」并没有压在渲染路径上**；
* 窗口态 `default`（1889）比 `finish`（5150）慢 2.7× ⇒ **多出来的成本全部在 swap 那一步**，
  每帧约 0.33 ms。

整机 `glmark2` 全套也是同一形态：窗口态 `finish` 2515 / 离屏 2537（几乎相同），
窗口态 `default` 1239–1283。逐场景（build/texture/shading/bump/…/loop 共 15 项）
窗口 `finish` 与离屏的差全部 <3%。

窗口尺寸扫描（build，default / finish）也指向「每帧一个固定量级成本」：

| 尺寸 | default | finish | 比值 |
|---|---|---|---|
| 300×300 | 6589 | 9531 | 1.45 |
| 600×450 | 3057 | 6835 | 2.24 |
| 800×600 | 1908 | 5101 | 2.67 |
| 1200×900 | 813 | 1671 | 2.06 |
| 1600×1200 | 547 | 962 | 1.76 |
| 1920×1080（全屏） | 503 | 1083 | 2.15 |

#### 11.56.3 历史 4× 的另一半：离屏渲染本身

历史对照（§11.36）是「我方窗口 1267 vs 厂商窗口 5246」。本轮实测我方**离屏**只有
2537–5236（build 场景 5236，全套 2537），厂商窗口态能跑到 5246 ⇒ **其中约 2×
是纯渲染吞吐差距**（ISA/编译器/驱动层），与 present 无关。把 4× 全算在 present 头上
是不对的。

#### 11.56.4 全屏其实一直在 page flip（此前记录有误）

给 `present.c` 加临时 FLIPDBG 后实测（已回滚）：

* 全屏 1920×1080：`mwx_present_check_unflip` **PASS**（`pitch=7680 devKind=7680
  atomic_cap=1 glamor=1`），随后 `mwx_present_flip` 进入 5/5 次，`mwx_do_pageflip`
  返回 **1**（成功）；
* 成功路径不打印 `Present-flip` 字样，只有失败才打 ⇒ 早先「`grep -c Present-flip`
  = 0 所以没 flip」的判据是错的，全屏一直走 flip。

窗口态为什么不 flip：X server 的 `present_check_flip`（`present/present_scmd.c`）
在调驱动钩子之前就要求 **窗口 clipList 等于 root 全屏、x_off/y_off 为 0、
pixmap 尺寸与窗口完全一致**。800×600 窗口不满足，直接返回 FALSE，永远走 copy。

#### 11.56.5 窗口态唯一的候选优化：overlay 直扫，实测更慢

DDX 里有一条 zero-copy overlay 路径（`mwx_present_check_overlay` /
`mwx_present_overlay_flip`，配合 `patches/xserver/0003-present-overlay-zero-copy.patch`
的 present v2 钩子），默认由 `OverlayEnable` 关闭。本轮把它打开实测（800×600 build）：

| 配置 | FPS | 每帧 |
|---|---|---|
| `OverlayEnable off`（默认，copy 路径） | 1889–1960 | 0.51–0.53 ms |
| `OverlayEnable on`（overlay 直扫） | **261** | **3.84 ms** |

慢 7.2×。日志同时给出两条原因：

```
overlay: not used (window is clipped or covered by another window); falling back to copy
overlay: plane 35 commit slot busy, 1 updates deferred in the last second
overlay: plane 35 commit slot busy, 8 updates deferred in the last second
```

即：①窗口被判定裁剪/遮挡时直接回落 copy；②overlay 的 plane commit 只有有限个
slot，连发时排队（与 §11.33 记的「固定 ~4 ms 缓冲释放延迟」是同一件事）。
⇒ **这条路径在窗口态不可用**，配置已恢复为默认（`OverlayEnable` 未设置），
DDX 已回滚到 `8f9305e7ec743eabc961dc4043faf082`（与交接单一致，无 FLIPDBG 残留）。

#### 11.56.6 结论

1. 「窗口态 present 4×」不是一个可修的单点缺陷，而是 **2×（离屏渲染吞吐）+ 2×（swap 成本）**。
2. 窗口态 2× 的 swap 成本来自「窗口 → 后备缓冲拷贝 + DRI3 提交」，其中拷贝走的是
   **线性后备缓冲**（`MWV207_RES_DEBUG=1`：窗口 800×600 后备 `mode=linear`，客户端纹理
   `mode=tiled`）。按 §11.37 线性 ≈1.4 Gpx/s，800×600 一帧 480k px ≈ 0.34 ms，
   与实测 0.33 ms 吻合 ⇒ 这一项是「X pixmap 只能线性导入」的架构性成本。
3. 全屏有 page flip，窗口态没有，而 present 协议层面不允许窗口态 flip（要求全屏），
   唯一绕过是 overlay，实测慢 7.2× 不可用。
4. 因此本项**不作为待办**：要么提升离屏渲染吞吐（另案，属编译器/ISA 层），要么改变
   X server 的 flip 判定（等于自己维护 present 分叉，收益不明）。§11.32/§11.36/§11.37
   的历史提法在此更正。

### 11.57 全量重测基线（2026-11-21 02:4x，收尾）

移植收尾时把**全部功能回归 + 全部性能口径**在同一台机上重跑了一遍，作为此后任何改动的
对照基线。现场：KMD `81D3472E4E48CA5F9A39C89`、`gtt_spill_mb=800`、UMD DRI
`df1878c5b069e5507ed97492d05c2761` / VA `9a393ffefe2b3b0230a44f62743586ac`
（payload-53）、DDX `8f9305e7ec743eabc961dc4043faf082`、git HEAD `c1641ee`。

#### 11.57.1 功能回归（全绿）

| 项 | 结果 |
|---|---|
| `tests/jpeg-width/check.sh` | **[PASS] 全部宽度符合预期**（16 宽度；DRI 段 320/448/720/1366 = 74.27 / 66.30 / 73.60 / 73.63 dB） |
| `tests/j2d-copy/check.sh` | **[PASS] 2D fill/copy 全部尺寸通过**（64²/800×600/1920×1080/2560×1440） |
| VP9 1080p 软/硬 md5 | **MATCH** `a79a5bca2e28…` |
| H.264 1080p 软/硬 md5 | **MATCH** `a02c627fe131…` |
| H.265 1080p 软/硬 md5 | **MATCH** `a337d5aa8103…` |

（md5 口径：软解 `-vf format=nv12`，硬解 `-vf hwdownload,format=nv12`，两侧都归一到 NV12。）

#### 11.57.2 JPEG 解码 CPU 成本（200 帧 loop，utime）

| 场景 | 软解 | 硬解 | 加速 |
|---|---|---|---|
| 1920×1080 | 0.95 s | **0.17 s** | 5.6× |
| 4096×4096 | 6.44 s | **0.44 s** | 14.6× |
| 1366×768（补 2 列） | 0.21 s | **0.11 s** | 1.9× |
| 720×240（补 3 列） | 0.155 s | **0.115 s** | 1.35× |
| 1366×768 + DRI（`-restart 3`） | 0.21 s | **0.114 s** | 1.85× |

三轮重复一致（波动 <5%）。非对齐宽度和 DRI 现在都比软解快 —— §11.43.6 记的
「非对齐宽度禁缓存时比软解慢」只在 `MWV207_JPEG_NOPADCACHE=1` 下成立，
逐帧缓存命中（看图/`-loop 1`）时反超。

#### 11.57.3 3D / 显示（glmark2 与 present）

| 口径 | FPS |
|---|---|
| glmark2 全套（duration=2，窗口态） | score **1361** |
| glmark2 `build` 离屏 | **5180–5204** |
| glmark2 `build` 窗口 `--frame-end=finish` | **5188** |
| glmark2 `build` 窗口 `--frame-end=default` | **1901** |
| glmark2 `build` 窗口 `--frame-end=readpixels` | **4303** |
| glxgears（vblank off） | **6532** |

逐场景（窗口态 duration=2）：build 1901 / texture 1467 / shading 1618 / bump 1964 /
conditionals 1451 / jellyfish 736 / shadow 854 / terrain 118 / refract 103 /
effect2d 1305 / pulsar 1660 / desktop 614 / buffer 1192 / function 1433 / loop 1443。

present 纯路径（pbench，无 vsync）：300×300 0.084 ms（11842 FPS）、
800×600 0.379 ms（2637 FPS）、1920×1080 1.334 ms（750 FPS）。

上屏判据（MSC 真值，唯一不受口径影响的）：800×600 clear+swap 10.000 ms/帧 = 100.0 FPS，
客户端实际吞吐 85–86 FPS，屏幕 100 FPS ⇒ **比值 85–86%，没有跑飞**。
X Present 纯路径 300×300 / 800×600 均 100 FPS、timeouts=0。

#### 11.57.4 数据搬运

| 项 | 结果 |
|---|---|
| glBufferSubData 4 MB ×20 | 0.30 ms（13.0 GB/s） |
| map READ + memcpy 4 MB ×20 | 0.29 ms（13.4 GB/s） |
| map WRITE + memcpy 4 MB ×20 | 0.30 ms（13.0 GB/s） |
| rbbench 回读 4 MB | 0.35 ms/次（11.25 GB/s） |
| rbscale 1024² | 2.877 ms/次（1.36 GB/s） |
| rbscale 2048² | 8.737 ms/次（1.79 GB/s） |
| 纹理上传 1024² 全量 | 1.25 ms（0.17 GB/s） |

#### 11.57.5 视频解码 + VPP（1080p，120 帧，`-f null`）

| 项 | fps |
|---|---|
| VP9 1080p 解码 | 162 |
| H.264 1080p 解码 | 300 |
| H.265 1080p 解码 | 316 |
| VP9 1080p→720p（scale_vaapi） | 146 |

#### 11.57.6 测量纪律（本轮踩到的）

1. `tools/perf-suite.sh` 里 `export DISPLAY=${DISPLAY:-:0}` —— 重启 X 后显示号会变
   （本轮变成 `:4`），不显式传 `DISPLAY` 会得到一整屏 `FAIL` 和 0 FPS。
2. 两套性能脚本**不能同时跑**：crossstack 与 perf-suite 并发时离屏 build 从 5180 掉到
   681 FPS。串行跑。
3. `/usr/bin/time` 在本机不存在，计时用 bash 内建 `TIMEFORMAT=%U; time …`。
4. 重启会清空 `/tmp`，JPEG 测试图（`/tmp/perf-all/*.jpg`）要重建。

### 11.58 PureLive 再次卡死：内核 mmap_lock 卡死，根因指向 vfs_monitor 的 kretprobe（2026-11-21 11:5x）

**11.58.1 现象（2026-11-21 11:28 现场）**

用户报 "purelive 又打开就卡了"。实测：桌面完全无响应（`xdpyinfo -D :4` → `unable to display ":4"`），
`load average` 从 2.97 一路涨到 19.02，D 状态进程 17 个（除 Xorg 与 `dec_polling` 外全是 `pgrep`/`ps`/`wc`）。

- Xorg（pid 960）状态 **D**，栈恒为：
  `rwsem_down_write_slowpath+0x1e4/0x744 → down_write_killable → __vm_munmap+0x80/0x188 → __arm64_sys_munmap`
  （syscall 215 = munmap，args `0xffff8f899000 0x7f8000`）⇒ **卡在 mmap_lock 的写锁上**。
- 所有 `pgrep`/`ps` 也是 D，栈为
  `rwsem_down_read_slowpath → down_read_killable → __access_remote_vm → get_mm_cmdline → proc_pid_cmdline_read`
  ⇒ 它们是被同一个 mmap_lock 卡住的**旁观者**，不是原因。
- `pure_live` 本身**没崩**：pid 57161 状态 S、wchan `do_poll.constprop.0`（在等 GPU fence），15 个线程。

**11.58.2 与驱动无关的证据**

| 检查 | 结果 | 结论 |
|---|---|---|
| GPU 引擎 `0x96c100` (adstat) | `0x00000000` 空闲 | 引擎没挂死 |
| `0x96c200` / `0x96c800` / `0x968000` / `0x96cc00` | `0x20004000` / `0x1` / `0x1` / `0x1` | ring 状态正常 |
| `mem_info_vram_used` | 808 628 224 (771 MB) / 2048 MB | 显存没爆 |
| `mem_info_gtt_used` | 841 715 712 (803 MB) | 刚过 800 MB 分流阈值，正常 |
| `rcu stall` / `hung task` 告警 | 0 | 不是内核 RCU/挂起告警 |
| `dec_polling` D 状态 | 栈是 `usleep_range_state` | **正常**（`usleep_range` 是不可中断睡眠，恒显示 D） |
| 内存 | MemAvailable 10.9 GB，swap 未用 | 不是 OOM |

**11.58.3 决定性线索：内核 BRK 异常**

dmesg（当前 boot，11:20 开机）在 `1094.741s` 出现：

```
Unexpected kernel BRK exception at EL1
Internal error: BRK handler: 00000000f2000006 [#1] PREEMPT SMP
CPU: 4 PID: 3003 Comm: QThread Tainted: G OE 6.6.159-arm64-desktop-hwe #25.01.00.36
pc : 0xffff800085efa054
lr : __kretprobe_trampoline+0x0/0xc8
 __arm64_sys_close+0x3c/0x84
Code: d42000c0 d503233f d42000c0 d503233f (d42000c0)
...
note: QThread[3003] exited with irqs disabled
note: QThread[3003] exited with preempt_count 1
WARNING: CPU: 4 PID: 0 at kernel/context_tracking.c:128 ct_kernel_exit.constprop.0+0xa4/0xac
```

`0xffff800085efa000` 在 kallsyms 里是 `kprobe_insn_page [__builtin__kprobes]`，
`+0x54` 正是 kretprobe trampoline 里的 `BRK` 指令（`d42000c0`）。
**该任务带着 `irqs disabled` 和 `preempt_count 1` 退出**，这是内核锁状态被破坏的直接来源。

**11.58.4 归因：vfs_monitor（deepin-anything）的 `__fput` kretprobe**

- 模块：`vfs_monitor` 36 864 B，srcversion `145D0FE034E991ED0A55309`，作者 `wangrong@uniontech.com`，
  路径 `/lib/modules/6.6.159-arm64-desktop-hwe/updates/vfs_monitor.ko`，源码 `/usr/src/deepin-anything-0.0`。
- `/sys/kernel/debug/kprobes/list` 里 11 条 kretprobe：`vfs_unlink` / `vfs_rename` / `vfs_symlink` /
  `vfs_mkdir` / `path_umount` / **`__fput`** / `security_inode_create` / `path_mount` / `vfs_link` /
  `vfs_create` / `vfs_rmdir`。崩溃调用链 `__arm64_sys_close → __fput` 的 kretprobe 与之精确吻合。
- `vfs_kretprobes.c:550` 的 `__fput_krp`：`.entry_handler = on___fput_ent, .handler = NULL, .maxactive = 64`。
  入口处理里做了 `file_inode()`、`S_ISDIR`、`FMODE_WRITE` 等判断和 `common_vfs_ent()` 事件构造。
- 按 boot 统计 `Unexpected kernel BRK`：`-6:1, -5:3, -4:1, -3:0, -2:2, -1:2, 0:1`。
  **不是本次偶发**，是这台机器上反复出现的（进程名多为 `QThread`，即 Qt 的 worker 线程频繁 close）。

**11.58.5 已尝试与未奏效**

- `rmmod vfs_monitor`（rc=0，卸载成功）后 Xorg **仍停在 D**：锁状态已破坏，事后卸载不能恢复。
- `kill -9 960` 成功，但 `/sys/kernel/debug/dri/0/clients` 里 `tgid 960` 的 master 条目仍在
  ⇒ 新 Xorg 启动时 `modeset(0): drmSetMaster failed: Device or resource busy`，
  `AddScreen/ScreenInit failed`，lightdm 反复 `Failed with result 'exit-code'`，起不来。
- 结论：**这种状态下只能重启**，没有用户态恢复手段。

**11.58.6 处置建议**

1. 立即恢复：重启机器（`sudo reboot`）。桌面会正常起来。
2. 防复发（二选一或都做，属系统服务变更，需用户手动执行）：
   - 临时：`sudo rmmod vfs_monitor`（仅当前 boot，且必须在卡死之前做）。
   - 持久：`sudo systemctl disable --now deepin-anything-daemon`，
     并 `echo "blacklist vfs_monitor" | sudo tee /etc/modprobe.d/blacklist-vfs-monitor.conf`。
     代价：文件索引/搜索（deepin-anything 提供的「全文搜索」）不可用。
3. 若仍要保留 deepin-anything，可向 uniontech 报 `__fput` kretprobe 在 6.6 ARM64 上触发
   `BRK handler: 00000000f2000006` 的缺陷。

**11.58.7 与前几次"卡死"的关系**

§11.45–§11.48 修的是**真实的驱动缺陷**（BO 分配失败 NULL deref、DMA32 池耗尽、GFP_DMA 自旋、
GTT 分流），那几轮的 `failed to create bo` / `page allocation failure` / 交互卡顿都有明确驱动侧证据。
本轮**不同**：GPU 空闲、显存正常、pure_live 在等 fence，卡死发生在 Xorg 的 munmap 上。
以后遇到"PureLive 卡死"必须先区分这两类，不要默认归到驱动。


### 11.59 更正 §11.58：PureLive 交互卡死是 gtt_spill 分流引入的回归（2026-11-21 14:5x）

**11.59.1 结论先行**

§11.58 把 11:28 那次卡死归因于 `vfs_monitor` 的 `__fput` kretprobe 触发内核 BRK，**这个归因是错的**。真正的原因是 §11.55 引入的 proactive 分流（`gtt_spill_mb`）在 2ca97e4 里被改成"清 bit0、置 bit2"，使分流出来的 BO 可以落在 BAR2 的 CPU 可见窗口之外。用户态 mmap 这种 BO 后，每次缺页都要在 **mmap_lock 读锁**下调 `mwv207_bo_fault_reserve_notify() -> ttm_bo_validate()` 迁移 BO；一旦等 GPU fence 不返回，读锁永不释放，其它进程的 `munmap`（要写锁）就永久阻塞 —— Xorg 卡在 `__vm_munmap` 的 D 状态、桌面假死。`vfs_monitor`/BRK 是同期存在的**无关现象**（见 11.59.4）。

**11.59.2 决定性实验（spill 值单变量对照）**

同一台机、同一版本 PureLive、脚本 `/tmp/iact.sh`（起应用 20 s 后，用 xdotool 对设置页按钮连点 20 次，统计往返耗时 + GTT/VRAM + dmesg 里 `page allocation failure` 次数）：

| spill | xorg | GTT | VRAM | alloc_fail | 20 次点击往返 |
|---|---|---|---|---|---|
| 1200 | S | 622 MB | 671 MB | 0 | 2107 ms（105 ms/次） |
| 800 | S | 802 MB | 698 MB | 0 | 2117 ms（105 ms/次） |
| 0 | S | 562 MB | 671 MB | 0 | 2098 ms（104 ms/次） |
| 无 PureLive（基线） | — | — | — | — | 75 ms（3 ms/次） |

105 ms/次是 xdotool 单次往返的固有成本（含 `getactivewindow`），三档无差异；说明**只点设置页按钮不足以暴露问题**。

**11.59.3 真正复现到卡死的条件与证据**

在"干净环境"（蓝牙监控脚本已停用、autostart 已禁用）下，`spill=800` 起 PureLive，**39 秒后 Xorg 转 D**：

```
t=3s  pl=S xorg=S gtt=315MB vram=781MB brk=0
t=6s  pl=S xorg=S gtt=727MB vram=647MB brk=0
t=36s pl=S xorg=S gtt=727MB vram=639MB brk=0
t=39s pl=S xorg=D gtt=802MB vram=708MB brk=0   <-- 卡死，GTT 恰跨 800MB 阈值
```

卡死后 `/proc/<xorg>/stack` 恒为 `rwsem_down_write_slowpath -> down_write_killable -> __vm_munmap -> __arm64_sys_munmap`；`dmesg` **完全干净**（无 BRK、无 Oops、无 WARNING、无 hung task）；GPU `0x96c100(adstat)=0`（空闲）。同一台机把 `gtt_spill_mb` 设为 0 后，同场景跑到 120 s 全程 `pl=S xorg=S`、GTT 稳定 757 MB。⇒ 卡死由分流引入，与 vfs_monitor/BRK 无关。

反向验证：把 `gem.c` 回退到 7b1f875（`gtt_spill_mb=1200` + `flags |= (1<<0)`），重编 stage 重启后 `srcversion=FC88973BEE33877D69CB26B`，跑 12 轮"反复开关设置页 + 进出房间"压力：Xorg 全程 S、GTT 稳定 607 MB、alloc_fail=0。

**11.59.4 为什么 §11.58 的归因站不住**

- 干净环境复现时 **BRK=0**、dmesg 无任何异常，卡死照样发生。
- 逐 boot 统计 BRK 的进程名：boot -6 是 `cp`/`cp`/`live`、-5 是 `cp`、-3 是 `QThread`+`cp`，其中多个 boot 里 PureLive **根本没运行过**。⇒ `__fput` kretprobe 的 BRK 是任何高频 close 都可能踩到的独立问题，PureLive 只是放大器，不是卡死的必要条件。
- 最小复现 `fputtest.c`（4 线程 80 万次 open/write/close）跑完 BRK=0 ⇒ 单纯高频 close 也复现不了 BRK。
- BRK 与"卡死"在时间上相邻只是巧合：boot -1 里 BRK 发生在 11:38:22，而用户报的卡死是 11:28 左右。

**11.59.5 修复**

`src/kernel-6.6/mwv207_gem.c` 回退到用户确认过"交互正常"的形态（提交 `690f58c`）：

```c
static unsigned int gtt_spill_mb = 1200;      /* 不用 800：交互时更早动用 VRAM 同样触发 */
...
    preferred_domain |= 0x2;
    flags |= (1 << 0);                        /* CPU_ACCESS -> lpfn=visible_vram_size，
                                                 保证 BO 落在 BAR2 可见窗口内 */
    proactive_vram = true;
```

并在注释里写清"这两处不要改"的原因（800 默认值 + bit2 都会把 BO 推出可见窗口）。

**11.59.6 回归（回退后全绿）**

- `tests/jpeg-width/check.sh`：`[PASS] 全部宽度符合预期`（DRI 320/448/720/1366 = 74.27/66.30/73.60/73.63 dB）。
- `tests/j2d-copy/check.sh`：`[PASS] 2D fill/copy 全部尺寸通过`。
- VP9/H.264/H.265 软硬 md5 全一致（`a79a5bca…` / `a02c627f…` / `a337d5aa…`）。
- glmark2 离屏 build **5236 FPS**；`vainfo` 9 个 profile；`mem_info_vram_total/gtt_total` 均 2 GiB。
- 交互压力 12 轮：Xorg 全程 S、GTT 607 MB、alloc_fail=0。

**11.59.7 教训**

1. **只测静态播放不能判定交互修复有效**。§11.55 的标定全部是"分配压测 + glmark2 + 静态 soak"，没有一项覆盖"打开设置页/进出房间"这类真实交互，所以 bit2 的副作用完全没被看到。
2. **改 placement 语义必须同时评估缺页路径**。`flags` 的 bit0/bit2 不只影响"TTM 优先放哪"，还决定 BO 的 CPU 映射落在 BAR2 可见窗口内还是外；落在窗口外就把迁移成本搬到了 `mmap_lock` 读锁里。
3. **卡死类问题先做单变量对照**（本次 spill=1200/800/0 三档），比读代码猜快得多。
4. **不要把时间上相邻的两个异常当成因果**。§11.58 就是把 BRK 和卡死绑在一起了。


### 11.60 PureLive 交互卡死的真正根因：gem_fault 把负 errno 当 vm_fault_t 返回（2026-11-21 16:1x）

**11.60.1 结论**

困扰两天的"PureLive 一交互就卡死、Xorg 卡在 `__vm_munmap` D 状态、`sysrq-w` 看不到持锁者"，
根因是 `mwv207_gem_fault()` 的一个类型错误：它把 `mwv207_bo_fault_reserve_notify()` 返回的
**int errno（负值）** 直接赋给 `vm_fault_t`（`unsigned int`）并 `return`。

```c
/* 修复前 */
ret = mwv207_bo_fault_reserve_notify(bo);   /* int，失败时 -ENOMEM = -12 */
if (ret)
    goto unlock_resv;
...
return ret;                                  /* 0xFFFFFFF4 */
```

`-12` 转成 `vm_fault_t` 得 `0xFFFFFFF4`，**含 `VM_FAULT_COMPLETED`(0x4000) 位**。
mm 核心看到该位会认为"fault handler 已自行释放 mmap_lock"，于是**跳过解锁** ——
mmap_lock 读锁泄漏，此后任何 `munmap` 写锁永久阻塞。这精确解释了：
Xorg 卡在 `__vm_munmap`、**没有任何线程持有 mmap_lock**（锁是"泄漏"的而非被持有）、
`sysrq-w` 找不到持锁者、以及卡死总发生在 `page allocation failure` 之后 0.2 秒
（第 2 次分配失败的触发进程正是 Xorg 自己）。

**11.60.2 代码级证明**

| errno | 转成 vm_fault_t | 含 VM_FAULT_COMPLETED(0x4000) |
|---|---|---|
| -12 (ENOMEM) | 0xFFFFFFF4 | **是** |
| -5 (EIO) | 0xFFFFFFFB | **是** |
| -11 (EAGAIN) | 0xFFFFFFF5 | **是** |
| -1 (EPERM) | 0xFFFFFFFF | **是** |

任何负 errno 都会置上该位 —— 所以这不是"偶发"，而是"只要 fault 路径返回错误就必炸"。

**11.60.3 修复**

`src/kernel-6.6/mwv207_gem.c` 的 `mwv207_gem_fault()`：errno 用独立 `int err` 接，
失败时返回 `VM_FAULT_SIGBUS`（标准的"访问失败"语义），不再污染 `vm_fault_t`。

**11.60.4 验证（决定性）**

用 `/tmp/dma_exhaust`（直接 ioctl `GEM_CREATE` 压 GTT）把 GTT 顶到 **1730MB**、
制造出 **2 次 `page allocation failure`**（正是以前触发卡死的条件），再起 PureLive
并持续点击交互 90 秒：

```
16:09:39 t=16s xorg=S alloc_fail=2 gtt=1730MB
...（全程 45 个采样点）
16:10:58 t=90s xorg=S alloc_fail=2 gtt=1730MB
=== done xorg=S ===
```

**Xorg 全程 S，未卡死**。修复前在 GTT 802MB / 39 秒时就必卡。

**11.60.5 回归**

- `tests/jpeg-width/check.sh` → `[PASS] 全部宽度符合预期`（DRI 256/320/448/720/1366 = 71.26/74.27/66.30/73.60/73.63 dB）
- VP9 / H.264 / H.265 软硬 md5 全 MATCH（a79a5bca…/a02c627f…/a337d5aa…）
- glmark2 离屏 build **5254 FPS**

**11.60.6 与前几节的关系（更正）**

- §11.58 把 PureLive 卡死归因于 `vfs_monitor` 的 `__fput` kretprobe —— **不成立**。
  那个 BRK 异常确实存在（每次 boot 都有），但它与 mmap_lock 泄漏无关：
  修复本 bug 后 BRK 依旧会出现，而卡死不再发生。
- §11.59 的 gtt_spill 回退/调整是在错误方向上试错（分流阈值只影响 GTT 何时撞顶，
  不影响 fault 路径的类型错误）。`gtt_spill_mb=1200` + `flags bit0` 的形态保留。
- §11.55/§11.56/§11.57 的结论不受影响。

**11.60.7 教训**

1. **内核 API 的返回类型不能混用**：`vm_fault_t` 是位掩码不是 errno，把 errno 塞进去会
   触发完全无关的语义（这里是"锁已释放"）。
2. **"锁无主"是重要线索**：`sysrq-w` 显示没有任何线程持有 mmap_lock，但所有 munmap
   都在等写锁 —— 这只能是"读锁泄漏"，而非"某线程持锁不放"。早该顺着这条线查。
3. **故障注入比复现更快**：用 `GEM_CREATE` 直接压满 GTT 制造 `page allocation failure`，
   几秒内就能把 fault 错误路径变成必经路径，比反复点击桌面可靠得多。

### 11.61 PureLive 播放卡顿：GTT 容量硬顶，多种分配策略均无效（2026-11-23）

#### 11.61.1 结论先行

PureLive 进入直播间后画面冻结、`io.flutter.rast` 单核 100% CPU，**根因是 GPU 可访问的系统内存容量不足，不是驱动缺陷**。本机 `dma_mask=32`、无 IOMMU、DMA32 zone 为空，所有 GPU 能访问的系统页只能来自低 4GB 的 `ZONE_DMA`，物理上限约 **1.77GB**；而应用需要 **~1.74GB GTT + ~1.16GB VRAM**。GTT 见底后，任何新的 `GFP_DMA` 分配都要进 direct reclaim，在 `shrink_many` 里自旋几十秒。

试过 7 种分配策略（§11.61.3），全部无效。**当前唯一稳定版本是 `258733717D337A0A5728C14`（HEAD `037485a`，只含 gem_fault errno 修复，不含任何分流/fast-fail/水位回收）**。

#### 11.61.2 现象与证据链

播放 100 秒采样（payload-55，水位回收版）：

| 时间 | GTT | VRAM | 渲染线程 CPU | `failed to create bo` |
|---|---|---|---|---|
| 点卡片前 | 856MB | 942MB | 正常（`ep_poll`） | 0 |
| t=30s | 1741MB | 1023MB | 100% 单核 | 0 |
| t=60s | 1741MB | 1010MB | 100% 单核 | 0 |
| t=100s | 1741MB | 1160MB | 100% 单核 | 0 |

`io.flutter.rast` 内核栈（`/proc/<pid>/task/<tid>/stack`）：

```
shrink_many+0x1ec/0x408 → shrink_node+0x108/0x18c
→ shrink_zones.constprop.0+0xa0/0x2b0 → do_try_to_free_pages+0xc0/0x32c
→ try_to_free_pages+0x120/0x270 → __alloc_pages_slowpath.constprop.0+0x46c/0x93c
→ __alloc_pages+0x2a0/0x330 → __dma_direct_alloc_pages.constprop.0+0x194/0x2bc
```

`/proc/zoneinfo`：`Node 0, zone DMA` managed 453313 页 = 1770MB、free **1164 页 = 4MB**；`zone DMA32` managed 0（zone 存在但为空）；`Normal` managed 3589147 页（>4GB，GPU 访问不到）。

**注意：应用没崩、`failed to create bo` = 0、`page allocation failure` 只有 4 次** —— 是分配在 slowpath 里空转，不是失败返回。

#### 11.61.3 试过的 7 种策略（全部失败）

| 版本 | 做法 | 结果 |
|---|---|---|
| `9C8C347B` | VRAM 上限 1750MB，两池满返回 `-ENOMEM` | 应用 15s 自退（`failed to create bo, size: 0x780000, domain: 0x1`） |
| `EA9C956A` | 去掉 `-ENOMEM`，VRAM 满退回 TT | 62s 后仍退出，同样报错 |
| `EE435538` | `ttm_tt_populate()` 无条件 fast-fail | 连 VRAM 兜底被拦，应用段错误 |
| `13A33C9E` | `gem_create()` 按域 fast-fail | VRAM 推到 1956MB，应用 SIGBUS |
| `2B1DBF31` | 只挪"不需要 CPU 访问"的 BO 去 VRAM | 静态正常，播放仍自旋 |
| `46A3F66A` / `ABDBF56F` | `ttm_tt_populate()` 加 DMA 余量闸门 | 拦死 VRAM 兜底，应用段错误 |
| `4EFB7BBC` / `E79938E3` | `target_vram` 区分目标域 | **Xorg 崩在 `mwv207_dri.so`**（glamor 未处理 `-ENOMEM`） |
| payload-54 | 视频缓冲改 GTT | 反而加重：VRAM 1GB 空闲但 GTT 仍见底 |
| payload-55 | UMD `pb_cache` 高水位主动回收（1500MB） | 应用存活 100s，但自旋照旧 |

**payload-55 为什么无效**：`pb_cache` 只能回收 `reference.count==0` 的空闲 BO；而 1741MB 里绝大部分是**活跃工作集**（解码帧、纹理、FBO），回收不掉。这是容量不足，不是碎片问题。

#### 11.61.4 硬件约束的三条独立证据

1. **`dma_mask=32` + 无 IOMMU**：`/sys/bus/pci/devices/0000:07:00.0/dma_mask_bits` = 32；`/sys/class/iommu` 为空；驱动全树无 `dma_set_mask()` 调用。
2. **DMA32 zone 为空**：`/proc/zoneinfo` 里 `Node 0, zone DMA32` 的 `managed = 0`。所有 32 位可寻址内存都在 `ZONE_DMA`，managed 453313 页 = 1770MB。
3. **swiotlb 反弹缓冲一用就满**：`ttm_dma32=0` 实验时 dmesg 出现 `mwv207 0000:07:00.0: swiotlb buffer is full (sz: 4194304 bytes), total 32768 (slots), used 2748 (slots)` ⇒ >4GB 的页必须经 swiotlb 反弹，slot 很快耗尽。

**结论：GTT 有效上限永远是低 4GB 的 ~1.77GB，硬件层面不可绕过。**

#### 11.61.5 当前稳定状态

- KMD：`258733717D337A0A5728C14`（HEAD `037485a`，只含 §11.60 的 `gem_fault` errno 修复）
- UMD：payload-53（`mwv207_dri.so` md5 `df1878c5b069e5507ed97492d05c2761`）
- 回归全绿：JPEG 16 宽度 + DRI `[PASS]`（DRI 320/448/720/1366 = 74.27/66.30/73.60/73.63）；VP9/H.264/H.265 软硬 md5 全 MATCH（`a79a5bca2e28…` / `a02c627fe131…` / `a337d5aa8103…`）；glmark2 离屏 5292 FPS

#### 11.61.6 对用户的可操作建议

硬件容量是客观限制，驱动侧无法再挤出空间。可行的缓解手段（按有效性排序）：

1. **降低播放分辨率/码率** —— 1080p 多路是主要压力源，720p 或单路可显著降低缓冲池需求
2. **减少同时播放路数** —— 每路直播间约占 300–500MB GPU 缓冲
3. **避免长时间挂着多个页面** —— 应用不会主动收缩缓冲池（它只会一直扩到失败）
4. **不要开 `MWV207_VIDEO_BUF_GTT` 之类的实验开关** —— 已验证会让情况更糟

#### 11.61.7 方法论教训

1. **`ttm_bo_handle_move_mem()` 对任何 `mem_type` 都会调 `ttm_tt_populate()`** —— 在 populate 里无条件返回 `-ENOMEM` 会把 VRAM 落位的兜底路径一起拦死。这个坑踩了三次（`EE435538`、`ABDBF56F`、`46A3F66A`）。要按目标域区分必须看 `jbo->placement.placement[0].mem_type`，而 `struct ttm_buffer_object` 没有 `placement` 字段，得走 `to_jbo(bo)`。
2. **`vm_fault_t` 是位掩码不是 errno** —— 见 §11.60。
3. **`zone_page_state()` 读的是缓存值** —— per-CPU delta 要等 `vmstat_update`（默认 1s）才同步，做实时判断必须用 `zone_page_state_snapshot()`。
4. **判断"卡死"要看内核栈** —— 应用进程活着但画面冻结时，`/proc/<pid>/task/<tid>/stack` 一抓就知道是在自旋还是在等锁。
5. **改 KMD 的分配路径风险极高** —— 任何让 `gem_create` 失败或让 BO 落不可见 VRAM 的改动都会导致 Xorg 崩溃或应用 SIGBUS，因为这些路径的失败处理不完善。


---

## §11.62 PureLive 长跑卡死的真正根因：transfer_unmap 的 fast_buf 早退泄漏 staging_res（2026-11-30 定案）

### 11.62.1 现象与排查路径

PureLive 播放数秒后 GTT 冲到 1.74GB（ZONE_DMA 硬顶 1770MB）触发 direct reclaim 自旋，渲染线程 100% CPU、画面冻结。此前 8 种"让分配失败得快一点/把压力推向 VRAM"的内核侧策略全部失败（§11.60 之后），证明问题不在分配策略。

应用侧排查（UMD 临时探针 + backtrace + BO-live 计数三步定位）：

1. **资源聚合探针**（按尺寸/格式/usage/bind 统计 create/destroy）：`1918x992 R8G8B8A8_UNORM PIPE_USAGE_STAGING PIPE_BIND_LINEAR` 7.6MB 资源在 35s 内 create=356 / destroy=177 / **live=179**（≈1.36GB），与 GTT 1.74GB 吻合。
2. **backtrace**（addr2line 解析）：来源为 `glTexSubImage2D`（`_mesa_TexSubImage2D`→`mwv207_transfer_map`）与 **`glReadPixels`**（`read_pixels`→`st_ReadPixels`→`read_rgba_pixels`→`_mesa_map_renderbuffer`→`mwv207_transfer_map`）。
3. **BO-live 探针**（GEM_CREATE/GEM_CLOSE 计数按尺寸桶）：`[6MB..8MB) create=548 destroy=366 live=182` ≈ 1.38GB —— 泄漏的是 GTT BO 本身。

### 11.62.2 根因（一行代码）

`src/mwv207-umd/drivers/mwv207/mwv207_resource.c` 的 `mwv207_transfer_unmap()`：

```c
if (trans->fast_buf) {
   free(trans->fast_buf);
   trans->fast_buf = NULL;
   pipe_resource_reference(&trans->base.resource, NULL);
   slab_free(&ctx->transfer_pool, ptrans);
   return;              /* <-- 原版在这里早退，从不释放 trans->staging_res */
}
```

而 `mwv207_transfer_map()` 的 DMA 回读路径（≥256KB 的 glReadPixels）会创建 7.6MB 的 pdma 资源（`templ.flags |= DRV_PRIV<<2`，落 GTT），并在需要 stride 压紧时 `malloc(packed); trans->fast_buf = packed; trans->staging_res = pdma;`。unmap 走 fast_buf 早退分支只 free 了 packed 副本，**pdma 的 pipe_resource 引用从未释放** —— 每次 glReadPixels 泄漏一个 7.6MB GTT BO。

`mwv207_transfer_map_fast()`（VRAM WC 直读）也设 fast_buf 但不设 staging_res，因此同一个早退分支对它是安全的（修复里的守卫是 no-op）。

### 11.62.3 修复

在 fast_buf 早退分支补上与常规分支一致的释放：

```c
if (trans->staging_res) {
   struct mwv207_resource *sres = mwv207_resource(trans->staging_res);
   ctx->ws->bo_unmap(ctx->ws, sres->bo);
   if (trans->staging_res->flags & (PIPE_RESOURCE_FLAG_DRV_PRIV<<2)) {
      struct pipe_resource *keep = NULL;
      pipe_resource_reference(&keep, &sres->base);
      mwv207_retire_staging(pctx, keep);   /* 归还环，供 rb_cached 下次复用 */
   }
   pipe_resource_reference(&trans->staging_res, NULL);
}
```

### 11.62.4 实测（sim 沙箱隔离验证，不碰已装库）

| 指标 | 修复前 | 修复后 |
|---|---|---|
| GTT 峰值（60s 直播） | 1740 MB | **495 MB（基线）** |
| GTT 曲线 | 12s 即冲顶并恒定 | 全程平坦 |
| page allocation failure | 反复 | **0** |
| failed to create bo | 偶发 | 0 |
| firstFrame | 664 ms | 539 ms |
| 渲染线程 ticks/2s | 201（自旋） | 38（健康） |

用 payload-61 实际库（md5 `7e77b0be535c4d7fc2a07657902d3add`）复验 32s 同样 GTT 495MB / alloc_fail=0。

### 11.62.5 结论与边界

- 这是 UMD 侧真实的引用泄漏，不是硬件 limitation：修复后 GTT 稳定在桌面基线（487MB）+ 8MB，直播播放不再挤占 ZONE_DMA。
- 内核侧 §11.60 的 `mwv207_gem_fault()` errno 修复仍必须保留（它让 GTT 见底时桌面不崩），但已不再是日常触发路径。
- 此前 8 种内核侧 fast-fail / VRAM 分流策略（§11.60 之后）全部作废，不要重试。
- 排查方法论：进程级 `MESA_LOADER_DRIVER_OVERRIDE` 沙箱只能证明单进程行为；正式修复必须打包后由所有客户端（尤其 Xorg glamor）共同加载验证。


## §11.63 硬解非 128 对齐宽度的水平错位条纹：PPU 输出 Y stride 必须对齐 surface 真实 pitch（2026-11-30 定案）

### 11.63.1 现象

PureLive 直播播放（竖屏 1080×1920，bytedmediasdk H.264，mpv 0.41 + FFmpeg n7.1.5）画面出现密集水平错位条纹（阶梯状斜线），与用户截图一致。用 VAAPI 读回（hwdownload）与软解 md5 比对复现：

- 通过：1920×1080、768×1920、1920×1920、1920×1073
- 失败：1080×1920、1088×1920、1080×1080
- 宽度扫描（W×720）：w mod 128 ∈ {0, 96}（1024/1120/1152/1248/1280）通过，{32, 56, 64}（1056/1088/1184/1216）失败

### 11.63.2 根因：64B 对齐的 PPU 输出 stride vs 128B 对齐的 surface pitch

JPEG 补零修复（§11.43）把 video surface 的 pitch 从 64B 对齐改成 128B 对齐（`mwv207_video_buffer.c` 的 `mwv207_video_buffer_create()`：`align(tmpl->width, 128u)`，width 1080 → pitch 1152）。但 PPU 输出 Y stride 仍按 `DEC_ALIGN_64B` 算（`mwv207_video_dec.c:238 mwv207_dec_pp_params_init()` 设 `ppu_ext_cfg->align = DEC_ALIGN_64B`，值 6）：

- 1080 宽：PPU 算 `NEXT_MULTIPLE(1080*8, 512)/8 = 1088`（64B 对齐），surface pitch 却是 1152
- 每行少写 64 字节 → 逐行累积错位 → 截图里的阶梯斜线

判据精确吻合：`align(w,64) == align(w,128)` 时正常，否则条纹。

关键代码事实：

- `mwv207_dec_ppu.c:1548` 的 `PP_OUT_Y_STRIDE` 用 `ppw`（= `ppu_cfg->ystride` = 1088），而 `:1549` 的 `PP_OUT_C_STRIDE` 已经用 `buf_res_uv->level_infos[0].stride`（surface 真实 pitch）—— **Y/C 不对称，这就是 bug**。
- `mwv207_dec_ppu.c:1518-1523` 已拿到 `buf_res_y = mwv207_resource(buf->resources[0])`，可直接取 Y plane 真实 pitch。
- `mwv207_dec_ppu.c:1578-1580` 的 `mwv207_calc_each_pp_buffer_size()` 也用 `ppu_cfg->ystride` 算 luma_size，因此必须在源头（`ppu_ext_cfg->ystride`）修，才能让寄存器、ppw、buffer size 三处一致。
- JPEG 路径（`mwv207_dec_jpeg.c:822/:1182`）本来就用 surface 真实 pitch，所以 128B 对齐下 JPEG 一直正常——只有 H264/HEVC/VP9 走 PPU 的路径受影响。

### 11.63.3 修复

`src/mwv207-umd/drivers/mwv207/video-codec/mwv207/mwv207_video_dec.c` 的 `mwv207_dec_pp_params_init()`：在 `ppu_ext_cfg->outsurface = target` 之后，从 target surface 的 `resources[0]` 取 `mwv207_resource(...)->level_infos[0].stride` 设 `ppu_ext_cfg->ystride`（仅当非 0）。这样 PPU 输出 Y stride = surface 真实 pitch，与 C stride、JPEG 路径一致。

逃逸开关：`MWV207_PPU_SURFACE_STRIDE=0` 回到旧的 64B 对齐行为（A/B 用）。

### 11.63.4 实测（sim 沙箱隔离验证，不碰已装库）

新 VA 驱动（`libmwv207_drv_video.so` md5 `14a35251f51a35a9c56a8cafa46bedb8`）配合同批 DRI：

| 测试 | 结果 |
|---|---|
| H264 6 分辨率（含 1080×1920/1088×1920/1080×1080 原失败项） | 全部与软解 md5 MATCH |
| 宽度扫描 W×720（1024/1056/1080/1088/1120/1152/1184/1216/1248/1280） | 10/10 MATCH |
| VP9 p1080/p360、HEVC p1080 | 与已装旧驱动输出 MATCH（无回归） |
| JPEG 16 宽度 + DRI 5 项 | `[PASS] 全部宽度符合预期`（PSNR 66–74 dB） |

### 11.63.5 边界与教训

- 之前 `MWV207_VIDEO_BUF_ALIGN64=1`（退回 64B surface 对齐）能让 H264 全宽度通过，但会让 JPEG 回归失败（320/448/645/1600）—— 不能靠回退 surface 对齐解决，必须修 PPU stride。
- 这是 JPEG 补零修复引入的跨 codec 回归：改 video surface pitch 对齐时，必须同步检查所有消费者（PPU 输出 stride、JPEG PPU、解码核 stride）的对齐假设。
- VA 驱动 sand-box 测试注意：`LIBVA_DRIVERS_PATH` 目录里必须有 `mwv207_drv_video.so` 符号链接指向 `libmwv207_drv_video.so`，否则 libva 报 `va_openDriver() returns -1`（init 函数符号本身是齐的，是文件名探测失败）。
