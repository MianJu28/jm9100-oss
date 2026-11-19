/*
* SPDX-License-Identifier: GPL
*
* Copyright (c) 2020 ChangSha JingJiaMicro Electronics Co., Ltd.
* All rights reserved.
*
* Author:
*      shanjinkui <shanjinkui@jingjiamicro.com>
*
* The software and information contained herein is proprietary and
* confidential to JingJiaMicro Electronics. This software can only be
* used by JingJiaMicro Electronics Corporation. Any use, reproduction,
* or disclosure without the written permission of JingJiaMicro
* Electronics Corporation is strictly prohibited.
*/
#include <linux/version.h>
#include <linux/delay.h>
#include <drm/drm_crtc.h>
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_vblank.h>
#include <drm/drm_plane.h>
#include <drm/drm_print.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_gem_atomic_helper.h>
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 10, 0))
#include <drm/drm_panic.h>
#endif
#include "mwv207_bo.h"
#include "mwv207_va.h"
#include "mwv207_vi.h"
#include "mwv207_vbios.h"

#define MWV207_WIN_BASE(idx)     (0x990000 + 0x100 * (idx) + ((idx) > 1 ? 0xC00 : 0))

#define MWV207_VA_BASE(idx)      (0x990000 + 0x100 * (idx) + ((idx) > 1 ? 0x600 : 0))

#define crtc_to_va(crtc) container_of(crtc, struct mwv207_va, crtc)
#define plane_to_va(plane) (((plane)->type == DRM_PLANE_TYPE_PRIMARY)  \
		? container_of(plane, struct mwv207_va, primary)     \
		: ((plane)->type == DRM_PLANE_TYPE_CURSOR           \
		   ? container_of(plane, struct mwv207_va, cursor)  \
		   : container_of(plane, struct mwv207_va, overlay)))
/* WIN0 的一组目标寄存器值（见 mwv207_win0_apply 的映射）。 */
struct mwv207_win0_state {
	bool enable;
	u32  addr;	/* 缓冲地址 >> 6 */
	u32  pitch;
	u32  w, h;
	u32  x, y;
};

struct mwv207_va {
	struct drm_crtc   crtc;
	struct drm_plane  primary;
	struct drm_plane  cursor;
	/* WIN0 硬件窗口（厂商同一套寄存器用于 "大于 64x64 的光标"）：
	 * 可显示任意线性缓冲、任意位置、支持逐像素 alpha，用作 overlay 平面。 */
	struct drm_plane  overlay;
	/* 挂起的 WIN0 目标状态：commit_tail 里只记录，vblank 中断里才落寄存器，
	 * 避免在扫描中途切缓冲（横向撕裂）。 */
	spinlock_t	  win0_lock;
	struct mwv207_win0_state win0_pending;
	bool		  win0_pending_valid;
	void __iomem   *mmio;
	struct mwv207_device *jdev;
	struct drm_pending_vblank_event *event;
	int idx;
	uint16_t lutdata[768];
};

static u32 rgb_formats[] = {
	DRM_FORMAT_RGB565,
	DRM_FORMAT_RGB888,
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_ARGB8888,
	DRM_FORMAT_XRGB2101010,
};

static uint64_t format_modifiers[] = {
	DRM_FORMAT_MOD_LINEAR,
	DRM_FORMAT_MOD_INVALID
};

static u32 cursor_formats[] = {
	DRM_FORMAT_ARGB8888,
};

/* WIN0 硬件窗口只能读 32bpp；ARGB8888 走逐像素 alpha，XRGB8888 视为不透明。 */
static u32 overlay_formats[] = {
	DRM_FORMAT_ARGB8888,
	DRM_FORMAT_XRGB8888,
};

static inline u32 mwv207_va_read(struct mwv207_va *va, u32 reg)
{
	return readl(va->mmio + reg);
}

static inline void mwv207_va_write(struct mwv207_va *va, u32 reg, u32 value)
{
	writel_relaxed(value, va->mmio + reg);
}

static inline void mwv207_va_modify(struct mwv207_va *va, u32 reg,
		u32 mask, u32 value)
{
	u32 rvalue = mwv207_va_read(va, reg);

	rvalue = (rvalue & ~mask) | (value & mask);
	mwv207_va_write(va, reg, rvalue);
}

static bool mwv207_plane_format_mod_supported(struct drm_plane *plane,
						  uint32_t format, uint64_t modifier)
{
	if (modifier == DRM_FORMAT_MOD_LINEAR)
		return true;
	return false;
}

static int mwv207_plane_atomic_check(struct drm_plane *plane,
		struct drm_atomic_state *state)
{

	return 0;
}

static int mwv207_plane_prepare_fb(struct drm_plane *plane,
				       struct drm_plane_state *new_state)
{
	struct mwv207_bo *jbo;
	int ret;

	if (!new_state->fb)
		return 0;

	jbo = mwv207_bo_from_gem(new_state->fb->obj[0]);

	ret = mwv207_bo_reserve(jbo, false);
	if (ret)
		return ret;

