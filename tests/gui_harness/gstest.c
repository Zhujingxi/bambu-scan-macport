/* gstest: draws with a few generic geometry shaders (triangle pass-through with a face normal, point to
   quad sprite, triangle amplification into several primitives, triangle to line-strip wireframe) into a
   256x256 FBO and writes each image as gstest_<name>.rgba in the current directory, so the GPU (zink)
   output can be compared with llvmpipe's: python3 gstest_compare.py <dirA> <dirB>.
   usage: gstest.exe */
#include <windows.h>
#include <GL/gl.h>
#include <stdio.h>
#include <string.h>

typedef char GLchar;
typedef ptrdiff_t GLsizeiptr;
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_VERTEX_SHADER 0x8B31
#define GL_GEOMETRY_SHADER 0x8DD9
#define GL_LINK_STATUS 0x8B82
#define GL_COMPILE_STATUS 0x8B81
#define GL_ARRAY_BUFFER 0x8892
#define GL_STATIC_DRAW 0x88E4
#define GL_FRAMEBUFFER 0x8D40
#define GL_RENDERBUFFER 0x8D41
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_DEPTH_ATTACHMENT 0x8D00
#define GL_DEPTH_COMPONENT24 0x81A6
#define GL_RGBA8 0x8058
#define WGL_CONTEXT_MAJOR_VERSION_ARB 0x2091
#define WGL_CONTEXT_MINOR_VERSION_ARB 0x2092
#define WGL_CONTEXT_PROFILE_MASK_ARB 0x9126
#define WGL_CONTEXT_CORE_PROFILE_BIT_ARB 1

#define GL_FUNCS \
    F(GLuint, glCreateShader, (GLenum)) F(void, glShaderSource, (GLuint, GLsizei, const GLchar **, const GLint *)) \
    F(void, glCompileShader, (GLuint)) F(void, glGetShaderiv, (GLuint, GLenum, GLint *)) \
    F(void, glGetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *)) F(GLuint, glCreateProgram, (void)) \
    F(void, glAttachShader, (GLuint, GLuint)) F(void, glLinkProgram, (GLuint)) \
    F(void, glGetProgramiv, (GLuint, GLenum, GLint *)) F(void, glGetProgramInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *)) \
    F(void, glUseProgram, (GLuint)) F(void, glGenVertexArrays, (GLsizei, GLuint *)) F(void, glBindVertexArray, (GLuint)) \
    F(void, glGenBuffers, (GLsizei, GLuint *)) F(void, glBindBuffer, (GLenum, GLuint)) \
    F(void, glBufferData, (GLenum, GLsizeiptr, const void *, GLenum)) \
    F(void, glVertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *)) \
    F(void, glEnableVertexAttribArray, (GLuint)) F(void, glGenFramebuffers, (GLsizei, GLuint *)) \
    F(void, glBindFramebuffer, (GLenum, GLuint)) F(void, glGenRenderbuffers, (GLsizei, GLuint *)) \
    F(void, glBindRenderbuffer, (GLenum, GLuint)) F(void, glRenderbufferStorage, (GLenum, GLenum, GLsizei, GLsizei)) \
    F(void, glFramebufferRenderbuffer, (GLenum, GLenum, GLenum, GLuint))
#define F(ret, name, args) static ret (WINAPI *name) args;
GL_FUNCS
#undef F

#define VS_POS "#version 460 core\nlayout(location=0) in vec3 pos;\nlayout(location=1) in vec3 col;\nout vec3 v_col;\n" \
               "void main() { v_col = col; gl_Position = vec4(pos, 1.0); }\n"
#define FS_COL "#version 460 core\nin vec3 g_col;\nout vec4 frag;\nvoid main() { frag = vec4(g_col, 1.0); }\n"

