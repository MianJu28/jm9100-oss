/* sync1 — 单帧"1 次满屏 draw + 一次结束动作"的逐帧耗时, 三种结束方式
 * 用来判断某栈的 glFinish 是否真的等 GPU 干完活。
 * gcc -O2 -o sync1 sync1.c -lGL -lX11 -lm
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
int main(int argc,char**argv){
    int w=argc>1?atoi(argv[1]):1920, h=argc>2?atoi(argv[2]):1080;
    Display*d=XOpenDisplay(NULL); if(!d){fprintf(stderr,"no X\n");return 1;}
    int a[]={GLX_RENDER_TYPE,GLX_RGBA_BIT,GLX_DRAWABLE_TYPE,GLX_PBUFFER_BIT,None};
    int n=0; GLXFBConfig*f=glXChooseFBConfig(d,DefaultScreen(d),a,&n);
    if(!f||n<1){fprintf(stderr,"no fbconfig\n");return 1;}
    GLXContext c=glXCreateNewContext(d,f[0],GLX_RGBA_TYPE,NULL,True);
    int pa[]={GLX_PBUFFER_WIDTH,w,GLX_PBUFFER_HEIGHT,h,None};
    GLXPbuffer p=glXCreatePbuffer(d,f[0],pa);
    glXMakeContextCurrent(d,p,p,c);
    GLuint pr=glCreateProgram();
    glAttachShader(pr,sh(GL_VERTEX_SHADER,VS)); glAttachShader(pr,sh(GL_FRAGMENT_SHADER,FS));
    glBindAttribLocation(pr,0,"a"); glLinkProgram(pr); glUseProgram(pr);
    static const float v[]={-1,-1,1,-1,-1,1,-1,1,1,-1,1,1};
    glEnableVertexAttribArray(0); glVertexAttribPointer(0,2,GL_FLOAT,GL_FALSE,0,v);
    glViewport(0,0,w,h);
    printf("  %dx%d  renderer=%s\n",w,h,glGetString(GL_RENDERER));
    unsigned char px[4];
    for(int mode=0;mode<3;mode++){
        for(int i=0;i<3;i++){glClear(GL_COLOR_BUFFER_BIT);glDrawArrays(GL_TRIANGLES,0,6);glFinish();}
        double t0=now_us();
        for(int i=0;i<40;i++){
            glClear(GL_COLOR_BUFFER_BIT);
            glDrawArrays(GL_TRIANGLES,0,6);
            if(mode==0) glFinish();
            else if(mode==1) glFlush();
            else glReadPixels(0,0,1,1,GL_RGBA,GL_UNSIGNED_BYTE,px);
        }
        if(mode!=0) glFinish();
        double t1=now_us();
        printf("  %-10s : %8.3f us/frame\n", mode==0?"finish":(mode==1?"flush":"readpixels"), (t1-t0)/40);
    }
    glXMakeCurrent(d,None,NULL); glXDestroyContext(d,c); XCloseDisplay(d);
    return 0;
}
