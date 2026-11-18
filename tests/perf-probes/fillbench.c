#define GL_GLEXT_PROTOTYPES 1   /* 必须在任何 GL 头之前 (glx.h 会先 include gl.h) */
/* fillbench: decompose per-frame cost on the mwv207 driver.
 * Usage: fillbench <w> <h> <iters>
 * Measures, all off-screen into an RGBA8 FBO (what glmark2 --off-screen uses):
 *   FBO clear              -- glClear only
 *   FBO fullscreen quad    -- pure fill, 1-NOP fragment shader (Gpx/s)
 *   FBO tiny quad          -- per-draw-call + submit overhead (2x2 scissor)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
   void *p = glXGetProcAddressARB((const GLubyte *)n);
   if (!p) { fprintf(stderr, "missing %s\n", n); exit(1); }
   return p;
}

static GLuint compile(GLenum type, const char *src)
{
   GLuint s = glCreateShader(type);
   glShaderSource(s, 1, &src, NULL);
   glCompileShader(s);
   GLint ok = 0; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      char log[4096]; GLsizei len = 0;
      glGetShaderInfoLog(s, sizeof(log), &len, log);
      printf("SHADER COMPILE FAIL (%s): %.*s\n",
             type == GL_VERTEX_SHADER ? "vs" : "fs", len, log);
   }
   return s;
}

int main(int argc, char **argv)
{
   int w = argc > 1 ? atoi(argv[1]) : 800;
   int h = argc > 2 ? atoi(argv[2]) : 600;
   int n = argc > 3 ? atoi(argv[3]) : 1000;

   Display *d = XOpenDisplay(NULL);
   if (!d) { printf("no display\n"); return 1; }

   int attrs[] = { GLX_RGBA, GLX_DOUBLEBUFFER,
                   GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8,
                   GLX_BLUE_SIZE, 8, GLX_ALPHA_SIZE, 8, None };
   XVisualInfo *vi = glXChooseVisual(d, DefaultScreen(d), attrs);
   if (!vi) { printf("no visual\n"); return 1; }
   GLXContext ctx = glXCreateContext(d, vi, NULL, True);
   if (!ctx) { printf("no ctx\n"); return 1; }

   Window root = DefaultRootWindow(d);
   XSetWindowAttributes swa;
   swa.colormap = XCreateColormap(d, root, vi->visual, AllocNone);
   swa.event_mask = 0;
   Window win = XCreateWindow(d, root, 0, 0, w, h, 0, vi->depth, InputOutput,
                              vi->visual, CWColormap | CWEventMask, &swa);
   glXMakeCurrent(d, win, ctx);
   printf("GL_RENDERER: %s\n", glGetString(GL_RENDERER));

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
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
   p_glGenFramebuffers(1, &fbo);
   p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
   p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
   printf("fbo complete=%d\n", p_glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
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
   GLuint vs = compile(GL_VERTEX_SHADER, vs_src);
   GLuint fs = compile(GL_FRAGMENT_SHADER, fs_src);
   GLuint prog = glCreateProgram();
   glAttachShader(prog, vs); glAttachShader(prog, fs); glLinkProgram(prog);
   GLint ok = 0; glGetProgramiv(prog, GL_LINK_STATUS, &ok);
   if (!ok) {
      char log[4096]; GLsizei len = 0;
      glGetProgramInfoLog(prog, sizeof(log), &len, log);
      printf("LINK FAIL: %.*s\n", len, log);
      return 1;
   }
   glUseProgram(prog);
   GLuint vao = 0; p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);

   /* 1. clear */
   glClear(GL_COLOR_BUFFER_BIT); glFinish();
   double t0 = now_ms();
   for (int i = 0; i < n; i++) glClear(GL_COLOR_BUFFER_BIT);
   glFinish();
   double t1 = now_ms();
   printf("clear          : %8.4f ms/frame\n", (t1 - t0) / n);

   /* 2. fullscreen quad: pure fill */
   glDrawArrays(GL_TRIANGLES, 0, 3); glFinish();
   t0 = now_ms();
   for (int i = 0; i < n; i++) glDrawArrays(GL_TRIANGLES, 0, 3);
   glFinish();
   t1 = now_ms();
   {
      double ms = (t1 - t0) / n;
      double gpx = (double) w * h / (ms * 1e-3) / 1e9;
      printf("quad fill      : %8.4f ms/frame   %.2f Gpx/s\n", ms, gpx);
   }

   /* 3. tiny quad: per-draw overhead */
   glEnable(GL_SCISSOR_TEST);
   glScissor(0, 0, 2, 2);
   glDrawArrays(GL_TRIANGLES, 0, 3); glFinish();
   t0 = now_ms();
   for (int i = 0; i < n; i++) glDrawArrays(GL_TRIANGLES, 0, 3);
   glFinish();
   t1 = now_ms();
   printf("tiny draw      : %8.4f us/draw\n", (t1 - t0) / n * 1000.0);
   glDisable(GL_SCISSOR_TEST);

   return 0;
}