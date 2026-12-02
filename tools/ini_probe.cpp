// ini_probe.cpp -- checks what GetPrivateProfileStringW actually sees for lktray's settings file.
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char** argv)
{
    // Built from the environment so the probe carries no machine-specific account name.
    static char def[MAX_PATH * 2];
    if (argc <= 1)
    {
        char local[MAX_PATH] = "";
        DWORD n = GetEnvironmentVariableA("LOCALAPPDATA", local, MAX_PATH);
        snprintf(def, sizeof(def), "%s\\LinkLock\\lktray.ini", (n && n < MAX_PATH) ? local : ".");
    }
    const char* path = argc > 1 ? argv[1] : def;
    wchar_t wpath[MAX_PATH], raw[4096];
    MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, MAX_PATH);

    DWORD attrs = GetFileAttributesW(wpath);
    printf("path      : %s\n", path);
    printf("attrs     : %lu (INVALID=%lu)\n", attrs, (DWORD)INVALID_FILE_ATTRIBUTES);

    memset(raw, 0xAB, sizeof(raw));
    SetLastError(0);
    DWORD got = GetPrivateProfileStringW(L"linklock", L"", L"", raw, ARRAYSIZE(raw), wpath);
    printf("all keys  : ret=%u lasterr=%lu text='%S'\n", got, GetLastError(), raw);

    SetLastError(0);
    wchar_t one[64] = L"-";
    DWORD g2 = GetPrivateProfileStringW(L"linklock", L"keep_awake", L"?", one, ARRAYSIZE(one), wpath);
    printf("keep_awake: ret=%u lasterr=%lu value='%S'\n", g2, GetLastError(), one);

    int iv = GetPrivateProfileIntW(L"linklock", L"keep_awake", -7, wpath);
    printf("as int    : %d\n", iv);
    return 0;
}
