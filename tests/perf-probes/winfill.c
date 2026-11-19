/*
 * winfill — 纯填充率对照: 窗口后备缓冲(经 DRI3 导出的扫描出缓冲) vs FBO 纹理
 *
 * 目的: 定位"pbuffer / 大窗口每个像素比 FBO 慢 4 倍"到底是布局(线性 vs 超平铺)
 *       还是目标类型的固定开销。
 *
 * 构建: gcc -O2 -o ~/bench/winfill winfill.c -lGL -lX11 -lm
 * 运行: DISPLAY=:0 ./winfill 800 600        # 480k px, 低于 SCANOUT_LINEAR_MIN -> 平铺
 *       DISPLAY=:0 ./winfill 1920 1080      # 2.07M px, >= 阈值 -> 强制线性
 *       MWV207_SCANOUT_LINEAR_MIN=0 MWV207_SCANOUT_TILE=1 ./winfill 1920 1080
 *                                           # 同上但走"平铺 + 线性影子"
 *
 * 2026-11-19 结果 (MWV207, Mesa 24.1.2):
 *   800x600  窗口 86 us  5.57 Gpx/s   (平铺)
 *   1920x1080 窗口 1465 us 1.42 Gpx/s  (线性)
 *   1920x1080 窗口 355 us  5.84 Gpx/s  (MWV207_SCANOUT_LINEAR_MIN=0, 平铺)
 *   -> 线性渲染目标每像素约慢 4.1x, 与目标类型无关
 */
#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static double now_us(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

static GLuint sh(GLenum t, const char *s)
{
   GLuint x = glCreateShader(t);
   glShaderSource(x, 1, &s, NULL);
   glCompileShader(x);
   GLint ok = 0;
   glGetShaderiv(x, GL_COMPILE_STATUS, &ok);
   if (!ok) { char l[800]; glGetShaderInfoLog(x, sizeof l, NULL, l); fprintf(stderr, "%s\n", l); exit(1); }
   return x;
}

int main(int argc, char **argv)
{
   int w = argc > 1 ? atoi(argv[1]) : 800, h = argc > 2 ? atoi(argv[2]) : 600;
   Display *dpy = XOpenDisplay(NULL);
   if (!dpy) { fprintf(stderr, "no display\n"); return 1; }

   int attr[] = { GLX_RGBA, GLX_DOUBLEBUFFER, GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8,
                  GLX_BLUE_SIZE, 8, GLX_DEPTH_SIZE, 0, None };
   XVisualInfo *vi = glXChooseVisual(dpy, DefaultScreen(dpy), attr);
   if (!vi) { fprintf(stderr, "no visual\n"); return 1; }

   XSetWindowAttributes swa;
   swa.override_redirect = True;
   swa.colormap = XCreateColormap(dpy, RootWindow(dpy, vi->screen), vi->visual, AllocNone);
   Window win = XCreateWindow(dpy, RootWindow(dpy, vi->screen), 0, 0, w, h, 0, vi->depth,
                              InputOutput, vi->visual, CWOverrideRedirect | CWColormap, &swa);
   XMapWindow(dpy, win);
   XSync(dpy, False);

   GLXContext ctx = glXCreateContext(dpy, vi, NULL, True);
   if (!ctx || !glXMakeCurrent(dpy, win, ctx)) { fprintf(stderr, "no ctx\n"); return 1; }
   fprintf(stderr, "GL_RENDERER: %s\n", glGetString(GL_RENDERER));

   const char *VS = "#version 130\nin vec2 a;void main(){gl_Position=vec4(a,0.0,1.0);}\n";
   const char *FS = "#version 130\nout vec4 o;void main(){o=vec4(1.0);}\n";
   GLuint prog = glCreateProgram();
   glAttachShader(prog, sh(GL_VERTEX_SHADER, VS));
   glAttachShader(prog, sh(GL_FRAGMENT_SHADER, FS));
   glBindAttribLocation(prog, 0, "a");
   glLinkProgram(prog);
   glUseProgram(prog);

   static const float v[] = { -1, -1, 1, -1, -1, 1, -1, 1, 1, -1, 1, 1 };
   GLuint vbo;
   glGenBuffers(1, &vbo);
   glBindBuffer(GL_ARRAY_BUFFER, vbo);
   glBufferData(GL_ARRAY_BUFFER, sizeof v, v, GL_STATIC_DRAW);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
   glViewport(0, 0, w, h);

   for (int i = 0; i < 5; i++) glDrawArrays(GL_TRIANGLES, 0, 6);
   glFinish();
   double t0 = now_us();
   for (int i = 0; i < 200; i++) glDrawArrays(GL_TRIANGLES, 0, 6);
   glFinish();
   double t1 = now_us();

   double usf = (t1 - t0) / 200;
   printf("window %dx%d fill : %8.3f us/frame  %6.3f ns/px  %6.2f Gpx/s\n",
          w, h, usf, usf * 1e3 / (double)(w * h), (double)w * h / (usf * 1e3));
   return 0;
}
