/* gstest: draws SceneRenderer-style geometry-shader programs into an offscreen FBO and prints a pixel
   summary, so a driver without geometry shaders (zink on MoltenVK, using the wine-dlls/mesa-zink
   emulation) can be compared against llvmpipe, which runs them natively.
   usage: gstest.exe [sprite.geom normal.geom]   (the app's exact geometry shader sources, extracted from
   SceneRenderer.dll, so gs_emul recognises them; prints covered pixels and a color checksum per case) */
#include <windows.h>
#include <GL/gl.h>
#include <stdio.h>
#include <string.h>

typedef char GLchar;
typedef ptrdiff_t GLsizeiptr;
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_VERTEX_SHADER 0x8B31
#define GL_GEOMETRY_SHADER 0x8DD9
#define GL_TESS_EVALUATION_SHADER 0x8E87
#define GL_PATCHES 0x000E
#define GL_PATCH_VERTICES 0x8E72
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GL_ARRAY_BUFFER 0x8892
#define GL_STATIC_DRAW 0x88E4
#define GL_FRAMEBUFFER 0x8D40
#define GL_RENDERBUFFER 0x8D41
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_DEPTH_STENCIL_ATTACHMENT 0x821A
#define GL_DEPTH24_STENCIL8 0x88F0
#define GL_RGBA8 0x8058
#define WGL_CONTEXT_MAJOR_VERSION_ARB 0x2091
#define WGL_CONTEXT_MINOR_VERSION_ARB 0x2092
#define WGL_CONTEXT_PROFILE_MASK_ARB 0x9126

#define FN(ret, name, args) typedef ret (APIENTRY *name##_t) args; static name##_t name;
FN(GLuint, glCreateShader, (GLenum))
FN(void, glShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *))
FN(void, glCompileShader, (GLuint))
FN(void, glGetShaderiv, (GLuint, GLenum, GLint *))
FN(void, glGetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))
FN(GLuint, glCreateProgram, (void))
FN(void, glAttachShader, (GLuint, GLuint))
FN(void, glLinkProgram, (GLuint))
FN(void, glGetProgramiv, (GLuint, GLenum, GLint *))
FN(void, glGetProgramInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))
FN(void, glUseProgram, (GLuint))
FN(GLint, glGetUniformLocation, (GLuint, const GLchar *))
FN(void, glUniform2f, (GLint, GLfloat, GLfloat))
FN(void, glUniformMatrix4fv, (GLint, GLsizei, GLboolean, const GLfloat *))
FN(void, glGenVertexArrays, (GLsizei, GLuint *))
FN(void, glBindVertexArray, (GLuint))
FN(void, glGenBuffers, (GLsizei, GLuint *))
FN(void, glBindBuffer, (GLenum, GLuint))
FN(void, glBufferData, (GLenum, GLsizeiptr, const void *, GLenum))
FN(void, glVertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *))
FN(void, glEnableVertexAttribArray, (GLuint))
FN(void, glPatchParameteri, (GLenum, GLint))
FN(void, glGenFramebuffers, (GLsizei, GLuint *))
FN(void, glBindFramebuffer, (GLenum, GLuint))
FN(void, glGenRenderbuffers, (GLsizei, GLuint *))
FN(void, glBindRenderbuffer, (GLenum, GLuint))
FN(void, glRenderbufferStorage, (GLenum, GLenum, GLsizei, GLsizei))
FN(void, glFramebufferRenderbuffer, (GLenum, GLenum, GLenum, GLuint))
typedef HGLRC (WINAPI *ccab_t)(HDC, HGLRC, const int *);

#define W 128
#define H 128

static GLuint compile(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    GLint ok;
    char log[2048];
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) { glGetShaderInfoLog(s, sizeof(log), NULL, log); printf("compile error: %s\n", log); }
    return s;
}

static GLuint program(const char *vs, const char *gs, GLenum gs_type, const char *fs)
{
    GLuint p = glCreateProgram();
    GLint ok;
    char log[2048];
    glAttachShader(p, compile(GL_VERTEX_SHADER, vs));
    if (gs) glAttachShader(p, compile(gs_type, gs));
    glAttachShader(p, compile(GL_FRAGMENT_SHADER, fs));
    glLinkProgram(p);
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) { glGetProgramInfoLog(p, sizeof(log), NULL, log); printf("link error: %s\n", log); return 0; }
    return p;
}

