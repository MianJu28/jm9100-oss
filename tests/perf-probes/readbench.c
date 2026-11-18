/* readbench — 回读成本归因: 是否由 tile-status 的整面 disable 引起
 * gcc -O2 -o readbench readbench.c -lGL -lX11 -lm
 * 四个用例, 每个都在 800x600 / 1920x1080 上量:
 *   A draw + readpixels         (没 clear, ts.enable 应为 false)
 *   B clear + draw + readpixels (快速清屏后 ts.enable 应为 true)
 *   C clear + draw + 100x100 局部回读
 *   D clear + draw + 全画布回读
 */
#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
static double now_us(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec*1e6+t.tv_nsec/1e3;}
static const char*VS="#version 130\nin vec2 a;\nvoid main(){gl_Position=vec4(a,0,1);}\n";
static const char*FS="#version 130\nout vec4 o;\nvoid main(){o=vec4(1.0);}\n";
static GLuint sh(GLenum t,const char*s){GLuint x=glCreateShader(t);glShaderSource(x,1,&s,NULL);glCompileShader(x);return x;}
int main(void){
    Display*d=XOpenDisplay(NULL); if(!d){fprintf(stderr,"no X\n");return 1;}
    int a[]={GLX_RENDER_TYPE,GLX_RGBA_BIT,GLX_DRAWABLE_TYPE,GLX_PBUFFER_BIT,None};
    int n=0; GLXFBConfig*f=glXChooseFBConfig(d,DefaultScreen(d),a,&n);
    GLXContext c=glXCreateNewContext(d,f[0],GLX_RGBA_TYPE,NULL,True);
    int pa[]={GLX_PBUFFER_WIDTH,16,GLX_PBUFFER_HEIGHT,16,None};
    GLXPbuffer p=glXCreatePbuffer(d,f[0],pa);
    glXMakeContextCurrent(d,p,p,c);
    GLuint pr=glCreateProgram();
    glAttachShader(pr,sh(GL_VERTEX_SHADER,VS)); glAttachShader(pr,sh(GL_FRAGMENT_SHADER,FS));
    glBindAttribLocation(pr,0,"a"); glLinkProgram(pr); glUseProgram(pr);
    static const float v[]={-1,-1,1,-1,-1,1,-1,1,1,-1,1,1};
    glEnableVertexAttribArray(0); glVertexAttribPointer(0,2,GL_FLOAT,GL_FALSE,0,v);
    printf("  renderer=%s\n",glGetString(GL_RENDERER));

    int sizes[][2]={{800,600},{1920,1080}};
    for(int s=0;s<2;s++){
        int w=sizes[s][0],h=sizes[s][1];
        GLuint fbo,tex;
        glGenFramebuffers(1,&fbo); glBindFramebuffer(GL_FRAMEBUFFER,fbo);
        glGenTextures(1,&tex); glBindTexture(GL_TEXTURE_2D,tex);
        glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,w,h,0,GL_RGBA,GL_UNSIGNED_BYTE,NULL);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
        glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,tex,0);
        glViewport(0,0,w,h);
        unsigned char px[4];
        unsigned char *buf = malloc((size_t)w*h*4);
        int N=8;

        /* A: 只 draw 不 clear */
        for(int i=0;i<2;i++){glDrawArrays(GL_TRIANGLES,0,6);glReadPixels(0,0,1,1,GL_RGBA,GL_UNSIGNED_BYTE,px);}
        double t0=now_us();
        for(int i=0;i<N;i++){glDrawArrays(GL_TRIANGLES,0,6);glReadPixels(0,0,1,1,GL_RGBA,GL_UNSIGNED_BYTE,px);}
        double t1=now_us();
        printf("  %4dx%-4d A draw+1px 回读          : %8.1f us\n",w,h,(t1-t0)/N);

        /* B: clear + draw + 1px */
        for(int i=0;i<2;i++){glClear(GL_COLOR_BUFFER_BIT);glDrawArrays(GL_TRIANGLES,0,6);glReadPixels(0,0,1,1,GL_RGBA,GL_UNSIGNED_BYTE,px);}
        t0=now_us();
        for(int i=0;i<N;i++){glClear(GL_COLOR_BUFFER_BIT);glDrawArrays(GL_TRIANGLES,0,6);glReadPixels(0,0,1,1,GL_RGBA,GL_UNSIGNED_BYTE,px);}
        t1=now_us();
        printf("  %4dx%-4d B clear+draw+1px 回读    : %8.1f us\n",w,h,(t1-t0)/N);

        /* C: clear + draw + 100x100 */
        t0=now_us();
        for(int i=0;i<N;i++){glClear(GL_COLOR_BUFFER_BIT);glDrawArrays(GL_TRIANGLES,0,6);glReadPixels(0,0,100,100,GL_RGBA,GL_UNSIGNED_BYTE,buf);}
        t1=now_us();
        printf("  %4dx%-4d C clear+draw+100x100 回读: %8.1f us\n",w,h,(t1-t0)/N);

        /* D: clear + draw + 全画布 */
        t0=now_us();
        for(int i=0;i<3;i++){glClear(GL_COLOR_BUFFER_BIT);glDrawArrays(GL_TRIANGLES,0,6);glReadPixels(0,0,w,h,GL_RGBA,GL_UNSIGNED_BYTE,buf);}
        t1=now_us();
        printf("  %4dx%-4d D clear+draw+整面回读    : %8.1f us\n",w,h,(t1-t0)/3);
        free(buf);
        glBindFramebuffer(GL_FRAMEBUFFER,0);
        glDeleteTextures(1,&tex); glDeleteFramebuffers(1,&fbo);
    }
    glXMakeCurrent(d,None,NULL); glXDestroyContext(d,c); XCloseDisplay(d);
    return 0;
}
