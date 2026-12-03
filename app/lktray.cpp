// lktray.cpp -- LinkLock tray agent.
//
// What it is for: this machine's panels drop their DisplayPort link when they deep-sleep, and
// Windows then collapses the desktop and shuffles every window onto the remaining screens. The
// driver side (SWD\LKIDD) can put a virtual monitor of our own into the display set; this agent
// keeps one mirror per panel ready and moves it onto the panel's desktop rectangle the moment the
// panel disappears, so the rectangle - and with it every window on it - never goes away.
//
// Everything hard is done by lkctl.exe (the same tool we test with by hand), so there is exactly
// one implementation of the DisplayConfig logic and the tray can never drift from it.
//
// Language: English strings only. Nothing here is specific to this machine: the number of mirrors
// and the behaviour come from lktray.ini next to the executable, and panels/mirrors are read from
// the live display set.

// wcstok with the pre-ISO signature: the parsers below are single-threaded over one buffer.
#define _CRT_NON_CONFORMING_WCSTOK

#define _CRT_SECURE_NO_WARNINGS   // wcstok / _wfopen: this app parses its own small INI file
#include <windows.h>
#include <shellapi.h>
#include <strsafe.h>
#include <stdio.h>
#include <stdlib.h>
#include <io.h>           // _chsize_s for the ini rewrite
#include <wchar.h>        // _wcsicmp for the WM_SETTINGCHANGE strings
#include "lkui.h"          // Panel / Slot / Settings and the guard<->UI API
#include "version.h"       // the one version stamp: shown in the menu and in the window title

static const wchar_t* kWndClass = L"LinkLockTrayWnd";
static const UINT     kTrayId = 0x4C4C;            // "LL"
static const UINT     kTrayMsg = WM_APP + 1;
static const UINT     kTickMsg = WM_APP + 2;

// The tray menu has three commands; everything else lives in the window.
enum
{
    IDM_OPEN = 1,        // open the LinkLock window
    IDM_ENABLED = 2,     // master switch for the guard
    IDM_EXIT = 3,        // tear the mirrors down and quit
};

// A second `lktray.exe` asks the running one to show its window.
static const UINT kOpenUiMsg = WM_APP + 3;



static wchar_t g_exeDir[MAX_PATH] = L"";
static wchar_t g_dataDir[MAX_PATH] = L"";   // where lktray.ini / lktray.log may be written
static wchar_t g_lkctl[MAX_PATH] = L"";
static wchar_t g_ini[MAX_PATH] = L"";
static wchar_t g_icon[MAX_PATH] = L"";
static wchar_t g_log[MAX_PATH] = L"";

// Settings. Defaults fit any machine: two mirrors, snap on drop.
// There is deliberately no "keep the screens awake" option: the entire point of LinkLock is that the
// real panels may sleep or be switched off, and the desktop still does not rearrange because the
// mirrors stay connected. Holding the panels awake would hide the very thing this app guarantees.
Settings g_set;

static HWND  gWnd = nullptr;
static bool  gReady = false;          // the panel list we guard against has been taken once
static Panel gWatch[16];              // the panels we expect to stay present
static UINT  gWatchCount = 0;

// ---------------------------------------------------------------- logging

void Log(const wchar_t* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    wchar_t line[1024];
    StringCchVPrintfW(line, ARRAYSIZE(line), fmt, ap);
    va_end(ap);

    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t stamp[64];
    StringCchPrintfW(stamp, ARRAYSIZE(stamp), L"%02d:%02d:%02d ", st.wHour, st.wMinute, st.wSecond);

    HANDLE h = CreateFileW(g_log, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE)
    {
        wchar_t out[1200];
        StringCchPrintfW(out, ARRAYSIZE(out), L"%s%s\r\n", stamp, line);
        char utf8[2400];
        int n = WideCharToMultiByte(CP_UTF8, 0, out, -1, utf8, sizeof(utf8), nullptr, nullptr);
        DWORD done = 0;
        if (n > 1) { WriteFile(h, utf8, (DWORD)(n - 1), &done, nullptr); }
        CloseHandle(h);
    }
}

// ---------------------------------------------------------------- running lkctl