static const struct { const char *name; GLenum mode; const char *gs; } tests[] = {
    /* one triangle out per triangle in, colour from the face normal */
    { "facenormal", GL_TRIANGLES,
      "#version 460 core\nlayout(triangles) in;\nlayout(triangle_strip, max_vertices = 3) out;\n"
      "in vec3 v_col[];\nout vec3 g_col;\n"
      "void main() {\n"
      "  vec3 n = normalize(cross(gl_in[1].gl_Position.xyz - gl_in[0].gl_Position.xyz,\n"
      "                           gl_in[2].gl_Position.xyz - gl_in[0].gl_Position.xyz));\n"
      "  for (int i = 0; i < 3; i++) {\n"
      "    g_col = 0.5 * abs(n) + 0.5 * v_col[i];\n    gl_Position = gl_in[i].gl_Position;\n    EmitVertex();\n  }\n"
      "  EndPrimitive();\n}\n" },
    /* point sprite: a 4-vertex strip around each point */
    { "pointquad", GL_POINTS,
      "#version 460 core\nlayout(points) in;\nlayout(triangle_strip, max_vertices = 4) out;\n"
      "in vec3 v_col[];\nout vec3 g_col;\nuniform vec2 half_size = vec2(0.06, 0.09);\n"
      "void main() {\n"
      "  for (int i = 0; i < 4; i++) {\n"
      "    vec2 c = vec2(i & 1, i >> 1) * 2.0 - 1.0;\n"
      "    g_col = v_col[0] * (0.6 + 0.4 * c.x);\n"
      "    gl_Position = gl_in[0].gl_Position + vec4(c * half_size, 0.0, 0.0);\n    EmitVertex();\n  }\n}\n" },
    /* amplification: three shrunken, shifted copies of every triangle, each its own primitive */
    { "amplify", GL_TRIANGLES,
      "#version 460 core\nlayout(triangles) in;\nlayout(triangle_strip, max_vertices = 9) out;\n"
      "in vec3 v_col[];\nout vec3 g_col;\n"
      "void main() {\n"
      "  vec4 c = (gl_in[0].gl_Position + gl_in[1].gl_Position + gl_in[2].gl_Position) / 3.0;\n"
      "  for (int k = 0; k < 3; k++) {\n"
      "    for (int i = 0; i < 3; i++) {\n"
      "      g_col = v_col[i].brg * float(k + 1) / 3.0;\n"
      "      gl_Position = c + 0.4 * (gl_in[i].gl_Position - c) + vec4(0.25 * float(k - 1), 0.0, 0.0, 0.0);\n"
      "      EmitVertex();\n    }\n    EndPrimitive();\n  }\n}\n" },
    /* wireframe: a closed line strip around every triangle */
    { "wire", GL_TRIANGLES,
      "#version 460 core\nlayout(triangles) in;\nlayout(line_strip, max_vertices = 4) out;\n"
      "in vec3 v_col[];\nout vec3 g_col;\n"
      "void main() {\n"
      "  for (int i = 0; i < 4; i++) {\n"
      "    g_col = vec3(1.0) - v_col[i % 3];\n    gl_Position = gl_in[i % 3].gl_Position;\n    EmitVertex();\n  }\n}\n" },
};

static GLuint shader(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    GLint ok;
    char log[2048];
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) { glGetShaderInfoLog(s, sizeof(log), NULL, log); printf("compile failed: %s\n", log); }
    return s;
}

