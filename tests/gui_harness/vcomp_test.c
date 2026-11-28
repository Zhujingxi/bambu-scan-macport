/* vcomp_test: count iterations Wine's vcomp hands out for an OpenMP schedule(dynamic) loop.
   Bambu Scan's Mesh.dll (newer MSVC) passes flags 0x62 = INCREMENT|0x20|CHUNKED; Wine 11 only knows
   0x40|{1,2,3} and FIXMEs the rest. A loop that gets 0 iterations leaves its output uninitialised.
   Also checks the 64-bit pair (_vcomp_for_dynamic_*_i8) that wine-dlls/vcomp140 adds: core_grail.dll and
   post_vale.dll call it while saving a scan, and Wine's own is an aborting stub.
   usage: vcomp_test.exe   (exit 0 = every loop covered exactly its iterations) */
#include <windows.h>
#include <stdio.h>

typedef void (__cdecl *for_init_t)(unsigned, unsigned, unsigned, int, unsigned);
typedef int (__cdecl *for_next_t)(unsigned *, unsigned *);
typedef void (__cdecl *for_init8_t)(unsigned, unsigned long long, unsigned long long, long long, unsigned long long);
typedef int (__cdecl *for_next8_t)(unsigned long long *, unsigned long long *);

typedef void (__cdecl *fork_t)(int, int, void *, ...);

static for_init8_t init8;
static for_next8_t next8;
static int inner_ok;

/* Runs one 64-bit loop; returns 1 if the chunks tile [first..last] exactly, in order. */
static int check8(const char *name, unsigned flags, unsigned long long first, unsigned long long last,
                  long long step, unsigned long long chunk)
{
    int up = (flags & 0x40) != 0;
    unsigned long long b, e, expect = first, n = 0, want = 1 + (up ? last - first : first - last) / step;
    int ok = 1;
    init8(flags, first, last, step, chunk);
    while (next8(&b, &e)) {
        if (b != expect) ok = 0;
        n += 1 + (up ? e - b : b - e) / step;
        expect = up ? e + step : e - step;
    }
    ok &= n == want;
    printf("i8 %s: %llu/%llu iterations%s\n", name, n, want, ok ? "" : "  <-- WRONG");
    return ok;
}

static int check8(const char *, unsigned, unsigned long long, unsigned long long, long long, unsigned long long);
static void __cdecl inner_region(void) { inner_ok = check8("nested inner", 0x42, 0, 49, 1, 5); }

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
    init8 = (for_init8_t)(void *)GetProcAddress(m, "_vcomp_for_dynamic_init_i8");
    next8 = (for_next8_t)(void *)GetProcAddress(m, "_vcomp_for_dynamic_next_i8");
    for (unsigned i = 0; i < sizeof flags / sizeof flags[0]; i++) {
        char name[32];
        sprintf(name, "flags 0x%02x", flags[i]);
        bad |= !check8(name, flags[i], 0, 99, 1, 4);
    }
    bad |= !check8("decrement step 3", 0x02, 300, 0, 3, 7);
    bad |= !check8("above 2^32", 0x42, 5, 5ull << 33, 1, 1ull << 28);
    bad |= !check8("empty", 0x42, 10, 9, 1, 4);
    {   /* a nested parallel region (as compiled code emits it) runs a loop between two outer chunks */
        fork_t fork = (fork_t)(void *)GetProcAddress(m, "_vcomp_fork");
        unsigned long long b, e, n = 0;
        init8(0x42, 0, 99, 1, 10);
        next8(&b, &e); n += e - b + 1;
        fork(0, 0, (void *)inner_region);
        bad |= !inner_ok;
        while (next8(&b, &e)) n += e - b + 1;
        printf("i8 nested outer: %llu/100 iterations%s\n", n, n == 100 ? "" : "  <-- WRONG");
        bad |= n != 100;
    }
    return bad;
}
