/* glbench: frames per second of a depth-tested, shaded triangle mesh in a W x H window, presented with
   SwapBuffers. Compares Mesa llvmpipe settings (LP_NUM_THREADS, window size) the way the 3D view uses them.
   GLBENCH_GDI=1 skips GL and only blits a W x H DIB with SetDIBitsToDevice (Mesa's software present path).
   GLBENCH_DPI_UNAWARE=1 skips the DPI-awareness call (Wine then upscales the window in software).
   GLBENCH_NOSWAP=1 replaces SwapBuffers with glFinish, to split render cost from present cost.
   usage: glbench.exe [width height [seconds [triangles]]] */
#include <windows.h>
#include <GL/gl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
    int w = argc > 2 ? atoi(argv[1]) : 1512, h = argc > 2 ? atoi(argv[2]) : 900;
    double secs = argc > 3 ? atof(argv[3]) : 4;
    int ntri = argc > 4 ? atoi(argv[4]) : 200000, frames = 0, i, noswap = getenv("GLBENCH_NOSWAP") != NULL;
    PIXELFORMATDESCRIPTOR pfd = { sizeof(pfd), 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER,
                                  PFD_TYPE_RGBA, 32, 0, 0, 0, 0, 0, 0, 8, 0, 0, 0, 0, 0, 0, 24, 8 };
    RECT r = { 0, 0, w, h };
    float *v, *n;
    LARGE_INTEGER f, t0, t;
    HWND wnd;
    HDC dc;
    MSG msg;

    /* Qt 6 is per-monitor DPI aware; an unaware window would add Wine's software DPI upscale */
    if (!getenv("GLBENCH_DPI_UNAWARE")) SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    wnd = CreateWindowA("STATIC", "glbench", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, r.right - r.left,
                        r.bottom - r.top, NULL, NULL, NULL, NULL);
    dc = GetDC(wnd);
    if (getenv("GLBENCH_GDI")) {
        BITMAPINFO bi = { { sizeof(bi.bmiHeader), w, -h, 1, 32, BI_RGB } };
        unsigned *px = malloc(4u * w * h);
        LARGE_INTEGER a, b, c;
        double t_msg = 0, t_blit = 0;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&t0);
        do {
            QueryPerformanceCounter(&a);
            while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&msg);
            for (i = 0; i < w * h; i += 64) px[i] = frames * 2654435761u;
            QueryPerformanceCounter(&b);
            SetDIBitsToDevice(dc, 0, 0, w, h, 0, 0, 0, h, px, &bi, DIB_RGB_COLORS);
            QueryPerformanceCounter(&c);
            t_msg += (double)(b.QuadPart - a.QuadPart) / f.QuadPart;
            t_blit += (double)(c.QuadPart - b.QuadPart) / f.QuadPart;
            frames++;
            QueryPerformanceCounter(&t);
        } while ((t.QuadPart - t0.QuadPart) < secs * f.QuadPart);
        printf("GDI %dx%d: %.1f fps (per frame: messages %.2f ms, blit %.2f ms)\n", w, h,
               frames / ((double)(t.QuadPart - t0.QuadPart) / f.QuadPart), 1e3 * t_msg / frames, 1e3 * t_blit / frames);
        return 0;
    }
    SetPixelFormat(dc, ChoosePixelFormat(dc, &pfd), &pfd);
    wglMakeCurrent(dc, wglCreateContext(dc));
    printf("%s | %dx%d, %d triangles\n", (const char *)glGetString(GL_RENDERER), w, h, ntri);

    /* a dense wavy sheet covering the viewport, like a point-cloud/mesh view */
    v = malloc(sizeof(float) * 9 * ntri);
    n = malloc(sizeof(float) * 9 * ntri);
    for (i = 0; i < ntri; i++) {
        int g = (int)sqrt(ntri / 2.0), cx = (i / 2) % g, cy = (i / 2) / g, k;
        float x0 = -1 + 2.0f * cx / g, y0 = -1 + 2.0f * cy / g, s = 2.0f / g;
        float px[3] = { x0, x0 + s, i & 1 ? x0 : x0 + s }, py[3] = { y0, i & 1 ? y0 + s : y0, y0 + s };
        for (k = 0; k < 3; k++) {
            v[9 * i + 3 * k] = px[k];
            v[9 * i + 3 * k + 1] = py[k];
            v[9 * i + 3 * k + 2] = 0.2f * sinf(px[k] * 9) * cosf(py[k] * 7);
            n[9 * i + 3 * k] = -cosf(px[k] * 9);
            n[9 * i + 3 * k + 1] = sinf(py[k] * 7);
            n[9 * i + 3 * k + 2] = 1;
        }
    }
    glViewport(0, 0, w, h);
    glEnable(GL_DEPTH_TEST);
    glEnable(GL_LIGHTING);
    glEnable(GL_LIGHT0);
    glEnable(GL_NORMALIZE);
    glEnableClientState(GL_VERTEX_ARRAY);
    glEnableClientState(GL_NORMAL_ARRAY);
    glVertexPointer(3, GL_FLOAT, 0, v);
    glNormalPointer(GL_FLOAT, 0, n);

    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    do {
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&msg);
        glClearColor(0.1f, 0.1f, 0.12f, 1);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glLoadIdentity();
        glRotatef(frames * 0.5f, 0.3f, 0.2f, 1);
        glScalef(1.3f, 1.3f, 1.3f);
        glDrawArrays(GL_TRIANGLES, 0, 3 * ntri);
        if (noswap) glFinish(); else SwapBuffers(dc);
        frames++;
        QueryPerformanceCounter(&t);
    } while ((t.QuadPart - t0.QuadPart) < secs * f.QuadPart);
    printf("%.1f fps\n", frames / ((double)(t.QuadPart - t0.QuadPart) / f.QuadPart));
    return 0;
}
