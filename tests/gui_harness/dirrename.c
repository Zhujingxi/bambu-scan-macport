#include <windows.h>
#include <stdio.h>
#include <wchar.h>

int main(void)
{
    WCHAR temp[MAX_PATH], dir[MAX_PATH], moved[MAX_PATH + 8], pattern[MAX_PATH + 4];
    WIN32_FIND_DATAW data;
    DWORD length = GetTempPathW(MAX_PATH, temp);
    if (!length || length >= MAX_PATH || !GetTempFileNameW(temp, L"bsr", 0, dir)) return 1;
    if (!DeleteFileW(dir) || !CreateDirectoryW(dir, NULL)) return 1;
    swprintf(pattern, MAX_PATH + 4, L"%ls\\*", dir);
    swprintf(moved, MAX_PATH + 8, L"%ls-moved", dir);
    HANDLE search = FindFirstFileW(pattern, &data);
    BOOL renamed = search != INVALID_HANDLE_VALUE && MoveFileExW(dir, moved, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED);
    if (!renamed) fprintf(stderr, "Rename during enumeration failed, Win32 error %lu\n", GetLastError());
    if (search != INVALID_HANDLE_VALUE) FindClose(search);
    return RemoveDirectoryW(renamed ? moved : dir) && renamed ? 0 : 1;
}