static void report(const char *name)
{
    static unsigned char px[W * H * 4];
    unsigned covered = 0, sum = 0;
    glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
    for (int i = 0; i < W * H; i++) {
        if (px[4 * i] | px[4 * i + 1] | px[4 * i + 2]) covered++;
        sum = sum * 31 + px[4 * i] + 7 * px[4 * i + 1] + 13 * px[4 * i + 2];
    }
    printf("%-34s covered=%5u checksum=%08x glerr=0x%x\n", name, covered, sum, glGetError());
}

static const char *vs_point =
    "#version 440 core\nlayout(location=0) in vec3 pos;\nout vec4 color;\n"
    "void main(){ gl_Position = vec4(pos, 1.0); color = vec4(0.5 + 0.5 * pos, 1.0); }\n";
/* SceneRenderer point -> quad expansion (034.geom) */
static const char *gs_sprite =
    "#version 440 core\nlayout (points) in;\nlayout (triangle_strip, max_vertices = 4) out;\nuniform vec2 offset;\n"
    "in vec4 color[];\nout vec4 g_color;\nvoid main(void)\n{\n    g_color=color[0];\n\t\tvec2 refp=offset;\n"
    "    vec4 center = gl_in[0].gl_Position;\n    gl_Position = center + vec4(refp[0], refp[1], 0.0, 0.0);\n    EmitVertex();\n"
    "    gl_Position = center + vec4(refp[0], -refp[1], 0.0, 0.0);\n    EmitVertex();\n"
    "    gl_Position = center + vec4(-refp[0], refp[1], 0.0, 0.0);\n    EmitVertex();\n"
    "    gl_Position = center + vec4(-refp[0], -refp[1], 0.0, 0.0);\n    EmitVertex();\n\t  EndPrimitive();\n}\n";
/* the same quad, built by tessellation instead (what the emulation generates) */
static const char *tes_sprite =
    "#version 440 core\nlayout(quads, equal_spacing, ccw) in;\nuniform vec2 offset;\nin vec4 color[];\nout vec4 g_color;\n"
    "void main(){ g_color = color[0]; vec2 s = 2.0 * gl_TessCoord.xy - 1.0;\n"
    "  gl_Position = gl_in[0].gl_Position + vec4(s * offset, 0.0, 0.0); }\n";
static const char *fs_color =
    "#version 440 core\nin vec4 g_color;\nout vec4 frag;\nvoid main(){ frag = g_color; }\n";

static const char *vs_tri =
    "#version 460 core\nlayout(location=0) in vec3 pos;\nvoid main(){ gl_Position = vec4(pos, 1.0); }\n";
/* SceneRenderer face-normal pass-through (011.geom) */
static const char *gs_normal =
    "#version 460 core\nlayout(triangles) in;\nlayout(triangle_strip, max_vertices = 3) out;\nuniform mat4 ProjectMatrix;\n"
    "out vec3 g_normal;\nvoid main(void) {\n"
    "    g_normal = cross(vec3(gl_in[1].gl_Position - gl_in[0].gl_Position), vec3(gl_in[2].gl_Position - gl_in[1].gl_Position));\n"
    "    g_normal = -normalize(vec3(ProjectMatrix*vec4(g_normal,0.0)));\n"
    "    gl_Position = gl_in[0].gl_Position;\n    gl_PrimitiveID = gl_PrimitiveIDIn;\n    EmitVertex();\n"
    "    gl_Position = gl_in[1].gl_Position;\n    gl_PrimitiveID = gl_PrimitiveIDIn;\n    EmitVertex();\n"
    "    gl_Position = gl_in[2].gl_Position;\n    gl_PrimitiveID = gl_PrimitiveIDIn;\n    EmitVertex();\n    EndPrimitive();\n}\n";
static const char *fs_normal =
    "#version 460 core\nin vec3 g_normal;\nout vec4 frag;\n"
    "void main(){ frag = vec4(abs(g_normal), 1.0) * (gl_FrontFacing ? 1.0 : 0.5) + vec4(float(gl_PrimitiveID % 2) * 0.2, 0, 0, 0); }\n";

static char *read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    static char buf[2][16384];
    static int n;
    size_t len;
    if (!f) { printf("cannot read %s\n", path); return NULL; }
    len = fread(buf[n], 1, sizeof(buf[n]) - 1, f);
    fclose(f);
    buf[n][len] = 0;
    return buf[n++];
}

