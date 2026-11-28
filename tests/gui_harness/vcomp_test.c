/* vcomp_test: count iterations Wine's vcomp hands out for an OpenMP schedule(dynamic) loop.
   Bambu Scan's Mesh.dll (newer MSVC) passes flags 0x62 = INCREMENT|0x20|CHUNKED; Wine 11 only knows
   0x40|{1,2,3} and FIXMEs the rest. A loop that gets 0 iterations leaves its output uninitialised.
   usage: vcomp_test.exe   (exit 0 = every flag combination ran all 100 iterations) */
#include <windows.h>
#include <stdio.h>

typedef void (__cdecl *for_init_t)(unsigned, unsigned, unsigned, int, unsigned);
typedef int (__cdecl *for_next_t)(unsigned *, unsigned *);

int main(void) {
    HMODULE m = LoadLibraryA("vcomp140.dll");
    if (!m) { printf("vcomp140.dll not loadable\n"); return 2; }
    for_init_t init = (for_init_t)(void *)GetProcAddress(m, "_vcomp_for_dynamic_init");
    for_next_t next = (for_next_t)(void *)GetProcAddress(m, "_vcomp_for_dynamic_next");
    static const unsigned flags[] = {0x42, 0x62, 0x41, 0x61, 0x43, 0x63};
    int bad = 0;
    for (unsigned i = 0; i < sizeof flags / sizeof flags[0]; i++) {
        unsigned b, e, n = 0;
        init(flags[i], 0, 99, 1, 4);   /* for (i = 0; i <= 99; i++), chunk 4 */
        while (next(&b, &e)) n += e - b + 1;
        printf("flags 0x%02x: %u/100 iterations%s\n", flags[i], n, n == 100 ? "" : "  <-- WRONG");
        bad |= n != 100;
    }
    return bad;
}
