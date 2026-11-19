/* shapebox: 同样的字节量, 不同的矩形形状, 测整面回读的 DMA 形状敏感性 */
#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_ms(void) {
   struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
   return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static GLuint sh, prog;
static const char *vs =
   "#version 130\n"
   "out vec2 uv;\n"
   "void main(){ vec2 p = vec2((gl_VertexID==1)?3.0:-1.0,(gl_VertexID==2)?3.0:-1.0);\n"
   " gl_Position = vec4(p,0,1); uv = p*0.5+0.5; }\n";
static const char *fs =
   "#version 130\n"
   "in vec2 uv; out vec4 o;\n"
   "void main(){ o = vec4(fract(uv*97.0), fract(uv.x*13.0+uv.y*7.0), 1.0); }\n";

static void draw_pattern(int w, int h)
{
   glViewport(0,0,w,h);
   glClearColor(0.1,0.2,0.3,1); glClear(GL_COLOR_BUFFER_BIT);
   glUseProgram(prog);
   glDrawArrays(GL_TRIANGLES, 0, 3);
}

int main(int argc, char **argv)
{
   int W = argc > 1 ? atoi(argv[1]) : 2048;
   int H = argc > 2 ? atoi(argv[2]) : 2048;
   Display *d = XOpenDisplay(NULL);
   if (!d) { fprintf(stderr, "no display\n"); return 1; }
   int attr[] = { GLX_RGBA, GLX_DOUBLEBUFFER, GLX_RED_SIZE,8, GLX_GREEN_SIZE,8,
                  GLX_BLUE_SIZE,8, GLX_ALPHA_SIZE,8, GLX_DEPTH_SIZE,24, None };
   XVisualInfo *vi = glXChooseVisual(d, DefaultScreen(d), attr);
   Window root = RootWindow(d, vi->screen);
   XSetWindowAttributes swa; swa.colormap = XCreateColormap(d, root, vi->visual, AllocNone);
   swa.override_redirect = True;
   Window win = XCreateWindow(d, root, 0,0, 64,64, 0, vi->depth, InputOutput, vi->visual,
                              CWColormap|CWOverrideRedirect, &swa);
   XMapWindow(d, win);
   GLXContext ctx = glXCreateContext(d, vi, NULL, True);
   glXMakeCurrent(d, win, ctx);

   GLuint fbo, tex, rb;
   glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   glGenTextures(1, &tex); glBindTexture(GL_TEXTURE_2D, tex);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
   glGenRenderbuffers(1, &rb); glBindRenderbuffer(GL_RENDERBUFFER, rb);
   glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, W, H);
   glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rb);
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      fprintf(stderr, "fbo incomplete\n"); return 1;
   }
   sh = glCreateShader(GL_VERTEX_SHADER); glShaderSource(sh,1,&vs,NULL); glCompileShader(sh);
   GLuint fsh = glCreateShader(GL_FRAGMENT_SHADER); glShaderSource(fsh,1,&fs,NULL); glCompileShader(fsh);
   prog = glCreateProgram(); glAttachShader(prog,sh); glAttachShader(prog,fsh); glLinkProgram(prog);

   draw_pattern(W,H); glFinish();

   struct { int w, h; } shapes[] = {
      {2048, 32}, {1024, 64}, {512, 128}, {256, 256}, {128, 512}, {64, 1024}, {32, 2048},
      {2048, 256}, {2048, 1024},
   };
   printf("surface %dx%d\n", W, H);
   for (unsigned i = 0; i < sizeof(shapes)/sizeof(shapes[0]); i++) {
      int w = shapes[i].w, h = shapes[i].h;
      if (w > W || h > H) continue;
      unsigned bytes = (unsigned)w * h * 4;
      unsigned char *buf = malloc(bytes);
      glReadPixels(0,0,w,h,GL_RGBA,GL_UNSIGNED_BYTE,buf);  /* warm up */
      double best = 1e9;
      for (int it = 0; it < 5; it++) {
         double t0 = now_ms();
         glReadPixels(0,0,w,h,GL_RGBA,GL_UNSIGNED_BYTE,buf);
         glFinish();
         double dt = now_ms() - t0;
         if (dt < best) best = dt;
      }
      printf("%5dx%-5d %8u B  %8.1f us  %5.2f GB/s\n", w, h, bytes, best*1e3,
             bytes / (best*1e6));
      free(buf);
   }
   return 0;
}
