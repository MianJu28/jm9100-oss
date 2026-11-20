# 交接：回读路径优化（tiled → linear）

> ⚠️ **本文已过期（2026-11-20）** —— 其中的 md5、KMD srcversion、
> 「二、要做的」状态都已变化。最新交接单见 `docs/HANDOFF-20261120.md`。
> 本文保留仅作历史参考：§11.29/§11.30 的原始任务描述仍有价值。

生成时间：2026-11-19 08:06（会话上下文耗尽前的交接单）

## 一、已经完成、不需要重做的

| 事项 | 结论 | 提交 |
|---|---|---|
| 离屏 1.48× 差距 | **不存在**，是 glmark2 跨栈口径幻觉（§11.27） | 14c3027 |
| 回读慢根因 | 硬件做**整面转换**，矩形 box 无效；速率 0.39 Gpx/s，厂商 1.8 Gpx/s（§11.28） | 6f3141c |
| verify 脚本假失败 | 探针 XMapRaised + 每帧提升 + 3 次重试，连跑 3/3 PASS=4 | a80d96d |
| 小 box CPU 定点回读 | 已实现并装机，像素级 0 差异；1px@800×600 1.58 ms→107 µs（§11.29） | 001c55a |
| DDX overlay 零拷贝 | 正常，`plane 35 crtc=crtc_0 fb>0` | — |
| glmark2 全屏闪烁/黑横条 | WIN0 每帧开关 + 无 vblank latch + 全屏抢了 flip；三处已修，全屏走 page flip（§11.31） | 本条 |
| 拷贝路径 vs 厂商栈 | 差距是「有没有拷贝」；拷贝本身 15 GB/s 已到上限（§11.32） | 本条 |
| 窗口态零拷贝实测 | 固定 ~4 ms 缓冲释放延迟，比拷贝慢 3–25×，保持 overlay 默认关（§11.33） | 本条 |

已证伪、**不要重复**：D5 三窥孔（§11.25）、GPU 提频、带宽饱和论（§11.18）、
overlay 快于拷贝（§11.23）、KMD async 提交（§11.22）、CRTC_GET_SEQUENCE 轮询（§11.24）、
指令级 shader 对比（§11.27，我们的 FS 只有 1 条 NOP，VS 14 条已近最优）。

## 二、要做的（按顺序）

### ① 小 box 走 CPU 定点读取（✅ 已完成 2026-11-19，见 §11.29）

结果：`MWV207_READBACK_FAST`（默认开）=1 时，面积 ≤64×64 的纯读映射直接按 tile 布局
在 CPU 反平铺；`cmp`/`tiledump`/`tsprobe` 像素级全 0 差异；1px@800×600 1.58 ms→107 µs。
以下为原始任务描述，留档：

- 落点：`src/mwv207-umd/drivers/mwv207/mwv207_resource.c` 的 `mwv207_transfer_map()` READ 分支
- 逻辑：box 面积 < 阈值（建议 64×64）且源 `mode == MWV207_SUPERTILED` 时，
  自己按 tile 布局算出命中 tile，`memcpy` 出对应像素，跳过 GPU blit
- tile 布局依据：`mwv207_blit.c:495-560` 里 `0x5028 = 4`、`0x5027 = 0x40`（4×4 tile，块行 0x40）
- 必须加回退开关 `MWV207_READBACK_FAST=0`（风格参照 `MWV207_STAGING_REUSE`）
- 验收：`tests/perf-probes/readsize` 800×600 单像素 1.58 ms → ~10 µs；像素级比对用
  `tests/shader-peephole/peep.c`（EGL surfaceless，`peep <out.rgba> [ref.rgba]`，比对 `maxdiff`）

### ③ 反汇编找矩形 untile（收益更大，工作量大）

- `objdump -d /usr/lib/aarch64-linux-gnu/libdrm_jmgpu.so.1.0.0`，看 `jmo_SURF_FillFromTile`(0x42020)、
  `jmo_HARDWARE_FillFromTileStatus`(0x9f7c0)、`ClearTileStatusWindowAligned`(0xcb774)
  往哪些寄存器写窗口参数；若有窗口语义，可复用到我们的 blit 上

## 三、环境与命令（都已验证）

```bash
# UMD 迭代（增量约 5 秒，不用重启 X、不用切栈）
cd ~/jm9100-oss && ./tools/build-umd.sh
sudo install -m 0755 ref/oh-mesa/User_source_code/mesa-24.1.2/build-full/src/gallium/targets/dri/libmwv207_dri.so \
     /usr/local/lib/mwv207-oss/libmwv207_dri.so

# 回读基准（GLX，需 DISPLAY）
export DISPLAY=:0
~/bench/readsize 800 600 10        # 单像素回读面积扫描
~/bench/xzbench 800 600 500        # 填充速率

# overlay 结构验证
echo 666 | sudo -S -p "" env SUDO_PASS=666 DISPLAY=:0 ./tools/verify-overlay-present.sh

# DDX 重编（需先建 xserver 树，重启后 /tmp 已清空）
./tools/build-xglamor.sh --build && ./tools/build-xddx.sh --build
```

## 四、当前现场

