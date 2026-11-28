/* fboprobe: which framebuffer attachment combinations are complete in the current GL driver.
   Covers what QOpenGLFramebufferObject builds (color texture/renderbuffer, packed or separate
   depth/stencil, multisampled variants). Run with MESA_DEBUG=incomplete_fbo for Mesa's reason.
   usage: fboprobe.exe */
#include <windows.h>
#include <GL/gl.h>
#include <stdio.h>

#define GL_FRAMEBUFFER 0x8D40
#define GL_RENDERBUFFER 0x8D41
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_DEPTH_ATTACHMENT 0x8D00
#define GL_STENCIL_ATTACHMENT 0x8D20
#define GL_DEPTH_STENCIL_ATTACHMENT 0x821A
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_DEPTH24_STENCIL8 0x88F0
#define GL_DEPTH32F_STENCIL8 0x8CAD
#define GL_DEPTH_COMPONENT24 0x81A6
#define GL_DEPTH_COMPONENT32F 0x8CAC
#define GL_STENCIL_INDEX8 0x8D48
#define GL_RGBA8 0x8058
#define GL_RGBA16F 0x881A
#define GL_RGBA32F 0x8814
#define GL_R32F 0x822E
#define GL_R32UI 0x8236
#define GL_RG32F 0x8230

typedef void (APIENTRY *gen_t)(GLsizei, GLuint *);
typedef void (APIENTRY *bind_t)(GLenum, GLuint);
typedef void (APIENTRY *rbs_t)(GLenum, GLsizei, GLenum, GLsizei, GLsizei);
typedef void (APIENTRY *fbrb_t)(GLenum, GLenum, GLenum, GLuint);
typedef GLenum (APIENTRY *check_t)(GLenum);
typedef void (APIENTRY *del_t)(GLsizei, const GLuint *);

static gen_t genFB, genRB;
static bind_t bindFB, bindRB;
static rbs_t rbStorageMS;
static fbrb_t fbRB;
static check_t checkFB;
static del_t delFB, delRB;

static void probe(const char *name, GLenum color, GLenum ds, GLenum ds_att, GLenum stencil, int samples)
{
    GLuint fb, rb[3] = { 0 };
    GLenum st;
    genFB(1, &fb);
    bindFB(GL_FRAMEBUFFER, fb);
    genRB(3, rb);
    bindRB(GL_RENDERBUFFER, rb[0]);
    rbStorageMS(GL_RENDERBUFFER, samples, color, 1024, 768);
    fbRB(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb[0]);
    if (ds) {
        bindRB(GL_RENDERBUFFER, rb[1]);
        rbStorageMS(GL_RENDERBUFFER, samples, ds, 1024, 768);
        fbRB(GL_FRAMEBUFFER, ds_att, GL_RENDERBUFFER, rb[1]);
    }
    if (stencil) {
        bindRB(GL_RENDERBUFFER, rb[2]);
        rbStorageMS(GL_RENDERBUFFER, samples, stencil, 1024, 768);
        fbRB(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rb[2]);
    }
    st = checkFB(GL_FRAMEBUFFER);
    printf("%-44s samples=%d: %s (0x%04x) glerr=0x%x\n", name, samples,
           st == GL_FRAMEBUFFER_COMPLETE ? "complete" : "INCOMPLETE", st, glGetError());
    bindFB(GL_FRAMEBUFFER, 0);
    delRB(3, rb);
    delFB(1, &fb);
}

