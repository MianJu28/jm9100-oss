/* roprobe — 回读单次成本（不含 draw / 含 draw 对比）+ 64x64 边界正确性 */
#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
static double now_us(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec*1e6+t.tv_nsec/1e3;}
static const char*VS="#version 130\nin vec2 a;\nvoid main(){gl_Position=vec4(a,0,1);}\n";
static const char*FS="#version 130\nout vec4 o;\nvoid main(){o=vec4(floor(gl_FragCoord.x)/255.0,floor(gl_FragCoord.y)/255.0,0.0,1.0);}\n";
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
    int W=800,H=600;
    GLuint fbo,tex;
    glGenFramebuffers(1,&fbo); glBindFramebuffer(GL_FRAMEBUFFER,fbo);
    glGenTextures(1,&tex); glBindTexture(GL_TEXTURE_2D,tex);
    glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,W,H,0,GL_RGBA,GL_UNSIGNED_BYTE,NULL);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
    glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,tex,0);
    glViewport(0,0,W,H);
    glDrawArrays(GL_TRIANGLES,0,6); glFinish();
    unsigned char *ref=malloc((size_t)W*H*4);
    glReadPixels(0,0,W,H,GL_RGBA,GL_UNSIGNED_BYTE,ref);
    int bad=0;
    for(int y=0;y<H;y++)for(int x=0;x<W;x++){unsigned char*q=ref+((size_t)y*W+x)*4;
        if(q[0]!=(unsigned char)(x<256?x:255)||q[1]!=(y<256?y:255)||q[3]!=0xff)bad++;}
    printf("pattern bad=%d\n",bad);
    unsigned char px[4];
    /* 单次回读（无 draw）第一次含 mmap */
    glReadPixels(400,300,1,1,GL_RGBA,GL_UNSIGNED_BYTE,px);
    double t0=now_us();
    int N=200;
    for(int i=0;i<N;i++) glReadPixels(i%W,i%H,1,1,GL_RGBA,GL_UNSIGNED_BYTE,px);
    printf("1px read-only      : %8.2f us\n",(now_us()-t0)/N);
    /* draw+read 组合（readsize 的口径） */
    t0=now_us();
    for(int i=0;i<N;i++){glDrawArrays(GL_TRIANGLES,0,6);glReadPixels(0,0,1,1,GL_RGBA,GL_UNSIGNED_BYTE,px);}
    printf("draw+1px           : %8.2f us\n",(now_us()-t0)/N);
    /* 64x64 = 4096 px 边界，且未对齐起点 */
    unsigned char *big=malloc(100*100*4);
    glReadPixels(13,29,64,64,GL_RGBA,GL_UNSIGNED_BYTE,big);
    int maxd=0,nd=0;
    for(int y=0;y<64;y++)for(int x=0;x<64;x++){unsigned char*q=big+((size_t)y*64+x)*4;
        unsigned char*r=ref+((size_t)(29+y)*W+(13+x))*4;
        for(int k=0;k<4;k++){int dd=abs(q[k]-r[k]); if(dd)nd++; if(dd>maxd)maxd=dd;}}
    printf("64x64 @13,29 maxdiff=%d bytes=%d/%d\n",maxd,nd,64*64*4);
    t0=now_us();
    for(int i=0;i<50;i++) glReadPixels(13,29,64,64,GL_RGBA,GL_UNSIGNED_BYTE,big);
    printf("64x64 read-only    : %8.2f us\n",(now_us()-t0)/50);
    t0=now_us();
    for(int i=0;i<20;i++) glReadPixels(0,0,100,100,GL_RGBA,GL_UNSIGNED_BYTE,big);
    printf("100x100 read-only  : %8.2f us\n",(now_us()-t0)/20);
    return 0;
}
