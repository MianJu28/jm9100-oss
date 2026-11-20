/* mwv207_2d.c —— 见 mwv207_2d.h 的说明 */
#include "mwv207_2d.h"

uint32_t mwv207_2d_phase(uint32_t stride)
{
	uint32_t sq;

	if (!stride || (stride % 64))
		return 0;
	sq = stride / 64;
	return (0x40u * sq * sq) & 0x3ffu;
}

int mwv207_2d_delta(uint32_t stride, uint32_t bo_off, uint32_t *delta)
{
	uint32_t ph;

	if (!stride || (stride % 64))
		return -1;
	ph = mwv207_2d_phase(stride);
	/* 引擎可表达的地址 ≡ phase (mod 0x400)：lo 提供 64 KB 步进、d 提供 0x400
	 * 步进。BO 起始偏移通常不满足这个相位，所以在 BO 内让出 delta 字节。 */
	*delta = (ph - (bo_off & 0x3ffu)) & 0x3ffu;
	return 0;
}

int mwv207_2d_encode(const struct mwv207_2d_surface *s,
                     uint32_t *addr_word, uint32_t *desc_word)
{
	uint32_t stride = s->stride, off = s->gpu_addr;
	uint32_t sq, base, k, g, lo;

	if (!stride || (stride % 64))
		return -1;
	sq = stride / 64;
	base = 0x40u * sq * sq;

	/* target = (lo<<16) + base + 0x400*d ；解出 (lo, d) 使两者同时成立。
	 * d 取 0..255，g 可以超过 0x10000，所以 lo 必须允许进位。 */
	for (k = 0; k < 256; k++) {
		g = base + 0x400u * k;
		if (off >= g && (((off - g) & 0xffffu) == 0)) {
			lo = (off - g) >> 16;
			*addr_word = ((stride / 16) << 16) | (lo & 0xffffu);
			*desc_word = (sq << 16) | (k << 8);
			return 0;
		}
	}
	return -1;
}

int mwv207_2d_build_fill(const struct mwv207_2d_surface *dst, uint32_t color,
                         uint32_t *cmds, int max_words)
{
	uint32_t aw, dw, n = 0;

	if (max_words < 16 || mwv207_2d_encode(dst, &aw, &dw))
		return -1;

	cmds[n++] = 0x40001008; cmds[n++] = 0;
	cmds[n++] = 0x4000100c; cmds[n++] = 0;
	cmds[n++] = 0x40001014; cmds[n++] = 0;
	cmds[n++] = 0x40001020; cmds[n++] = color;
	cmds[n++] = 0x40001054; cmds[n++] = 0xffffffffu;	/* 写掩码，不是地址 */
	cmds[n++] = MWV207_2D_OP_FILL; cmds[n++] = 0;
	cmds[n++] = aw;
	cmds[n++] = dw;
	cmds[n++] = (dst->height << 16) | (dst->width & 0xffffu);
	cmds[n++] = MWV207_2D_OP_END;
	return (int)n;
}

int mwv207_2d_build_copy(const struct mwv207_2d_surface *dst,
                         const struct mwv207_2d_surface *src,
                         uint32_t width, uint32_t height,
                         uint32_t *cmds, int max_words)
{
	uint32_t aw_d, dw_d, aw_s, dw_s, n = 0;
	/* op 字 = (height<<16) | width。早期把高 16 位当成"操作类型码 0x0089"，
	 * 实为巧合：厂商样本的高度恰为 0x89。64 行图看不出差别（137>64），
	 * 1920x1080 只拷了 137 行才暴露。 */
	uint32_t opw = ((height & 0xffffu) << 16) | (width & 0xffffu);

	if (max_words < 32)
		return -1;
	if (mwv207_2d_encode(dst, &aw_d, &dw_d))
		return -1;
	if (mwv207_2d_encode(src, &aw_s, &dw_s))
		return -1;

	cmds[n++] = 0x40001008; cmds[n++] = 0;
	cmds[n++] = 0x4000100c; cmds[n++] = 0;
	cmds[n++] = 0x40001014; cmds[n++] = 0;
	/* 源面的地址/描述字走 0x1010 / 0x1018（fill 不用这两个寄存器） */
	cmds[n++] = 0x40001010; cmds[n++] = aw_s;
	cmds[n++] = 0x40001018; cmds[n++] = dw_s;
	cmds[n++] = 0x40001054; cmds[n++] = 0xffffffffu;
	cmds[n++] = MWV207_2D_OP_COPY;
	cmds[n++] = (MWV207_2D_FMT_32BPP | 0x20000u);
	/* 目标三元组：addr / desc / (类型<<16 | 宽度) */
	cmds[n++] = aw_d; cmds[n++] = dw_d; cmds[n++] = opw;
	/* 源三元组 */
	cmds[n++] = aw_s; cmds[n++] = dw_s; cmds[n++] = opw;
	/* 尾部 5 个零字（DDX 原样如此，缺了不生效） */
	cmds[n++] = 0; cmds[n++] = 0; cmds[n++] = 0; cmds[n++] = 0; cmds[n++] = 0;
	cmds[n++] = MWV207_2D_OP_END;
	(void)height;
	return (int)n;
}
