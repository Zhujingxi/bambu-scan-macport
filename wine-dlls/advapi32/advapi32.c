/* advapi32.dll proxy: forwards every export to Wine's original (shipped as advapi3w.dll, see rename_original.py)
 * except RegGetValueA/W, where Wine 11 still enforces Windows 7's strict check rejecting
 * RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ without RRF_NOEXPAND (ERROR_INVALID_PARAMETER).
 * Windows 8.1/10/11 allow that combination and expand REG_EXPAND_SZ into REG_SZ.
 * Superdog.dll queries HKLM\HARDWARE\DESCRIPTION\System\CentralProcessor\0 with flags=6;
 * without this fix its machine fingerprint fails with error 13, breaking both outlier detection and meshing. */

#include <windows.h>

typedef LSTATUS (WINAPI *reg_get_value_a_fn)(HKEY, LPCSTR, LPCSTR, DWORD, LPDWORD, PVOID, LPDWORD);
typedef LSTATUS (WINAPI *reg_get_value_w_fn)(HKEY, LPCWSTR, LPCWSTR, DWORD, LPDWORD, PVOID, LPDWORD);

static DWORD normalize_rrf_flags(DWORD flags)
{
    if ((flags & (RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND))
        == (RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ))
        flags &= ~RRF_RT_REG_EXPAND_SZ;
    return flags;
}

static void *real_kb(const char *name)
{
    static HMODULE kb;
    if (!kb) kb = GetModuleHandleW(L"kernelbase.dll");
    if (!kb) kb = LoadLibraryW(L"kernelbase.dll");
    return kb ? (void *)GetProcAddress(kb, name) : NULL;
}

LSTATUS WINAPI bs_RegGetValueA(HKEY hkey, LPCSTR subkey, LPCSTR value, DWORD flags,
                               LPDWORD type, PVOID data, LPDWORD cb)
{
    reg_get_value_a_fn fn = (reg_get_value_a_fn)real_kb("RegGetValueA");
    if (!fn) return ERROR_PROC_NOT_FOUND;
    return fn(hkey, subkey, value, normalize_rrf_flags(flags), type, data, cb);
}

LSTATUS WINAPI bs_RegGetValueW(HKEY hkey, LPCWSTR subkey, LPCWSTR value, DWORD flags,
                               LPDWORD type, PVOID data, LPDWORD cb)
{
    reg_get_value_w_fn fn = (reg_get_value_w_fn)real_kb("RegGetValueW");
    if (!fn) return ERROR_PROC_NOT_FOUND;
    return fn(hkey, subkey, value, normalize_rrf_flags(flags), type, data, cb);
}