int main(void)
{
    PIXELFORMATDESCRIPTOR pfd = { sizeof(pfd), 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER,
                                  PFD_TYPE_RGBA, 32, 0, 0, 0, 0, 0, 0, 8, 0, 0, 0, 0, 0, 0, 24, 8 };
    const int attribs[] = { WGL_CONTEXT_MAJOR_VERSION_ARB, 4, WGL_CONTEXT_MINOR_VERSION_ARB, 6,
                            WGL_CONTEXT_PROFILE_MASK_ARB, WGL_CONTEXT_CORE_PROFILE_BIT_ARB, 0 };
    HGLRC (WINAPI *create_attribs)(HDC, HGLRC, const int *);
    static unsigned char px[256 * 256 * 4];
    float verts[64 * 6];
    GLuint vao, vbo, fbo, rb[2];
    int i, n = 0, failed = 0;
    HWND wnd = CreateWindowA("STATIC", "gstest", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, NULL, NULL, NULL, NULL);
    HDC dc = GetDC(wnd);

    SetPixelFormat(dc, ChoosePixelFormat(dc, &pfd), &pfd);
    wglMakeCurrent(dc, wglCreateContext(dc));
    create_attribs = (void *)wglGetProcAddress("wglCreateContextAttribsARB");
    if (!create_attribs || !wglMakeCurrent(dc, create_attribs(dc, NULL, attribs))) { printf("no GL 4.6 core context\n"); return 1; }
#define F(ret, name, args) name = (void *)wglGetProcAddress(#name);
    GL_FUNCS
#undef F
    printf("%s\n", (const char *)glGetString(GL_RENDERER));

    /* a 4x4 grid of triangles with varying winding, depth and colour; also drawn as points */
    for (i = 0; i < 16; i++) {
        float x = -0.8f + 0.4f * (i % 4), y = -0.8f + 0.4f * (i / 4), s = (i & 1) ? 0.15f : -0.15f;
        float tri[3][6] = { { x - 0.15f, y - 0.12f, 0.1f * (i % 3), 1, 0.2f, 0.1f },
                            { x + s, y - 0.1f, -0.2f, 0.1f, 1, 0.3f * (i % 2) },
                            { x, y + 0.15f, 0.3f, 0.2f, 0.1f, 1 } };
        memcpy(verts + n * 6, tri, sizeof(tri));
        n += 3;
    }

    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, n * 6 * sizeof(float), verts, GL_STATIC_DRAW);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), 0);
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void *)(3 * sizeof(float)));
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);

    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glGenRenderbuffers(2, rb);
    glBindRenderbuffer(GL_RENDERBUFFER, rb[0]);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, 256, 256);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb[0]);
    glBindRenderbuffer(GL_RENDERBUFFER, rb[1]);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, 256, 256);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rb[1]);
    glViewport(0, 0, 256, 256);
    glEnable(GL_DEPTH_TEST);

    for (i = 0; i < (int)(sizeof(tests) / sizeof(tests[0])); i++) {
        GLuint prog = glCreateProgram();
        GLint ok;
        char path[64], log[2048];
        unsigned long sum = 0;
        int j, lit = 0;
        FILE *f;

        glAttachShader(prog, shader(GL_VERTEX_SHADER, VS_POS));
        glAttachShader(prog, shader(GL_GEOMETRY_SHADER, tests[i].gs));
        glAttachShader(prog, shader(GL_FRAGMENT_SHADER, FS_COL));
        glLinkProgram(prog);
        glGetProgramiv(prog, GL_LINK_STATUS, &ok);
        if (!ok) {
            glGetProgramInfoLog(prog, sizeof(log), NULL, log);
            printf("%-10s link FAILED: %s\n", tests[i].name, log);
            failed++;
            continue;
        }
        glUseProgram(prog);
        glClearColor(0.05f, 0.05f, 0.05f, 1);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glDrawArrays(tests[i].mode, 0, n);
        glReadPixels(0, 0, 256, 256, GL_RGBA, GL_UNSIGNED_BYTE, px);
        for (j = 0; j < 256 * 256; j++) {
            sum = sum * 31 + px[j * 4] + (px[j * 4 + 1] << 8) + (px[j * 4 + 2] << 16);
            lit += px[j * 4] > 13 || px[j * 4 + 1] > 13 || px[j * 4 + 2] > 13;
        }
        GLenum error = glGetError();
        printf("%-10s glerr=0x%x lit=%d hash=%08lx\n", tests[i].name, error, lit, sum & 0xffffffff);
        failed += lit == 0 || error != GL_NO_ERROR;
        snprintf(path, sizeof(path), "gstest_%s.rgba", tests[i].name);
        f = fopen(path, "wb");
        if (!f) { perror(path); return 1; }
        if (fwrite(px, 1, sizeof(px), f) != sizeof(px) || fclose(f) != 0) { perror(path); return 1; }
    }
    printf(failed ? "FAILED\n" : "done\n");
    return failed != 0;
}
