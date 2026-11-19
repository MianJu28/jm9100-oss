/*
 * overlay-probe.c —— 驱动一次真实的 overlay 零拷贝 present，供验证脚本采样
 *
 * 这个工具只做一件事：建一个 override-redirect 的 GLX 窗口并持续 swap。
 *
 * 为什么用 override-redirect：这种窗口不会被窗口管理器 reparent 进 frame，
 * 也不会被重定向，只要它没被别的窗口盖住，DDX 的 mwx_present_check_overlay()
 * 就会判它可用，从而走 WIN0 overlay 平面。普通窗口也行（bit4 判据已删除），
 * 但普通窗口的位置和叠放顺序由窗口管理器决定，可能恰好被别的窗口遮挡，
 * 不适合做自动化验证。
 *
 * tools/verify-overlay-present.sh 会在它跑着的时候读
 * /sys/kernel/debug/dri/0/state，确认 overlay 平面真的挂上了 CRTC 且带非零
 * framebuffer —— 这是"零拷贝通路是否生效"唯一可靠的判据。
 *
 * 为什么不能用 ms/frame 判断：overlay 提交要等扫描完成，DRI3 双缓冲会把
 * 吞吐稳定锁在刷新率上（实测恒定 10.000 ms/frame），而拷贝路径关掉 vsync
 * 反而能跑到 0.3 ms 量级。用耗时做判据会得到完全相反的结论。
 *
 * 用法: overlay-probe [W H N]
 *   默认 800 600 3000
 * 输出: 第一行 "WID 0x..."（窗口 id，便于和 Xorg 日志对齐），
 *       最后一行 "probe done: N frames"。
 */
#include <epoxy/gl.h>
#include <epoxy/glx.h>
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static double
now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

int
main(int argc, char **argv)
{
    int w = argc > 1 ? atoi(argv[1]) : 800;
    int h = argc > 2 ? atoi(argv[2]) : 600;
    int n = argc > 3 ? atoi(argv[3]) : 3000;
    Display *dpy;
    int scr;
    XVisualInfo *vi;
    XSetWindowAttributes swa;
    Window win;
    GLXContext ctx;
    int attr[] = {
        GLX_RGBA, GLX_DOUBLEBUFFER,
        GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8,
        None
    };
    double t0;
    int i;

    if (w <= 0 || h <= 0 || n <= 0) {
        fprintf(stderr, "usage: %s [W H N]\n", argv[0]);
        return 2;
    }

    dpy = XOpenDisplay(NULL);
    if (!dpy) {
        fprintf(stderr, "cannot open display\n");
        return 1;
    }
    scr = DefaultScreen(dpy);

    vi = glXChooseVisual(dpy, scr, attr);
    if (!vi) {
        fprintf(stderr, "no suitable GLX visual\n");
        return 1;
    }

    /* CopyFromParent 是这里唯一正确的 visual：传 vi->visual 会 BadMatch。 */
    swa.override_redirect = True;
    win = XCreateWindow(dpy, RootWindow(dpy, scr), 100, 100, w, h, 0,
                        CopyFromParent, InputOutput, CopyFromParent,
                        CWOverrideRedirect, &swa);
    XStoreName(dpy, win, "overlay-probe");
    XMapRaised(dpy, win);
    XRaiseWindow(dpy, win);
    XSync(dpy, 0);

    printf("WID 0x%lx\n", win);
    fflush(stdout);

    ctx = glXCreateContext(dpy, vi, NULL, True);
    if (!ctx) {
        fprintf(stderr, "cannot create GLX context\n");
        return 1;
    }
    glXMakeCurrent(dpy, win, ctx);
    glViewport(0, 0, w, h);

    /* 预热：让 DDX 先完成 plane 认领与首批 FB 导入。 */
    for (i = 0; i < 100; i++) {
        glClear(GL_COLOR_BUFFER_BIT);
        XRaiseWindow(dpy, win);
        glXSwapBuffers(dpy, win);
    }

    t0 = now_ms();
    for (i = 0; i < n; i++) {
        glClear(GL_COLOR_BUFFER_BIT);
        XRaiseWindow(dpy, win);
        glXSwapBuffers(dpy, win);
    }

    printf("probe done: %d frames in %.1f ms\n", n, now_ms() - t0);
    fflush(stdout);

    glXMakeCurrent(dpy, None, NULL);
    glXDestroyContext(dpy, ctx);
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    return 0;
}
