/*
 * xzbench — 单程序对照: 同样着色器, 只换渲染目标 (pbuffer vs FBO 纹理)
 * 目的: 判断"每像素成本"差异是渲染目标类型相关, 还是全局的。
 *
 * 构建: gcc -O2 -o xzbench xzbench.c -lGL -lX11 -lm
 * 运行: DISPLAY=:0 [__GLX_VENDOR_LIBRARY_NAME=mwv207] ./xzbench <label>
 *
 * 量四件事, 每件都在 800x600 与 1920x1080 两个尺寸上做:
 *   F1 往 pbuffer 里满屏填充 (N 帧一次 finish)  -> ns/px
 *   F2 往 FBO 纹理里满屏填充                      -> ns/px
 *   C  每帧 clear+finish (小 scissor, 固定开销)   -> us
 *   S  空 glFinish / glFlush                      -> us
 */
#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_us(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

static Display *dpy; static Window root;
static GLXContext ctx; static GLXFBConfig fbc;

static const char *VS =
    "#version 130\n"
    "in vec2 a;\n"
    "void main(){ gl_Position = vec4(a,0.0,1.0); }\n";
static const char *FS =
    "#version 130\n"
    "out vec4 o;\n"
    "void main(){ o = vec4(1.0); }\n";

static GLuint prog, vbo;

static GLuint sh(GLenum t, const char *s) {
    GLuint x = glCreateShader(t); glShaderSource(x,1,&s,NULL); glCompileShader(x);
    GLint ok=0; glGetShaderiv(x,GL_COMPILE_STATUS,&ok);
    if(!ok){ char l[1200]; glGetShaderInfoLog(x,sizeof l,NULL,l); fprintf(stderr,"shader: %s\n",l); exit(1);} return x;
}

