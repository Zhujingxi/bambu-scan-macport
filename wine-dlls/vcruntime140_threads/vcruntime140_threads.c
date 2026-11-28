#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>

typedef uint32_t bs_tss_t;
typedef void (__cdecl *bs_tss_dtor_t)(void *val);

typedef struct bs_thrd_t {
    void *hnd;
    unsigned int id;
} bs_thrd_t;

enum {
    bs_thrd_success = 0,
    bs_thrd_nomem = 1,
    bs_thrd_timedout = 2,
    bs_thrd_busy = 3,
    bs_thrd_error = 4
};

static BOOL CALLBACK call_once_trampoline(PINIT_ONCE init_once, PVOID param, PVOID *context)
{
    (void)init_once;
    (void)context;
    if (param) {
        ((void (__cdecl *)(void))param)();
    }
    return TRUE;
}

void __cdecl call_once(PINIT_ONCE flag, void (__cdecl *func)(void))
{
    if (!flag || !func) {
        return;
    }
    InitOnceExecuteOnce(flag, call_once_trampoline, (PVOID)func, NULL);
}

bs_thrd_t __cdecl thrd_current(void)
{
    bs_thrd_t t;
    t.hnd = GetCurrentThread();
    t.id = (unsigned int)GetCurrentThreadId();
    return t;
}

int __cdecl thrd_equal(bs_thrd_t lhs, bs_thrd_t rhs)
{
    return lhs.id == rhs.id;
}

void __cdecl thrd_yield(void)
{
    SwitchToThread();
}

int __cdecl tss_create(bs_tss_t *key, bs_tss_dtor_t dtor)
{
    DWORD fls_idx;
    if (!key) {
        return bs_thrd_error;
    }
    fls_idx = FlsAlloc((PFLS_CALLBACK_FUNCTION)dtor);
    if (fls_idx == FLS_OUT_OF_INDEXES) {
        return bs_thrd_error;
    }
    *key = (bs_tss_t)fls_idx;
    return bs_thrd_success;
}

void __cdecl tss_delete(bs_tss_t key)
{
    FlsFree((DWORD)key);
}

void * __cdecl tss_get(bs_tss_t key)
{
    return FlsGetValue((DWORD)key);
}

int __cdecl tss_set(bs_tss_t key, void *val)
{
    return FlsSetValue((DWORD)key, val) ? bs_thrd_success : bs_thrd_error;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
    }
    return TRUE;
}