int main(int argc, char **argv)
{
    PIXELFORMATDESCRIPTOR pfd = { sizeof(pfd), 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER,
                                  PFD_TYPE_RGBA, 32, 0, 0, 0, 0, 0, 0, 8, 0, 0, 0, 0, 0, 0, 24, 8 };
    HWND wnd = CreateWindowA("STATIC", "gstest", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, NULL, NULL, NULL, NULL);
    HDC dc = GetDC(wnd);
    const int attrs[] = { WGL_CONTEXT_MAJOR_VERSION_ARB, 4, WGL_CONTEXT_MINOR_VERSION_ARB, 6, WGL_CONTEXT_PROFILE_MASK_ARB, 1, 0 };
    GLuint vao, vbo, fb, rb[2], p;
    float pts[64 * 3], tris[] = { -0.9f, -0.9f, 0, 0.9f, -0.9f, 0.5f, 0, 0.9f, 0,   0.9f, 0.9f, 0, -0.9f, 0.9f, -0.5f, 0, -0.2f, 0 };
    static const float ident[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };

    if (argc > 2) {
        gs_sprite = read_file(argv[1]);
        gs_normal = read_file(argv[2]);
        if (!gs_sprite || !gs_normal) return 2;
    }
    SetPixelFormat(dc, ChoosePixelFormat(dc, &pfd), &pfd);
    wglMakeCurrent(dc, wglCreateContext(dc));
    wglMakeCurrent(dc, ((ccab_t)(void *)wglGetProcAddress("wglCreateContextAttribsARB"))(dc, NULL, attrs));
#define LOAD(name) name = (name##_t)(void *)wglGetProcAddress(#name);
    LOAD(glCreateShader) LOAD(glShaderSource) LOAD(glCompileShader) LOAD(glGetShaderiv) LOAD(glGetShaderInfoLog)
    LOAD(glCreateProgram) LOAD(glAttachShader) LOAD(glLinkProgram) LOAD(glGetProgramiv) LOAD(glGetProgramInfoLog)
    LOAD(glUseProgram) LOAD(glGetUniformLocation) LOAD(glUniform2f) LOAD(glUniformMatrix4fv) LOAD(glGenVertexArrays)
    LOAD(glBindVertexArray) LOAD(glGenBuffers) LOAD(glBindBuffer) LOAD(glBufferData) LOAD(glVertexAttribPointer)
    LOAD(glEnableVertexAttribArray) LOAD(glPatchParameteri) LOAD(glGenFramebuffers) LOAD(glBindFramebuffer)
    LOAD(glGenRenderbuffers) LOAD(glBindRenderbuffer) LOAD(glRenderbufferStorage) LOAD(glFramebufferRenderbuffer)
    printf("%s | %s\n", (const char *)glGetString(GL_RENDERER), (const char *)glGetString(GL_VERSION));

    glGenFramebuffers(1, &fb);
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glGenRenderbuffers(2, rb);
    glBindRenderbuffer(GL_RENDERBUFFER, rb[0]);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, W, H);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb[0]);
    glBindRenderbuffer(GL_RENDERBUFFER, rb[1]);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, W, H);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rb[1]);
    glViewport(0, 0, W, H);
    glEnable(GL_DEPTH_TEST);

    for (int i = 0; i < 64; i++) {
        pts[3 * i] = -0.85f + 0.24f * (i % 8);
        pts[3 * i + 1] = -0.85f + 0.24f * (i / 8);
        pts[3 * i + 2] = 0.01f * i - 0.3f;
    }
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, NULL);
    glEnableVertexAttribArray(0);

    glBufferData(GL_ARRAY_BUFFER, sizeof(pts), pts, GL_STATIC_DRAW);
    if ((p = program(vs_point, gs_sprite, GL_GEOMETRY_SHADER, fs_color))) {
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glUseProgram(p);
        glUniform2f(glGetUniformLocation(p, "offset"), 0.05f, 0.03f);
        glDrawArrays(GL_POINTS, 0, 64);
        report("sprite (geometry shader)");
    }
    if ((p = program(vs_point, tes_sprite, GL_TESS_EVALUATION_SHADER, fs_color))) {
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glUseProgram(p);
        glUniform2f(glGetUniformLocation(p, "offset"), 0.05f, 0.03f);
        glPatchParameteri(GL_PATCH_VERTICES, 1);
        glDrawArrays(GL_PATCHES, 0, 64);
        report("sprite (tessellation by hand)");
    }
    glBufferData(GL_ARRAY_BUFFER, sizeof(tris), tris, GL_STATIC_DRAW);
    if ((p = program(vs_tri, gs_normal, GL_GEOMETRY_SHADER, fs_normal))) {
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glUseProgram(p);
        glUniformMatrix4fv(glGetUniformLocation(p, "ProjectMatrix"), 1, GL_FALSE, ident);
        glDrawArrays(GL_TRIANGLES, 0, 6);
        report("face normal (geometry shader)");
    }
    return 0;
}
