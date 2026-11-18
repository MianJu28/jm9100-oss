#define GL_GLEXT_PROTOTYPES 1   /* 必须在任何 GL 头之前 (glx.h 会先 include gl.h) */
/* framebench: measure the per-frame submit/sync round-trip on the mwv207 driver.
 * Usage: framebench <w> <h> <iters> [draws-per-frame]
 * All off-screen into an RGBA8 FBO. Each "frame" ends with glFinish, which is
 * what a benchmark harness does when it times a frame.
 *   A) clear + glFinish                       -> pure frame sync cost
 *   B) clear + 1 tiny draw + glFinish          -> + one submit
 *   C) clear + N tiny draws + glFinish         -> per-draw amortised
 *   D) same but one glFinish for the whole batch -> cost of NOT syncing
 */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <GL/glx.h>
#include <GL/gl.h>
#include <GL/glext.h>

static double now_ms(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static PFNGLGENFRAMEBUFFERSPROC        p_glGenFramebuffers;
static PFNGLBINDFRAMEBUFFERPROC        p_glBindFramebuffer;
static PFNGLFRAMEBUFFERTEXTURE2DPROC   p_glFramebufferTexture2D;
static PFNGLCHECKFRAMEBUFFERSTATUSPROC p_glCheckFramebufferStatus;
static PFNGLGENVERTEXARRAYSPROC        p_glGenVertexArrays;
static PFNGLBINDVERTEXARRAYPROC        p_glBindVertexArray;

static void *get(const char *n)
{
   void *p = glXGetProcAddressARB((const GLubyte *) n);
   if (!p) { fprintf(stderr, "missing %s\n", n); exit(1); }
   return p;
}

int main(int argc, char **argv)
{
   int w = argc > 1 ? atoi(argv[1]) : 800;
   int h = argc > 2 ? atoi(argv[2]) : 600;
   int n = argc > 3 ? atoi(argv[3]) : 500;
   int nd = argc > 4 ? atoi(argv[4]) : 4;

   Display *d = XOpenDisplay(NULL);
   if (!d) { printf("no display\n"); return 1; }
   int attrs[] = { GLX_RGBA, GLX_DOUBLEBUFFER,
                   GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8,
                   GLX_BLUE_SIZE, 8, GLX_ALPHA_SIZE, 8, None };
   XVisualInfo *vi = glXChooseVisual(d, DefaultScreen(d), attrs);
   GLXContext ctx = glXCreateContext(d, vi, NULL, True);
   Window root = DefaultRootWindow(d);
   XSetWindowAttributes swa;
   swa.colormap = XCreateColormap(d, root, vi->visual, AllocNone);
   swa.event_mask = 0;
   Window win = XCreateWindow(d, root, 0, 0, w, h, 0, vi->depth, InputOutput,
                              vi->visual, CWColormap | CWEventMask, &swa);
   glXMakeCurrent(d, win, ctx);

   p_glGenFramebuffers        = (PFNGLGENFRAMEBUFFERSPROC) get("glGenFramebuffers");
   p_glBindFramebuffer        = (PFNGLBINDFRAMEBUFFERPROC) get("glBindFramebuffer");
   p_glFramebufferTexture2D   = (PFNGLFRAMEBUFFERTEXTURE2DPROC) get("glFramebufferTexture2D");
   p_glCheckFramebufferStatus = (PFNGLCHECKFRAMEBUFFERSTATUSPROC) get("glCheckFramebufferStatus");
   p_glGenVertexArrays        = (PFNGLGENVERTEXARRAYSPROC) get("glGenVertexArrays");
   p_glBindVertexArray        = (PFNGLBINDVERTEXARRAYPROC) get("glBindVertexArray");

   GLuint tex, fbo;
   glGenTextures(1, &tex);
   glBindTexture(GL_TEXTURE_2D, tex);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
   p_glGenFramebuffers(1, &fbo);
   p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
   glViewport(0, 0, w, h);
   glClearColor(0.2f, 0.3f, 0.4f, 1.0f);

   static const char *vs_src =
      "#version 130\n"
      "void main(){\n"
      "  vec2 p = vec2((gl_VertexID==1)?3.0:-1.0, (gl_VertexID==2)?3.0:-1.0);\n"
      "  gl_Position = vec4(p, 0.0, 1.0);\n"
      "}\n";
   static const char *fs_src =
      "#version 130\n"
      "out vec4 o;\n"
      "void main(){ o = vec4(0.7,0.5,0.3,1.0); }\n";
   GLuint vs = glCreateShader(GL_VERTEX_SHADER);
   glShaderSource(vs, 1, &vs_src, NULL); glCompileShader(vs);
   GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
   glShaderSource(fs, 1, &fs_src, NULL); glCompileShader(fs);
   GLuint prog = glCreateProgram();
   glAttachShader(prog, vs); glAttachShader(prog, fs); glLinkProgram(prog);
   glUseProgram(prog);
   GLuint vao = 0; p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
   glEnable(GL_SCISSOR_TEST);
   glScissor(0, 0, 2, 2);   /* fill cost negligible */

   double t0, t1;

   /* A) clear + finish per frame */
   glClear(GL_COLOR_BUFFER_BIT); glFinish();
   t0 = now_ms();
   for (int i = 0; i < n; i++) { glClear(GL_COLOR_BUFFER_BIT); glFinish(); }
   t1 = now_ms();
   printf("A clear+finish      : %8.2f us/frame\n", (t1 - t0) / n * 1000.0);

   /* B) clear + 1 draw + finish per frame */
   glClear(GL_COLOR_BUFFER_BIT); glDrawArrays(GL_TRIANGLES, 0, 3); glFinish();
   t0 = now_ms();
   for (int i = 0; i < n; i++) {
      glClear(GL_COLOR_BUFFER_BIT);
      glDrawArrays(GL_TRIANGLES, 0, 3);
      glFinish();
   }
   t1 = now_ms();
   printf("B clear+1draw+finish: %8.2f us/frame\n", (t1 - t0) / n * 1000.0);

   /* C) clear + nd draws + finish per frame */
   glClear(GL_COLOR_BUFFER_BIT);
   for (int i = 0; i < nd; i++) glDrawArrays(GL_TRIANGLES, 0, 3);
   glFinish();
   t0 = now_ms();
   for (int i = 0; i < n; i++) {
      glClear(GL_COLOR_BUFFER_BIT);
      for (int j = 0; j < nd; j++) glDrawArrays(GL_TRIANGLES, 0, 3);
      glFinish();
   }
   t1 = now_ms();
   printf("C clear+%02ddraw+finish: %8.2f us/frame  (%.2f us/draw marginal)\n",
          nd, (t1 - t0) / n * 1000.0,
          ((t1 - t0) - (n * 0.0)) / n / nd * 1000.0);

   /* D) batch: nd draws per frame, one finish for everything */
   glClear(GL_COLOR_BUFFER_BIT);
   for (int i = 0; i < nd; i++) glDrawArrays(GL_TRIANGLES, 0, 3);
   glFinish();
   t0 = now_ms();
   for (int i = 0; i < n; i++) {
      glClear(GL_COLOR_BUFFER_BIT);
      for (int j = 0; j < nd; j++) glDrawArrays(GL_TRIANGLES, 0, 3);
   }
   glFinish();
   t1 = now_ms();
   printf("D batch (1 finish)  : %8.2f us/frame  (%.2f us/draw)\n",
          (t1 - t0) / n * 1000.0, (t1 - t0) / n / nd * 1000.0);

   /* E) finish latency on an empty pipeline */
   glFinish();
   t0 = now_ms();
   for (int i = 0; i < n; i++) glFinish();
   t1 = now_ms();
   printf("E empty glFinish    : %8.2f us/call\n", (t1 - t0) / n * 1000.0);

   return 0;
}