	jbo->flags |= (1<<0);
	ret = mwv207_bo_pin_reserved(jbo, 0x2);
	mwv207_bo_unreserve(jbo);
	if (ret)
		return ret;

	mwv207_bo_ref(jbo);

	drm_gem_plane_helper_prepare_fb(plane, new_state);

	return 0;
}

static void mwv207_plane_cleanup_fb(struct drm_plane *plane,
				       struct drm_plane_state *old_state)
{
	struct mwv207_bo *jbo;

	if (!old_state->fb)
		return;

	jbo = mwv207_bo_from_gem(old_state->fb->obj[0]);
	if (!jbo)
		return;

	mwv207_bo_unpin(jbo);
	mwv207_bo_unref(jbo);
}

static u64 mwv207_plane_fb_addr(struct drm_plane *plane)
{
	struct drm_framebuffer *fb;
	struct mwv207_bo *bo;
	u32 src_x, src_y;
	u64 fbaddr;

	src_x = plane->state->src_x >> 16;
	src_y = plane->state->src_y >> 16;

	fb = plane->state->fb;
	bo = mwv207_bo_from_gem(fb->obj[0]);
	fbaddr = mwv207_bo_gpu_phys(bo);
	fbaddr += src_x * fb->format->cpp[0] + fb->pitches[0] * src_y;

	return fbaddr;
}

static void mwv207_primary_atomic_update(struct drm_plane *plane,
		struct drm_atomic_state *old_state)
{
	struct mwv207_va *va = plane_to_va(plane);
	struct drm_framebuffer *fb;
	u32 src_w, src_h;
	u64 fbaddr;

	if (!plane->state->fb || !plane->state->crtc)
		return;

	src_w = plane->state->src_w >> 16;
	src_h = plane->state->src_h >> 16;
	fbaddr = mwv207_plane_fb_addr(plane);
	fb = plane->state->fb;

	mwv207_va_write(va, 0x434, fb->pitches[0] >> 4);

	mwv207_va_write(va, 0x43C, ((src_h - 1) << 16) | (src_w - 1) | 0x3);

	mwv207_va_write(va, 0x4F8, (src_w - 1) << 16);

	mwv207_va_write(va, 0x438, fbaddr >> 6);

	switch (fb->format->format) {
	case DRM_FORMAT_RGB565:
		mwv207_va_modify(va, 0x430, 1, 1);
		break;
	case DRM_FORMAT_XRGB2101010:
	case DRM_FORMAT_ARGB2101010:
		mwv207_va_modify(va, 0x430, 1 << 1, 1 << 1);
		break;
	case DRM_FORMAT_ARGB8888:
		mwv207_va_modify(va, 0x430, 0x3, 0);
		break;
	default:
		break;
	}
}

static void mwv207_primary_atomic_disable(struct drm_plane *plane,
		struct drm_atomic_state *old_state)
{

}

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 10, 0))
static int mwv207_primary_plane_get_scanout_buffer(struct drm_plane *plane,
						   struct drm_scanout_buffer *sb)
{
	struct drm_framebuffer *fb;
	struct mwv207_bo *jbo;

	if (!plane->state || !plane->state->fb)
		return -EINVAL;

	fb = plane->state->fb;
	jbo = gem_to_mwv207_bo(fb->obj[0]);

	if (!jbo->kmap.virtual &&
	    ttm_bo_kmap(&jbo->tbo, 0, PFN_UP(jbo->tbo.base.size), &jbo->kmap)) {
		DRM_WARN("mwv207 bo map failed, panic won't be displayed\n");
		return -ENOMEM;
	}

	if (jbo->kmap.bo_kmap_type & TTM_BO_MAP_IOMEM_MASK)
		iosys_map_set_vaddr_iomem(&sb->map[0], jbo->kmap.virtual);
	else
		iosys_map_set_vaddr(&sb->map[0], jbo->kmap.virtual);

	sb->width = fb->width;
	sb->height = fb->height;
	sb->format = fb->format;
	sb->pitch[0] = fb->pitches[0];

	return 0;
}
#endif

/* ---- WIN0 硬件窗口用作 overlay 平面 -------------------------------------
 *
 * 厂商用同一套窗口寄存器实现"大于 64x64 的光标"（jmgpu_plane_set_cursor_win0，
 * mwv207-1.8.0.uos/jmgpu_console.c）：该窗口能显示任意线性缓冲的任意位置，
 * 带逐像素 alpha。这里把它注册成 DRM overlay 平面，供合成器/客户端把一整帧
 * 直接扫出（present 零拷贝）或做半透明叠加。
 *
 * 寄存器（相对 window base = MWV207_WIN_BASE(idx)）来自厂商同名常量：
 *   0x02C  PARAPSIDAL   : bit(1<<idx) = 窗口使能
 *   0x050  EVENTUATED   : 缓冲地址 >> 6
 *   0x068  LONGITUDINALLY: (pitch << 16) | pitch
 *   0x028  REHANDICAP   : 8
 *   0x03C  SEASONABLENESS: 0
 *   0x014  MATSTER      : 0xFF
 *   0x09C  RHODIZONIC   : 1
 *   0x0E0  CLEANLIEST   : 0
 *   0x0E4  PLOTTINGLY   : (w-1) | ((h-1) << 16)
 *   0x00C  HERPETOGRAPHY: ((w-1) | 0x3) | ((h-1) << 16)
 *   0x054  INGEMINATE   : 1
 *   0x064  SHOWERIEST   : 1
 *   0x084  40000        : 2
 *   0x0EC  BLEND_MODE0_WIN0 : 0
 *   0x010  BIREFRINGENCE: (x & 0xFFFF) | ((y & 0xFFFF) << 16)
 */