// Runs lkctl.exe and returns its stdout as UTF-16 (the tool prints ASCII, so this is a plain
// widen). capture == nullptr means "do not care about the output".
bool RunLkctl(const wchar_t* args, wchar_t* capture, size_t captureChars, int* exitCode)
{
    wchar_t cmd[MAX_PATH * 3];
    StringCchPrintfW(cmd, ARRAYSIZE(cmd), L"\"%s\" %s", g_lkctl, args);

    HANDLE rPipe = nullptr, wPipe = nullptr;
    if (capture != nullptr)
    {
        SECURITY_ATTRIBUTES sa = {};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;      // without this the child gets an invalid stdout
        if (!CreatePipe(&rPipe, &wPipe, &sa, 0))
        {
            rPipe = wPipe = nullptr;
            capture[0] = L'\0';
        }
        else
        {
            capture[0] = L'\0';
            SetHandleInformation(rPipe, HANDLE_FLAG_INHERIT, 0);   // only the write end travels
        }
    }

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    if (rPipe != nullptr)
    {
        si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        si.hStdOutput = wPipe;
        si.hStdError = wPipe;
    }

    PROCESS_INFORMATION pi = {};
    BOOL ok = CreateProcessW(nullptr, cmd, nullptr, nullptr,
                             rPipe != nullptr, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
                             nullptr, g_exeDir, &si, &pi);
    if (!ok)
    {
        Log(L"run lkctl failed (%lu): %s", (DWORD)GetLastError(), cmd);
        if (rPipe != nullptr) { CloseHandle(rPipe); CloseHandle(wPipe); }
        return false;
    }

    if (wPipe != nullptr) { CloseHandle(wPipe); }   // child owns the write end now

    if (capture != nullptr && rPipe != nullptr)
    {
        char raw[16384];
        size_t used = 0;
        DWORD avail = 0;
        // The child is quick, so the loop must not decide "nothing to read" from a single peek:
        // once the process is gone, peek once more before giving up, then drain until empty.
        while (used + 1 < sizeof(raw))
        {
            if (!PeekNamedPipe(rPipe, nullptr, 0, nullptr, &avail, nullptr)) { break; }
            if (avail == 0)
            {
                if (WaitForSingleObject(pi.hProcess, 200) == WAIT_TIMEOUT) { continue; }
                if (!PeekNamedPipe(rPipe, nullptr, 0, nullptr, &avail, nullptr) || avail == 0) { break; }
            }
            DWORD got = 0;
            if (!ReadFile(rPipe, raw + used, (DWORD)(sizeof(raw) - used - 1), &got, nullptr) || got == 0)
            {
                break;
            }
            used += got;
        }
        raw[used] = '\0';
        // lkctl prints through the C runtime in _O_U16TEXT, so on a pipe its stdout is UTF-16LE
        // with no byte-order mark. Anything else (a plain tool, a crash message) is decoded as
        // UTF-8 instead.
        if (used >= 2 && raw[1] == '\0')
        {
            MultiByteToWideChar(1200 /* CP_UTF16LE */, 0, raw, (int)used, capture, (int)captureChars);
        }
        else
        {
            MultiByteToWideChar(CP_UTF8, 0, raw, -1, capture, (int)captureChars);
        }
    }

    WaitForSingleObject(pi.hProcess, 30000);
    if (exitCode != nullptr)
    {
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        *exitCode = (int)code;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (rPipe != nullptr) { CloseHandle(rPipe); }
    return true;
}

// ---------------------------------------------------------------- reading the display set

static bool FieldU(const wchar_t* line, const wchar_t* key, unsigned* out)
{
    const wchar_t* p = wcsstr(line, key);
    if (p == nullptr) { return false; }
    p += wcslen(key);
    return (swscanf_s(p, L"%u", out) == 1);
}

static bool FieldI(const wchar_t* line, const wchar_t* key, long* out)
{
    const wchar_t* p = wcsstr(line, key);
    if (p == nullptr) { return false; }
    p += wcslen(key);
    return (swscanf_s(p, L"%ld", out) == 1);
}

static bool FieldStr(const wchar_t* line, const wchar_t* key, wchar_t* out, size_t chars)
{
    const wchar_t* p = wcsstr(line, key);
    if (p == nullptr) { return false; }
    p += wcslen(key);
    size_t i = 0;
    while (p[i] != L'\0' && p[i] != L'|' && i + 1 < chars) { out[i] = p[i]; i++; }
    out[i] = L'\0';
    return true;
}

// "lkctl display panels --json" -> one entry per active display.
UINT ReadPanels(Panel* out, UINT max)
{
    wchar_t buf[16384];
    if (!RunLkctl(L"display panels --json", buf, ARRAYSIZE(buf), nullptr)) { return 0; }

    UINT count = 0;
    wchar_t* line = wcstok(buf, L"\r\n");
    while (line != nullptr && count < max)
    {
        if (wcsstr(line, L"t=") != nullptr)
        {
            Panel p;
            unsigned v = 0;
            if (FieldU(line, L"t=", &v)) { p.id = (UINT32)v; }
            p.hasMode = FieldStr(line, L"mode=target ", p.name, 0);   // probe only
            if (p.hasMode)
            {
                const wchar_t* m = wcsstr(line, L"mode=target ");
                if (m != nullptr)
                {
                    m += wcslen(L"mode=target ");
                    unsigned w = 0, h = 0, r = 60;
                    if (swscanf_s(m, L"%ux%u@%u", &w, &h, &r) >= 2)
                    {
                        p.w = w; p.h = h; p.refresh = r ? r : 60;
                    }
                }
                // the name field comes after t= and before mode=
                wchar_t nm[64] = L"";
                if (FieldStr(line, L"|name=", nm, ARRAYSIZE(nm)))
                {
                    StringCchCopyW(p.name, ARRAYSIZE(p.name), nm);
                }
                long x = 0, y = 0;
                FieldI(line, L"|x=", &x);
                FieldI(line, L"|y=", &y);
                p.x = x; p.y = y;
                unsigned rw = 0, rh = 0;
                FieldU(line, L"|w=", &rw);
                FieldU(line, L"|h=", &rh);
                p.rw = rw; p.rh = rh;
                FieldStr(line, L"|conn=", p.conn, ARRAYSIZE(p.conn));
                unsigned bits = 0;
                if (FieldU(line, L"|bits=", &bits)) { p.bits = bits; }
                FieldStr(line, L"|enc=", p.enc, ARRAYSIZE(p.enc));
            wchar_t owner[32] = L"";
                FieldStr(line, L"|owner=", owner, ARRAYSIZE(owner));
                p.linklock = (wcscmp(owner, L"linklock") == 0);
                out[count++] = p;
            }
        }
        line = wcstok(nullptr, L"\r\n");
    }
    return count;
}

// "lkctl query" -> the driver's slots and which OS target id each became.
UINT ReadSlots(Slot* out, UINT max)
{
    wchar_t buf[8192];
    if (!RunLkctl(L"query", buf, ARRAYSIZE(buf), nullptr)) { return 0; }

    UINT count = 0;
    wchar_t* line = wcstok(buf, L"\r\n");
    while (line != nullptr && count < max)
    {
        const wchar_t* s = wcsstr(line, L"slot ");
        if (s != nullptr)
        {
            Slot sl;
            unsigned slot = 0, w = 0, h = 0, r = 0, arrived = 0, tid = 0;
            s += wcslen(L"slot ");
            int used = swscanf_s(s, L"%u %ux%u@%u arrived=%u target id=%u",
                                 &slot, &w, &h, &r, &arrived, &tid);
            if (used >= 5)
            {
                sl.slot = slot; sl.w = w; sl.h = h; sl.refresh = r;
                sl.arrived = (arrived != 0); sl.targetId = (UINT32)tid;
                out[count++] = sl;
            }
        }
        line = wcstok(nullptr, L"\r\n");
    }
    return count;
}

// ---------------------------------------------------------------- settings

// `virtual=1920x1080@60:100,2560x1440@60:150` - the standalone displays from the "Virtual
// displays" page: mode plus the Windows scale wanted on it, so a restart puts the same monitors
// back in the same shape.
static void ParseVirt(const wchar_t* s)
{
    g_set.virtCount = 0;
    while (*s != L'\0' && g_set.virtCount < kVirtMax)
    {
        unsigned w = 0, h = 0, r = 0, sc = 0;
        const wchar_t* q = s;
        w = (unsigned)wcstoul(q, (wchar_t**)&q, 10);
        if (*q != L'x' && *q != L'X') { break; }
        q++;
        h = (unsigned)wcstoul(q, (wchar_t**)&q, 10);
        if (*q == L'@') { q++; r = (unsigned)wcstoul(q, (wchar_t**)&q, 10); }
        if (*q == L':') { q++; sc = (unsigned)wcstoul(q, (wchar_t**)&q, 10); }
        if (w == 0 || h == 0) { break; }

        VirtReq& v = g_set.virt[g_set.virtCount++];
        v.w = w; v.h = h;
        v.refresh = (r != 0) ? r : 60;
        v.scale = (sc >= 100 && sc <= 200) ? (int)sc : 100;

        while (*q != L'\0' && *q != L',') { q++; }
        if (*q == L',') { q++; }
        s = q;
    }
}

// Notepad saves a hand-edited ini as UTF-8 with a BOM, and the profile API then sees the section as
// "\ufeff[linklock]" and finds nothing: every key falls back to its default and the file looks full
// while changing nothing. Strip it once, in place.
static void StripIniBom(void)
{
    FILE* f = _wfopen(g_ini, L"rb+");
    if (f == nullptr) { return; }

    unsigned char head[3] = {};
    if (fread(head, 1, 3, f) != 3 || head[0] != 0xEF || head[1] != 0xBB || head[2] != 0xBF)
    {
        fclose(f);
        return;
    }

    fseek(f, 0, SEEK_END);
    long total = ftell(f);
    long rest = total - 3;
    unsigned char* buf = (rest > 0) ? (unsigned char*)malloc((size_t)rest) : nullptr;
    if (buf != nullptr)
    {
        fseek(f, 3, SEEK_SET);
        size_t got = fread(buf, 1, (size_t)rest, f);
        fseek(f, 0, SEEK_SET);
        fwrite(buf, 1, got, f);
        fflush(f);
        _chsize_s(_fileno(f), (long long)got);
        Log(L"the settings file had a UTF-8 BOM; it was removed so its keys can be read");
    }
    free(buf);
    fclose(f);
}

void LoadSettings(void)
{
    StripIniBom();

    // First run: write the defaults out so the file exists and can be edited. Asking
    // GetPrivateProfileStringW for "every key in the section" is *not* a usable existence test -
    // that call form comes back empty even for a perfectly readable file.
    if (GetFileAttributesW(g_ini) == INVALID_FILE_ATTRIBUTES)
    {
        WritePrivateProfileStringW(L"linklock", L"max_mirrors", L"2", g_ini);
        WritePrivateProfileStringW(L"linklock", L"auto_snap", L"1", g_ini);
        WritePrivateProfileStringW(L"linklock", L"enabled", L"1", g_ini);
        Log(L"no settings file yet, wrote defaults to it");
    }

    g_set.maxMirrors = GetPrivateProfileIntW(L"linklock", L"max_mirrors", 2, g_ini);
    if (g_set.maxMirrors < 0) { g_set.maxMirrors = 0; }
    // Mirrors own slots 0..kVirtSlotBase-1 and the standalone displays slots 4..7, so four mirrors
    // is the most this adapter can serve at once.
    if (g_set.maxMirrors > kVirtSlotBase) { g_set.maxMirrors = kVirtSlotBase; }
    g_set.autoSnap = (GetPrivateProfileIntW(L"linklock", L"auto_snap", 1, g_ini) != 0);
    g_set.enabled = (GetPrivateProfileIntW(L"linklock", L"enabled", 1, g_ini) != 0);

    wchar_t virt[512] = L"";
    GetPrivateProfileStringW(L"linklock", L"virtual", L"", virt, ARRAYSIZE(virt), g_ini);
    ParseVirt(virt);

    // The panels the user switched LinkLock off for, by target id. A target id belongs to the
    // adapter's output, so it survives a restart; a panel that is re-plugged into a different output
    // simply comes back guarded, which is the safe way for the one case where the id does change.
    wchar_t noLinkText[256] = L"";
    GetPrivateProfileStringW(L"linklock", L"no_link", L"", noLinkText, ARRAYSIZE(noLinkText), g_ini);
    g_set.noLinkCount = 0;
    for (const wchar_t* q = noLinkText; *q != L'\0' && g_set.noLinkCount < (int)ARRAYSIZE(g_set.noLink); )
    {
        wchar_t* end = nullptr;
        unsigned long id = wcstoul(q, &end, 10);
        if (end == q) { break; }
        g_set.noLink[g_set.noLinkCount++] = (UINT32)id;
        q = end;
        while (*q != L'\0' && *q != L',') { q++; }
        if (*q == L',') { q++; }
    }

    // Which panels the user turned LinkLock on for. Absent (an older ini, or a fresh install) means
    // an empty list, which under this model means "nothing is mirrored yet" - see Settings::linked.
    wchar_t linkedText[256] = L"";
    GetPrivateProfileStringW(L"linklock", L"linked", L"", linkedText, ARRAYSIZE(linkedText), g_ini);
    g_set.linkedCount = 0;
    for (const wchar_t* q = linkedText; *q != L'\0' && g_set.linkedCount < (int)ARRAYSIZE(g_set.linked); )
    {
        wchar_t* end = nullptr;
        unsigned long id = wcstoul(q, &end, 10);
        if (end == q) { break; }
        g_set.linked[g_set.linkedCount++] = (UINT32)id;
        q = end;
        while (*q != L'\0' && *q != L',') { q++; }
        if (*q == L',') { q++; }
    }
}

// The window writes settings back through this, so the file always matches g_set.
// Started as `lktray.exe --view`: the window without the agent. This process may look at the display
// set but must never change it, which is how the window can be opened while somebody is working.
bool g_view = false;

void SaveSettings(void)
{
    if (g_view) { return; }       // the view window only came to read these settings
    wchar_t num[16];
    StringCchPrintfW(num, ARRAYSIZE(num), L"%d", g_set.maxMirrors);
    WritePrivateProfileStringW(L"linklock", L"max_mirrors", num, g_ini);
    WritePrivateProfileStringW(L"linklock", L"auto_snap", g_set.autoSnap ? L"1" : L"0", g_ini);
    WritePrivateProfileStringW(L"linklock", L"enabled", g_set.enabled ? L"1" : L"0", g_ini);
    // "start_links" used to say whether the LinkLock displays get linked onto the panels. That is not
    // a choice a user can sensibly make - the whole point of the tool is a display that is there all
    // the time - so the option is gone and a stale key from an older ini is deleted on the next save.
    WritePrivateProfileStringW(L"linklock", L"start_links", nullptr, g_ini);

    wchar_t virt[512] = L"";
    for (int i = 0; i < g_set.virtCount; i++)
    {
        wchar_t part[64];
        StringCchPrintfW(part, ARRAYSIZE(part), L"%s%ux%u@%u:%d", (i ? L"," : L""),
                         g_set.virt[i].w, g_set.virt[i].h, g_set.virt[i].refresh, g_set.virt[i].scale);
        StringCchCatW(virt, ARRAYSIZE(virt), part);
    }
    WritePrivateProfileStringW(L"linklock", L"virtual", virt, g_ini);

    wchar_t noLink[256] = L"";
    for (int i = 0; i < g_set.noLinkCount; i++)
    {
        wchar_t part[32];
        StringCchPrintfW(part, ARRAYSIZE(part), L"%s%u", (i ? L"," : L""), g_set.noLink[i]);
        StringCchCatW(noLink, ARRAYSIZE(noLink), part);
    }
    WritePrivateProfileStringW(L"linklock", L"no_link", noLink, g_ini);

    wchar_t linked[256] = L"";
    for (int i = 0; i < g_set.linkedCount; i++)
    {
        wchar_t part[32];
        StringCchPrintfW(part, ARRAYSIZE(part), L"%s%u", (i ? L"," : L""), g_set.linked[i]);
        StringCchCatW(linked, ARRAYSIZE(linked), part);
    }
    WritePrivateProfileStringW(L"linklock", L"linked", linked, g_ini);
}

// "Start with Windows" is the ordinary per-user logon entry - no elevation needed, and the
// installer already writes the same value, so the UI and the installer stay in agreement.
static const wchar_t* kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

bool AutoStartGet(void)
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_READ, &key) != ERROR_SUCCESS) { return false; }
    wchar_t val[MAX_PATH + 8]; DWORD cb = sizeof(val); DWORD type = 0;
    LONG rc = RegQueryValueExW(key, L"LinkLock", nullptr, &type, (BYTE*)val, &cb);
    RegCloseKey(key);
    return (rc == ERROR_SUCCESS && type == REG_SZ && val[0] != L'\0');
}

