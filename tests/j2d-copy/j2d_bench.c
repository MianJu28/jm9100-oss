/* j2d_bench.c —— 2D 引擎整面 fill/copy 吞吐微基准（对比 present 的 PE 拷贝基线 ~9 GB/s）
 *
 * 用法: j2d_bench [w] [h] [iters]
 * 地址按 mwv207_2d_encode() 编码，BO 真实 VRAM 偏移用 BAR2 扫描定位（与 j2d_lib.c 同法）。
 * 每轮 copy 之间不重填 src（测纯 copy 吞吐）；末尾校验一次结果。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <sys/ioctl.h>
#include <poll.h>
#include <sys/mman.h>
#include <xf86drm.h>
#include "mwv207_2d.h"

#define VRAM_SZ (256u*1024u*1024u)
#define MWV_IOCTL(cmd, arg) DRM_IOWR(DRM_COMMAND_BASE + (cmd), arg)
struct mwv207_ctx { uint32_t op, flags, handle, resv; };
struct gem_create_in { uint64_t size, alignment; uint32_t preferred_domain, flags; };
struct gem_create_out { uint32_t handle, resv; };
union gem_create { struct gem_create_in in; struct gem_create_out out; };
struct gem_mmap_in { uint32_t handle, pad; };
struct gem_mmap_out { uint64_t offset; };
union gem_mmap { struct gem_mmap_in in; struct gem_mmap_out out; };
struct submit {
	uint32_t ctx, engine_type, engine_id, flags, fence_fd;
	uint32_t cmd_size, nr_relocs, nr_bos, nr_cmd_dat, padding;
	uint64_t cmds, relocs, bos, cmd_dats;
};
struct bo_acc { uint32_t handle, flags; };
#define IOCTL_CTX     MWV_IOCTL(0x04, struct mwv207_ctx)
#define IOCTL_CREATE  MWV_IOCTL(0x01, union gem_create)
#define IOCTL_MMAP    MWV_IOCTL(0x02, union gem_mmap)
#define IOCTL_SUBMIT  MWV_IOCTL(0x05, struct submit)

static int fd; static uint32_t ctx; static uint8_t *vram;

static uint32_t *mkbo(uint32_t size, uint32_t *h)
{
	union gem_create c; union gem_mmap m;
	memset(&c, 0, sizeof(c)); c.in.size = size; c.in.alignment = 0x10000; c.in.preferred_domain = 2;
	if (ioctl(fd, IOCTL_CREATE, &c)) { perror("GEM_CREATE"); exit(1); }
	*h = c.out.handle;
	memset(&m, 0, sizeof(m)); m.in.handle = *h;
	if (ioctl(fd, IOCTL_MMAP, &m)) { perror("GEM_MMAP"); exit(1); }
	void *p = mmap(NULL, size, PROT_READ|PROT_WRITE, MAP_SHARED, fd, (off_t)m.out.offset);
	if (p == MAP_FAILED) { perror("mmap"); exit(1); }
	return p;
}
/* 用两个哨兵在 BAR2 里定位 BO 的 VRAM 偏移 */
static long findbo(uint32_t *d, uint32_t size, uint32_t m0, uint32_t m1)
{
	d[0] = m0; d[size/4-1] = m1;
	/* BO 用 alignment=0x10000 创建，起点必在 64 KB 边界上 */
	for (uint32_t o = 0; o < VRAM_SZ-4; o += 0x10000)
		if (*(uint32_t*)(vram+o) == m0 && *(uint32_t*)(vram+o+size-4) == m1) return (long)o;
	return -1;
}
static int run(uint32_t *cmds, uint32_t n, uint32_t hs, uint32_t hd)
{
	struct submit sub; struct bo_acc acc[2] = {{hs,1},{hd,1}};
	memset(&sub, 0, sizeof(sub));
	sub.ctx = ctx; sub.engine_type = 3; sub.engine_id = 0; sub.flags = 2;
	sub.cmd_size = n*4; sub.cmds = (uint64_t)(uintptr_t)cmds;
	sub.nr_bos = 2; sub.bos = (uint64_t)(uintptr_t)acc;
	if (ioctl(fd, IOCTL_SUBMIT, &sub)) return -2;
	int fdo = sub.fence_fd, pr = -1;
	if (fdo >= 0) { struct pollfd p = {.fd = fdo, .events = POLLIN}; pr = poll(&p,1,1500); close(fdo); }
	return pr;
}
static double now_ms(void){ struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t); return t.tv_sec*1e3+t.tv_nsec/1e6; }