static void mwv207_win0_write(struct mwv207_va *va, u32 reg, u32 value)
{
	jdev_write(va->jdev, MWV207_WIN_BASE(va->idx) + reg, value);
}

/* 把一份目标状态落进 WIN0 寄存器。
 *
 * 这套寄存器没有影子寄存器：写进去立即生效。所以在扫描过程中写会让画面被
 * 拼成"上一帧的上半 + 这一帧的下半"（横向撕裂/闪烁）。调用点必须保证屏幕
 * 此刻不在扫描（CRTC 关闭、modeset 刚起时序）或者正处于 vblank 中断里。
 */
static void mwv207_win0_apply(struct mwv207_va *va,
		const struct mwv207_win0_state *st)
{
	if (!st->enable) {
		mwv207_win0_write(va, 0x02C, 0);
		return;
	}

	mwv207_win0_write(va, 0x0EC, 0);
	mwv207_win0_write(va, 0x050, st->addr);
	mwv207_win0_write(va, 0x068, (st->pitch << 16) | st->pitch);
	mwv207_win0_write(va, 0x028, 8);
	mwv207_win0_write(va, 0x03C, 0);
	mwv207_win0_write(va, 0x014, 0xFF);
	mwv207_win0_write(va, 0x09C, 1);
	mwv207_win0_write(va, 0x0E0, 0);
	mwv207_win0_write(va, 0x0E4, (st->w - 1) | ((st->h - 1) << 16));
	mwv207_win0_write(va, 0x00C, ((st->w - 1) | 0x3) | ((st->h - 1) << 16));
	mwv207_win0_write(va, 0x054, 1);
	mwv207_win0_write(va, 0x064, 1);
	mwv207_win0_write(va, 0x084, 2);
	mwv207_win0_write(va, 0x010,
			(st->x & 0xFFFF) | ((st->y & 0xFFFF) << 16));
	mwv207_win0_write(va, 0x02C, 1u << va->idx);
}

/* 记录一份待落盘状态；较新的会覆盖较旧的（只保留最新一帧，不排队）。 */
static void mwv207_win0_defer(struct mwv207_va *va,
		const struct mwv207_win0_state *st)
{
	unsigned long flags;

	spin_lock_irqsave(&va->win0_lock, flags);
	va->win0_pending = *st;
	va->win0_pending_valid = true;
	spin_unlock_irqrestore(&va->win0_lock, flags);
}

/* 若有挂起状态，立即落进寄存器。vblank 中断里每帧调用一次。 */
static void mwv207_win0_flush(struct mwv207_va *va)
{
	struct mwv207_win0_state st;
	unsigned long flags;
	bool valid;

	spin_lock_irqsave(&va->win0_lock, flags);
	valid = va->win0_pending_valid;
	st = va->win0_pending;
	va->win0_pending_valid = false;
	spin_unlock_irqrestore(&va->win0_lock, flags);

	if (valid)
		mwv207_win0_apply(va, &st);
}

/* CRTC 要关掉了：丢掉挂起状态并确保窗口关闭，别把旧缓冲的地址留在硬件里。 */
static void mwv207_win0_reset(struct mwv207_va *va)
{
	unsigned long flags;

	spin_lock_irqsave(&va->win0_lock, flags);
	va->win0_pending_valid = false;
	spin_unlock_irqrestore(&va->win0_lock, flags);

	mwv207_win0_write(va, 0x02C, 0);
}

static void mwv207_overlay_atomic_update(struct drm_plane *plane,
		struct drm_atomic_state *old_state)
{
	struct mwv207_va *va = plane_to_va(plane);
	struct mwv207_win0_state st = { .enable = true };
	struct drm_framebuffer *fb;
	u32 w, h, pitch;
	u64 fbaddr;

	if (!plane->state->fb || !plane->state->crtc)
		return;

	w = plane->state->src_w >> 16;
	h = plane->state->src_h >> 16;
	fb = plane->state->fb;
	pitch = fb->pitches[0];
	fbaddr = mwv207_plane_fb_addr(plane);

	if (!w || !h || (pitch & 0x3F))
		return;

	st.addr = (u32)(fbaddr >> 6);
	st.pitch = pitch;
	st.w = w;
	st.h = h;
	st.x = (u32)plane->state->crtc_x & 0xFFFF;
	st.y = (u32)plane->state->crtc_y & 0xFFFF;

