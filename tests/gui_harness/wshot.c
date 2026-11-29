/* wshot: capture a window (or desktop) to BMP from inside Wine.
   usage: wshot out.bmp [title-substring]   (no title -> whole virtual screen)
          wshot --list                       (visible titled top-level windows) */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static const char *g_want; static HWND g_found;
static BOOL CALLBACK find_cb(HWND h, LPARAM l) {
    char t[512]; RECT r;
    if (!IsWindowVisible(h) || !GetWindowTextA(h, t, sizeof t)) return TRUE;
    if (l) { GetWindowRect(h, &r); printf("%p [%ld,%ld %ldx%ld] %s\n", (void *)h, r.left, r.top, r.right - r.left, r.bottom - r.top, t); return TRUE; }
    if (strstr(t, g_want) || (g_want[0] == '@' && h == (HWND)(ULONG_PTR)strtoull(g_want + 1, NULL, 16))) { g_found = h; return FALSE; }
    return TRUE;
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: wshot out.bmp [title]\n"); return 2; }
    SetProcessDPIAware();
    if (!strcmp(argv[1], "--list")) { EnumWindows(find_cb, 1); return 0; }
    RECT r = { GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN), 0, 0 };
    r.right = r.left + GetSystemMetrics(SM_CXVIRTUALSCREEN); r.bottom = r.top + GetSystemMetrics(SM_CYVIRTUALSCREEN);
    HWND hwnd = NULL;
    if (argc > 2) {
        g_want = argv[2]; EnumWindows(find_cb, 0); hwnd = g_found;
        if (!hwnd) { fprintf(stderr, "window not found\n"); return 3; }
        GetWindowRect(hwnd, &r);
    }
    int w = r.right - r.left, h = r.bottom - r.top;
    HDC scr = GetDC(NULL), mem = CreateCompatibleDC(scr);
    BITMAPINFO bi = {0};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    void *bits; HBITMAP bmp = CreateDIBSection(scr, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    SelectObject(mem, bmp);
    BOOL ok;
    if (hwnd) { /* Qt ignores WM_PRINT (PrintWindow is black); read Wine's window surface instead */
        HDC wdc = GetWindowDC(hwnd); ok = BitBlt(mem, 0, 0, w, h, wdc, 0, 0, SRCCOPY); ReleaseDC(hwnd, wdc);
    } else ok = BitBlt(mem, 0, 0, w, h, scr, r.left, r.top, SRCCOPY);
    printf("rect=%ld,%ld %dx%d ok=%d\n", r.left, r.top, w, h, ok);
    if (!bmp || !bits || !ok) return 4;
    FILE *f = fopen(argv[1], "wb"); if (!f) return 4;
    BITMAPFILEHEADER fh = {0}; DWORD sz = (DWORD)w * h * 4;
    fh.bfType = 0x4D42; fh.bfOffBits = sizeof fh + sizeof bi.bmiHeader; fh.bfSize = fh.bfOffBits + sz;
    ok = fwrite(&fh, sizeof fh, 1, f) == 1 && fwrite(&bi.bmiHeader, sizeof bi.bmiHeader, 1, f) == 1 &&
         fwrite(bits, sz, 1, f) == 1;
    return fclose(f) == 0 && ok ? 0 : 4;
}