int main(void)
{
    PIXELFORMATDESCRIPTOR pfd = { sizeof(pfd), 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER,
                                  PFD_TYPE_RGBA, 32, 0, 0, 0, 0, 0, 0, 8, 0, 0, 0, 0, 0, 0, 24, 8 };
    HWND wnd = CreateWindowA("STATIC", "fboprobe", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, NULL, NULL, NULL, NULL);
    HDC dc = GetDC(wnd);
    static const int ms[] = { 0, 4, 8 };
    SetPixelFormat(dc, ChoosePixelFormat(dc, &pfd), &pfd);
    wglMakeCurrent(dc, wglCreateContext(dc));
    printf("%s | %s\n", (const char *)glGetString(GL_RENDERER), (const char *)glGetString(GL_VERSION));
    {   /* what SceneRenderer's GPU memory monitor reads (GL_NVX_gpu_memory_info, KiB) */
        GLint dedicated = -1, total = -1, avail = -1, ati[4] = { -1, -1, -1, -1 };
        glGetIntegerv(0x9047, &dedicated);
        glGetIntegerv(0x9048, &total);
        glGetIntegerv(0x9049, &avail);
        glGetIntegerv(0x87FB, ati); /* GL_VBO_FREE_MEMORY_ATI */
        printf("NVX dedicated %d MiB, total %d MiB, available %d MiB | ATI vbo free %d MiB | err 0x%x\n",
               dedicated / 1024, total / 1024, avail / 1024, ati[0] / 1024, glGetError());
    }
    genFB = (gen_t)(void *)wglGetProcAddress("glGenFramebuffers");
    genRB = (gen_t)(void *)wglGetProcAddress("glGenRenderbuffers");
    bindFB = (bind_t)(void *)wglGetProcAddress("glBindFramebuffer");
    bindRB = (bind_t)(void *)wglGetProcAddress("glBindRenderbuffer");
    rbStorageMS = (rbs_t)(void *)wglGetProcAddress("glRenderbufferStorageMultisample");
    fbRB = (fbrb_t)(void *)wglGetProcAddress("glFramebufferRenderbuffer");
    checkFB = (check_t)(void *)wglGetProcAddress("glCheckFramebufferStatus");
    delFB = (del_t)(void *)wglGetProcAddress("glDeleteFramebuffers");
    delRB = (del_t)(void *)wglGetProcAddress("glDeleteRenderbuffers");
    if (!rbStorageMS || !checkFB) { printf("no FBO entry points\n"); return 2; }
    for (int i = 0; i < 3; i++) {
        probe("RGBA8", GL_RGBA8, 0, 0, 0, ms[i]);
        probe("RGBA8 + D24S8 (packed)", GL_RGBA8, GL_DEPTH24_STENCIL8, GL_DEPTH_STENCIL_ATTACHMENT, 0, ms[i]);
        probe("RGBA8 + D32FS8 (packed)", GL_RGBA8, GL_DEPTH32F_STENCIL8, GL_DEPTH_STENCIL_ATTACHMENT, 0, ms[i]);
        probe("RGBA8 + DEPTH24 + STENCIL8 (separate)", GL_RGBA8, GL_DEPTH_COMPONENT24, GL_DEPTH_ATTACHMENT, GL_STENCIL_INDEX8, ms[i]);
        probe("RGBA8 + DEPTH24", GL_RGBA8, GL_DEPTH_COMPONENT24, GL_DEPTH_ATTACHMENT, 0, ms[i]);
        probe("RGBA8 + DEPTH32F", GL_RGBA8, GL_DEPTH_COMPONENT32F, GL_DEPTH_ATTACHMENT, 0, ms[i]);
        probe("RGBA16F + D24S8", GL_RGBA16F, GL_DEPTH24_STENCIL8, GL_DEPTH_STENCIL_ATTACHMENT, 0, ms[i]);
        probe("RGBA32F + D24S8", GL_RGBA32F, GL_DEPTH24_STENCIL8, GL_DEPTH_STENCIL_ATTACHMENT, 0, ms[i]);
        probe("R32F", GL_R32F, 0, 0, 0, ms[i]);
        probe("R32UI", GL_R32UI, 0, 0, 0, ms[i]);
        probe("RG32F", GL_RG32F, 0, 0, 0, ms[i]);
    }
    return 0;
}