static void setup_gl(void) {
    fprintf(stderr,"  [setup] shaders\n");
    prog = glCreateProgram();
    glAttachShader(prog, sh(GL_VERTEX_SHADER, VS));
    glAttachShader(prog, sh(GL_FRAGMENT_SHADER, FS));
    glBindAttribLocation(prog, 0, "a");
    glLinkProgram(prog);
    GLint ok=0; glGetProgramiv(prog,GL_LINK_STATUS,&ok);
    if(!ok){ char l[1200]; glGetProgramInfoLog(prog,sizeof l,NULL,l); fprintf(stderr,"link: %s\n",l); exit(1);} 
    glUseProgram(prog);
    fprintf(stderr,"  [setup] linked\n");
    static const float v[]={-1,-1, 1,-1, -1,1, -1,1, 1,-1, 1,1};
    glGenBuffers(1,&vbo); glBindBuffer(GL_ARRAY_BUFFER,vbo);
    glBufferData(GL_ARRAY_BUFFER,sizeof v,v,GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0,2,GL_FLOAT,GL_FALSE,0,0);
    printf("  GL_RENDERER: %s | %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION));
}

static void fill(int n) { for(int i=0;i<n;i++) glDrawArrays(GL_TRIANGLES,0,6); }

/* 返回 ns/px */
static double measure(int n, double *us_per_frame) {
    fill(3); glFinish();
    double t0=now_us(); fill(n); glFinish(); double t1=now_us();
    *us_per_frame = (t1-t0)/n;
    return *us_per_frame*1e3; /* ns/frame */
}

int main(int argc, char **argv)
{
    const char *label = argc>1?argv[1]:"(no label)";
    setvbuf(stdout,NULL,_IONBF,0);
    dpy = XOpenDisplay(NULL);
    if(!dpy){ fprintf(stderr,"XOpenDisplay 失败 (DISPLAY=%s)\n", getenv("DISPLAY")); return 1; }
    root = DefaultRootWindow(dpy);
    int attr[] = { GLX_RENDER_TYPE, GLX_RGBA_BIT, GLX_DRAWABLE_TYPE, GLX_PBUFFER_BIT|GLX_WINDOW_BIT,
                   GLX_RED_SIZE,8, GLX_GREEN_SIZE,8, GLX_BLUE_SIZE,8, GLX_ALPHA_SIZE,8, None };
    int nf=0; GLXFBConfig *f = glXChooseFBConfig(dpy, DefaultScreen(dpy), attr, &nf);
    if(!f||nf<1){ fprintf(stderr,"glXChooseFBConfig 失败\n"); return 1; }
    fbc=f[0];
    /* 用 1x1 的极小 pbuffer 建 context, 再 aim 到不同 pbuffer 上 */
    /* 用 FBConfig 直接建 context (glXCreateNewContext), 不依赖 XVisualInfo:
       纯 pbuffer 的 FBConfig 常常没有对应的 visual, 用 glXCreateContext 会崩。 */
    ctx = glXCreateNewContext(dpy, fbc, GLX_RGBA_TYPE, NULL, True);
    if(!ctx){ fprintf(stderr,"glXCreateNewContext 失败\n"); return 1; }
    fprintf(stderr,"[ctx ok]\n");

    fprintf(stderr,"=== %s ===\n", label);
    int setup_done = 0;
    int sizes[][2] = {{800,600},{1920,1080}};
    int nsizes = 2;

    for(int s=0;s<nsizes;s++){
        int w=sizes[s][0], h=sizes[s][1];
        int pattr[]={GLX_PBUFFER_WIDTH,w,GLX_PBUFFER_HEIGHT,h,None};
        fprintf(stderr,"  [loop] %dx%d create pbuffer\n",w,h);
        GLXPbuffer pb = glXCreatePbuffer(dpy,fbc,pattr);
        if(!pb){ fprintf(stderr,"pbuffer %dx%d 创建失败\n",w,h); continue; }
        if(!glXMakeContextCurrent(dpy,pb,pb,ctx)){ fprintf(stderr,"pbuffer makecurrent 失败\n"); continue; }
        fprintf(stderr,"  [loop] makecurrent ok, ctx=%p\n",(void*)ctx);
        if(!setup_done){ setup_gl(); setup_done=1; }   /* 必须先有 current context 才能建 GL 资源 */
        glViewport(0,0,w,h);
        fprintf(stderr,"  [loop] measure\n");
        double usf, nsf; nsf = measure(200,&usf);
        printf("  pbuffer %4dx%-4d fill : %8.3f us/frame  %6.3f ns/px  %6.2f Gpx/s\n",
               w,h,usf,nsf/(double)(w*h),(double)w*h/(usf*1e3));
        /* 每帧 clear+finish 固定开销 (scissor 压填充, pbuffer 上) */
        glEnable(GL_SCISSOR_TEST); glScissor(0,0,2,2);
        double t0=now_us();
        for(int i=0;i<300;i++){ glClear(GL_COLOR_BUFFER_BIT); glFinish(); }
        double t1=now_us();
        printf("  pbuffer %4dx%-4d clear+fin: %8.3f us/frame\n", w,h,(t1-t0)/300);
        glDisable(GL_SCISSOR_TEST);

        /* FBO 纹理 */
        GLuint fbo,tex;
        glGenFramebuffers(1,&fbo); glBindFramebuffer(GL_FRAMEBUFFER,fbo);
        glGenTextures(1,&tex); glBindTexture(GL_TEXTURE_2D,tex);
        glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,w,h,0,GL_RGBA,GL_UNSIGNED_BYTE,NULL);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
        glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,tex,0);
        if(glCheckFramebufferStatus(GL_FRAMEBUFFER)!=GL_FRAMEBUFFER_COMPLETE){
            fprintf(stderr,"  FBO 不完整, 跳过纹理测试\n");
        } else {
            glViewport(0,0,w,h);
            nsf = measure(200,&usf);
            printf("  texture %4dx%-4d fill : %8.3f us/frame  %6.3f ns/px  %6.2f Gpx/s\n",
                   w,h,usf,nsf/(double)(w*h),(double)w*h/(usf*1e3));
            glEnable(GL_SCISSOR_TEST); glScissor(0,0,2,2);
            t0=now_us();
            for(int i=0;i<300;i++){ glClear(GL_COLOR_BUFFER_BIT); glFinish(); }
            t1=now_us();
            printf("  texture %4dx%-4d clear+fin: %8.3f us/frame\n", w,h,(t1-t0)/300);
            glDisable(GL_SCISSOR_TEST);
            /* 1 像素回读 */
            unsigned char px[4];
            t0=now_us();
            for(int i=0;i<5;i++){ glClear(GL_COLOR_BUFFER_BIT); fill(1); glReadPixels(0,0,1,1,GL_RGBA,GL_UNSIGNED_BYTE,px); }
            t1=now_us();
            printf("  texture %4dx%-4d 1px readback: %8.3f us/frame\n", w,h,(t1-t0)/5);
        }
        glBindFramebuffer(GL_FRAMEBUFFER,0);
        glDeleteTextures(1,&tex); glDeleteFramebuffers(1,&fbo);
        glXDestroyPbuffer(dpy,pb);
    }

    /* 空同步成本 */
    glFinish();
    double t0=now_us();
    for(int i=0;i<2000;i++) glFinish();
    double t1=now_us();
    printf("  empty glFinish : %8.3f us/call\n",(t1-t0)/2000);
    t0=now_us();
    for(int i=0;i<2000;i++) glFlush();
    t1=now_us();
    printf("  empty glFlush  : %8.3f us/call\n",(t1-t0)/2000);

    glXMakeCurrent(dpy,None,NULL);
    glXDestroyContext(dpy,ctx);
    XCloseDisplay(dpy);
    return 0;
}