	/*
	 * WIN0 直写立即生效，所以不能在这里就写：commit_tail 跑在任何扫描行上，
	 * 写下去就会当场换缓冲 ⇒ 横向撕裂。只记下目标状态，交给该 CRTC 的
	 * vblank 中断（mwv207_va_handle_vblank → mwv207_win0_flush）落盘。
	 * CRTC 还没在扫描时（modeset 之前/关闭）直接写，没有撕裂风险。
	 */
	if (plane->state->crtc->state->active)
		mwv207_win0_defer(va, &st);
	else
		mwv207_win0_apply(va, &st);
}

static void mwv207_overlay_atomic_disable(struct drm_plane *plane,
		struct drm_atomic_state *old_state)
{
	struct mwv207_va *va = plane_to_va(plane);
	struct drm_plane_state *old_plane_state;
	struct drm_crtc_state *old_crtc_state;
	struct mwv207_win0_state st = { .enable = false };

	old_plane_state = drm_atomic_get_old_plane_state(old_state, plane);
	old_crtc_state = old_plane_state && old_plane_state->crtc ?
		drm_atomic_get_old_crtc_state(old_state, old_plane_state->crtc) : NULL;

	/* 关窗口同样要等 vblank：中途关掉会露出下面的主平面旧帧。
	 * CRTC 本身也在这笔提交里关掉（old enable == false）时没有扫描，
	 * 直接写即可；此时 mwv207_crtc_atomic_disable 也已经把窗口关掉了。 */
	if (old_crtc_state && old_crtc_state->enable)
		mwv207_win0_defer(va, &st);
	else
		mwv207_win0_apply(va, &st);
}

static const struct drm_plane_helper_funcs mwv207_overlay_helper_funcs = {
	.prepare_fb     = mwv207_plane_prepare_fb,
	.cleanup_fb     = mwv207_plane_cleanup_fb,
	.atomic_check   = mwv207_plane_atomic_check,
	.atomic_update  = mwv207_overlay_atomic_update,
	.atomic_disable = mwv207_overlay_atomic_disable,
};

static bool mwv207_overlay_enabled;

module_param_named(overlay, mwv207_overlay_enabled, bool, 0644);
MODULE_PARM_DESC(overlay,
	"注册 WIN0 硬件窗口作为 DRM overlay 平面（实验性，默认关闭）");

static void mwv207_cursor_switch(struct mwv207_va *va, bool on)
{
	mwv207_va_modify(va, 0x478, 0xff, on ? 6 : 0);
}

static void mwv207_cursor_atomic_update(struct drm_plane *plane,
		struct drm_atomic_state *old_state)
{
	int crtc_x, crtc_y, pos_x, pos_y, hot_x, hot_y;
	struct mwv207_va *va = plane_to_va(plane);
	u64 fbaddr;

	if (!plane->state->fb || !plane->state->crtc)
		return;

	crtc_x = plane->state->crtc_x;
	crtc_y = plane->state->crtc_y;
	fbaddr = mwv207_plane_fb_addr(plane);

	mwv207_va_write(va, 0x4B4, fbaddr >> 6);

	pos_x = crtc_x < 0 ? 0 : crtc_x;
	hot_x = crtc_x < 0 ? -crtc_x : 0;
	pos_y = crtc_y < 0 ? 0 : crtc_y;
	hot_y = crtc_y < 0 ? -crtc_y : 0;
	mwv207_va_write(va, 0x454, (hot_x & 0x3f) | ((hot_y & 0x3f) << 16));
	mwv207_va_write(va, 0x4A8, (pos_x & 0xffff) | ((pos_y & 0xffff) << 16));

	mwv207_cursor_switch(va, 1);
}

static void mwv207_cursor_atomic_disable(struct drm_plane *plane,
		struct drm_atomic_state *old_state)
{
	struct mwv207_va *va = plane_to_va(plane);

	mwv207_cursor_switch(va, 0);
}

static const struct drm_plane_funcs mwv207_plane_funcs = {
	.reset                  = drm_atomic_helper_plane_reset,
	.update_plane	        = drm_atomic_helper_update_plane,
	.disable_plane	        = drm_atomic_helper_disable_plane,
	.atomic_duplicate_state = drm_atomic_helper_plane_duplicate_state,
	.atomic_destroy_state   = drm_atomic_helper_plane_destroy_state,
	.format_mod_supported   = mwv207_plane_format_mod_supported,
	.destroy	        = drm_plane_cleanup,
};

static const struct drm_plane_helper_funcs mwv207_primary_helper_funcs = {
	.prepare_fb         = mwv207_plane_prepare_fb,
	.cleanup_fb         = mwv207_plane_cleanup_fb,
	.atomic_check       = mwv207_plane_atomic_check,
	.atomic_update      = mwv207_primary_atomic_update,
	.atomic_disable     = mwv207_primary_atomic_disable,
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 10, 0))
	.get_scanout_buffer = mwv207_primary_plane_get_scanout_buffer,
#endif
};

