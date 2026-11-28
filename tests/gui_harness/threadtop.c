/* threadtop: which DLL is burning CPU in another Wine process. macOS `sample` cannot walk Wine stacks
   under Rosetta, so this samples each busy thread's RIP from inside Wine and maps it to a module.
   usage: threadtop.exe <exe name> [seconds]   e.g. threadtop.exe "Bambu Scan.exe" 3 */
#include <windows.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_THREADS 1024
#define MAX_MODS 1024

struct mod { ULONG_PTR base, end; char name[64]; unsigned hits; };
struct thr { DWORD tid; HANDLE h; ULONGLONG cpu0, cpu; ULONG_PTR start; };

static struct mod mods[MAX_MODS];
static ULONG_PTR ntdll_off[65536];
static int nntdll;
static int nmods;

static ULONGLONG cpu_time(HANDLE h)
{
    FILETIME c, e, k, u;
    if (!GetThreadTimes(h, &c, &e, &k, &u)) return 0;
    return ((ULONGLONG)k.dwHighDateTime << 32 | k.dwLowDateTime) + ((ULONGLONG)u.dwHighDateTime << 32 | u.dwLowDateTime);
}

static struct mod *find_mod(ULONG_PTR a)
{
    for (int i = 0; i < nmods; i++) if (a >= mods[i].base && a < mods[i].end) return &mods[i];
    return NULL;
}

static const char *mod_name(ULONG_PTR a)
{
    struct mod *m = find_mod(a);
    return m ? m->name : "(unix/jit)";
}

static int by_cpu(const void *a, const void *b)
{
    ULONGLONG x = ((const struct thr *)a)->cpu, y = ((const struct thr *)b)->cpu;
    return x < y ? 1 : x > y ? -1 : 0;
}

int main(int argc, char **argv)
{
    static struct thr t[MAX_THREADS];
    HMODULE hm[MAX_MODS];
    PROCESSENTRY32 pe = { sizeof(pe) };
    THREADENTRY32 te = { sizeof(te) };
    DWORD pid = 0, needed;
    double secs = argc > 2 ? atof(argv[2]) : 3;
    int n = 0, i, s, busy;
    HANDLE snap, proc;
    typedef LONG (WINAPI *qit_t)(HANDLE, int, void *, ULONG, ULONG *);
    qit_t qit = (qit_t)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationThread");
    unsigned unknown = 0;

    if (argc < 2) { printf("usage: threadtop.exe <exe name> [seconds]\n"); return 2; }
    snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS | TH32CS_SNAPTHREAD, 0);
    for (BOOL ok = Process32First(snap, &pe); ok; ok = Process32Next(snap, &pe))
        if (!_stricmp(pe.szExeFile, argv[1])) pid = pe.th32ProcessID;
    if (!pid || !(proc = OpenProcess(PROCESS_ALL_ACCESS, FALSE, pid))) { printf("process not found\n"); return 2; }

    if (EnumProcessModules(proc, hm, sizeof(hm), &needed))
        for (i = 0; i < (int)(needed / sizeof(HMODULE)) && i < MAX_MODS; i++) {
            MODULEINFO mi;
            if (!GetModuleInformation(proc, hm[i], &mi, sizeof(mi))) continue;
            mods[nmods].base = (ULONG_PTR)mi.lpBaseOfDll;
            mods[nmods].end = mods[nmods].base + mi.SizeOfImage;
            GetModuleBaseNameA(proc, hm[i], mods[nmods].name, sizeof(mods[nmods].name));
            nmods++;
        }

    for (BOOL ok = Thread32First(snap, &te); ok && n < MAX_THREADS; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid) continue;
        if (!(t[n].h = OpenThread(THREAD_ALL_ACCESS, FALSE, te.th32ThreadID))) continue;
        t[n].tid = te.th32ThreadID;
        t[n].cpu0 = cpu_time(t[n].h);
        if (qit) qit(t[n].h, 9 /* ThreadQuerySetWin32StartAddress */, &t[n].start, sizeof(t[n].start), NULL);
        n++;
    }

    /* sample RIPs of every thread for the whole window; only busy threads count at the end */
    {
        static unsigned short rip_mod[MAX_THREADS][256];
        static ULONG_PTR last_rip[MAX_THREADS];
        static int nrip[MAX_THREADS], moved[MAX_THREADS];
        DWORD end = GetTickCount() + (DWORD)(secs * 1000);
        while (GetTickCount() < end) {
            for (i = 0; i < n; i++) {
                CONTEXT ctx = { 0 };
                struct mod *m;
                ctx.ContextFlags = CONTEXT_CONTROL;
                if (SuspendThread(t[i].h) == (DWORD)-1) continue;
                if (GetThreadContext(t[i].h, &ctx) && nrip[i] < 256) {
                    if (ctx.Rip != last_rip[i]) moved[i]++;
                    last_rip[i] = ctx.Rip;
                    m = find_mod(ctx.Rip);
                    if (m && !_stricmp(m->name, "ntdll.dll") && nntdll < 65536) ntdll_off[nntdll++] = ctx.Rip - m->base;
                    rip_mod[i][nrip[i]++] = m ? (unsigned short)(m - mods + 1) : 0;
                }
                ResumeThread(t[i].h);
            }
            Sleep(10);
        }
        for (i = 0; i < n; i++) {
            t[i].cpu = cpu_time(t[i].h) - t[i].cpu0;
            /* Wine on macOS reports no times for other processes' threads: estimate from RIP movement */
            if (!t[i].cpu && nrip[i]) t[i].cpu = (ULONGLONG)(secs * 1e7 * moved[i] / nrip[i]);
        }
        /* attribute samples of threads using >= 20% of a core */
        printf("%-6s %5s  %-28s %s\n", "tid", "cpu%", "start module", "where it runs (sampled)");
        for (i = 0; i < n; i++) {
            double pct = t[i].cpu / (secs * 1e5);
            if (pct < 20) continue;
            for (s = 0; s < nrip[i]; s++) {
                if (rip_mod[i][s]) mods[rip_mod[i][s] - 1].hits++;
                else unknown++;
            }
        }
        qsort(t, n, sizeof(t[0]), by_cpu);
        for (i = busy = 0; i < n; i++) {
            double pct = t[i].cpu / (secs * 1e5);
            if (pct < 20) continue;
            busy++;
            printf("%-6lx %5.0f  %-28s\n", t[i].tid, pct, mod_name(t[i].start));
        }
        printf("\n%d busy threads; RIP samples by module:\n", busy);
        for (i = 0; i < nmods; i++) if (mods[i].hits) printf("  %6u  %s\n", mods[i].hits, mods[i].name);
        if (getenv("THREADTOP_NTDLL")) for (s = 0; s < nntdll; s++) printf("ntdll+%llx\n", (unsigned long long)ntdll_off[s]);
        if (unknown) printf("  %6u  (unix side: wine .so / native)\n", unknown);
    }
    return 0;
}
