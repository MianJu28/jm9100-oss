# perf-probes — 分层性能探针（§11.25–§11.27 用）

这些探针是为了把"某个性能数字到底测的是什么"逐层拆开而写的。
每一支都只量一件事，并且刻意做成**同栈内可复跑、跨栈可直接对比**。

构建（在目标机上，全部只需 gcc，无第三方依赖）：

```bash
cd tests/perf-probes
gcc -O2 -o xzbench    xzbench.c    -lGL -lX11 -lm
gcc -O2 -o readbench  readbench.c  -lGL -lX11 -lm
gcc -O2 -o fillbench  fillbench.c  -lGL -lX11 -lm
gcc -O2 -o framebench framebench.c -lGL -lX11 -lm
gcc -O2 -o sync1      sync1.c      -lGL -lX11 -lm
gcc -O2 -o eglbench   eglbench.c   -lEGL -lGLESv2 -lm
```

运行注意：

- GLX 探针需要 `DISPLAY`；SSH 非登录 shell 不会继承桌面环境的 `DISPLAY`，要显式 `export DISPLAY=:0`。
- 在**厂商栈**上跑 GLX 探针必须加 `export __GLX_VENDOR_LIBRARY_NAME=mwv207`，
  否则 glvnd 会选到 mesa 的 llvmpipe（软件渲染），量出来的是 CPU 数字。
  OSS 栈则**不要**设这个变量（载荷通过 `/etc/ld.so.conf.d/00-mwv207-oss.conf` 排在最前）。
- `eglbench` 是 EGL surfaceless 版，本来是为了在"桌面被停掉"的厂商态也能量；
  实测厂商 libEGL 只支持 DRI2（需要 X），会静默回落到 llvmpipe，**厂商态数据不可用**。
- 每支都要跑 3 次看抖动；单次结果不可信（首次运行常含预热开销，例如 pbuffer 首测会高 3 倍以上）。

各探针量什么：

| 探针 | 量什么 | 关键输出 |
|---|---|---|
| `fillbench` | FBO 纹理目标的满屏填充上限、`glClear` 成本、单 draw 成本 | Gpx/s、µs |
| `framebench` | 每帧固定开销（clear+finish）、每 draw 边际成本、批量摊薄效果 | µs/帧 |
| `xzbench` | **同一份着色器只换渲染目标**（pbuffer vs FBO 纹理），排除探针差异 | ns/px、µs |
| `readbench` | 回读成本归因：读 1px / 100×100 / 整面，有无 clear，暂存复用开关 | µs |
| `sync1` | 单帧「1 draw + 结束方式」逐帧耗时，判断各栈 `glFinish` 是否真的等 GPU | µs/帧 |
| `eglbench` | 不依赖 X 的版本（EGL surfaceless），厂商栈会回落 llvmpipe，仅供参考 | Gpx/s、µs |

实测数据留档在目标机 `~/bench/`：`oss-baseline.txt`、`oss-xzbench.txt`、`oss-readbench.txt`、
`vendor-summary.txt`。结论见 `docs/HANDOVER-ZEROCOPY-PRESENT.md` §11.25–§11.27。

## 结论摘要

- 填充率：OSS 5.61–5.95 Gpx/s，厂商 5.30–5.77 Gpx/s，**持平**。
- 清屏：OSS 19–34 µs，厂商 223–767 µs，**OSS 快 6–40×**。
- 同步：空 `glFinish` OSS 15.1 µs，厂商 34.4 µs，**OSS 快 2.3×**。
- 回读：1 像素 OSS 1793/8135 µs，厂商 263/807 µs，**厂商快 6.8–10×**（唯一真实落后项）。
- 回读成本与读取像素数几乎无关（1px 1570 µs vs 整面 2829 µs），是**整面转换**的固定成本，
  且与 tile-status、暂存分配都无关。
