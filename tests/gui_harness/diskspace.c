#include <windows.h>
#include <stdio.h>
#include <wchar.h>

/* Checks GetDiskFreeSpaceExW on a regular file path, the way MSVC's
 * std::filesystem::space (__std_fs_space) uses it. Exit code 0 if T1-T5 pass. */

typedef struct { ULARGE_INTEGER avail, total, free; } Space;

static int failures;

static void report(const char *id, BOOL ok, const char *what, DWORD error)
{
    if (ok) printf("%s PASS %s\n", id, what);
    else printf("%s FAIL %s (Win32 error %lu)\n", id, what, error);
    fflush(stdout);
}

static void check(const char *id, BOOL ok, const char *what, DWORD error)
{
    report(id, ok, what, error);
    if (!ok) failures++;
}

static BOOL get_space(const WCHAR *path, Space *space)
{
    return GetDiskFreeSpaceExW(path, &space->avail, &space->total, &space->free);
}

static BOOL same_volume(const Space *a, const Space *b)
{
    return a->total.QuadPart == b->total.QuadPart;
}

/* Rebuild of the MSVC STL logic behind std::filesystem::space (__std_fs_space): call
 * GetDiskFreeSpaceExW directly; on ERROR_DIRECTORY resolve the NT path, rewrite it to
 * \\?\GLOBALROOT\Device\HarddiskVolumeN\ and retry on the parent. Unpatched Wine takes the
 * fallback and fails on it (WineHQ bug 60620); patched Wine succeeds on the direct route. */
static BOOL std_fs_space(const WCHAR *path, Space *space, const char **route)
{
    WCHAR nt[4 * MAX_PATH], root[4 * MAX_PATH + 16];
    *route = "direct";
    if (get_space(path, space)) return TRUE;
    if (GetLastError() != ERROR_DIRECTORY) return FALSE;
    HANDLE file = CreateFileW(path, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (file == INVALID_HANDLE_VALUE) return FALSE;
    DWORD length = GetFinalPathNameByHandleW(file, nt, ARRAYSIZE(nt), VOLUME_NAME_NT | FILE_NAME_NORMALIZED);
    CloseHandle(file);
    if (!length || length >= ARRAYSIZE(nt)) return FALSE;
    WCHAR *slash = wcsrchr(nt, L'\\');
    if (!slash) return FALSE;
    *slash = 0;
    swprintf(root, ARRAYSIZE(root), L"\\\\?\\GLOBALROOT%ls\\", nt);
    *route = "GLOBALROOT fallback";
    return get_space(root, space);
}

int main(void)
{
    WCHAR temp[MAX_PATH], dir[MAX_PATH], file[MAX_PATH + 8], globalroot[4 * MAX_PATH], nt[4 * MAX_PATH];
    Space dir_space = {0}, file_space = {0}, std_space = {0}, mapped_space = {0}, probe = {0};
    const char *route;
    DWORD length = GetTempPathW(MAX_PATH, temp);
    if (!length || length >= MAX_PATH || !GetTempFileNameW(temp, L"bsd", 0, dir)) return 2;
    DeleteFileW(dir);
    if (!CreateDirectoryW(dir, NULL)) return 2;
    swprintf(file, ARRAYSIZE(file), L"%ls\\probe.bin", dir);
    HANDLE handle = CreateFileW(file, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (handle == INVALID_HANDLE_VALUE) { RemoveDirectoryW(dir); return 2; }
    DWORD written;
    WriteFile(handle, "bambu", 5, &written, NULL);
    printf("dir  %ls\nfile %ls\n", dir, file);

    check("T1", get_space(dir, &dir_space), "GetDiskFreeSpaceExW(directory)", GetLastError());

    BOOL ok = get_space(file, &file_space);
    DWORD error = GetLastError();
    BOOL same = ok && same_volume(&dir_space, &file_space); /* total only: avail can change between the two calls */
    check("T2", ok && same, ok ? "GetDiskFreeSpaceExW(file) matches directory volume" : "GetDiskFreeSpaceExW(file)", error);

    ok = std_fs_space(file, &std_space, &route);
    error = GetLastError();
    printf("T3 route: %s (%s)\n", route, ok ? "ok" : "failed");
    check("T3", ok, "__std_fs_space logic on file", error);

    HANDLE mapping = CreateFileMappingW(handle, NULL, PAGE_READWRITE, 0, 4096, NULL);
    void *view = mapping ? MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, 4096) : NULL;
    if (!view) printf("T4 setup: mapping failed, Win32 error %lu\n", GetLastError());
    ok = view && get_space(file, &mapped_space);
    error = GetLastError();
    check("T4", ok, "GetDiskFreeSpaceExW(file) with open file mapping", error);

    BOOL fixed = GetDriveTypeW(L"C:\\") == DRIVE_FIXED;
    DWORD spc, bps, free_clusters, clusters;
    BOOL cluster_ok = GetDiskFreeSpaceW(L"C:\\", &spc, &bps, &free_clusters, &clusters);
    error = GetLastError();
    /* Informational, no PASS/FAIL: unpatched Wine reports DRIVE_NO_ROOT_DIR (1) for a file path, patched Wine DRIVE_FIXED (3). */
    printf("INFO GetDriveTypeW(file) = %u (1 = DRIVE_NO_ROOT_DIR before the patch, 3 = DRIVE_FIXED after)\n", GetDriveTypeW(file));
    check("T5", fixed && cluster_ok, fixed ? "C:\\ is DRIVE_FIXED, GetDiskFreeSpaceW(C:\\)" : "GetDriveTypeW(C:\\) != DRIVE_FIXED", error);

    /* T6 is informational: Wine cannot resolve \\?\GLOBALROOT paths (WineHQ bug 60620). */
    HANDLE dir_handle = CreateFileW(dir, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (dir_handle != INVALID_HANDLE_VALUE && GetFinalPathNameByHandleW(dir_handle, nt, ARRAYSIZE(nt), VOLUME_NAME_NT | FILE_NAME_NORMALIZED)) {
        swprintf(globalroot, ARRAYSIZE(globalroot), L"\\\\?\\GLOBALROOT%ls\\", nt);
        ok = get_space(globalroot, &probe);
        error = GetLastError();
        printf("T6 path %ls\n", globalroot);
        if (ok) printf("T6 PASS (unexpected, informational) direct GetDiskFreeSpaceExW(GLOBALROOT path)\n");
        else printf("T6 FAIL (expected, informational, WineHQ bug 60620) direct GetDiskFreeSpaceExW(GLOBALROOT path) (Win32 error %lu)\n", error);
    } else printf("T6 SKIP could not resolve NT path\n");
    if (dir_handle != INVALID_HANDLE_VALUE) CloseHandle(dir_handle);

    if (view) UnmapViewOfFile(view);
    if (mapping) CloseHandle(mapping);
    CloseHandle(handle);
    DeleteFileW(file);
    RemoveDirectoryW(dir);
    printf(failures ? "RESULT FAIL (%d of T1-T5)\n" : "RESULT PASS (T1-T5)\n", failures);
    return failures ? 1 : 0;
}
