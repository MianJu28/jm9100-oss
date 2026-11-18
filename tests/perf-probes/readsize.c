/* readsize — 1 像素回读成本 vs 表面面积：判断是否整面固定成本 */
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
    Display*d=XOpenDisplay(NULL); if(!d)return 1;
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
    int sizes[][2]={{64,64},{256,256},{512,512},{800,600},{1024,1024},{1920,1080}};
    unsigned char px[4];
    for(unsigned s=0;s<sizeof(sizes)/sizeof(sizes[0]);s++){
        int w=sizes[s][0],h=sizes[s][1];
        GLuint fbo,tex;
        glGenFramebuffers(1,&fbo); glBindFramebuffer(GL_FRAMEBUFFER,fbo);
        glGenTextures(1,&tex); glBindTexture(GL_TEXTURE_2D,tex);
        glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,w,h,0,GL_RGBA,GL_UNSIGNED_BYTE,NULL);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
        glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,tex,0);
        glViewport(0,0,w,h);
        int N=10;
        for(int i=0;i<2;i++){glDrawArrays(GL_TRIANGLES,0,6);glReadPixels(0,0,1,1,GL_RGBA,GL_UNSIGNED_BYTE,px);}
        double t0=now_us();
        for(int i=0;i<N;i++){glDrawArrays(GL_TRIANGLES,0,6);glReadPixels(0,0,1,1,GL_RGBA,GL_UNSIGNED_BYTE,px);}
        double t1=now_us();
        printf("  surface %4dx%-4d (%7d px)  1px readback+draw: %8.1f us\n",w,h,w*h,(t1-t0)/N);
        glBindFramebuffer(GL_FRAMEBUFFER,0);
        glDeleteTextures(1,&tex); glDeleteFramebuffers(1,&fbo);
    }
    glXMakeCurrent(d,None,NULL); glXDestroyContext(d,c); XCloseDisplay(d);
    return 0;
}
