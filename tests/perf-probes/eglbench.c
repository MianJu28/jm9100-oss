/*
 * eglbench — EGL surfaceless 版的填充/每帧开销探针
 *
 * 目的: 在同一台机器上量出"纯 GPU 能力"的三个数, 不依赖 X server。
 *   (a) 满屏 1-NOP 片元的填充速率 (Gpx/s)      —— 硬件 fill rate
 *   (b) 空 glFinish 的往返延迟 (us)            —— 每帧固定同步成本
 *   (c) 单次 draw 的边际成本 (us)              —— 提交/状态切换成本
 *
 * 之所以要 EGL surfaceless: 厂商栈切换会把 lightdm 停掉, 没有 X display,
 * GLX 探针就失效了; EGL surfaceless 不需要任何窗口系统。
 *
 * 构建: gcc -O2 -o eglbench eglbench.c -lEGL -lGLESv2 -lm
 * 运行: ./eglbench            全部跑一遍
 *       ./eglbench -s 800 600 只跑该尺寸的填充
 */

#define GL_GLEXT_PROTOTYPES 1
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

static EGLDisplay dpy;
static EGLContext ctx;
static EGLSurface surf;

/* ---- surfaceless 初始化 ---------------------------------------------- */
static int egl_init(void)
{
    PFNEGLGETPLATFORMDISPLAYEXTPROC getPlatformDisplay =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");

    if (getPlatformDisplay) {
        dpy = getPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
        if (dpy == EGL_NO_DISPLAY)
            fprintf(stderr, "eglGetPlatformDisplay(SURFACELESS) failed\n");
    }
    if (dpy == EGL_NO_DISPLAY || dpy == NULL)
        dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);

    if (!eglInitialize(dpy, NULL, NULL)) {
        fprintf(stderr, "eglInitialize failed (0x%x)\n", eglGetError());
        return 0;
    }

    eglBindAPI(EGL_OPENGL_ES_API);

    EGLint cfg_attr[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    EGLConfig cfg;
    EGLint n = 0;
    if (!eglChooseConfig(dpy, cfg_attr, &cfg, 1, &n) || n < 1) {
        fprintf(stderr, "eglChooseConfig failed\n");
        return 0;
    }

    ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT,
                           (EGLint[]){EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE});
    if (ctx == EGL_NO_CONTEXT) {
        fprintf(stderr, "eglCreateContext failed (0x%x)\n", eglGetError());
        return 0;
    }
    surf = eglCreatePbufferSurface(dpy, cfg, (EGLint[]){EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE});
    if (surf == EGL_NO_SURFACE) {
        fprintf(stderr, "eglCreatePbufferSurface failed (0x%x)\n", eglGetError());
        return 0;
    }
    if (!eglMakeCurrent(dpy, surf, surf, ctx)) {
        fprintf(stderr, "eglMakeCurrent failed (0x%x)\n", eglGetError());
        return 0;
    }
    return 1;
}

/* ---- 着色器 ---------------------------------------------------------- */
static const char *vs_src =
    "#version 100\n"
    "attribute vec2 a;\n"
    "void main() { gl_Position = vec4(a, 0.0, 1.0); }\n";

static const char *fs_src =
    "#version 100\n"
    "precision mediump float;\n"
    "void main() { gl_FragColor = vec4(1.0); }\n";

static GLuint mk_shader(GLenum t, const char *src)
{
    GLuint s = glCreateShader(t);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetShaderInfoLog(s, sizeof log, NULL, log);
        fprintf(stderr, "shader compile failed: %s\n", log);
        exit(1);
    }
    return s;
}

static GLuint prog;

static void gl_setup(void)
{
    GLuint vs = mk_shader(GL_VERTEX_SHADER, vs_src);
    GLuint fs = mk_shader(GL_FRAGMENT_SHADER, fs_src);
    prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glBindAttribLocation(prog, 0, "a");
    glLinkProgram(prog);
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetProgramInfoLog(prog, sizeof log, NULL, log);
        fprintf(stderr, "link failed: %s\n", log);
        exit(1);
    }
    glUseProgram(prog);
    printf("GL_VERSION : %s\n", glGetString(GL_VERSION));
    printf("GL_RENDERER: %s\n", glGetString(GL_RENDERER));
    printf("GL_VENDOR  : %s\n", glGetString(GL_VENDOR));
}

/* 全屏三角对 (覆盖整个 FBO) */
static void draw_fullscreen(int n)
{
    static const GLfloat v[] = { -1, -1, 1, -1, -1, 1, -1, 1, 1, -1, 1, 1 };
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, v);
    for (int i = 0; i < n; i++)
        glDrawArrays(GL_TRIANGLES, 0, 6);
    glDisableVertexAttribArray(0);
}

