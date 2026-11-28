/* glprobe: report the highest core OpenGL context available inside Wine, and whether a
   GLSL shader of a given version compiles there. Bambu Scan's SceneRenderer needs GLSL 440-460.
   usage: glprobe.exe */
#include <windows.h>
#include <GL/gl.h>
#include <stdio.h>

#define WGL_CONTEXT_MAJOR_VERSION_ARB 0x2091
#define WGL_CONTEXT_MINOR_VERSION_ARB 0x2092
#define WGL_CONTEXT_PROFILE_MASK_ARB 0x9126
#define WGL_CONTEXT_CORE_PROFILE_BIT_ARB 0x0001
#define GL_SHADING_LANGUAGE_VERSION 0x8B8C
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_COMPILE_STATUS 0x8B81
typedef HGLRC(WINAPI *CCA)(HDC, HGLRC, const int *);
typedef GLuint(APIENTRY *CS)(GLenum);
typedef void(APIENTRY *SS)(GLuint, GLsizei, const char *const *, const GLint *);
typedef void(APIENTRY *CPS)(GLuint);
typedef void(APIENTRY *GSI)(GLuint, GLenum, GLint *);
typedef void(APIENTRY *GSL)(GLuint, GLsizei, GLsizei *, char *);

int main(void) {
    HWND w = CreateWindowA("STATIC", "glprobe", WS_POPUP, 0, 0, 16, 16, NULL, NULL, NULL, NULL);
    HDC dc = GetDC(w);
    PIXELFORMATDESCRIPTOR pfd = {sizeof pfd, 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER, PFD_TYPE_RGBA, 32};
    pfd.cDepthBits = 24;
    SetPixelFormat(dc, ChoosePixelFormat(dc, &pfd), &pfd);
    HGLRC legacy = wglCreateContext(dc);
    wglMakeCurrent(dc, legacy);
    printf("legacy: %s | %s\n", glGetString(GL_VERSION), glGetString(GL_RENDERER));
    CCA cca = (CCA)wglGetProcAddress("wglCreateContextAttribsARB");
    if (!cca) { printf("no wglCreateContextAttribsARB\n"); return 1; }
    static const int vers[][2] = {{4, 6}, {4, 5}, {4, 4}, {4, 3}, {4, 2}, {4, 1}, {3, 3}};
    for (unsigned i = 0; i < sizeof vers / sizeof vers[0]; i++) {
        int attr[] = {WGL_CONTEXT_MAJOR_VERSION_ARB, vers[i][0], WGL_CONTEXT_MINOR_VERSION_ARB, vers[i][1],
                      WGL_CONTEXT_PROFILE_MASK_ARB, WGL_CONTEXT_CORE_PROFILE_BIT_ARB,
                      0x2094 /* WGL_CONTEXT_FLAGS_ARB */, 0x2 /* FORWARD_COMPATIBLE: macOS core needs it */, 0};
        HGLRC rc = cca(dc, NULL, attr);
        printf("core %d.%d: %s\n", vers[i][0], vers[i][1], rc ? "OK" : "FAILED");
        if (!rc) continue;
        wglMakeCurrent(dc, rc);
        printf("  GL_VERSION=%s\n  GL_RENDERER=%s\n  GLSL=%s\n", glGetString(GL_VERSION), glGetString(GL_RENDERER),
               glGetString(GL_SHADING_LANGUAGE_VERSION));
        CS cs = (CS)wglGetProcAddress("glCreateShader"); SS ss = (SS)wglGetProcAddress("glShaderSource");
        CPS cp = (CPS)wglGetProcAddress("glCompileShader"); GSI gi = (GSI)wglGetProcAddress("glGetShaderiv");
        GSL gl = (GSL)wglGetProcAddress("glGetShaderInfoLog");
        static const char *srcs[] = {"#version 410 core\nout vec4 c; void main(){c=vec4(1);}\n",
                                     "#version 440 core\nlayout(location=0) out vec4 c; void main(){c=vec4(1);}\n",
                                     "#version 460 core\nlayout(location=0) out vec4 c; void main(){c=vec4(1);}\n"};
        for (int k = 0; k < 3; k++) {
            GLuint s = cs(GL_FRAGMENT_SHADER); GLint ok = 0; char log[256] = "";
            ss(s, 1, &srcs[k], NULL); cp(s); gi(s, GL_COMPILE_STATUS, &ok); gl(s, sizeof log, NULL, log);
            printf("  compile GLSL %.12s: %s %s", srcs[k] + 9, ok ? "OK" : "FAILED", ok ? "\n" : log);
            if (!ok && !log[0]) printf("\n");
        }
        return 0;   /* the highest version that works is the answer */
    }
    return 1;
}