void AutoStartSet(bool on)
{
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_WRITE, nullptr, &key, nullptr) != ERROR_SUCCESS)
    {
        Log(L"autostart: cannot open the logon key");
        return;
    }
    if (on)
    {
        wchar_t path[MAX_PATH]; GetModuleFileNameW(nullptr, path, ARRAYSIZE(path));
        RegSetValueExW(key, L"LinkLock", 0, REG_SZ, (const BYTE*)path, (DWORD)((wcslen(path) + 1) * sizeof(wchar_t)));
        Log(L"autostart: enabled (%s)", path);
    }
    else
    {
        RegDeleteValueW(key, L"LinkLock");
        Log(L"autostart: removed");
    }
    RegCloseKey(key);
}

// The guard stops trusting its remembered panel list and takes a new one.
void Rebaseline(void)
{
    gReady = false;
    gWatchCount = 0;
}

// ---------------------------------------------------------------- actions

// Put every display's desktop rectangle back in line with its mode (see lk_disp.cpp).
void DoSync(const wchar_t* why)
{
    int rc = 1;
    RunLkctl(L"display sync", nullptr, 0, &rc);
    Log(L"sync (%s) -> %d", why, rc);
}


// Which panels get a mirror: one that already has a mirror riding its rectangle keeps it (stable),
// then biggest first (their loss hurts most), ties broken by target id. The mirror builder and the
// watchdog both use this - if they each picked their own favourite panel they would spend their
// time moving the same mirror between two rectangles. Ties matter here: a 4K TV and two 4K panels
// have exactly the same area, so a pure size sort flips between them on every pass.
// The user can switch LinkLock off for one panel from the window. That choice has to outlive the
// guard's next tick, which would otherwise hand the panel a mirror again five seconds later.
bool IsOptedOut(UINT32 targetId)
{
    for (int i = 0; i < g_set.noLinkCount; i++)
    {
        if (g_set.noLink[i] == targetId) { return true; }
    }
    return false;
}

void SetPanelOptOut(UINT32 targetId, bool optedOut)
{
    int at = -1;
    for (int i = 0; i < g_set.noLinkCount; i++)
    {
        if (g_set.noLink[i] == targetId) { at = i; break; }
    }
    if (optedOut)
    {
        if (at >= 0) { return; }
        if (g_set.noLinkCount >= (int)ARRAYSIZE(g_set.noLink)) { return; }
        g_set.noLink[g_set.noLinkCount++] = targetId;
    }
    else
    {
        if (at < 0) { return; }
        for (int i = at; i + 1 < g_set.noLinkCount; i++) { g_set.noLink[i] = g_set.noLink[i + 1]; }
        g_set.noLinkCount--;
    }
    SaveSettings();
    Log(L"LinkLock for panel t=%u is now %s", targetId, optedOut ? L"off by request" : L"on again");
}

// Is this panel in the wanted set? Only an explicit "Turn LinkLock on" for this display puts it there.
bool IsLinked(UINT32 targetId)
{
    for (int i = 0; i < g_set.linkedCount; i++)
    {
        if (g_set.linked[i] == targetId) { return true; }
    }
    return false;
}

void SetPanelLinked(UINT32 targetId, bool on)
{
    if (on)
    {
        if (IsLinked(targetId)) { return; }
        if (g_set.linkedCount >= (int)ARRAYSIZE(g_set.linked)) { return; }
        g_set.linked[g_set.linkedCount++] = targetId;
        SetPanelOptOut(targetId, false);      // asking for LinkLock cancels an earlier "off"
    }
    else
    {
        bool moved = false;
        for (int i = 0; i < g_set.linkedCount; i++)
        {
            if (g_set.linked[i] != targetId) { continue; }
            for (int j = i; j + 1 < g_set.linkedCount; j++) { g_set.linked[j] = g_set.linked[j + 1]; }
            g_set.linkedCount--;
            moved = true;
            break;
        }
        if (!moved) { return; }
    }
    SaveSettings();
    Log(L"LinkLock wanted for panel t=%u: %s", targetId, on ? L"yes (asked for)" : L"no (asked off)");
}

// An explicit request from the window ("Turn LinkLock on for this display") outranks the size
// ranking for one round of the allocator. Without it the click only raised the mirror budget and the
// allocator then handed the new mirror to whatever panel it ranked first - measured 2026-12-02 17:50,
// where asking for the primary panel produced a mirror for the TV instead, and the window's own
// follow-up snap then put that mirror on the primary's rectangle. The OS resolved the collision by
// swapping the two physical panels' desktop rectangles, which moved the user's windows.
static UINT32 gPreferId = 0;
static ULONGLONG gPreferUntil = 0;

void PreferPanel(UINT32 targetId)
{
    gPreferId = targetId;
    gPreferUntil = targetId ? (GetTickCount64() + 60000) : 0;
}

static bool IsPreferred(UINT32 targetId)
{
    return gPreferId != 0 && targetId == gPreferId && GetTickCount64() < gPreferUntil;
}

static UINT AssignPanels(const Panel* panels, UINT pc, UINT* outIdx, UINT maxOut)
{
    UINT phys[16];
    UINT n = 0;
    for (UINT i = 0; i < pc && n < ARRAYSIZE(phys); i++)
    {
        // Only a panel the user named gets a mirror. A panel that is merely "not switched off" is
        // not a request - that reading is what re-mirrored the two 4K panels on 2026-12-03.
        if (!panels[i].linklock && IsLinked(panels[i].id) && !IsOptedOut(panels[i].id))
        {
            phys[n++] = i;
        }
    }

    // Does a mirror already sit on this panel's rectangle?
    bool linked[16];
    for (UINT a = 0; a < n; a++)
    {
        linked[a] = false;
        for (UINT j = 0; j < pc; j++)
        {
            if (!panels[j].linklock) { continue; }
            if (panels[j].x == panels[phys[a]].x && panels[j].y == panels[phys[a]].y &&
                panels[j].rw == panels[phys[a]].rw && panels[j].rh == panels[phys[a]].rh)
            {
                linked[a] = true;
                break;
            }
        }
    }

    for (UINT a = 0; a < n; a++)
    {
        for (UINT b = a + 1; b < n; b++)
        {
            const Panel& A = panels[phys[a]];
            const Panel& B = panels[phys[b]];
            UINT64 areaA = (UINT64)A.w * A.h, areaB = (UINT64)B.w * B.h;
            bool swap = false;
            bool prefA = IsPreferred(A.id), prefB = IsPreferred(B.id);
            if (prefB != prefA)                            { swap = prefB; }
            else if (linked[b] != linked[a])               { swap = linked[b]; }
            else if (areaB != areaA)                       { swap = areaB > areaA; }
            else                                           { swap = B.id < A.id; }
            if (swap)
            {
                UINT t = phys[a]; phys[a] = phys[b]; phys[b] = t;
                bool lb = linked[a]; linked[a] = linked[b]; linked[b] = lb;
            }
        }
    }

    UINT want = n < (UINT)g_set.maxMirrors ? n : (UINT)g_set.maxMirrors;
    if (want > maxOut) { want = maxOut; }
    for (UINT i = 0; i < want; i++) { outIdx[i] = phys[i]; }
    return want;
}

// Create/keep the configured number of mirrors. `lkctl set` requests an *exact* set of virtual
// monitors, so this builds the whole list at once (biggest panels first) and lets the driver's
// reconcile keep the monitors that already match. Existing mirrors end up parked clear to the
// right of the physical desktop, ready to be snapped onto a rectangle that goes dark.
// Defined below; the mirror builder needs it before its definition.
const Panel* MirrorForMode(const Panel* panels, UINT count, UINT w, UINT h, long x, long y);

// Defined below; pairing goes through it as well, so the rule about whether a mirror may be moved
// at all is asked in one place only.
static bool SnapMirror(UINT32 mirrorId, long x, long y, const wchar_t* why);

// The other pairing route, clone-attach: only reached when the snap above refused to move anything.
static bool PairPanel(UINT32 panelId, UINT32 mirrorId, const wchar_t* why);

// The driver reports one line per slot; find the entry for a slot number. Slot numbers matter here
// because a monitor's identity is keyed on its slot, so the code must be able to say "slot 4"
// rather than "the fifth entry in whatever order the query happened to return".
static const Slot* SlotByNumber(const Slot* slots, UINT count, UINT number)
{
    for (UINT i = 0; i < count; i++)
    {
        if (slots[i].slot == number) { return &slots[i]; }
    }
    return nullptr;
}

// Is an offered display big enough for the panel it stands beside? Area decides it: an oversized
// LinkLock display is harmless, an undersized one clamps the panel down through the clone pair.
static bool BigEnough(UINT haveW, UINT haveH, UINT needW, UINT needH)
{
    return (ULONGLONG)haveW * haveH >= (ULONGLONG)needW * needH;
}

