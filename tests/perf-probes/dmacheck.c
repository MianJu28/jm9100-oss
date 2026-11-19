/* dmacheck: 每帧换一个唯一颜色, 读回整面并校验, 用来抓「等待没生效/读到旧帧」 */
#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
   int W = argc > 1 ? atoi(argv[1]) : 800;
   int H = argc > 2 ? atoi(argv[2]) : 600;
   int frames = argc > 3 ? atoi(argv[3]) : 60;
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
   if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
      { fprintf(stderr, "fbo incomplete\n"); return 1; }

   unsigned char *buf = malloc((size_t)W*H*4);
   int bad = 0;
   for (int f = 0; f < frames; f++) {
      unsigned r = (f * 7 + 1) & 0xff, g = (f * 13 + 5) & 0xff, b = (f * 29 + 11) & 0xff;
      glClearColor(r/255.0f, g/255.0f, b/255.0f, 1.0f);
      glClear(GL_COLOR_BUFFER_BIT);
      glReadPixels(0,0,W,H,GL_RGBA,GL_UNSIGNED_BYTE,buf);
      unsigned char *p = buf;
      int row_bad = 0;
      for (long i = 0; i < (long)W*H; i++, p += 4) {
         if (p[0] != r || p[1] != g || p[2] != b) { row_bad = 1; break; }
      }
      if (row_bad) {
         bad++;
         if (bad <= 3)
            printf("frame %d: expected %02x%02x%02x got %02x%02x%02x\n",
                   f, r, g, b, p[0], p[1], p[2]);
      }
   }
   printf("%dx%d frames=%d mismatched frames=%d\n", W, H, frames, bad);
   return bad ? 1 : 0;
}