static const struct drm_plane_helper_funcs mwv207_cursor_helper_funcs = {
	.prepare_fb     = mwv207_plane_prepare_fb,
	.cleanup_fb     = mwv207_plane_cleanup_fb,
	.atomic_check   = mwv207_plane_atomic_check,
	.atomic_update  = mwv207_cursor_atomic_update,
	.atomic_disable = mwv207_cursor_atomic_disable,
};

static void mwv207_va_misc_reset(struct mwv207_va *va)
{
	struct mwv207_device *jdev = va->jdev;

	jdev_write(jdev, (0x9b001c), 0xfffff);
	jdev_write(jdev, (0x9b0020), 0xfffff);
	jdev_write(jdev, (0x9b0024), 0xfffff);

	jdev_write(jdev, (0x9b0028), 0x03020100);

	jdev_write(jdev, MWV207_WIN_BASE(va->idx) + 0x2c, 0);
}

static int mwv207_va_lut_fifo_wait(struct mwv207_va *va, u32 used)
{
	int i;

	mb();
	for (i = 0; i < 120; ++i) {
		if (mwv207_va_read(va, 0x450) <= used)
			return 0;
		usleep_range(1000, 1001);
	}

	return -EBUSY;
}

static void mwv207_va_lut_fifo_activate(struct mwv207_va *va, int rgb)
{

	mb();
	mwv207_va_write(va, 0x44C, rgb);
	mwv207_va_write(va, 0x448, 1);
	udelay(2);
	mwv207_va_write(va, 0x448, 0);
	udelay(2);
}

static int mwv207_va_lut_fifo_input(struct mwv207_va *va,  u32 value)
{
	int ret;

	ret = mwv207_va_lut_fifo_wait(va, 10);
	if (ret)
		return ret;

	mb();
	mwv207_va_write(va, 0x444, value);

	return 0;
}

static void mwv207_va_lut_enable(struct mwv207_va *va)
{
	u32 active_ram, value;
	int i, ram, rgb;
	u16 *data;

	mwv207_va_modify(va, 0x460, 1 << 31, 0 << 31);
	value = (va->lutdata[384] * 15 / 8) | 0x80000000;
	jdev_write(va->jdev, MWV207_WIN_BASE(va->idx) + 0x38, value);

	for (ram = 0; ram < 2; ram++) {
		active_ram = mwv207_va_read(va, 0x440);
		for (rgb = 0; rgb < 3; rgb++) {
			data = &va->lutdata[rgb * 256];
			mwv207_va_lut_fifo_activate(va, rgb);
			for (i = 0; i < 1024; i++) {

				value = min_t(u32, 1024 - 5, (data[i / 4] << 2) | 0x03);
				if (mwv207_va_lut_fifo_input(va, value))
					pr_warn("mwv207: failed to write lut");
			}

			if (mwv207_va_lut_fifo_wait(va, 0))
				pr_warn("mwv207: failed to configure lut");
		}

		mb();
		mwv207_va_write(va, 0x440, 1 - active_ram);
	}
}

static void mwv207_mode_fixup(struct drm_display_mode *adjusted_mode, struct drm_display_mode *mode)
{
	memcpy(adjusted_mode, mode, sizeof(*adjusted_mode));

	mode->crtc_hdisplay     = adjusted_mode->crtc_hdisplay * 2;
	mode->crtc_hblank_start = adjusted_mode->crtc_hblank_start * 2;
	mode->crtc_hblank_end   = adjusted_mode->crtc_hblank_end * 2;
	mode->crtc_hsync_start  = adjusted_mode->crtc_hsync_start * 2;
	mode->crtc_hsync_end    = adjusted_mode->crtc_hsync_end * 2;
	mode->crtc_htotal       = adjusted_mode->crtc_htotal * 2;
	mode->crtc_clock        = adjusted_mode->crtc_clock * 2;
}