void EnsureMirrors(void)
{
    Panel panels[24];
    UINT pc = ReadPanels(panels, ARRAYSIZE(panels));
    if (pc == 0) { return; }

    UINT assign[16];
    UINT want = AssignPanels(panels, pc, assign, ARRAYSIZE(assign));
    if (want == 0 && g_set.virtCount == 0)
    {
        // Nothing is wanted, so anything still attached has to be let go. `display off <target>` only
        // removes the path from the live desktop: the adapter keeps holding that monitor and Windows
        // re-attaches it to the panel inside a second, which is exactly the "I turned it off and it
        // came back on its own" of 2026-12-03 07:00. `clear` empties the driver's wanted set, and an
        // empty wanted set has nothing left to put back.
        Slot slots[16];
        if (ReadSlots(slots, ARRAYSIZE(slots)) > 0)
        {
            int rc = 1;
            RunLkctl(L"clear", nullptr, 0, &rc);
            Log(L"nothing linked and no standalone displays wanted -> clearing the adapter (%d)", rc);
            DoSync(L"after clear");
        }
        return;
    }
    Panel phys[16];
    UINT physCount = 0;
    for (UINT i = 0; i < want; i++) { phys[physCount++] = panels[assign[i]]; }

    // Already in the shape we want? Then there is nothing to hand the driver. The standalone
    // displays from the "Virtual displays" page belong to that shape as well: `set` names an exact
    // set, so everything the adapter should hold has to be in one call or the rest departs.
    const int virtN = g_set.virtCount;
    Slot slots[16];
    UINT sc = ReadSlots(slots, ARRAYSIZE(slots));

    // The slot table says what the adapter is asked to hold; the panel list says what is actually on
    // the desktop. Releasing a monitor leaves its slot behind, so comparing the slot table alone
    // would keep answering "already right" while a panel stands unguarded.
    Panel mirrors[24];
    UINT mc = 0;
    for (UINT i = 0; i < pc; i++) { if (panels[i].linklock) { mirrors[mc++] = panels[i]; } }
    bool claimed[24] = {};

    bool same = (sc == want + (UINT)virtN) && (mc == want + (UINT)virtN);
    for (UINT i = 0; same && i < want; i++)
    {
        // Bigger is allowed, smaller is not. A LinkLock display that is larger than its panel costs
        // nothing - the panel keeps its own mode and Windows uses the pixels it has - while a smaller
        // one clamps the whole pair down. So a slot at 3840x2160 against a panel currently reporting
        // 1920x1080 is the wanted shape, not a difference to chase.
        if (slots[i].slot != i || !BigEnough(slots[i].w, slots[i].h, phys[i].w, phys[i].h) ||
            slots[i].refresh != phys[i].refresh)
        {
            same = false;
            break;
        }
        bool found = false;
        for (UINT j = 0; j < mc; j++)
        {
            if (claimed[j]) { continue; }
            if (BigEnough(mirrors[j].w, mirrors[j].h, phys[i].w, phys[i].h) &&
                mirrors[j].refresh == phys[i].refresh) { claimed[j] = true; found = true; break; }
        }
        if (!found) { same = false; }
    }
    for (int j = 0; same && j < virtN; j++)
    {
        const Slot* s = SlotByNumber(slots, sc, (UINT)(kVirtSlotBase + j));
        if (s == nullptr || s->w != g_set.virt[j].w || s->h != g_set.virt[j].h ||
            s->refresh != g_set.virt[j].refresh)
        {
            same = false;
            break;
        }
        bool found = false;
        for (UINT k = 0; k < mc; k++)
        {
            if (claimed[k]) { continue; }
            if (mirrors[k].w == g_set.virt[j].w && mirrors[k].h == g_set.virt[j].h &&
                mirrors[k].refresh == g_set.virt[j].refresh) { claimed[k] = true; found = true; break; }
        }
        if (!found) { same = false; }
    }

    if (!same)
    {
        // A panel the guard expects to be present is missing from the list. If it only went missing
        // a moment ago, the topology is mid-change (a mode switch, somebody else's `lkctl set`, a link
        // re-training) and rebuilding the wanted set from the reduced list is how a working desktop
        // gets broken: measured 2026-12-02 18:46, an install script's `set` briefly left the 4K panels
        // out of the panel list, the guard rebuilt from what it could see, wrote 1920x1080 into slot 1
        // - and because that LinkLock display was clone-paired to the 4K panel, the panel itself
        // dropped to 1080p and Windows re-stacked every other display underneath it. A panel that has
        // genuinely gone still gets its mirror re-balanced, just after it has been gone long enough to
        // be sure.
        struct GoneMark { UINT32 id; ULONGLONG since; };
        static GoneMark gone[8] = {};
        const ULONGLONG now = GetTickCount64();
        bool midChange = false;
        for (UINT w = 0; w < gWatchCount; w++)
        {
            if (gWatch[w].linklock) { continue; }
            bool seen = false;
            for (UINT i = 0; i < pc; i++)
            {
                if (!panels[i].linklock && panels[i].id == gWatch[w].id) { seen = true; break; }
            }
            GoneMark* mark = nullptr;
            for (UINT i = 0; i < ARRAYSIZE(gone); i++)
            {
                if (gone[i].id == gWatch[w].id) { mark = &gone[i]; break; }
            }
            if (seen)
            {
                if (mark != nullptr) { mark->id = 0; mark->since = 0; }
                continue;
            }
            if (mark == nullptr)
            {
                for (UINT i = 0; i < ARRAYSIZE(gone); i++)
                {
                    if (gone[i].id == 0) { mark = &gone[i]; break; }
                }
                if (mark == nullptr) { mark = &gone[0]; }
                mark->id = gWatch[w].id;
                mark->since = now;
            }
            if (now - mark->since < 20000)
            {
                if (!midChange)
                {
                    Log(L"watched panel t=%u has been out of the display set for %llu s - not rewriting "
                        L"the driver's wanted set yet", gWatch[w].id, (now - mark->since) / 1000);
                }
                midChange = true;
            }
        }
        if (midChange) { return; }

        // What the slot is asked to hold: the panel's size, raised to the slot's own size when the
        // slot is already larger. Without the raise a momentary clamp of the panel becomes permanent,
        // because the clamp is written back into the display that then holds the clamp in place.
        // Measured 2026-12-02 18:46 and again 20:57: slot 1 was written at 1920x1080 next to a 4K
        // Samsung, the Samsung stayed at 1080p, Windows re-stacked the rest of the desktop, and the
        // log's own "desired set" line defended the result.
        Panel goal[16];
        for (UINT i = 0; i < want; i++)
        {
            goal[i] = phys[i];
            const Slot* s = SlotByNumber(slots, sc, i);
            if (s != nullptr && (ULONGLONG)s->w * s->h > (ULONGLONG)phys[i].w * phys[i].h)
            {
                goal[i].w = s->w;
                goal[i].h = s->h;
                goal[i].refresh = s->refresh;
                Log(L"mirror slot %u keeps %ux%u@%u although panel t=%u reports %ux%u: that size comes "
                    L"from Windows clamping the pair, not from the panel", i, s->w, s->h, s->refresh,
                    phys[i].id, phys[i].w, phys[i].h);
            }
        }

        wchar_t list[512];
        list[0] = L'\0';
        for (UINT i = 0; i < want; i++)
        {
            // With standalone displays in the same call each entry has to name its slot, or the
            // standalone ones would be numbered straight after the mirrors and Windows would see
            // them as different monitors every time a panel comes or goes. Without them the command
            // stays exactly the form that has been running.
            wchar_t part[64];
            if (virtN)
            {
                StringCchPrintfW(part, ARRAYSIZE(part), L"%s%u:%ux%u@%u", (i ? L"," : L""), i,
                                 goal[i].w, goal[i].h, goal[i].refresh);
            }
            else
            {
                StringCchPrintfW(part, ARRAYSIZE(part), L"%s%ux%u@%u", (i ? L"," : L""),
                                 goal[i].w, goal[i].h, goal[i].refresh);
            }
            StringCchCatW(list, ARRAYSIZE(list), part);
        }
        for (int j = 0; j < virtN; j++)
        {
            wchar_t part[64];
            StringCchPrintfW(part, ARRAYSIZE(part), L",%u:%ux%u@%u", (UINT)(kVirtSlotBase + j),
                             g_set.virt[j].w, g_set.virt[j].h, g_set.virt[j].refresh);
            StringCchCatW(list, ARRAYSIZE(list), part);
        }

        wchar_t args[640];
        if (virtN == 0)
        {
            StringCchPrintfW(args, ARRAYSIZE(args), L"set %s --mirror", list);
        }
        else
        {
            wchar_t ms[64] = L"";
            for (UINT i = 0; i < want; i++)
            {
                wchar_t part[16];
                StringCchPrintfW(part, ARRAYSIZE(part), L"%s%u", (i ? L"," : L""), i);
                StringCchCatW(ms, ARRAYSIZE(ms), part);
            }
            StringCchPrintfW(args, ARRAYSIZE(args), L"set %s --mirror-slots %s", list, ms);
        }
        int rc = 1;
        RunLkctl(args, nullptr, 0, &rc);
        Log(L"desired set [%s] -> %d", args, rc);

        // Arrival is asynchronous; the OS target ids only exist once the monitors have arrived.
        for (int tryNo = 0; tryNo < 15; tryNo++)
        {
            Sleep(1000);
            sc = ReadSlots(slots, ARRAYSIZE(slots));
            bool all = (sc == want + (UINT)virtN);
            for (UINT i = 0; i < sc; i++)
            {
                if (!slots[i].arrived) { all = false; }
            }
            if (all) { break; }
        }

        // The driver can believe a monitor is present while the OS has that path switched off - an
        // unlink (`display off`) leaves exactly that split behind, and the next reconcile then has
        // nothing to create. Re-detecting the topology is what switches the path back on.
        Panel after[24];
        UINT ac = ReadPanels(after, ARRAYSIZE(after));
        UINT live = 0;
        for (UINT i = 0; i < ac; i++) { if (after[i].linklock) { live++; } }
        static ULONGLONG lastFix = 0;
        if (live < want + (UINT)virtN && GetTickCount64() - lastFix > 60000)
        {
            lastFix = GetTickCount64();
            int fixRc = 1;
            RunLkctl(L"display fix", nullptr, 0, &fixRc);
            Log(L"desktop holds %u of %u LinkLock display(s), re-detecting topology -> %d",
                live, want + (UINT)virtN, fixRc);
            for (int tryNo = 0; tryNo < 10; tryNo++)
            {
                Sleep(1000);
                ac = ReadPanels(after, ARRAYSIZE(after));
                live = 0;
                for (UINT i = 0; i < ac; i++) { if (after[i].linklock) { live++; } }
                if (live >= want + (UINT)virtN) { break; }
            }
        }
    }

    // Link each mirror to a panel: put it on that panel's exact rectangle. Two active paths cannot
    // occupy the same desktop area as separate surfaces, so the OS resolves the overlap by making
    // them one clone pair - measured after this, the panel path and the mirror path share the same
    // source id and the same source mode entry (path 0/1 share source 0 + mode entry 1), which is
    // what puts the panel's picture on the virtual display. Parking the mirrors to the right of the
    // desktop instead gave them their own empty area: no shared content and a desktop bounding box
    // twice as wide, which is the thing apps and full-screen games notice.
    pc = ReadPanels(panels, ARRAYSIZE(panels));
    for (UINT i = 0; i < want; i++)
    {
        // Pairing goes from the panel side, not from the slot list: slot numbers say what the driver
        // holds, not which panel a mirror is actually sitting on, and pairing by index can hand a
        // mirror that is already showing one panel to a different panel.
        const Panel& p = phys[i];

        const Panel* mine = nullptr;
        for (UINT j = 0; j < pc; j++)
        {
            if (!panels[j].linklock) { continue; }
            if (panels[j].x == p.x && panels[j].y == p.y &&
                panels[j].rw == p.rw && panels[j].rh == p.rh)
            {
                mine = &panels[j];
                break;
            }
        }
        if (mine != nullptr) { continue; }   // already riding this panel

        mine = MirrorForMode(panels, pc, p.w, p.h, p.x, p.y);
        if (mine == nullptr)
        {
            // Say it once per situation: while a panel is out this path runs on every guard tick,
            // and repeated lines bury the events that actually matter.
            wchar_t note[128];
            StringCchPrintfW(note, ARRAYSIZE(note), L"LinkLock: no free mirror for panel t=%u (%ux%u)",
                             p.id, p.w, p.h);
            static wchar_t lastNote[128] = L"";
            if (wcscmp(lastNote, note) != 0)
            {
                Log(L"%s", note);
                lstrcpynW(lastNote, note, ARRAYSIZE(lastNote));
            }
            continue;
        }

        if (!SnapMirror(mine->id, p.x, p.y, L"pairing"))
        {
            // The mirror could not be slid onto the panel's rectangle without dragging the panel
            // along, so ask the OS for the pair directly instead.
            PairPanel(p.id, mine->id, L"pairing");
        }
    }

    // Standalone displays get a free area of their own, in a row to the right of every physical
    // panel. A desktop rectangle cannot overlap another surface's rectangle, and the mirrors are
    // already sitting on the panels' rectangles, so "somewhere free" has to mean beyond them.
    // Only moved when it is not already there: this runs on every guard tick.
    if (virtN > 0)
    {
        pc = ReadPanels(panels, ARRAYSIZE(panels));
        long right = 0, top = 0;
        for (UINT j = 0; j < pc; j++)
        {
            if (panels[j].linklock) { continue; }
            if ((long)panels[j].x + (long)panels[j].rw > right) { right = (long)panels[j].x + (long)panels[j].rw; }
            if (panels[j].y < top) { top = panels[j].y; }
        }
        sc = ReadSlots(slots, ARRAYSIZE(slots));
        long cx = right;
        for (int j = 0; j < virtN; j++)
        {
            const Slot* s = SlotByNumber(slots, sc, (UINT)(kVirtSlotBase + j));
            if (s == nullptr || !s->arrived) { cx += (long)g_set.virt[j].w; continue; }

            bool placed = false;
            for (UINT k = 0; k < pc; k++)
            {
                if (panels[k].id == s->targetId && panels[k].x == cx && panels[k].y == top) { placed = true; break; }
            }
            if (!placed)
            {
                wchar_t args[128];
                StringCchPrintfW(args, ARRAYSIZE(args), L"display place %u %ld %ld", s->targetId, cx, top);
                int rc = 1;
                RunLkctl(args, nullptr, 0, &rc);
                Log(L"virtual display slot %u t=%u -> (%ld,%ld): place -> %d",
                    kVirtSlotBase + j, s->targetId, cx, top, rc);
            }
            cx += (long)g_set.virt[j].w;
        }
    }

    DoSync(L"after mirror creation");

    // A standalone display arrives in the generic 800x600 even though the driver was asked for its
    // mode, and Windows only opens that display's scale ladder once it actually sits in a real mode
    // (measured 2026-12-02: selectable scale [+0..+0] in 800x600, [+0..+3] in 1920x1080). So the mode
    // first, then the scale, and each only when it is not already what was asked for: this runs on
    // every guard tick.
    static int appliedScale[kVirtMax] = {};
    static UINT appliedModeW[kVirtMax] = {}, appliedModeH[kVirtMax] = {};
    static UINT32 memoTarget[kVirtMax] = {};
    for (int j = 0; j < virtN; j++)
    {
        sc = ReadSlots(slots, ARRAYSIZE(slots));
        const Slot* s = SlotByNumber(slots, sc, (UINT)(kVirtSlotBase + j));
        if (s == nullptr || !s->arrived) { continue; }

        // The memos are indexed by slot position, and releasing one display shifts the requests left,
        // so a changed target id means "this is a display we have never touched".
        if (memoTarget[j] != s->targetId)
        {
            memoTarget[j] = s->targetId;
            appliedModeW[j] = appliedModeH[j] = 0;
            appliedScale[j] = 0;
        }

        pc = ReadPanels(panels, ARRAYSIZE(panels));
        const Panel* row = nullptr;
        for (UINT k = 0; k < pc; k++) { if (panels[k].id == s->targetId) { row = &panels[k]; break; } }
        if (row != nullptr && (row->w != g_set.virt[j].w || row->h != g_set.virt[j].h) &&
            (appliedModeW[j] != g_set.virt[j].w || appliedModeH[j] != g_set.virt[j].h))
        {
            wchar_t args[128];
            StringCchPrintfW(args, ARRAYSIZE(args), L"display mode %u %ux%u@%u", s->targetId,
                             g_set.virt[j].w, g_set.virt[j].h, g_set.virt[j].refresh);
            int rc = 1;
            RunLkctl(args, nullptr, 0, &rc);
            Log(L"virtual display slot %u t=%u: driving %ux%u, wanted %ux%u@%u: mode -> %d",
                kVirtSlotBase + j, s->targetId, row->w, row->h, g_set.virt[j].w, g_set.virt[j].h,
                g_set.virt[j].refresh, rc);
            if (rc != 0) { continue; }          // no scale ladder to put a scale into yet
            appliedModeW[j] = g_set.virt[j].w;
            appliedModeH[j] = g_set.virt[j].h;
            appliedScale[j] = 0;                // a new mode changes what Windows will accept
        }

        if (g_set.virt[j].scale < 100 || appliedScale[j] == g_set.virt[j].scale) { continue; }
        if (SetDisplayScale(s->targetId, g_set.virt[j].scale)) { appliedScale[j] = g_set.virt[j].scale; }
    }
}

