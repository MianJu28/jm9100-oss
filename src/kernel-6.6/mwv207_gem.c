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
#include <drm/drm_gem_ttm_helper.h>
#include <drm/drm_prime.h>
#include <drm/drm_print.h>
#include <drm/drm_utils.h>
#include <drm/ttm/ttm_bo.h>
#include "mwv207_drm.h"
#include "mwv207_gem.h"
#include "mwv207_bo.h"
#include "mwv207_ttm.h"

/* FIX(jm9100-oss): PureLive 交互(proactive)分流阈值。
 * 本机 DMA32 zone 不存在、GPU 只有 32 位 PTE、无 IOMMU, GTT(TT) 物理
 * 硬顶 ~1.8GB。TT 填满后每次新分配都先撞 TT, TTM 用 GFP_DMA 在
 * ZONE_DMA 见底时 direct reclaim 自旋 -> 交互卡顿(打开设置页卡死)。
 * VRAM 是独立 ~2GB 池。TT 用量超过该阈值(MiB)时, 新 GTT BO 直接把
 * VRAM 放进 placement(TTM 优先落 VRAM), 不再先撞 TT。
 * 0 = 关闭 proactive, 退回旧的 "失败后 spill" 行为。
 *
 * 默认值 800 的依据(2026-11-21 实测, 见 HANDOVER-ZEROCOPY-PRESENT §11.55):
 * - 分流拐点精确跟随阈值(400/800/1200 分别在 432/800/1200MB 触发), 机制正确;
 * - 开启分流后 200x8MB BO 分配从 0.074 ms/个 降到 0.010 ms/个(快 7 倍,
 *   因为不再触发 TTM reclaim); 阈值 1600 太晚, 已回落到 0.044 ms/个;
 * - 阈值 400/800/1200 对 glmark2(5190-5226 FPS)、H.264/JPEG 硬解均无可测差异,
 *   即分流本身没有性能代价;
 * - 但 GTT 硬顶 ~1.8GB, 阈值 1200 时只留 620MB 余量, 800 时留 836MB,
 *   且 VRAM 侧实际只吸收了 ~216MB(BAR2 可见窗口仅 256MB, 是硬上限),
 *   所以阈值越低越安全、代价是 3D 可用 VRAM 变小(400 时 VRAM 已占 515MB)。
 * 800 是"安全余量翻倍、VRAM 仍充裕"的平衡点。
 * 可用 modprobe 参数现场调优: mwv207.gtt_spill_mb=1200 可退回更保守的旧行为。 */
static unsigned int gtt_spill_mb = 800;
module_param(gtt_spill_mb, uint, 0644);
MODULE_PARM_DESC(gtt_spill_mb,
		"TT(GTT) usage in MiB above which new GTT BOs prefer VRAM (0=disable)");

static vm_fault_t mwv207_gem_fault(struct vm_fault *vmf)
{
	struct ttm_buffer_object *bo = vmf->vma->vm_private_data;
	vm_fault_t ret;

	ret = ttm_bo_vm_reserve(bo, vmf);
	if (ret)
		goto unlock_resv;

	ret = mwv207_bo_fault_reserve_notify(bo);
	if (ret)
		goto unlock_resv;

	ret = ttm_bo_vm_fault_reserved(vmf, vmf->vma->vm_page_prot, TTM_BO_VM_NUM_PREFAULT);
	if (ret == VM_FAULT_RETRY && !(vmf->flags & FAULT_FLAG_RETRY_NOWAIT))
		return ret;

unlock_resv:
	dma_resv_unlock(bo->base.resv);
	return ret;
}

static const struct vm_operations_struct mwv207_ttm_vm_ops = {
	.fault = mwv207_gem_fault,
	.open = ttm_bo_vm_open,
	.close = ttm_bo_vm_close,
	.access = ttm_bo_vm_access
};

static int mwv207_gem_prime_pin(struct drm_gem_object *gem)
{
	struct mwv207_bo *jbo = mwv207_bo_from_gem(gem);
	int ret;

	ret = mwv207_bo_reserve(jbo, true);
	if (ret)
		return ret;
	ret = mwv207_bo_pin_reserved(jbo, 0x2);
	mwv207_bo_unreserve(jbo);
	return ret;
}

static void mwv207_gem_prime_unpin(struct drm_gem_object *gem)
{
	struct mwv207_bo *jbo = mwv207_bo_from_gem(gem);
	int ret;

	ret = mwv207_bo_reserve(jbo, true);
	if (ret)
		return;
	ret = mwv207_bo_unpin_reserved(jbo);
	mwv207_bo_unreserve(jbo);
}