/* ---- (a) 填充速率 ---------------------------------------------------- */
static void bench_fill(int w, int h, int frames)
{
    GLuint fbo, rb;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenTextures(1, &rb);
    glBindTexture(GL_TEXTURE_2D, rb);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rb, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        fprintf(stderr, "FBO incomplete %dx%d\n", w, h);
        return;
    }
    glViewport(0, 0, w, h);

    /* warmup */
    draw_fullscreen(3);
    glFinish();

    double t0 = now_us();
    for (int i = 0; i < frames; i++) {
        glClear(GL_COLOR_BUFFER_BIT);
        draw_fullscreen(1);
    }
    glFinish();
    double t1 = now_us();

    double us = (t1 - t0) / frames;
    double gpx = (double)w * h * frames / ((t1 - t0) * 1e3);
    printf("fill  %5dx%-5d : %8.3f us/frame  %6.3f Gpx/s  (+clear)\n", w, h, us, gpx);

    /* 纯填充, 不带 clear */
    t0 = now_us();
    for (int i = 0; i < frames; i++)
        draw_fullscreen(1);
    glFinish();
    t1 = now_us();
    us = (t1 - t0) / frames;
    gpx = (double)w * h * frames / ((t1 - t0) * 1e3);
    printf("fill  %5dx%-5d : %8.3f us/frame  %6.3f Gpx/s  (no clear)\n", w, h, us, gpx);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteTextures(1, &rb);
    glDeleteFramebuffers(1, &fbo);
}

/* ---- (b) 空 glFinish ------------------------------------------------- */
static void bench_empty_finish(int n)
{
    glFinish(); /* 排空 */
    double t0 = now_us();
    for (int i = 0; i < n; i++)
        glFinish();
    double t1 = now_us();
    printf("empty glFinish      : %8.3f us/call  (%d 次)\n", (t1 - t0) / n, n);

    t0 = now_us();
    for (int i = 0; i < n; i++)
        glFlush();
    t1 = now_us();
    printf("empty glFlush       : %8.3f us/call  (%d 次)\n", (t1 - t0) / n, n);
}

/* ---- (c) 每帧 clear+finish 与 draw 边际成本 -------------------------- */
static void bench_frame_overhead(int w, int h, int frames)
{
    GLuint fbo, rb;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenTextures(1, &rb);
    glBindTexture(GL_TEXTURE_2D, rb);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rb, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        return;
    glViewport(0, 0, w, h);
    /* 把填充压到 2x2 之类的小块, 让成本只剩每帧固定开销 */
    glEnable(GL_SCISSOR_TEST);
    glScissor(0, 0, 2, 2);
    draw_fullscreen(1);
    glFinish();

    double t0 = now_us();
    for (int i = 0; i < frames; i++) {
        glClear(GL_COLOR_BUFFER_BIT);
        glFinish();
    }
    double t1 = now_us();
    printf("frame %5dx%-5d A clear+finish   : %8.3f us/frame\n", w, h, (t1 - t0) / frames);

    t0 = now_us();
    for (int i = 0; i < frames; i++) {
        glClear(GL_COLOR_BUFFER_BIT);
        draw_fullscreen(1);
        glFinish();
    }
    t1 = now_us();
    printf("frame %5dx%-5d B clear+1draw+fin : %8.3f us/frame\n", w, h, (t1 - t0) / frames);

    t0 = now_us();
    for (int i = 0; i < frames; i++) {
        glClear(GL_COLOR_BUFFER_BIT);
        draw_fullscreen(4);
        glFinish();
    }
    t1 = now_us();
    printf("frame %5dx%-5d C clear+4draw+fin : %8.3f us/frame\n", w, h, (t1 - t0) / frames);

    /* 批量: 每帧 4 draw, 但只在整批结束 finish 一次 */
    t0 = now_us();
    for (int i = 0; i < frames; i++) {
        glClear(GL_COLOR_BUFFER_BIT);
        draw_fullscreen(4);
    }
    glFinish();
    t1 = now_us();
    printf("frame %5dx%-5d D batch4,1fin    : %8.3f us/frame\n", w, h, (t1 - t0) / frames);

    /* 读回 1 像素: 触发真正的完成等待 */
    unsigned char px[4];
    t0 = now_us();
    for (int i = 0; i < frames; i++) {
        glClear(GL_COLOR_BUFFER_BIT);
        draw_fullscreen(1);
        glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    }
    t1 = now_us();
    printf("frame %5dx%-5d E clear+1draw+read: %8.3f us/frame\n", w, h, (t1 - t0) / frames);

    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteTextures(1, &rb);
    glDeleteFramebuffers(1, &fbo);
}

int main(int argc, char **argv)
{
    if (!egl_init()) {
        fprintf(stderr, "EGL 初始化失败\n");
        return 1;
    }
    gl_setup();

    if (argc >= 4 && strcmp(argv[1], "-s") == 0) {
        int w = atoi(argv[2]), h = atoi(argv[3]);
        bench_fill(w, h, 500);
        bench_frame_overhead(w, h, 500);
        return 0;
    }

    bench_fill(400, 300, 500);
    bench_fill(800, 600, 500);
    bench_fill(1280, 1024, 300);
    bench_fill(1920, 1080, 200);
    bench_empty_finish(2000);
    bench_frame_overhead(400, 300, 500);
    bench_frame_overhead(800, 600, 500);
    bench_frame_overhead(1920, 1080, 300);

    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglTerminate(dpy);
    return 0;
}