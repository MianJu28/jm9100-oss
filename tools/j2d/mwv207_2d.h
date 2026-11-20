/*
 * mwv207_2d.h —— MWV207 2D 引擎最小可用封装（fill / copy）
 *
 * 2026-11-20 打通数据通路后的固化版本。命令编码全部来自实测（BAR2 直读校验）：
 *   - fill: 0x82000054 + (0, addr, desc, wh)
 *   - copy: 0x40001010/0x40001018 设源地址/描述字 + 0x8200001c + 6 操作数 + 5 个零字
 *
 * 地址编码（关键，与裸物理地址不同）：
 *   addr = (stride/16) << 16 | lo
 *   desc = (stride/64) << 16 | (d << 8)
 *   其中 lo/d 满足  target = (lo<<16) + 0x40*s*s + 0x400*d,  s = stride/64
 *
 * op 字（copy 的第三/第六操作数）= (height << 16) | width
 *   —— 高 16 位是**高度**，不是操作类型码。2026-11-20 的早期结论把它当成
 *   类型码 0x0089，纯属巧合：厂商抓包样本的高度正好是 0x89。64 行图看不出
 *   差别（137 > 64 仍全填），1920x1080 只拷了 137 行才暴露。
 *
 * 注意：0x40001054 是**写掩码**不是地址；0x40001010/0x40001018 只对 copy 有意义。
 *
 * 约束：地址必须满足  addr ≡ 0x40*(stride/64)^2  (mod 0x400)，否则
 * mwv207_2d_encode() 返回 -1。用 mwv207_2d_delta() 在 BO 内让出 delta 字节即可
 * 满足（delta < 0x400），不必强求 BO 对齐。
 *
 * 时序：fence 完成 ≠ 引擎写缓冲已排空到 DRAM。CPU 侧（BAR2/mmap）读结果前
 * 至少留 20 ms；纯 GPU 消费链（后续 3D/2D 命令）不需要。
 */
#ifndef MWV207_2D_H
#define MWV207_2D_H

#include <stdint.h>

/* 格式码（32bpp = 0xf0，见 tools/j2d/README.md 格式表） */
#define MWV207_2D_FMT_32BPP   0xf0u
/* fill 的 opcode / copy 的 opcode */
#define MWV207_2D_OP_FILL     0x82000054u
#define MWV207_2D_OP_COPY     0x8200001cu
/* 链终止 */
#define MWV207_2D_OP_END      0x81000000u

struct mwv207_2d_surface {
	uint32_t gpu_addr;	/* BO 的 GPU 物理地址（mwv207_bo_gpu_phys + offset） */
	uint32_t stride;	/* 行字节数 */
	uint32_t width;		/* 像素宽 */
	uint32_t height;	/* 像素高 */
	uint32_t format;	/* MWV207_2D_FMT_*，32bpp 用 0xf0 */
};

/*
 * 由 (stride, gpu_addr) 反解出命令里要写的地址字与描述字。
 * 返回 0 成功，-1 表示该地址在当前 stride 下无法编码（需换 BO 对齐/偏移）。
 */
int mwv207_2d_encode(const struct mwv207_2d_surface *s,
                     uint32_t *addr_word, uint32_t *desc_word);

/*
 * 引擎能表达的地址必须满足  addr ≡ 0x40*(stride/64)^2  (mod 0x400)。
 * BO 的真实 VRAM 偏移一般不在这个相位上，所以在 BO 内让出 delta 字节：
 *   s->gpu_addr = bo_base + delta   （读取结果也从 bo_base + delta 开始）
 * delta < 0x400，BO 需要额外留 0x1000 字节余量。
 */
uint32_t mwv207_2d_phase(uint32_t stride);
int mwv207_2d_delta(uint32_t stride, uint32_t bo_off, uint32_t *delta);

/*
 * 生成一条 fill 命令序列，返回写入的字数（不含 END 也可以，这里含 END）。
 * cmds 需要至少 16 个字的空间。
 */
int mwv207_2d_build_fill(const struct mwv207_2d_surface *dst, uint32_t color,
                         uint32_t *cmds, int max_words);

/*
 * 生成一条 copy 命令序列（src -> dst，同尺寸同 stride 的最常见情形）。
 * cmds 需要至少 32 个字的空间。
 */
int mwv207_2d_build_copy(const struct mwv207_2d_surface *dst,
                         const struct mwv207_2d_surface *src,
                         uint32_t width, uint32_t height,
                         uint32_t *cmds, int max_words);

#endif /* MWV207_2D_H */