const struct drm_gem_object_funcs mwv207_gem_object_funcs = {
	.free = mwv207_gem_free_object,
	.export = drm_gem_prime_export,
	.pin = mwv207_gem_prime_pin,
	.unpin = mwv207_gem_prime_unpin,
	.vmap = drm_gem_ttm_vmap,
	.vunmap = drm_gem_ttm_vunmap,
	.mmap = drm_gem_ttm_mmap,
	.vm_ops = &mwv207_ttm_vm_ops,
};

static int mwv207_gem_create(struct mwv207_device *jdev,
		u64 size, u64 align, u32 preferred_domain,
		u32 flags, struct drm_gem_object **gobj)
{
	struct mwv207_bo *jbo;
	int ret;
	bool proactive_vram = false;
	/* FIX(jm9100-oss): proactive 分流 —— TT 高水位时让新 GTT BO 直接
	 * 优先 VRAM, 避免先撞满的 TT 触发 GFP_DMA direct reclaim 自旋。
	 * 读 TT usage 的方式与 mem_info_gtt_used_show() 一致(注意 6.6 的
	 * ttm_resource_manager_usage() 返回字节数, 不要乘 PAGE_SIZE)。 */
	if (gtt_spill_mb) {
		struct ttm_resource_manager *tt_man =
			ttm_manager_type(&jdev->bdev, TTM_PL_TT);
		u64 tt_used = tt_man ? ttm_resource_manager_usage(tt_man) : 0;
		if (tt_used > (u64)gtt_spill_mb * 1024 * 1024 &&
		    (preferred_domain & 0x4)) {
			/* 把 VRAM 加入 placement: placement_from_domain() 按
			 * VRAM->TT->SYSTEM 顺序填充, TTM 优先落 VRAM。*/
			preferred_domain |= 0x2;
			/* 用户态对 GTT BO 传的 flags 自带 bit0(CPU_ACCESS),
			 * 它会把 VRAM placement 的 lpfn 限到
			 * visible_vram_size(BAR2 可见窗口, 本机 255MB); 桌面
			 * 常驻 BO 已占满该窗口 -> VRAM 分配失败后 TTM 静默
			 * 回落到 TT, 分流等于没做。改成提交路径
			 * (mwv207_submit.c:567-569) 的做法: 清 bit0、置 bit2
			 * (lpfn=4GB 全 VRAM); 需要 CPU 映射时由
			 * mwv207_bo_fault_reserve_notify() 的滑动窗口处理。*/
			flags &= ~(1 << 0);
			flags |= (1 << 2);
			proactive_vram = true;
		}
	}
	/* FIX(jm9100-oss): PureLive 长跑时把 GTT(TT)/DMA32 页池填到 ~1.8GB
	 * 物理上限(dma_mask=32、无 IOMMU、DMA32 zone 不存在,bare metal 只有
	 * 低 2GB 可寻址 RAM), SYSTEM(0x1) 兜底同源无效, 提高
	 * dma32_pages_limit 也无效。VRAM 是独立的 ~2GB 池且几乎全空,
	 * 分配失败时把 VRAM(0x2) 加进 placement 再试一次, 让 TTM 优先落
	 * VRAM(BAR2 256MB 可见区, CPU 侧 WC 映射照常可用)。
	 * 用显式 stage 布尔量推进, 避免恢复 flag 后重试分支互相回跳成死循环。*/
	bool cpu_flag_cleared = false;
	bool system_tried = false;
	bool vram_spill = false;

	*gobj = NULL;
retry:

	ret = mwv207_bo_create(jdev, size, align, ttm_bo_type_device,
			preferred_domain, flags, &jbo);
	if (ret) {
		if (ret != -ERESTARTSYS) {
			/* 原来的重试只覆盖两种窄情况: CPU_ACCESS flag 和
			 * VRAM-only(0x2)。PureLive 崩溃的 BO 是 GTT(0x4),
			 * 第一次带 CPU_ACCESS 失败、清 flag 再试仍失败, 就直接
			 * 把 -ENOMEM 返回给用户态, 没有最后一道兜底。*/
			/* 1) 先清 CPU_ACCESS flag 重试一次(原逻辑)。
			 * proactive 已置 bit0 是为了把 VRAM lpfn 限到可见窗口,
			 * 这里不能清掉, 否则 BO 落到 BAR2 外 mmap 会 -EINVAL。*/
			if ((flags & (1<<0)) && !cpu_flag_cleared && !proactive_vram) {
				flags &= ~(1<<0);
				cpu_flag_cleared = true;
				goto retry;
			}
			/* 2) 任何域都把 TTM_PL_SYSTEM(0x1) 加进 placement 再试:
			 * SYSTEM 用普通系统页, 提交路径会把 BO 迁到 TT/VRAM。
			 * 但 use_dma32=true 时 SYSTEM 页同样来自 DMA32 池, 对
			 * PureLive 这种把池填满的场景并不总能救回来。*/
			if (!system_tried && !(preferred_domain & 0x1)) {
				preferred_domain |= 0x1;
				system_tried = true;
				goto retry;
			}
			/* 3) SYSTEM 仍失败(TT/DMA32 池满)时把 VRAM 加进 placement:
			 * VRAM 池与 DMA32 独立且几乎全空。恢复 bit0(CPU_ACCESS)
			 * 使 placement 的 lpfn 限到 visible_vram_size, 保证落在
			 * BAR2 的 CPU 可见窗口内, io_mem_reserve 才允许 mmap。*/
			if (!vram_spill) {
				vram_spill = true;
				preferred_domain |= 0x2;
				flags |= (1<<0);
				goto retry;
			}
			DRM_DEBUG("Failed to allocate GEM object (%lld, %d, %llu, %d)\n",
				  size, preferred_domain, align, ret);
		}
		return ret;
	}

	*gobj = &jbo->tbo.base;
	(*gobj)->funcs = &mwv207_gem_object_funcs;

	return 0;
}

