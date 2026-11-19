/* cmp — 快速路径正确性：多格式/多偏移 小块 vs 整面参考 */
#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdlib.h>
static const char*VS="#version 130\nin vec2 a;\nvoid main(){gl_Position=vec4(a,0,1);}\n";
static const char*FS="#version 130\nout vec4 o;\nvoid main(){o=vec4(floor(gl_FragCoord.x)/255.0,floor(gl_FragCoord.y)/255.0,0.7,1.0);}\n";
static GLuint sh(GLenum t,const char*s){GLuint x=glCreateShader(t);glShaderSource(x,1,&s,NULL);glCompileShader(x);return x;}
static int rnd=12345;
static int r(void){rnd=rnd*1103515245+12345;return (rnd>>16)&0x7fff;}
static long cmpbox(int W,int x,int y,int w,int h,unsigned char*got,unsigned char*ref){
    long nd=0;
    for(int yy=0;yy<h;yy++)for(int xx=0;xx<w;xx++){
        unsigned char*a=got+((size_t)yy*w+xx)*4,*b=ref+((size_t)(y+yy)*W+(x+xx))*4;
        for(int k=0;k<4;k++) if(a[k]!=b[k]) nd++;
    }
    return nd;
}
static long run(int W,int H,GLenum ifmt,GLenum fmt,const char*tag){
    GLuint fbo,tex;
    glGenFramebuffers(1,&fbo); glBindFramebuffer(GL_FRAMEBUFFER,fbo);
    glGenTextures(1,&tex); glBindTexture(GL_TEXTURE_2D,tex);
    glTexImage2D(GL_TEXTURE_2D,0,ifmt,W,H,0,fmt,GL_UNSIGNED_BYTE,NULL);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
    glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,tex,0);
    if(glCheckFramebufferStatus(GL_FRAMEBUFFER)!=GL_FRAMEBUFFER_COMPLETE){printf("%s: fbo incomplete\n",tag);return -1;}
    glViewport(0,0,W,H);
    glClearColor(0.2f,0.4f,0.6f,1.0f); glClear(GL_COLOR_BUFFER_BIT);
    glDrawArrays(GL_TRIANGLES,0,6); glFinish();
    unsigned char *ref=malloc((size_t)W*H*4);
    glReadPixels(0,0,W,H,fmt,GL_UNSIGNED_BYTE,ref);
    long total=0;
    unsigned char *got=malloc(64*64*4);
    for(int i=0;i<200;i++){
        int x=r()%W,y=r()%H;
        glReadPixels(x,y,1,1,fmt,GL_UNSIGNED_BYTE,got);
        for(int k=0;k<4;k++) if(got[k]!=ref[((size_t)y*W+x)*4+k]) total++;
    }
    for(int i=0;i<12;i++){
        int x=r()%(W-64),y=r()%(H-64);
        glReadPixels(x,y,64,64,fmt,GL_UNSIGNED_BYTE,got);
        total+=cmpbox(W,x,y,64,64,got,ref);
    }
    for(int i=0;i<24;i++){
        int x=r()%(W-16),y=r()%(H-16);
        glReadPixels(x,y,16,16,fmt,GL_UNSIGNED_BYTE,got);
        total+=cmpbox(W,x,y,16,16,got,ref);
    }
    free(got); free(ref);
    glBindFramebuffer(GL_FRAMEBUFFER,0);
    glDeleteTextures(1,&tex); glDeleteFramebuffers(1,&fbo);
    printf("%s %dx%d: mismatch bytes=%ld\n",tag,W,H,total);
    return total;
}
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
    long t=0;
    t+=run(800,600,GL_RGBA8,GL_RGBA,"RGBA8");
    t+=run(800,600,GL_RGBA8,GL_BGRA,"RGBA8/bgra-read");
    t+=run(1024,768,GL_RGBA8,GL_RGBA,"RGBA8");
    return t?1:0;
}