// Move a mirror onto a rectangle (and take whatever was there with it). One apply, because the
// primary display cannot be moved out of (0,0) on its own.
//
// Whether a mirror may move at all is decided once, here. A mirror that stands on a patch of desktop
// no live panel covers cannot be slid onto a panel's rectangle: measured 2026-12-02, `display place`
// reported success but Windows left the mirror where it was and moved the *panel* to the mirror's old
// place instead. The pair then reads as broken, the next tick repeats the move from the other
// direction, and the panel walks back and forth across the desktop while its windows go with it. Only
// a mirror that is already standing on some panel's rectangle may be moved between panels.
static bool SnapMirror(UINT32 mirrorId, long x, long y, const wchar_t* why)
{
    Panel panels[24];
    UINT pc = ReadPanels(panels, ARRAYSIZE(panels));
    const Panel* m = nullptr;
    for (UINT i = 0; i < pc; i++)
    {
        if (panels[i].linklock && panels[i].id == mirrorId) { m = &panels[i]; break; }
    }
    if (m != nullptr)
    {
        bool onPanel = false;
        for (UINT i = 0; i < pc; i++)
        {
            if (panels[i].linklock) { continue; }
            if (panels[i].x == m->x && panels[i].y == m->y &&
                panels[i].rw == m->rw && panels[i].rh == m->rh) { onPanel = true; break; }
        }
        if (!onPanel)
        {
            // Dedupe on the move itself, not on which caller wanted it: the pairing loop and the
            // guard call with the same numbers a second apart, and two notes that differ only in the
            // caller alternate on every tick forever.
            static wchar_t lastRefusal[160] = L"";
            wchar_t note[160];
            StringCchPrintfW(note, ARRAYSIZE(note), L"t=%u (%ld,%ld) -> (%ld,%ld)",
                             mirrorId, m->x, m->y, x, y);
            if (wcscmp(lastRefusal, note) != 0)
            {
                Log(L"not moving mirror %s [%s]: it stands on empty desktop, and Windows would move "
                    L"the panel instead of pairing", note, why);
                lstrcpynW(lastRefusal, note, ARRAYSIZE(lastRefusal));
            }
            return false;
        }
    }

    wchar_t args[128];
    StringCchPrintfW(args, ARRAYSIZE(args), L"display place %u %ld %ld", mirrorId, x, y);
    int rc = 1;
    RunLkctl(args, nullptr, 0, &rc);
    Log(L"snap t=%u -> (%ld,%ld) [%s]: place -> %d", mirrorId, x, y, why, rc);
    if (rc == 0) { DoSync(why); }
    return rc == 0;
}

// The other way to pair: clone-attach. `display pair` points the LinkLock path at the surface the
// panel is already driven from, so no desktop rectangle is read, moved or swapped anywhere - which
// is exactly the thing `display place` gets wrong when the mirror stands on empty desktop (Windows
// then moves the PANEL to the mirror's old place and the windows go with it). Tried only when the
// snap above was refused, so the older proven route stays the first choice.
static bool PairPanel(UINT32 panelId, UINT32 mirrorId, const wchar_t* why)
{
    wchar_t args[96];
    StringCchPrintfW(args, ARRAYSIZE(args), L"display pair %u %u", panelId, mirrorId);
    int rc = 1;
    RunLkctl(args, nullptr, 0, &rc);

    // One note per situation: this runs from the guard's own rhythm, and a pairing Windows refuses
    // would otherwise fill the log every few seconds.
    static wchar_t lastNote[96] = L"";
    wchar_t note[96];
    StringCchPrintfW(note, ARRAYSIZE(note), L"t=%u onto panel t=%u [%s] -> %d",
                     mirrorId, panelId, why, rc);
    if (wcscmp(lastNote, note) != 0)
    {
        Log(L"pair %s", note);
        lstrcpynW(lastNote, note, ARRAYSIZE(lastNote));
    }
    if (rc == 0) { DoSync(why); }
    return rc == 0;
}

// The window asks a different question from the guard: not "which mirror could I move onto this
// rectangle" but "is a LinkLock monitor sitting on this rectangle right now". MirrorForMode skips a
// mirror that is already in place, so it answers "no" for exactly the panel that is already guarded.
const Panel* MirrorHoldingRect(const Panel* panels, UINT count, UINT w, UINT h, long x, long y)
{
    for (UINT i = 0; i < count; i++)
    {
        if (!panels[i].linklock) { continue; }
        if (panels[i].w != w || panels[i].h != h) { continue; }
        if (panels[i].x == x && panels[i].y == y) { return &panels[i]; }
    }
    return nullptr;
}

