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
typedef void (__cdecl *set_threads_t)(int);

static for_init_t init32;
static for_next_t next32;
static for_init8_t init8;
static for_next8_t next8;
static int inner_ok;
static fork_t fork_region;
static set_threads_t set_threads;
static LONG outer_calls, inner_calls;

static void __cdecl nested_worker(void)
{
    InterlockedIncrement(&inner_calls);
}

static void __cdecl outer_worker(void)
{
    InterlockedIncrement(&outer_calls);
    set_threads(2);
    fork_region(1, 0, (void *)nested_worker);
}

enum { MT_N = 4096 };
static LONG mt_hits[MT_N];

/* Mirrors MSVC's codegen for #pragma omp for schedule(dynamic) (chunksize=1, flags=0x62):
 * MSVC omits the inner begin..end loop and only runs iteration `begin`. */
static void __cdecl mt_dyn1_region(void)
{
    unsigned b, e;
    init32(0x62, 0, MT_N - 1, 1, 1);
    while (next32(&b, &e)) {
        if (b < MT_N && b == e) InterlockedIncrement(&mt_hits[b]);
    }
}

/* Runs one 64-bit loop; returns 1 if the chunks tile [first..last] exactly, in order. */
static int check8(const char *name, unsigned flags, unsigned long long first, unsigned long long last,
                  long long step, unsigned long long chunk)
{
    int up = (flags & 0x40) != 0;
    int is_dyn = (flags & 0x0f) == 2;
    unsigned long long b, e, expect = first, n = 0, want = 1 + (up ? last - first : first - last) / step;
    int ok = 1;
    init8(flags, first, last, step, chunk);
    while (next8(&b, &e)) {
        unsigned long long cnt = 1 + (up ? e - b : b - e) / step;
        if (b != expect) ok = 0;
        if (is_dyn && want <= 0xffffffffULL && chunk > 0 && cnt > chunk) ok = 0;
        n += cnt;
        expect = up ? e + step : e - step;
    }
    ok &= n == want;
    printf("i8 %s: %llu/%llu iterations%s\n", name, n, want, ok ? "" : "  <-- WRONG");
    return ok;
}

static void __cdecl inner_region(void) { inner_ok = check8("nested inner", 0x42, 0, 49, 1, 5); }

int main(void) {
    HMODULE m = LoadLibraryA("vcomp140.dll");
    if (!m) { printf("vcomp140.dll not loadable\n"); return 2; }
    init32 = (for_init_t)(void *)GetProcAddress(m, "_vcomp_for_dynamic_init");
    next32 = (for_next_t)(void *)GetProcAddress(m, "_vcomp_for_dynamic_next");
    fork_region = (fork_t)(void *)GetProcAddress(m, "_vcomp_fork");
    set_threads = (set_threads_t)(void *)GetProcAddress(m, "omp_set_num_threads");
    set_threads_t set_nested = (set_threads_t)(void *)GetProcAddress(m, "omp_set_nested");
    static const unsigned flags[] = {0x42, 0x62, 0x41, 0x61, 0x43, 0x63};
    int bad = 0;
    for (unsigned i = 0; i < sizeof flags / sizeof flags[0]; i++) {
        unsigned b, e, n = 0, max_chunk = 0;
        int is_dyn = (flags[i] & 0x0f) == 2;
        init32(flags[i], 0, 99, 1, 4);   /* for (i = 0; i <= 99; i++), chunk 4 */
        while (next32(&b, &e)) {
            unsigned cnt = e - b + 1;
            if (cnt > max_chunk) max_chunk = cnt;
            n += cnt;
        }
        int ok = (n == 100) && (!is_dyn || max_chunk <= 4);
        printf("flags 0x%02x (chunk 4): %u/100 max_chunk=%u%s\n", flags[i], n, max_chunk,
               ok ? "" : "  <-- WRONG");
        bad |= !ok;
    }
    /* Regression test for Mesh.dll+0x532ce9 / stitch_glide.dll+0xe279a:
     * dynamic chunksize=1 MUST hand out single iterations (b == e) for both 0x62 (up) and 0x22 (down). */
    {
        unsigned b, e, calls = 0;
        int ok = 1;
        init32(0x62, 0, 99, 1, 1);
        while (next32(&b, &e)) { if (b != e || b != calls) ok = 0; calls++; }
        ok &= calls == 100;
        printf("flags 0x62 (chunk 1 up): %u/100 calls%s\n", calls, ok ? "" : "  <-- WRONG");
        bad |= !ok;
    }
    {
        unsigned b, e, calls = 0;
        int ok = 1;
        init32(0x22, 99, 0, 1, 1);
        while (next32(&b, &e)) { if (b != e || b != 99 - calls) ok = 0; calls++; }
        ok &= calls == 100;
        printf("flags 0x22 (chunk 1 down): %u/100 calls%s\n", calls, ok ? "" : "  <-- WRONG");
        bad |= !ok;
    }
    {
        fork_region(1, 0, (void *)mt_dyn1_region);
        unsigned exact = 0;
        for (unsigned i = 0; i < MT_N; i++) if (mt_hits[i] == 1) exact++;
        int ok = exact == MT_N;
        printf("mt flags 0x62 (chunk 1): %u/%u exact-once%s\n", exact, MT_N, ok ? "" : "  <-- WRONG");
        bad |= !ok;
    }
    init8 = (for_init8_t)(void *)GetProcAddress(m, "_vcomp_for_dynamic_init_i8");
    next8 = (for_next8_t)(void *)GetProcAddress(m, "_vcomp_for_dynamic_next_i8");
    for (unsigned i = 0; i < sizeof flags / sizeof flags[0]; i++) {
        char name[32];
        sprintf(name, "flags 0x%02x", flags[i]);
        bad |= !check8(name, flags[i], 0, 99, 1, 4);
    }
    bad |= !check8("flags 0x62 chunk 1", 0x62, 0, 99, 1, 1);
    bad |= !check8("decrement step 3", 0x02, 300, 0, 3, 7);
    bad |= !check8("above 2^32", 0x42, 5, 5ull << 33, 1, 1ull << 28);
    bad |= !check8("empty", 0x42, 10, 9, 1, 4);
    {   /* a nested parallel region (as compiled code emits it) runs a loop between two outer chunks */
        unsigned long long b, e, n = 0;
        init8(0x42, 0, 99, 1, 10);
        next8(&b, &e); n += e - b + 1;
        fork_region(0, 0, (void *)inner_region);
        bad |= !inner_ok;
        while (next8(&b, &e)) n += e - b + 1;
        printf("i8 nested outer: %llu/100 iterations%s\n", n, n == 100 ? "" : "  <-- WRONG");
        bad |= n != 100;
    }
    set_threads(2);
    set_nested(1);
    fork_region(1, 0, (void *)outer_worker);
    set_nested(0);
    printf("nested worker calls: %ld across %ld outer workers\n", inner_calls, outer_calls);
    bad |= outer_calls != 2 || inner_calls != outer_calls;
    return bad;
}