static void mwv207_va_config_timing(struct mwv207_va *va)
{
	struct drm_display_mode *m      = &va->crtc.state->adjusted_mode;
	struct drm_display_mode *native = NULL;
	u32 hsbegin, hsend, hblankbegin, hblankend, htotal, hhalf;
	u32 vblank_1field_begin, vblank_1field_end;
	u32 vblank_2field_begin, vblank_2field_end;
	u32 vs_1field_begin, vs_1field_end;
	u32 vs_2field_begin, vs_2field_end;
	u32 is_interleaved;
	u32 vfrontporch, vsync, vtotal;
	int ret, value;

	ret = mwv207_vbios_set_pll(va->jdev, va->idx + MWV207_PLL_GRAPH0, m->crtc_clock);
	if (ret) {
		DRM_ERROR("mwv207: failed to set crtc clock: %d", ret);
		return;
	}

	is_interleaved = DRM_MODE_FLAG_INTERLACE & m->flags ? 1 : 0;
	if (is_interleaved && m->crtc_hdisplay == 720) {
		native = kmalloc(sizeof(*m), GFP_KERNEL);
		if (!native) {
			DRM_ERROR("mwv207: failed to kmalloc native mode\r\n");
			return;
		}
		mwv207_mode_fixup(m, native);
		m = native;
	}

	hblankbegin = 0;
	hblankend   = m->crtc_htotal - m->crtc_hdisplay;
	htotal      = m->crtc_htotal;
	hsbegin     = m->crtc_hsync_start - m->crtc_hdisplay;
	hsend       = m->crtc_hsync_end - m->crtc_hdisplay;
	hhalf       = is_interleaved ? (htotal / 2 + hsbegin) : htotal / 2;

	vblank_1field_begin = 0;
	vblank_1field_end   = is_interleaved ?
			((m->crtc_vtotal - m->crtc_vdisplay) * 2)
			: (m->crtc_vtotal - m->crtc_vdisplay);

	vblank_2field_begin =
	(m->crtc_vdisplay + (m->crtc_vtotal - m->crtc_vdisplay)) * 2;
	vblank_2field_end =
	(m->crtc_vdisplay + (m->crtc_vtotal - m->crtc_vdisplay)) * 2 +
	(m->crtc_vtotal - m->crtc_vdisplay + 1) * 2;

	vtotal          = m->crtc_vtotal;
	vfrontporch     = m->crtc_vsync_start - m->crtc_vdisplay;
	vsync           = m->crtc_vsync_end - m->crtc_vsync_start;
	vs_1field_begin = is_interleaved ? (vfrontporch * 2) : (vfrontporch);
	vs_1field_end   = is_interleaved ? ((vfrontporch + vsync) * 2)
			: (vfrontporch + vsync);
	vs_2field_begin =
		(m->crtc_vdisplay + (m->crtc_vtotal - m->crtc_vdisplay)) * 2 +
		vfrontporch * 2 + 1;
	vs_2field_end   =
		(m->crtc_vdisplay + (m->crtc_vtotal - m->crtc_vdisplay)) * 2 +
		(vfrontporch + vsync) * 2 + 1;

	mwv207_va_write(va, 0x400, hsbegin | (hsend << 16));
	mwv207_va_write(va, 0x404, hblankbegin | (hblankend << 16));
	mwv207_va_write(va, 0x408, htotal | (hhalf << 16));

	mwv207_va_write(va, 0x40C, vblank_1field_begin | (vblank_1field_end << 16));
	mwv207_va_write(va, 0x458, vblank_1field_begin | (vblank_1field_end << 16));
	mwv207_va_write(va, 0x410, vblank_2field_begin | (vblank_2field_end << 16));
	mwv207_va_write(va, 0x45C, vblank_2field_begin | (vblank_2field_end << 16));

	mwv207_va_write(va, 0x418, vs_1field_begin | (vs_1field_end << 16));
	mwv207_va_write(va, 0x41C, vs_2field_begin | (vs_2field_end << 16));

	mwv207_va_modify(va, 0x414, 0xffff, vtotal);

	value = is_interleaved;
	if (is_interleaved && m->crtc_hdisplay == 1440)
		value |= 0x2;
	mwv207_va_write(va, 0x464, value);

	mwv207_va_write(va, 0x420, 1);

	value = mwv207_va_read(va, 0x2a0);
	value &= ~0x6;
	value |= 1;
	mwv207_va_write(va, 0x2a0, value);

	kfree(native);
}

static int mwv207_crtc_enable_vblank(struct drm_crtc *crtc)
{
	struct mwv207_va *va = crtc_to_va(crtc);

	jdev_modify(va->jdev, (0x9907f0),
			1 << (12 + va->idx), 1 << (12 + va->idx));
	jdev_modify(va->jdev, (0x9907f8),
			1 << (12 + va->idx), 1 << (12 + va->idx));
	return 0;
}

static void mwv207_crtc_disable_vblank(struct drm_crtc *crtc)
{
	struct mwv207_va *va = crtc_to_va(crtc);

	jdev_modify(va->jdev, (0x9907f0),
			1 << (12 + va->idx), 0 << (12 + va->idx));
	jdev_modify(va->jdev, (0x9907f8),
			1 << (12 + va->idx), 0 << (12 + va->idx));
}

static int mwv207_crtc_atomic_check(struct drm_crtc *crtc,
			      struct drm_atomic_state *state)
{
	struct drm_crtc_state *crtc_state = drm_atomic_get_new_crtc_state(state,
									  crtc);
	struct drm_plane_state *old_plane_state, *new_plane_state;
	struct drm_plane *plane;
	bool primary_changed = false;
	int i;

	if (crtc_state->gamma_lut &&
	    drm_color_lut_size(crtc_state->gamma_lut) != 256)
		return -EINVAL;