// Find a mirror that can be moved to (x,y): same mode, not already there, and NOT currently riding
// another live panel's rectangle. Without that last rule a watchdog pass would happily pull the
// mirror off one working panel and hand it to a panel that has never had one - which moves the
// windows on the panel it came from, exactly the thing this app exists to prevent.
const Panel* MirrorForMode(const Panel* panels, UINT count, UINT w, UINT h, long x, long y)
{
    for (UINT i = 0; i < count; i++)
    {
        if (!panels[i].linklock) { continue; }
        if (panels[i].w != w || panels[i].h != h) { continue; }
        if (panels[i].x == x && panels[i].y == y) { continue; }   // already here

        bool serving = false;
        for (UINT j = 0; j < count; j++)
        {
            if (panels[j].linklock) { continue; }                 // a physical panel
            if (panels[j].x == panels[i].x && panels[j].y == panels[i].y &&
                panels[j].rw == panels[i].rw && panels[j].rh == panels[i].rh)
            {
                serving = true;                                   // it is this panel's mirror
                break;
            }
        }
        // A mirror can also be the last thing holding the rectangle of a panel that is currently
        // gone (asleep, cable out). That rectangle is precisely why the desktop has not collapsed,
        // and borrowing it for a different panel is what orphaned a window on 2026-12-02 10:36.
        for (UINT j = 0; j < gWatchCount && !serving; j++)
        {
            if (gWatch[j].x != panels[i].x || gWatch[j].y != panels[i].y ||
                gWatch[j].rw != panels[i].rw || gWatch[j].rh != panels[i].rh) { continue; }
            bool gone = true;
            for (UINT k = 0; k < count; k++)
            {
                if (!panels[k].linklock && panels[k].id == gWatch[j].id) { gone = false; break; }
            }
            if (gone) { serving = true; }
        }
        if (serving) { continue; }

        return &panels[i];
    }
    return nullptr;
}

// LinkLock from the menu: a virtual display takes this panel's rectangle and the OS renders both
// from one surface, so the mirror shows the same picture. The panel is NOT turned off - the whole
// point is that the panel may sleep on its own while the virtual display keeps the rectangle and
// the windows on it.
void LinkLockPanel(const Panel& p)
{
    // The window asking for LinkLock on a panel cancels an earlier "off for this panel", and this is
    // the only thing that puts the panel in the wanted set (see Settings::linked).
    SetPanelOptOut(p.id, false);
    SetPanelLinked(p.id, true);

    Panel panels[24];
    UINT pc = ReadPanels(panels, ARRAYSIZE(panels));
    if (MirrorHoldingRect(panels, pc, p.w, p.h, p.x, p.y) != nullptr)
    {
        Log(L"LinkLock %u (%s): already holding (%ld,%ld)", p.id, p.name, p.x, p.y);
        return;
    }

    // This one click is a request for THIS display, so the allocator has to rank it first for the
    // round it is about to run. It used to be absent, and the mirror bought a few lines below went to
    // the highest-ranked panel instead - the pairing loop then placed it there, and the snap this
    // function used to do straight afterwards dragged that same mirror onto the requested panel's
    // rectangle. Two decisions about one mirror, one second apart: the OS resolved the rectangle
    // collision by swapping two physical panels' desktop positions and the user's windows moved.
    PreferPanel(p.id);

    if (g_set.enabled)
    {
        // Every mirror may be spoken for. The click is an explicit request for one more, so raise the
        // budget by the least that lets this panel in rather than telling the user it cannot be done.
        // Count the panels that already have a LinkLock display riding their rectangle. Those pairs
        // stay where they are - pulling a mirror off a live panel is what moved her windows on
        // 2026-12-02 - so the panel being asked for needs one mirror MORE than exist today, not a
        // reshuffle of the ones in use. Ranking it first only decides which panel a *spare* mirror
        // goes to; with none spare, the budget is what has to give.
        UINT linked = 0;
        for (UINT i = 0; i < pc; i++)
        {
            const Panel& o = panels[i];
            if (o.linklock || o.id == p.id) { continue; }
            if (MirrorHoldingRect(panels, pc, o.w, o.h, o.x, o.y) != nullptr) { linked++; }
        }
        UINT need = linked + 1;
        if (need > (UINT)g_set.maxMirrors && need <= kVirtSlotBase)
        {
            Log(L"LinkLock %u: raising max_mirrors %d -> %u", p.id, g_set.maxMirrors, need);
            g_set.maxMirrors = (int)need;
            SaveSettings();
        }
    }

    // One path does the creating and the pairing: the guard's own. Asking here and letting it place
    // the mirror is what keeps "which mirror serves which panel" a single decision.
    EnsureMirrors();
    PreferPanel(0);

    pc = ReadPanels(panels, ARRAYSIZE(panels));
    const Panel* m = MirrorHoldingRect(panels, pc, p.w, p.h, p.x, p.y);
    if (m == nullptr)
    {
        // The pairing loop needs the monitor to have arrived before it can put it on the rectangle,
        // and arrival is asynchronous - give it the guard's own rhythm rather than declaring failure.
        for (int tryNo = 0; tryNo < 6 && m == nullptr; tryNo++)
        {
            Sleep(1000);
            pc = ReadPanels(panels, ARRAYSIZE(panels));
            m = MirrorHoldingRect(panels, pc, p.w, p.h, p.x, p.y);
        }
    }
    if (m == nullptr)
    {
        // No box here. The window already says what happened, in its own words and read back from the
        // desktop ("LinkLock could not be turned on for ... - see lktray.log"), and a modal box on the
        // agent's own thread stops the tray icon, the guard and any other window action until somebody
        // clicks OK - on a machine nobody is sitting at, that wedges the whole app.
        Log(L"LinkLock %u (%s): no LinkLock display on (%ld,%ld) after trying",
            p.id, p.name, p.x, p.y);
        return;
    }
    Log(L"LinkLock %u (%s): LinkLock display t=%u holds (%ld,%ld)", p.id, p.name, m->id, p.x, p.y);
}

// Release the mirror that guards one panel: that panel's area becomes ordinary desktop again,
// and Windows is free to collapse it. Everything else stays guarded.
void UnlinkPanel(UINT32 panelId)
{
    Panel panels[24];
    UINT pc = ReadPanels(panels, ARRAYSIZE(panels));
    const Panel* self = nullptr;
    for (UINT i = 0; i < pc; i++) { if (panels[i].id == panelId) { self = &panels[i]; break; } }
    if (self == nullptr) { Log(L"unlink: display %u is gone", panelId); return; }

    // Say so before the mirror goes: the guard runs on a timer, and without this it would treat the
    // missing mirror as damage and repair it a few seconds later. Taking the panel out of the wanted
    // set is what makes the choice stick; the off-mark alone only says "not now".
    SetPanelLinked(panelId, false);
    SetPanelOptOut(panelId, true);

    if (MirrorHoldingRect(panels, pc, self->w, self->h, self->x, self->y) == nullptr)
    {
        Log(L"unlink: %s (%u) has no mirror to release", self->name, panelId);
    }

    // The mirror has to leave the adapter, not just the desktop. Handing it `display off` left the
    // monitor attached, and the driver/Windows put it back on the panel's rectangle about a second
    // later (measured 2026-12-03 07:00: the panel switched off, then `commit: active=1` again with the
    // panel reading as guarded once more). The guard's own exact-set call releases it for good: `set`
    // with the smaller list, or `clear` when nothing is wanted.
    EnsureMirrors();
    DoSync(L"after unlink");
}

// Add standalone LinkLock monitors (the "Virtual displays" page). Returns false and explains why in
// `note` when there is no room or Windows did not bring them in - the window shows that text rather
// than guessing at what happened.
bool CreateVirtualDisplays(int count, UINT w, UINT h, UINT refresh, int scalePercent,
                           wchar_t* note, size_t noteChars)
{
    if (note != nullptr && noteChars > 0) { note[0] = L'\0'; }
    auto refuse = [&](const wchar_t* text) {
        if (note != nullptr && noteChars > 0) { lstrcpynW(note, text, (int)noteChars); }
        Log(L"virtual displays: %s", text);
        return false;
    };

    if (count <= 0 || count > kVirtMax)
    {
        return refuse(L"Pick 1 to 4 displays.");
    }
    // The driver validates the same range; failing here says why in one line instead of letting the
    // driver answer with a bare error code.
    if (w < 640 || w > 7680 || h < 480 || h > 4320)
    {
        return refuse(L"That resolution is outside 640x480 to 7680x4320.");
    }
    if (refresh != 0 && (refresh < 20 || refresh > 240))
    {
        return refuse(L"That refresh rate is outside 20 to 240 Hz.");
    }
    if (g_set.virtCount + count > kVirtMax)
    {
        wchar_t text[128];
        StringCchPrintfW(text, ARRAYSIZE(text), L"The adapter has room for %d more virtual display(s).",
                         kVirtMax - g_set.virtCount);
        return refuse(text);
    }

    for (int i = 0; i < count; i++)
    {
        VirtReq& v = g_set.virt[g_set.virtCount++];
        v.w = w; v.h = h;
        v.refresh = (refresh != 0) ? refresh : 60;
        v.scale = (scalePercent >= 100 && scalePercent <= 200) ? scalePercent : 100;
    }
    SaveSettings();
    const VirtReq& last = g_set.virt[g_set.virtCount - 1];
    Log(L"virtual displays: now asking for %d (last %ux%u@%u at %d%%)",
        g_set.virtCount, last.w, last.h, last.refresh, last.scale);

    EnsureMirrors();

    Slot slots[16];
    UINT sc = ReadSlots(slots, ARRAYSIZE(slots));
    int present = 0;
    for (int j = 0; j < g_set.virtCount; j++)
    {
        const Slot* s = SlotByNumber(slots, sc, (UINT)(kVirtSlotBase + j));
        if (s != nullptr && s->arrived) { present++; }
    }
    if (present < g_set.virtCount)
    {
        wchar_t text[128];
        StringCchPrintfW(text, ARRAYSIZE(text), L"Windows only brought in %d of %d virtual displays.",
                         present, g_set.virtCount);
        return refuse(text);
    }
    return true;
}