- 栈：OSS 用户态 + OSS KMD（`srcversion=0424A72F6E0A1D5FB5CAE52`，含 §11.31 WIN0 vblank 落盘、§11.35 DMA 跨行合并）；X `:0`；lightdm active
- 客户端实际加载的 UMD 是 `/usr/local/lib/mwv207-oss/mwv207_dri.so`（md5 `bdd1217bf80b9cd7873ed778a9599d64`，HEAD 构建 + `RUNPATH=$ORIGIN`）；`libmwv207_dri.so` 只是构建树产物名，装它不会生效（§11.36.4）
- DDX `mwv207oss_drv.so` md5 `8f9305e7ec743eabc961dc4043faf082`（overlay 默认关、全屏强制 flip、EBUSY 推迟完成）
- **默认行为**：全屏 Present 走主平面 page flip；窗口态走 glamor 拷贝；零拷贝 overlay 需 `Option "OverlayEnable" "On"` 且只服务非全屏窗口
- git：见本条提交，工作树干净；文档已追加 §11.29–§11.38；两栈基线在 `tests/perf-probes/results/{oss,vendor}-stack-20261119.txt`
- 2026-11-19 22:56 现场：glamor 模块为**干净发布构建**（`/usr/lib/xorg/modules/libglamoregl.so` md5 `5306a7d519dd96e61b337a19de2f0170`，含 0001 blit 快路径 + `GLAMOR_NO_BLIT` 开关，无 `MWV207DBG` 诊断）；诊断版留在 `~/bench/libglamoregl-debug.so`（md5 `8611ad7f946ec6108746d2c6d1de4f9b`），需要 A/B 时再原子替换。§11.38 已证明 overlay 窗口态慢 11×（完成事件钉下一个 vblank），保持默认关闭。
- 2026-11-19 23:50 现场：glamor blit 快路径**已纳入换栈流程**（commit `84ec01c`）——`tools/build-xglamor.sh` 加 `--install-only` 与原子替换（`.new` + `mv`），`switch-mwv207.sh` 的 `umd install` / `all install`（阶段 1d）/ `umd check` / `umd_do_rollback` 都会带上它；`umd check` 输出 `[OK] glamor blit 快路径在位 (5306a7d519dd)`。以后 ostree 部署切换把 `libglamoregl.so` 换回原版后，跑一次 `umd install` 即可恢复，不再静默退化 2.1×。
- 2026-11-19 18:45 现场变动：为加 `MWV207_RES_DEBUG` 诊断，我原地 `cp` 覆盖了 Xorg 已 mmap 的 `mwv207_dri.so`，Xorg 段错误，lightdm 把新 server 拉到 **`:1`**（原 `:0` 已结束）。当前 `DISPLAY=:1`；装机 UMD 是带诊断打印的构建（与 `payload-50` 的 MANIFEST 不一致，`umd verify` 会提示）。教训：装 `.so` 必须"写临时名 + `mv` 原子替换"，绝不能 `cp` 覆盖运行中进程已映射的文件。要回到干净载荷：`sudo ./switch-mwv207.sh umd install --force`
- 脚本化安装已验证（2026-11-19 18:22 X 重启后）：DDX/Xorg 核心/UMD 三者 md5 与构建树一致（Xorg 核心 `91ee2d4bc2d75468099a0d2cdd230014`）；`umd verify` 全通过（glamor、VA-API、OpenCL、EGL 全管线）；回读 800×600 1px 3.2–3.4 µs / 整面 ≈1410 µs；glmark2 窗口 1270、全屏 522（与 §11.36 基线 1267/582 一致，全屏走主平面 flip，`grep -c "still busy"`=0）
- 2026-11-20 01:32 现场：**JPEG baseline 硬件解码已打通**（commit `e9d5386`）——
  KMD `srcversion` 仍是 `0424A72F6E0A1D5FB5CAE52`，但 `mwv207_pipe_dec.c` 的完成判据
  改动需要重启才生效（当前运行中的模块还是旧的 `(stat & 0x1100)` 版本，
  **不重启则 JPEG 仍 TDR**）。装机 VA 库 `/usr/local/lib/mwv207-oss/libmwv207_drv_video.so`
  md5 `1ee8ac149e4272a7f2412bf40d2aa088`。`vainfo` 应报 `VAProfileJPEGBaseline : VAEntrypointVLD`。
  1080p 76.82 dB / 4K 79.39 dB；**宽度 slack≥16 的图（320/448/720/800/1366/1440/1600 等，
  16 的倍数里占 224/256）仍报 STRM_CORRUPTED**，详见 `docs/UNRESOLVED.md` 该节。
- 换栈入口已统一：`sudo ./switch-mwv207.sh umd install`（或 `all install`）现在同时装 UMD 载荷、自建 DDX `mwv207oss_drv.so` 与打了 present overlay 补丁的 Xorg 核心，回滚时一并还原；`--no-ddx` 可跳过。KMD 装完会重建 initramfs（否则重启仍加载旧模块）。当前载荷 `payload-50`（`24.1.2-fullstack-r40`）。

## 五、硬约束

- 切 KMD / 显示栈：**只给手动命令，不要自动重启或自动切换**
- 不要对生产 Xorg 用 `gdb -p` attach（会杀死它）；计数用 `strace -f -e trace=ioctl` 不用 `-T` 推断次数
- 测性能时不要挂 strace（1900 → 182 FPS）