int main(int argc, char **argv)
{
	uint32_t w = argc>1?atoi(argv[1]):800, h = argc>2?atoi(argv[2]):600, iters = argc>3?atoi(argv[3]):200;
	uint32_t stride = ((w*4+63)/64)*64, need = stride*h, size = need + 0x10000;
	uint32_t hs, hd;
	setvbuf(stdout, NULL, _IONBF, 0);
	fd = open("/dev/dri/renderD128", O_RDWR);
	if (fd < 0) { perror("open"); return 1; }
	struct mwv207_ctx c; memset(&c,0,sizeof(c));
	if (ioctl(fd, IOCTL_CTX, &c)) { perror("CTX"); return 1; } ctx = c.handle;
	int mfd = open("/sys/bus/pci/devices/0000:07:00.0/resource2", O_RDONLY|O_SYNC);
	vram = mmap(NULL, VRAM_SZ, PROT_READ, MAP_SHARED, mfd, 0);
	if (vram == MAP_FAILED) { perror("bar2 (需 sudo)"); return 1; }
	uint32_t *src = mkbo(size,&hs), *dst = mkbo(size,&hd);
	memset(src,0,size); memset(dst,0,size);
	long so = findbo(src,size,0x11110001,0x11110002); memset(src,0,size);
	long dof = findbo(dst,size,0x22220001,0x22220002); memset(dst,0,size);
	printf("w=%u h=%u stride=%u src=0x%lx dst=0x%lx\n", w,h,stride,so,dof);
	if (so < 0 || dof < 0) { printf("BO 定位失败\n"); return 1; }

	struct mwv207_2d_surface S = {.gpu_addr=(uint32_t)so,.stride=stride,.width=w,.height=h,.format=MWV207_2D_FMT_32BPP};
	struct mwv207_2d_surface D = {.gpu_addr=(uint32_t)dof,.stride=stride,.width=w,.height=h,.format=MWV207_2D_FMT_32BPP};
	uint32_t cmds[64]; int n;

	n = mwv207_2d_build_fill(&S, 0xa5a5a5a5, cmds, 64);
	if (n < 0) { printf("fill encode FAIL\n"); return 1; }
	if (run(cmds,n,hs,hd) != 1) { printf("fill fence 超时\n"); return 1; }
	usleep(20000);

	/* fill 吞吐 */
	double t0 = now_ms();
	for (uint32_t i = 0; i < iters; i++)
		if (run(cmds,n,hs,hd) != 1) { printf("fill fence 超时 iter=%u\n",i); break; }
	double t1 = now_ms();
	printf("fill  %ux%u ×%u: %.3f ms/次  %.2f GB/s\n", w,h,iters,(t1-t0)/iters,(double)need*iters/((t1-t0)/1e3)/1e9);

	/* copy 吞吐 */
	n = mwv207_2d_build_copy(&D, &S, w, h, cmds, 64);
	if (n < 0) { printf("copy encode FAIL\n"); return 1; }
	if (run(cmds,n,hs,hd) != 1) { printf("copy fence 超时（首轮）\n"); return 1; }
	usleep(20000);
	t0 = now_ms();
	for (uint32_t i = 0; i < iters; i++)
		if (run(cmds,n,hs,hd) != 1) { printf("copy fence 超时 iter=%u\n",i); break; }
	t1 = now_ms();
	double per = (t1-t0)/iters;
	printf("copy  %ux%u ×%u: %.3f ms/次  等效 %.2f GB/s（读+写 %.2f GB/s）\n",
	       w,h,iters,per,(double)need*iters/((t1-t0)/1e3)/1e9,(double)need*2*iters/((t1-t0)/1e3)/1e9);

	/* 校验最后一次 copy 的结果 */
	usleep(20000);
	uint32_t hit = 0;
	for (uint32_t i = 0; i < need/4; i++) if (*(uint32_t*)(vram+dof+i*4) == 0xa5a5a5a5) hit++;
	printf("校验 %u/%u %s\n", hit, need/4, hit == need/4 ? "OK" : "FAIL");
	return hit == need/4 ? 0 : 1;
}