// Take one LinkLock monitor out of the desktop: the row the user selected on the Virtual displays
// page, mirror or standalone.
void ReleaseDisplay(UINT32 targetId)
{
    Slot slots[16];
    UINT sc = ReadSlots(slots, ARRAYSIZE(slots));
    const Slot* mine = nullptr;
    for (UINT i = 0; i < sc; i++)
    {
        if (slots[i].targetId == targetId) { mine = &slots[i]; break; }
    }
    if (mine == nullptr)
    {
        Log(L"release: t=%u is not a LinkLock monitor", targetId);
        return;
    }

    if (mine->slot >= (UINT)kVirtSlotBase)
    {
        // Standalone: forget the request, and the next pass leaves it out of the exact set, which is
        // what makes the driver depart it.
        int idx = (int)mine->slot - kVirtSlotBase;
        if (idx >= 0 && idx < g_set.virtCount)
        {
            for (int j = idx; j + 1 < g_set.virtCount; j++) { g_set.virt[j] = g_set.virt[j + 1]; }
            g_set.virtCount--;
            SaveSettings();
            Log(L"release: virtual display slot %u t=%u removed from the set", mine->slot, targetId);
        }
        EnsureMirrors();
        return;
    }

    // A mirror guards a real panel. Releasing the mirror alone would leave the guard free to build a
    // new one for that panel, so unlink from the panel side.
    Panel panels[24];
    UINT pc = ReadPanels(panels, ARRAYSIZE(panels));
    const Panel* row = nullptr;
    for (UINT i = 0; i < pc; i++) { if (panels[i].id == targetId) { row = &panels[i]; break; } }
    if (row != nullptr)
    {
        for (UINT i = 0; i < pc; i++)
        {
            if (panels[i].linklock) { continue; }
            if (panels[i].x == row->x && panels[i].y == row->y &&
                panels[i].rw == row->rw && panels[i].rh == row->rh)
            {
                Log(L"release: mirror t=%u unlinks %s (t=%u)", targetId, panels[i].name, panels[i].id);
                UnlinkPanel(panels[i].id);
                return;
            }
        }
    }

    // Nothing is riding it: take it out of the active set directly.
    wchar_t args[64];
    StringCchPrintfW(args, ARRAYSIZE(args), L"display off %u", targetId);
    int rc = 1;
    RunLkctl(args, nullptr, 0, &rc);
    Log(L"release: parked mirror t=%u -> %d", targetId, rc);
    DoSync(L"after release");
}

// Windows' per-monitor scale for one of our monitors. The mechanism lives in lkctl (so it can be
// tried by hand and re-measured), here it is only called.
bool SetDisplayScale(UINT32 targetId, int scalePercent)
{
    wchar_t args[64];
    StringCchPrintfW(args, ARRAYSIZE(args), L"display scale %u %d", targetId, scalePercent);
    int rc = 1;
    RunLkctl(args, nullptr, 0, &rc);
    Log(L"display scale t=%u -> %d%% : %d", targetId, scalePercent, rc);
    return rc == 0;
}

// Put everything back: the saved physical layout comes back, mirrors are dropped.
void RestoreEverything(void)
{
    int rc = 1;
    RunLkctl(L"display restore", nullptr, 0, &rc);
    Log(L"display restore -> %d", rc);
    RunLkctl(L"clear", nullptr, 0, &rc);
    Log(L"clear (mirrors) -> %d", rc);
    gWatchCount = 0;      // re-baseline on the next tick
    DoSync(L"after restore");
}

// ---------------------------------------------------------------- the guard

// One pass: remember the panels, then repair what changed.
static void GuardTick(void)
{
    if (!g_set.enabled) { return; }

    Panel panels[24];
    UINT pc = ReadPanels(panels, ARRAYSIZE(panels));
    if (pc == 0) { return; }

    if (!gReady)
    {
        gWatchCount = 0;
        for (UINT i = 0; i < pc && gWatchCount < ARRAYSIZE(gWatch); i++)
        {
            if (panels[i].linklock) { continue; }
            gWatch[gWatchCount++] = panels[i];
        }
        gReady = true;
        Log(L"guard baseline: %u panel(s) watched", gWatchCount);
        return;
    }

    if (gWatchCount == 0)
    {
        // A restore was asked for: take a fresh baseline and let the mirrors be re-created.
        for (UINT i = 0; i < pc && gWatchCount < ARRAYSIZE(gWatch); i++)
        {
            if (panels[i].linklock) { continue; }
            gWatch[gWatchCount++] = panels[i];
        }
        EnsureMirrors();
        return;
    }

    for (UINT w = 0; w < gWatchCount; w++)
    {
        const Panel& want = gWatch[w];

        bool present = false;
        for (UINT i = 0; i < pc; i++)
        {
            if (!panels[i].linklock && panels[i].id == want.id) { present = true; break; }
        }
        if (present)
        {
            // Keep the remembered rectangle current: panels get rearranged in Settings, and the
            // rectangle we protect once the panel is gone must be where it actually was, not where
            // it was at logon.
            for (UINT i = 0; i < pc; i++)
            {
                if (!panels[i].linklock && panels[i].id == want.id) { gWatch[w] = panels[i]; break; }
            }

            // The pair can come apart by itself - a mode change, or Windows resolving an overlapping
            // rectangle its own way. While the panel is there, a mirror should still be riding its
            // rectangle, so put one back if it is not.
            if (!g_set.autoSnap) { continue; }

            // Only the panels that were given a mirror can be expected to have one riding them.
            UINT assign[16];
            UINT assigned = AssignPanels(panels, pc, assign, ARRAYSIZE(assign));
            bool mine = false;
            for (UINT i = 0; i < assigned; i++)
            {
                if (panels[assign[i]].id == want.id) { mine = true; break; }
            }
            if (!mine) { continue; }

            bool linked = false;
            for (UINT i = 0; i < pc; i++)
            {
                if (panels[i].linklock && panels[i].x == want.x && panels[i].y == want.y &&
                    panels[i].rw == want.rw && panels[i].rh == want.rh)
                {
                    linked = true;
                    break;
                }
            }
            if (linked) { continue; }

            const Panel* m = MirrorForMode(panels, pc, want.w, want.h, want.x, want.y);
            if (m == nullptr)
            {
                EnsureMirrors();
                pc = ReadPanels(panels, ARRAYSIZE(panels));
                m = MirrorForMode(panels, pc, want.w, want.h, want.x, want.y);
                if (m == nullptr) { continue; }
            }
            if (!SnapMirror(m->id, want.x, want.y, L"pair came apart"))
            {
                PairPanel(want.id, m->id, L"pair came apart");
            }
            continue;
        }

        // The panel is gone: the rectangle it occupied is exactly what the windows on it need.
        Log(L"panel %u (%s) is no longer in the display set", want.id, want.name);
        if (!g_set.autoSnap) { continue; }

        // With LinkLock the mirror is already sitting on that rectangle, which is the whole point:
        // it stays connected and holds the area while the panel stands by. Only go looking for
        // something to move when the rectangle is genuinely uncovered.
        bool held = false;
        for (UINT i = 0; i < pc; i++)
        {
            if (panels[i].linklock && panels[i].x == want.x && panels[i].y == want.y &&
                panels[i].rw == want.rw && panels[i].rh == want.rh)
            {
                Log(L"  mirror t=%u already holds (%ld,%ld) - nothing to do",
                    panels[i].id, want.x, want.y);
                held = true;
                break;
            }
        }
        if (held) { continue; }

        // Not MirrorForMode's busy check again: never pull the mirror off a panel that is still on.
        const Panel* m = MirrorForMode(panels, pc, want.w, want.h, want.x, want.y);
        if (m == nullptr)
        {
            Log(L"no mirror free for (%ld,%ld), re-creating mirrors", want.x, want.y);
            EnsureMirrors();
            pc = ReadPanels(panels, ARRAYSIZE(panels));
            m = MirrorForMode(panels, pc, want.w, want.h, want.x, want.y);
            if (m == nullptr) { continue; }
        }

        // If Windows already shrank the desktop, the mirror may now overlap something: place does
        // the swap in one apply, which is the only shape the OS accepts for the primary display.
        SnapMirror(m->id, want.x, want.y, L"panel dropped");
    }

    // A mirror without an EDID gets Windows' generic monitor INF, whose preferred size is 1080p,
    // so the desktop rectangle it gets can be smaller than the mode we asked the target to run.
    // That shape also poisons every later SetDisplayConfig call, so keep it corrected.
    bool mismatch = false;
    for (UINT i = 0; i < pc; i++)
    {
        if (!panels[i].linklock || panels[i].w == 0) { continue; }
        if (panels[i].rw != panels[i].w || panels[i].rh != panels[i].h)
        {
            Log(L"mirror t=%u sits in %lux%lu but runs %ux%u", panels[i].id,
                panels[i].rw, panels[i].rh, panels[i].w, panels[i].h);
            mismatch = true;
        }
    }
    if (mismatch) { DoSync(L"watched size mismatch"); }
}

// The watch loop only ends when the process dies, but the thread procedure still has to hand back a
// value on the path the compiler can see. C4702 is raised by the code generator and is not quieted by
// a pragma between statements, so the pair sits around the whole function.
#pragma warning(push)
#pragma warning(disable : 4702)
static DWORD WINAPI WatchThread(LPVOID)
{
    // Give the shell a moment before the first probe; a display query during logon can come back
    // with an empty set and that would look like a panel dropping.
    Sleep(4000);
    EnsureMirrors();
    for (;;)
    {
        GuardTick();
        Sleep(5000);
    }
    return 0;
}
#pragma warning(pop)

// ---------------------------------------------------------------- the icon and the menu

static HICON LoadIconPx(int px)
{
    HICON h = (HICON)LoadImageW(nullptr, g_icon, IMAGE_ICON, px, px, LR_LOADFROMFILE);
    if (h == nullptr)
    {
        // linklock.ico is also compiled into the exe (resource 2 is the dark mark), so the logo
        // survives a partial install.
        h = (HICON)LoadImageW(GetModuleHandleW(nullptr),
                              MAKEINTRESOURCEW(UiThemeWantsDark() ? 2 : 1), IMAGE_ICON, px, px, 0);
    }
    if (h == nullptr) { h = LoadIconW(nullptr, IDI_APPLICATION); }
    return h;
}

// Which mark file, and which icon compiled into the exe, for the current Windows setting.
static void SetIconPath(void)
{
    StringCchPrintfW(g_icon, ARRAYSIZE(g_icon), L"%s\\%s", g_exeDir,
                     UiThemeWantsDark() ? L"linklock-dark.ico" : L"linklock.ico");
}

static HICON LoadTrayIcon(void)
{
    // The shell tray is SM_CXSMICON wide (16 at 100 %, 32 at 200 %). Asking for that size takes the
    // matching image out of linklock.ico instead of taking 32 and letting Windows stretch it.
    int px = GetSystemMetrics(SM_CXSMICON);
    return LoadIconPx(px > 0 ? px : 16);
}