int mwv207_gem_dumb_create(struct drm_file *file, struct drm_device *dev,
		     struct drm_mode_create_dumb *args)
{
	struct mwv207_device *jdev = dev->dev_private;
	struct drm_gem_object *gobj;
	u32 handle;
	int ret;

	args->pitch = ALIGN(args->width * DIV_ROUND_UP(args->bpp, 8), 64);
	args->size = args->pitch * args->height;
	ret = mwv207_gem_create(jdev, args->size, 0x10000,
			0x2,
			(1<<0),
			&gobj);
	if (ret)
		return ret;

	ret = drm_gem_handle_create(file, gobj, &handle);
	mwv207_gem_object_put(gobj);
	if (ret)
		return ret;

	args->handle = handle;
	return 0;
}

void mwv207_gem_free_object(struct drm_gem_object *gobj)
{
	struct mwv207_bo *jbo;

	if (!gobj)
		return;

	jbo = mwv207_bo_from_gem(gobj);
#if (LINUX_VERSION_CODE < KERNEL_VERSION(6, 12, 0))
	mwv207_bo_unref(jbo);
#elif (LINUX_VERSION_CODE < KERNEL_VERSION(6, 19, 0))
	ttm_bo_put(&jbo->tbo);
#else
	ttm_bo_fini(&jbo->tbo);
#endif
}

int  mwv207_gem_create_ioctl(struct drm_device *dev, void *data,
			    struct drm_file *filp)
{
	struct mwv207_device *jdev = dev->dev_private;
	union drm_mwv207_gem_create *args = data;
	struct drm_gem_object *gobj;
	int ret;

	if (args->in.size == 0)
		return -EINVAL;
	if (args->in.alignment & (args->in.alignment - 1))
		return -EINVAL;
	if (args->in.preferred_domain & ~0x7)
		return -EINVAL;
	if (args->in.flags & ~((1<<0)|(1<<1)|(1<<2)))
		return -EINVAL;

	ret = mwv207_gem_create(jdev, args->in.size, args->in.alignment,
			args->in.preferred_domain,
			args->in.flags, &gobj);
	if (ret)
		return ret;

	ret = drm_gem_handle_create(filp, gobj, &args->out.handle);
	mwv207_gem_object_put(gobj);

	return ret;
}

int  mwv207_gem_mmap_ioctl(struct drm_device *dev, void *data,
			    struct drm_file *filp)
{
	union drm_mwv207_gem_mmap *args = data;
	struct drm_gem_object *obj;

	if (args->in.pad)
		return -EINVAL;

	obj = drm_gem_object_lookup(filp, args->in.handle);
	if (!obj)
		return -ENOENT;
	args->out.offset = mwv207_bo_mmap_offset(obj);
	mwv207_gem_object_put(obj);

	return 0;
}

int  mwv207_gem_wait_ioctl(struct drm_device *dev, void *data,
			    struct drm_file *filp)
{
	struct drm_mwv207_gem_wait *args = (struct drm_mwv207_gem_wait *)data;
	long timeout;
	bool write;
	int ret;

	if (args->op & ~(0x00000002 | 0x00000001))
		return -EINVAL;

	write = args->op & 0x00000002;
	timeout = drm_timeout_abs_to_jiffies(args->timeout);

	ret = drm_gem_dma_resv_wait(filp, args->handle, write, timeout);
	if (ret == -ETIME)
		ret = timeout ? -ETIMEDOUT : -EBUSY;

	return ret;
}

