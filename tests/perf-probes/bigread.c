/* bigread — 整面回读吞吐: FBO 纹理绘制后 glReadPixels 全表面计时 */
#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
static double now_us(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec*1e6+t.tv_nsec/1e3;}
static const char*VS="#version 130\nin vec2 a;\nvoid main(){gl_Position=vec4(a,0,1);}\n";
static const char*FS="#version 130\nout vec4 o;\nvoid main(){o=vec4(floor(gl_FragCoord.x)/255.0,floor(gl_FragCoord.y)/255.0,0.5,1.0);}\n";
static GLuint sh(GLenum t,const char*s){GLuint x=glCreateShader(t);glShaderSource(x,1,&s,NULL);glCompileShader(x);return x;}
int main(int argc,char**argv){
    int W=argc>1?atoi(argv[1]):800, H=argc>2?atoi(argv[2]):600, N=argc>3?atoi(argv[3]):20;
    Display*dpy=XOpenDisplay(NULL); if(!dpy)return 1;
    int att[]={GLX_RGBA,GLX_DOUBLEBUFFER,GLX_DEPTH_SIZE,0,None};
    XVisualInfo*vi=glXChooseVisual(dpy,0,att);
    Window root=DefaultRootWindow(dpy); XSetWindowAttributes swa; swa.colormap=XCreateColormap(dpy,root,vi->visual,AllocNone);
    swa.event_mask=StructureNotifyMask;
    Window win=XCreateWindow(dpy,root,0,0,64,64,0,vi->depth,InputOutput,vi->visual,CWColormap|CWEventMask,&swa);
    XMapWindow(dpy,win);
    GLXContext ctx=glXCreateContext(dpy,vi,NULL,GL_TRUE); glXMakeCurrent(dpy,win,ctx);
    GLuint fbo,tex; glGenFramebuffers(1,&fbo); glBindFramebuffer(GL_FRAMEBUFFER,fbo);
    glGenTextures(1,&tex); glBindTexture(GL_TEXTURE_2D,tex);
    glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,W,H,0,GL_RGBA,GL_UNSIGNED_BYTE,NULL);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST); glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
    glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,tex,0);
    if(glCheckFramebufferStatus(GL_FRAMEBUFFER)!=GL_FRAMEBUFFER_COMPLETE){printf("fbo incomplete\n");return 1;}
    GLuint p=glCreateProgram(); glAttachShader(p,sh(GL_VERTEX_SHADER,VS)); glAttachShader(p,sh(GL_FRAGMENT_SHADER,FS)); glLinkProgram(p); glUseProgram(p);
    GLuint vao,vb; glGenVertexArrays(1,&vao); glBindVertexArray(vao); glGenBuffers(1,&vb); glBindBuffer(GL_ARRAY_BUFFER,vb);
    float v[]={-1,-1, 1,-1, -1,1, 1,1}; glBufferData(GL_ARRAY_BUFFER,sizeof v,v,GL_STATIC_DRAW);
    GLint loc=glGetAttribLocation(p,"a"); glEnableVertexAttribArray(loc); glVertexAttribPointer(loc,2,GL_FLOAT,GL_FALSE,0,0);
    glViewport(0,0,W,H);
    unsigned char*out=malloc((size_t)W*H*4);
    glDrawArrays(GL_TRIANGLE_STRIP,0,4); glFinish();
    /* 小 box 与整面各来一次 */
    glReadPixels(0,0,1,1,GL_RGBA,GL_UNSIGNED_BYTE,out);
    double t0=now_us(); for(int i=0;i<N;i++) glReadPixels(0,0,1,1,GL_RGBA,GL_UNSIGNED_BYTE,out); double t1=now_us();
    printf("  %4dx%-4d 1px   : %8.2f us\n",W,H,(t1-t0)/N);
    t0=now_us(); for(int i=0;i<N;i++) glReadPixels(0,0,W,H,GL_RGBA,GL_UNSIGNED_BYTE,out); t1=now_us();
    printf("  %4dx%-4d full  : %8.2f us  (%.2f Gpx/s)\n",W,H,(t1-t0)/N,(double)W*H*N/((t1-t0)*1e3));
    return 0;
}