	/*
	 * 让"只改 overlay 平面"的提交走 no_vblank 快速路径。
	 *
	 * 背景：DRM 的提交槽是按 CRTC 记的，commit->flip_done 只有两种机会完成
	 * —— CRTC 的 vblank 事件真正送达，或者 crtc_state->no_vblank 让
	 * drm_atomic_helper_fake_vblank() 就地送掉。非阻塞提交（
	 * DRM_MODE_ATOMIC_NONBLOCK）在 DRM 里是"不把 commit_tail 丢 workqueue"
	 * 的前置条件，但 setup_commit() 仍会检查上一次提交的 flip_done 有没有
	 * 完成，没完成就 -EBUSY。overlay 用户态提交不带
	 * DRM_MODE_PAGE_FLIP_EVENT（那是 page flip 专用），于是 flip_done 永远
	 * 不会被完成，第二帧起每次都 -EBUSY，overlay 静默退化到整帧拷贝。
	 *
	 * 这里只在两种情况下打开 no_vblank：
	 *   1) 本次提交不改变显示模式（没有 modeset）；
	 *   2) 主平面没有变化，即屏幕上正在扫描的那块缓冲不变。
	 * 满足这两条时，硬件上没有"换帧"这件事发生（overlay 的 WIN0 窗口是在
	 * 同一块扫描面之上叠加），所以立刻回执是诚实的；主平面一旦变动仍然走
	 * 正常 vblank 路径，保留 page flip 的免撕裂语义。
	 */
	if (drm_atomic_crtc_needs_modeset(crtc_state))
		return 0;

	/*
	 * 用 old/new 两边的 crtc 都判一次：主平面被从本 CRTC 摘下来（crtc 变
	 * NULL）的提交同样会改变扫描源，绝不能当成"扫描面没动"。
	 */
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

	return 0;
}

static void mwv207_crtc_atomic_enable(struct drm_crtc *crtc,
		      struct drm_atomic_state *old_crtc_state)
{
	struct mwv207_va *va = crtc_to_va(crtc);
	struct drm_encoder *encoder;

	drm_for_each_encoder_mask(encoder, crtc->dev, crtc->state->encoder_mask)
		mwv207_output_set_crtc(encoder, crtc);

	mwv207_va_config_timing(va);
	drm_crtc_vblank_on(crtc);
	/* 同一笔提交里的 WIN0 目标状态此刻落盘：时序刚开始，还没在扫描。 */
	mwv207_win0_flush(va);
}

static void mwv207_crtc_atomic_disable(struct drm_crtc *crtc,
		       struct drm_atomic_state *old_crtc_state)
{
	struct mwv207_va *va = crtc_to_va(crtc);

	/* CRTC 关掉之前把 WIN0 关干净，别留旧缓冲地址。 */
	mwv207_win0_reset(va);

	drm_crtc_vblank_off(crtc);

	mwv207_va_write(va, 0x2c4, 0);
	mwv207_va_write(va, 0x2c0, 0);
	mwv207_va_write(va, 0x2a0, 2);
	mwv207_va_write(va, 0x2c4, 1);

}

static void mwv207_crtc_atomic_flush(struct drm_crtc *crtc,
		       struct drm_atomic_state *old_crtc_state)
{
	struct mwv207_va *va = crtc_to_va(crtc);
	struct drm_color_lut *lut;
	int i;

	if (crtc->state->color_mgmt_changed) {
		if (crtc->state->gamma_lut) {
			lut = (struct drm_color_lut *)crtc->state->gamma_lut->data;
			for (i = 0; i < 256; i++) {
				va->lutdata[i] = drm_color_lut_extract(lut[i].red, 8);
				va->lutdata[i + 256] = drm_color_lut_extract(lut[i].green, 8);
				va->lutdata[i + 512] = drm_color_lut_extract(lut[i].blue, 8);
			}
			mwv207_va_lut_enable(va);
		}
	}
}

static void mwv207_va_reset(struct drm_crtc *crtc)
{
	struct mwv207_va *va = crtc_to_va(crtc);

	mwv207_cursor_switch(va, 0);

	mwv207_va_lut_enable(va);
	mwv207_va_misc_reset(va);
	drm_atomic_helper_crtc_reset(crtc);
}

static const struct drm_crtc_funcs mwv207_crtc_funcs = {
	.reset                  = mwv207_va_reset,
	.destroy                = drm_crtc_cleanup,
	.set_config             = drm_atomic_helper_set_config,
	.atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
	.atomic_destroy_state   = drm_atomic_helper_crtc_destroy_state,
	.page_flip              = drm_atomic_helper_page_flip,
	.enable_vblank          = mwv207_crtc_enable_vblank,
	.disable_vblank         = mwv207_crtc_disable_vblank,
};

static const struct drm_crtc_helper_funcs mwv207_crtc_helper_funcs = {
	.atomic_check   = mwv207_crtc_atomic_check,
	.atomic_flush   = mwv207_crtc_atomic_flush,
	.atomic_enable  = mwv207_crtc_atomic_enable,
	.atomic_disable = mwv207_crtc_atomic_disable,
};

void mwv207_crtc_prepare_vblank(struct drm_crtc *crtc)
{
	struct drm_pending_vblank_event *event = crtc->state->event;
	struct mwv207_va *va = crtc_to_va(crtc);
	unsigned long flags;

	if (event) {
		if (crtc->state->active) {
			WARN_ON(drm_crtc_vblank_get(crtc) != 0);
			spin_lock_irqsave(&crtc->dev->event_lock, flags);
			va->event = event;
			spin_unlock_irqrestore(&crtc->dev->event_lock, flags);
		} else {
			spin_lock_irqsave(&crtc->dev->event_lock, flags);
			drm_crtc_send_vblank_event(crtc, crtc->state->event);
			spin_unlock_irqrestore(&crtc->dev->event_lock, flags);
		}
		crtc->state->event = NULL;
	}
}