static void AddTrayIcon(void)
{
    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = gWnd;
    nid.uID = kTrayId;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = kTrayMsg;
    nid.hIcon = LoadTrayIcon();
    StringCchCopyW(nid.szTip, ARRAYSIZE(nid.szTip), L"LinkLock - virtual display guard");
    Shell_NotifyIconW(NIM_ADD, &nid);

    // Version 4 notifications: the shell then tells us *what* the user did (NIN_SELECT,
    // NIN_KEYSELECT, WM_CONTEXTMENU) instead of raw mouse messages, and accessibility/keyboard
    // activation reaches the app as well.
    nid.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &nid);
}

// The shell keeps the HICON it was handed, so a light/dark switch means taking the mark out of the
// other file and offering it to the tray again.
static void ReloadTrayIcon(void)
{
    SetIconPath();
    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = gWnd;
    nid.uID = kTrayId;
    nid.uFlags = NIF_ICON;
    nid.hIcon = LoadTrayIcon();
    Shell_NotifyIconW(NIM_MODIFY, &nid);
    Log(L"tray mark reloaded for the %s Windows setting", UiThemeWantsDark() ? L"dark" : L"light");
}

static void RemoveTrayIcon(void)
{
    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = gWnd;
    nid.uID = kTrayId;
    Shell_NotifyIconW(NIM_DELETE, &nid);
}

// The status window is a live view of the display set: one STATIC child (so screen readers and UI
// Automation can read it) refreshed on a timer, so a takeover can be watched while it happens.
static void ShowMenu(void)
{
    HMENU menu = CreatePopupMenu();
    // The release the person is looking at, where they would look for it. Greyed and inert: a
    // message box on this thread would stop the tray icon and the guard until it is dismissed.
    AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, L"LinkLock " LK_VERSION_LABEL_W);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_OPEN, L"Open LinkLock");
    AppendMenuW(menu, MF_STRING | (g_set.enabled ? MF_CHECKED : MF_UNCHECKED), IDM_ENABLED,
                L"Use LinkLock displays");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_EXIT, L"Exit");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(gWnd);
    TrackPopupMenuEx(menu, TPM_BOTTOMALIGN | TPM_LEFTALIGN, pt.x, pt.y, gWnd, nullptr);
    PostMessageW(gWnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

// Exit has to leave the machine as it found it: every LinkLock monitor the app put into the
// display set goes back out, so no half-guarded ghost rectangle is left behind.
static void QuitApp(void)
{
    if (g_set.enabled)
    {
        Log(L"exit: releasing every mirror");
        RestoreEverything();
    }
    PostQuitMessage(0);
}

static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_CREATE:
        gWnd = h;
        return 0;

    case kTrayMsg:
        switch (LOWORD(lp))
        {
        case NIN_SELECT:        // left click / Enter on the icon
        case NIN_KEYSELECT:
        case WM_LBUTTONUP:      // the older shell notification, in case NIM_SETVERSION was refused
            UiShow();
            return 0;

        case WM_CONTEXTMENU:
        case WM_RBUTTONUP:
            ShowMenu();
            return 0;
        }
        return 0;

    case WM_COMMAND:
        switch (LOWORD(wp))
        {
        case IDM_OPEN:
            UiShow();
            return 0;

        case IDM_ENABLED:
            g_set.enabled = !g_set.enabled;
            SaveSettings();
            Rebaseline();            // coming back on must re-read the world, not act on the old one
            Log(L"LinkLock %s from the tray menu", g_set.enabled ? L"enabled" : L"disabled");
            UiRefresh();
            return 0;

        case IDM_EXIT:
            QuitApp();
            return 0;
        }
        return 0;

    case kOpenUiMsg:
        UiShow();
        return 0;

    // A plug, an unplug or a Settings change: the window redraws itself if it is open.
    case WM_DISPLAYCHANGE:
        UiRefresh();
        return 0;

    // Settings > Personalization > Colors: the window re-skins itself (it gets the same broadcast),
    // and the shell mark has to be handed over again because the tray does not look inside the .ico.
    case WM_SETTINGCHANGE:
        if (lp != 0 &&
            (_wcsicmp((const wchar_t*)lp, L"ImmersiveColorset") == 0 ||
             _wcsicmp((const wchar_t*)lp, L"ThemeChanged") == 0))
        {
            ReloadTrayIcon();
        }
        return 0;

    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

// Only one instance may own the tray icon and the guard.
static HANDLE gMutex = nullptr;

HINSTANCE g_hInst = nullptr;

int APIENTRY wWinMain(HINSTANCE, HINSTANCE, LPWSTR cmdLine, int)
{
    g_hInst = GetModuleHandleW(nullptr);
    g_view = (cmdLine != nullptr && wcsstr(cmdLine, L"--view") != nullptr);

    // Per-monitor v2 so the window is drawn at the panel's real resolution instead of being
    // resampled by the DWM - the tiles and their labels have to stay crisp on a 4K panel.
    // Resolved dynamically: the symbol is missing from older SDK headers.
    typedef BOOL(WINAPI* SetCtxFn)(HANDLE);
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    SetCtxFn setCtx = (SetCtxFn)((u32 != nullptr) ? GetProcAddress(u32, "SetProcessDpiAwarenessContext") : nullptr);
    if (setCtx != nullptr)
    {
        setCtx((HANDLE)-4);      // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
    }
    else
    {
        SetProcessDPIAware();
    }

    GetModuleFileNameW(nullptr, g_exeDir, ARRAYSIZE(g_exeDir));
    wchar_t* slash = wcsrchr(g_exeDir, L'\\');
    if (slash != nullptr) { *slash = L'\0'; }
    StringCchPrintfW(g_lkctl, ARRAYSIZE(g_lkctl), L"%s\\lkctl.exe", g_exeDir);
    SetIconPath();      // linklock.ico, or linklock-dark.ico on a dark machine

    // Settings and log go next to the exe while it is being developed, and into %LOCALAPPDATA%\LinkLock
    // once installed. Deciding that by "can I write here?" is wrong on this machine: Program Files
    // directories are writable for the setup user, so the installed copy kept reading an empty ini next
    // to the exe while the settings the user sees lived in %LOCALAPPDATA%. Location decides instead.
    wchar_t progFiles[MAX_PATH] = L"";
    bool installed = false;
    if (GetEnvironmentVariableW(L"ProgramFiles", progFiles, ARRAYSIZE(progFiles)) != 0 &&
        _wcsnicmp(g_exeDir, progFiles, wcslen(progFiles)) == 0)
    {
        installed = true;
    }
    if (installed && GetEnvironmentVariableW(L"LOCALAPPDATA", g_dataDir, ARRAYSIZE(g_dataDir)) != 0)
    {
        StringCchCatW(g_dataDir, ARRAYSIZE(g_dataDir), L"\\LinkLock");
        CreateDirectoryW(g_dataDir, nullptr);
    }
    else
    {
        wcscpy_s(g_dataDir, ARRAYSIZE(g_dataDir), g_exeDir);
    }
    StringCchPrintfW(g_ini, ARRAYSIZE(g_ini), L"%s\\lktray.ini", g_dataDir);
    StringCchPrintfW(g_log, ARRAYSIZE(g_log), L"%s\\lktray.log", g_dataDir);

    // Starting a second copy is harmless: it tells the instance that owns the tray icon to show
    // its window and exits. That is what a double-click on the app does while it is already running.
    // `--view` is the exception - it came only to look, so it stays up next to the running agent and
    // never takes over the tray icon or the guard.
    gMutex = CreateMutexW(nullptr, TRUE, L"Local\\LinkLock-tray");
    bool agentRunning = (GetLastError() == ERROR_ALREADY_EXISTS);
    if (agentRunning && !g_view)
    {
        HWND other = FindWindowW(kWndClass, nullptr);
        if (other != nullptr) { PostMessageW(other, kOpenUiMsg, 0, 0); }
        Log(L"another tray agent is already running, this one exits");
        return 0;
    }

    LoadSettings();
    if (g_view)
    {
        // Nothing in this process may reach the display set. Switching LinkLock off locally is the
        // cheapest guarantee - every creation path checks it - and SaveSettings refuses to write the
        // choice back, so the running agent's settings are untouched.
        g_set.enabled = false;
    }
    Log(L"tray agent starting (mirrors=%d auto_snap=%d enabled=%d)",
        g_set.maxMirrors, g_set.autoSnap ? 1 : 0, g_set.enabled ? 1 : 0);

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    // The logo, so anything this window owns (a task dialog, a window that is shown later) carries
    // the mark instead of the generic application icon.
    wc.hIcon = LoadIconPx(GetSystemMetrics(SM_CXICON));
    wc.hIconSm = LoadIconPx(GetSystemMetrics(SM_CXSMICON));
    wc.lpszClassName = kWndClass;
    RegisterClassExW(&wc);

    gWnd = CreateWindowExW(0, kWndClass, L"LinkLock " LK_VERSION_LABEL_W, WS_OVERLAPPEDWINDOW,
                           0, 0, 0, 0, nullptr, nullptr, wc.hInstance, nullptr);
    if (gWnd == nullptr)
    {
        Log(L"CreateWindow failed (%lu)", (DWORD)GetLastError());
        return 1;
    }

    if (g_view)
    {
        // A window that came to look: no tray icon (it is not the agent), no guard thread, and the
        // window opens straight away.
        Log(L"view window starting (agent running: %d) - no tray icon, no guard",
            agentRunning ? 1 : 0);
        UiShow();
    }
    else
    {
        AddTrayIcon();

        // The LinkLock displays are not something the user has to switch on per session: the driver
        // holds its wanted set in HKLM and rebuilds the monitors when the adapter starts, and Windows
        // puts a clone pair back on the rectangles it had before (measured 2026-12-02: after the
        // device node was disabled and enabled again with no agent running, both LinkLock displays
        // returned with new target ids and landed on their panels' rectangles on their own). What this
        // call adds is the repair for the cases the operating system cannot guess - a panel that
        // changed mode or a pairing that never got made.
        if (g_set.enabled)
        {
            EnsureMirrors();
        }
        else
        {
            Log(L"LinkLock is off, not creating mirrors");
        }
    }

    HANDLE th = g_view ? nullptr : CreateThread(nullptr, 0, WatchThread, nullptr, 0, nullptr);

    MSG msg = {};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    RemoveTrayIcon();
    if (th != nullptr) { TerminateThread(th, 0); CloseHandle(th); }
    Log(L"tray agent stopped");
    if (gMutex != nullptr) { CloseHandle(gMutex); }
    return 0;
}
