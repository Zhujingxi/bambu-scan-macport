/* vcomp140.dll proxy: forwards exports to Wine's vcomp.dll (vcomp140.def) with compatibility fixes:
 * 1. Newer MSVC (/openmp) sets bit 0x20 (FLAGS_CHUNKED) in _vcomp_for_dynamic_init flags (e.g.
 *    0x62 = INCREMENT|0x20|DYNAMIC, 0x22 = 0x20|DYNAMIC, 0x63 = INCREMENT|0x20|GUIDED). Wine 11
 *    only masks off 0x40, logs "unsupported flags", and falls back to GUIDED. For schedule(dynamic)
 *    with chunksize=1, MSVC omits the inner begin..end loop and only executes iteration `begin`,
 *    so GUIDED silently skips ~99% of iterations and crashes Mesh.dll during meshing. Stripping
 *    0x20 restores exact DYNAMIC chunking.
 * 2. Implements the 64-bit schedule(dynamic) loop pair (_i8), which Wine 11 leaves as aborting
 *    stubs. core_grail.dll and post_vale.dll call them while saving a scan. They are mapped onto
 *    Wine's 32-bit scheduler in index space: index i stands for iterations [i*k, i*k+k-1], with
 *    k = 1 unless the loop has more than 2^32 iterations.
 * 3. Serialize nested OpenMP regions. Wine creates a worker team for each parent thread during
 *    texture mapping, oversubscribing the CPU under Rosetta. Top-level regions still run in parallel. */
#include <windows.h>
#include <stdint.h>

#define FLAGS_CHUNKED   0x20
#define FLAGS_INCREMENT 0x40
#define MAX_DEPTH 8

typedef void (__cdecl *dyn_init_t)(unsigned int flags, unsigned int first, unsigned int last, int step,
                                   unsigned int chunksize);
typedef int (__cdecl *dyn_next_t)(unsigned int *begin, unsigned int *end);

struct loop {
    uint64_t first, step; /* step is signed, stored two's-complement so the mapping is plain wraparound */
    uint64_t k, n;
};

/* One entry per active loop on this thread: a nested parallel region (omp_set_nested) runs its own
 * loop before the outer one finishes. Pushed by init, popped when next reports the end. */
struct loops {
    int depth;
    struct loop stack[MAX_DEPTH];
};

/* FLS rather than __thread: mingw's emulated TLS would pull in libwinpthread-1.dll */
static DWORD fls = FLS_OUT_OF_INDEXES;
static dyn_init_t dyn_init;
static dyn_next_t dyn_next;

static void WINAPI free_loops(void *p) { HeapFree(GetProcessHeap(), 0, p); }

static BOOL CALLBACK resolve(INIT_ONCE *once, void *param, void **ctx)
{
    HMODULE m = LoadLibraryW(L"vcomp.dll");
    (void)once; (void)param; (void)ctx;
    dyn_init = (dyn_init_t)(void *)GetProcAddress(m, "_vcomp_for_dynamic_init");
    dyn_next = (dyn_next_t)(void *)GetProcAddress(m, "_vcomp_for_dynamic_next");
    fls = FlsAlloc(free_loops);
    return dyn_init && dyn_next && fls != FLS_OUT_OF_INDEXES;
}

static BOOL ensure_resolved(void)
{
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    return InitOnceExecuteOnce(&once, resolve, NULL, NULL);
}

void __cdecl bs_omp_set_nested(int nested)
{
    (void)nested;
}

static struct loops *get_loops(void)
{
    struct loops *t;

    if (!ensure_resolved()) return NULL;
    if (!(t = FlsGetValue(fls)) && (t = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*t))))
        FlsSetValue(fls, t);
    return t;
}

void __cdecl bs_vcomp_for_dynamic_init(unsigned int flags, unsigned int first, unsigned int last,
                                       int step, unsigned int chunksize)
{
    if (!ensure_resolved()) return;
    if (chunksize == 0) chunksize = 1;
    dyn_init(flags & ~FLAGS_CHUNKED, first, last, step, chunksize);
}

void __cdecl bs_vcomp_for_dynamic_init_i8(unsigned int flags, uint64_t first, uint64_t last, int64_t step,
                                          uint64_t chunksize)
{
    struct loops *t = get_loops();
    struct loop *l;
    uint64_t n = 0, units, chunk;

    if (!t) return;
    if (step > 0) n = 1 + ((flags & FLAGS_INCREMENT) ? last - first : first - last) / (uint64_t)step;
    /* shortcut: deeper nesting reuses the top slot, which breaks the loop it overwrote; raise MAX_DEPTH if seen */
    l = &t->stack[t->depth < MAX_DEPTH ? t->depth++ : MAX_DEPTH - 1];
    l->first = first;
    l->step = (flags & FLAGS_INCREMENT) ? (uint64_t)step : -(uint64_t)step;
    l->n = n;
    l->k = n > UINT32_MAX ? (n + 0x7fffffff) / 0x80000000 : 1;
    units = (n + l->k - 1) / l->k;
    chunk = (chunksize + l->k - 1) / l->k;
    if (chunk == 0) chunk = 1;
    if (chunk > UINT32_MAX) chunk = UINT32_MAX;
    /* step 0 makes Wine hand out nothing, so the first next() pops this entry */
    dyn_init((flags & ~(FLAGS_INCREMENT | FLAGS_CHUNKED)) | FLAGS_INCREMENT, 0, (unsigned int)(units - 1),
             n ? 1 : 0, (unsigned int)chunk);
}

int __cdecl bs_vcomp_for_dynamic_next_i8(uint64_t *begin, uint64_t *end)
{
    struct loops *t = get_loops();
    struct loop *l;
    unsigned int b, e;
    uint64_t last;

    if (!t || !t->depth) return 0;
    l = &t->stack[t->depth - 1];
    if (!dyn_next(&b, &e)) {
        t->depth--;
        return 0;
    }
    last = (uint64_t)e * l->k + l->k - 1;
    if (last > l->n - 1) last = l->n - 1;
    *begin = l->first + (uint64_t)b * l->k * l->step;
    *end = l->first + last * l->step;
    return 1;
}