static void mwv207_crtc_finish_vblank(struct drm_crtc *crtc)
{
	struct mwv207_va *va = crtc_to_va(crtc);
	int put_vblank = false;
	unsigned long flags;

	spin_lock_irqsave(&crtc->dev->event_lock, flags);
	if (va->event) {
		drm_crtc_send_vblank_event(crtc, va->event);
		va->event = NULL;
		put_vblank = true;
	}
	spin_unlock_irqrestore(&crtc->dev->event_lock, flags);

	if (put_vblank)
		drm_crtc_vblank_put(crtc);
}

irqreturn_t mwv207_va_handle_vblank(int irq, void *data)
{
	struct mwv207_device *jdev = data;
	struct drm_crtc *crtc;
	u32 fired;

	fired = jdev_read(jdev, (0x9907f4));
	if (!fired)
		return IRQ_NONE;
	jdev_write(jdev, (0x9907f4), fired);

	fired = (fired >> 12) & 0xf;
	drm_for_each_crtc(crtc, &jdev->base) {
		if (fired & (1 << drm_crtc_index(crtc))) {
			/* 与 vblank 严格对齐地更新 WIN0，避免扫描中途切缓冲。 */
			mwv207_win0_flush(crtc_to_va(crtc));
			drm_crtc_handle_vblank(crtc);
			mwv207_crtc_finish_vblank(crtc);
		}
	}

	return IRQ_HANDLED;
}

static int mwv207_va_init_single(struct mwv207_device *jdev, int idx)
{
	struct mwv207_va *va;
	uint16_t *lut;
	int ret, i;

	va = devm_kzalloc(jdev->dev, sizeof(*va), GFP_KERNEL);
	if (!va)
		return -ENOMEM;

	va->mmio = jdev->mmio + MWV207_VA_BASE(idx);
	va->jdev = jdev;
	va->idx = idx;
	spin_lock_init(&va->win0_lock);

	ret = drm_universal_plane_init(&jdev->base, &va->primary, 1 << idx,
			&mwv207_plane_funcs,
			rgb_formats, ARRAY_SIZE(rgb_formats),
			format_modifiers, DRM_PLANE_TYPE_PRIMARY, "primary_plane_%d", idx);
	if (ret)
		return ret;
	ret = drm_universal_plane_init(&jdev->base, &va->cursor, 1 << idx,
			&mwv207_plane_funcs,
			cursor_formats, ARRAY_SIZE(cursor_formats),
			format_modifiers, DRM_PLANE_TYPE_CURSOR, "cursor_%d", idx);
	if (ret)
		return ret;

	drm_plane_helper_add(&va->primary, &mwv207_primary_helper_funcs);
	drm_plane_helper_add(&va->cursor, &mwv207_cursor_helper_funcs);

	/* 可选：把 WIN0 硬件窗口注册成 overlay 平面（默认关闭，见模块参数 overlay）。
	 * 开启前必须确认没有别的路径在用 WIN0（厂商用它承载 >64x64 的光标）。 */
	if (mwv207_overlay_enabled) {
		ret = drm_universal_plane_init(&jdev->base, &va->overlay, 1 << idx,
				&mwv207_plane_funcs,
				overlay_formats, ARRAY_SIZE(overlay_formats),
				format_modifiers, DRM_PLANE_TYPE_OVERLAY,
				"overlay_win0_%d", idx);
		if (ret)
			return ret;
		drm_plane_helper_add(&va->overlay, &mwv207_overlay_helper_funcs);
		mwv207_win0_reset(va);
	}

	ret = drm_crtc_init_with_planes(&jdev->base, &va->crtc,
			&va->primary, &va->cursor, &mwv207_crtc_funcs, "crtc_%d",
			idx);
	if (ret)
		return ret;

	drm_crtc_helper_add(&va->crtc, &mwv207_crtc_helper_funcs);

	lut = &va->lutdata[0];
	for (i = 0; i < 256; i++)
		lut[i] = lut[i + 256] = lut[i + 512] = i;
	drm_crtc_enable_color_mgmt(&va->crtc, 768, true, 768);
	ret = drm_mode_crtc_set_gamma_size(&va->crtc, 256);

	/* crtc 索引与 va->idx 必须一致（vblank/CSC 都按 idx 取表）。原实现
	 * BUG_ON；不一致时只告警并继续，避免把整个 init 变成 panic。 */
	WARN_ON_ONCE(drm_crtc_index(&va->crtc) != va->idx);

	return ret;
}

int mwv207_va_init(struct mwv207_device *jdev)
{
	int i, nr, ret;

	nr = jdev->lite ? 2 : 4;
	for (i = 0; i < nr; i++) {
		ret = mwv207_va_init_single(jdev, i);
		if (ret)
			return ret;
	}

	return 0;
}
