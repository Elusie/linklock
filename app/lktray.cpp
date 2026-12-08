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
// g_set's lists and the engine's memory are shared by the window thread and the engine thread.
static CRITICAL_SECTION gState;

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
static int SlotOfRow(const Panel& row);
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
                unsigned src = 0xFFFFFFFF, srcad = 0;
                if (FieldU(line, L"|src=", &src)) { p.src = (UINT32)src; }
                if (FieldU(line, L"|srcad=", &srcad)) { p.srcad = (UINT32)srcad; }
                FieldStr(line, L"|mon=", p.mon, ARRAYSIZE(p.mon));
                // Windows does not always report our own display's name (seen on a PC with one
                // standalone display): say the name the app gave it instead of a bare "display".
                const int slot = SlotOfRow(p);
                if (p.name[0] == L'\0' && slot >= 0)
                {
                    if (slot >= kVirtSlotBase) { StringCchPrintfW(p.name, ARRAYSIZE(p.name), L"LinkLock V%d", slot - kVirtSlotBase + 1); }
                    else { StringCchPrintfW(p.name, ARRAYSIZE(p.name), L"LinkLock %d", slot + 1); }
                }
                out[count++] = p;
            }
        }
        line = wcstok(nullptr, L"\r\n");
    }
    return count;
}

// Is this LinkLock display mirrored with that panel? One surface, two paths - see Panel::src.
// Measured 2026-12-03 on this desktop: the left Samsung (t=37125) and its LinkLock display
// (t=1795162368) both report source id 0 on adapter 00015ffe, the right Samsung (t=37123) and its
// display (t=1828716801) both report source id 1. Both panels are awake, both show the same
// picture, and the desktop has the same number of surfaces as before - that is a LinkLock.
static bool MirroredWith(const Panel& mirror, const Panel& panel)
{
    if (!mirror.linklock || panel.linklock) { return false; }
    if (mirror.src == 0xFFFFFFFF || panel.src == 0xFFFFFFFF) { return false; }
    return mirror.src == panel.src && mirror.srcad == panel.srcad;
}

// Which driver slot a LinkLock row came from. The driver numbers its monitors 0x100+slot, and when
// Windows clone-pairs one of them onto a panel's own surface it keeps that number in the low 16 bits
// of the path's target id and tags its own in the high 16: measured 2026-12-03, slots 0 and 1 came
// back as t=0x6b000100 (low 16 = 256) and t=0x6d000101 (low 16 = 257) while `lkctl query` still
// reported target id 256/257. Matching a paired display to its slot by exact id therefore misses
// every pair - and the composition then builds a second display for a panel that already has one.
static int SlotOfRow(const Panel& row)
{
    if (!row.linklock) { return -1; }
    UINT low = row.id & 0xFFFFu;
    if (low < 0x100u || low > 0x100u + 31u) { return -1; }
    return (int)(low - 0x100u);
}

bool IsStandalone(const Panel& row) { return SlotOfRow(row) >= kVirtSlotBase; }

// "lkctl query" -> the driver's slots and which OS target it became.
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
        WritePrivateProfileStringW(L"linklock", L"enabled", L"1", g_ini);
        // Written out even though the code default is the same: an installed first run gets an ini that
        // says what it is doing, and reading a file that spells its state out beats one where three keys
        // are missing and every default has to be inferred.
        // 0, not 1: a fresh install has to show NO LinkLock displays. An earlier build defaulted this
        // to 1, so installing over a previous install came up with a mirror per display before anyone
        // had asked for one, and the desktop the user had arranged was suddenly wider. LinkLock is turned on
        // per display in the window.
        WritePrivateProfileStringW(L"linklock", L"link_all_displays", L"0", g_ini);
        // `no_link` is deliberately not written: an empty value passed to WritePrivateProfileStringW
        // deletes the key, so an empty opt-out list is simply an absent key.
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

    // LinkLock is off until a display is named. An ini that predates this key carries an explicit
    // `linked` list, and that list is what its owner last chose, so the upgrade honours it. Anything
    // else - a fresh install, or an old file with no list - starts with nothing guarded: an install
    // must never come up with displays the user did not ask for (2026-12-03, the complaint that
    // started 0.1.4: "whenever you uninstall and install a new version, we start at 0").
    g_set.linkAllDisplay = GetPrivateProfileIntW(L"linklock", L"link_all_displays", -1, g_ini);
    if (g_set.linkAllDisplay < 0)
    {
        g_set.linkAllDisplay = (g_set.linkedCount == 0) ? 0 : 1;
        Log(L"settings from before 'link_all_displays': keeping %s",
            g_set.linkAllDisplay ? L"the %d display(s) this file names"
                                 : L"nothing guarded until a display is named",
            g_set.linkedCount);
    }
    else
    {
        g_set.linkAllDisplay = (g_set.linkAllDisplay != 0) ? 1 : 0;
    }
}

// The window writes settings back through this, so the file always matches g_set.
// Started as `lktray.exe --view`: the window without the agent. This process may look at the display
// set but must never change it, which is how the window can be opened while somebody is working.
bool g_view = false;

void SaveSettings(void)
{
    if (g_view) { return; }       // the view window only came to read these settings
    EnterCriticalSection(&gState);
    wchar_t num[16];
    WritePrivateProfileStringW(L"linklock", L"enabled", g_set.enabled ? L"1" : L"0", g_ini);
    // LinkLock for every real display unless a display is in `no_link` below. Written explicitly so a
    // click that changes it - "Remove all virtual displays", "Turn LinkLock off for this display" -
    // survives a restart instead of being re-derived from the lists on the next start.
    StringCchPrintfW(num, ARRAYSIZE(num), L"%d", g_set.linkAllDisplay);
    WritePrivateProfileStringW(L"linklock", L"link_all_displays", num, g_ini);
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
    // Keys of the 0.1/0.2.1 engine that 0.2.2 no longer reads; deleting them keeps the file honest.
    static const wchar_t* const kOldKeys[] = { L"taken", L"unpairable", L"paired", L"max_mirrors", L"auto_snap", L"no_link" };
    for (const wchar_t* old : kOldKeys)
    {
        WritePrivateProfileStringW(L"linklock", old, nullptr, g_ini);
    }
    LeaveCriticalSection(&gState);
}

// "Start with Windows" is the per-user logon entry, and it starts the agent hidden: the tray icon
// and the engine, no window. 0.2.1's installer wrote an all-users (HKLM) entry without the switch
// while this checkbox read and wrote the per-user one, so the box said "off" while LinkLock started
// anyway. Both are read here; the installer now writes the per-user entry this box owns.
static const wchar_t* kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

static bool RunValueSet(HKEY root)
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, kRunKey, 0, KEY_READ, &key) != ERROR_SUCCESS) { return false; }
    wchar_t val[MAX_PATH + 32]; DWORD cb = sizeof(val); DWORD type = 0;
    LONG rc = RegQueryValueExW(key, L"LinkLock", nullptr, &type, (BYTE*)val, &cb);
    RegCloseKey(key);
    return (rc == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ) && val[0] != L'\0');
}

bool AutoStartGet(void)
{
    return RunValueSet(HKEY_CURRENT_USER) || RunValueSet(HKEY_LOCAL_MACHINE);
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
        wchar_t cmd[MAX_PATH + 32];
        StringCchPrintfW(cmd, ARRAYSIZE(cmd), L"\"%s\" --background", path);
        RegSetValueExW(key, L"LinkLock", 0, REG_SZ, (const BYTE*)cmd, (DWORD)((wcslen(cmd) + 1) * sizeof(wchar_t)));
        Log(L"autostart: on (%s)", cmd);
    }
    else
    {
        RegDeleteValueW(key, L"LinkLock");
        // An all-users entry from an older installer can only go with administrator rights; try.
        HKEY lm = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kRunKey, 0, KEY_SET_VALUE, &lm) == ERROR_SUCCESS)
        {
            RegDeleteValueW(lm, L"LinkLock");
            RegCloseKey(lm);
        }
        Log(L"autostart: off%s", RunValueSet(HKEY_LOCAL_MACHINE) ? L" (an all-users entry from an older install remains)" : L"");
    }
    RegCloseKey(key);
}

// ---------------------------------------------------------------- actions

// Put every display's desktop rectangle back in line with its mode (see lk_disp.cpp).
void DoSync(const wchar_t* why)
{
    int rc = 1;
    RunLkctl(L"display sync", nullptr, 0, &rc);
    Log(L"sync (%s) -> %d", why, rc);
}


// ---------------------------------------------------------------- the engine (0.2.2)
//
// 0.2.2 replaces the guard that 0.1.x and 0.2.1 grew (some 2100 lines of takeover records, a
// mirror budget, size matching and "unpairable slot" heuristics) with one rule, run on one thread:
//
//   the driver holds exactly the slots that are wanted; every linked panel owns one mirror slot for
//   good, remembered in lktray.ini [pairs] together with its mode, its name and a generated EDID
//   (%LOCALAPPDATA%\LinkLock\edid\slotN.bin); and a slot whose display is not clone-paired with its
//   panel gets `lkctl display clone <panel> <display>`.
//
// What went wrong in 0.2.1, read out of the user's lktray.log on 2026-12-04:
//  - mirrors were matched to panels by SIZE (MirrorOfSize). Both Samsungs run 3840x2160, so turning
//    LinkLock on for the second one logged "a LinkLock display of 3840x2160 is already kept for it"
//    and returned - no display, no clone, nothing.
//  - the max_mirrors budget ranked panels and handed slots out by rank, so switching one panel off
//    could create a display for another and switching the other off removed nothing.
//  - the window thread and the watch thread both ran the engine, with no lock between them.
// None of that survives: matching is by slot (SlotOfRow), slots belong to panels, and every change
// to the display set is made by the engine thread below.

static const UINT kTipMsg = WM_APP + 4;     // engine -> window thread: tooltip and window refresh

static HANDLE gWake = nullptr;              // auto-reset: run a pass now
static HANDLE gDone = nullptr;              // auto-reset: a pass finished
static HANDLE gWorker = nullptr;
static DWORD  gWorkerTid = 0;
static volatile LONG gReqSeq = 0;           // passes asked for
static volatile LONG gDoneSeq = 0;          // passes finished (the request number they covered)
static volatile bool gQuit = false;         // Exit: the engine empties the adapter and stops

// What one mirror slot belongs to. Kept across restarts, so the same panel gets the same slot - and
// with it the same monitor identity, the same EDID and the same Windows display-database entry -
// every time it is linked.
struct SlotMem
{
    UINT32 panel = 0;              // 0 = the slot belongs to nobody
    UINT w = 0, h = 0, hz = 0;     // the panel's mode the slot was made for
    UINT cmW = 0, cmH = 0;         // the panel's physical size, copied into the EDID
    bool noEdid = false;           // the generated EDID was refused once: this slot arrives without
    ULONGLONG used = 0;            // seconds since 1601 when the panel was last linked
    wchar_t name[64] = L"";        // the panel's name, for the log and the ini reader
    UINT32 ident = 0;              // the EDID serial this slot's monitor carries (0.2.4), see MakeIdent
};
static SlotMem gMem[kVirtSlotBase];
static bool gVirtNoEdid[kVirtMax] = {};

// What each live slot was created with (mode + EDID bytes), so a slot whose identity has to change
// is taken out first: the driver keeps a live monitor's identity and only applies a new one to a
// monitor it creates (lk_ctl.cpp, "identityDiffers").
static UINT32 gLiveKey[16] = {};           // 0 = unknown (created before this process started)

// How the clone attempts for each panel are going. Not saved: a restart tries again.
struct CloneTry
{
    UINT32 panel = 0;
    int fails = 0;
    ULONGLONG next = 0;            // GetTickCount64 before which no new attempt is made
    bool gaveUp = false;           // three refusals: the slot leaves the set until the next click
};
static CloneTry gTry[16];
static int gTryCount = 0;

static ULONGLONG NowSeconds(void)
{
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return u.QuadPart / 10000000ull;
}

// The identity a LinkLock monitor carries: its EDID serial number and serial string. Windows keys its
// display database on the monitors' identities, and replays a saved clone pairing whenever the same
// set of identities comes back. Up to 0.2.3 the identity followed the slot number (serial
// 0x4C4B0000+slot), so "LinkLock 1" was the same monitor to Windows whichever panel it was made for:
// after slot 0 had once been paired with the right Samsung, a slot 0 made for the left one arrived
// already paired with the right one (0.2.3 report: tagged t=0x0F000100 sharing t=37123's source), and
// no clone request can move a display that is already in another pair. Now each slot gets a fresh
// identity when it is given to a panel, and a new one when Windows pairs it with a screen LinkLock is
// not on for - a set of identities Windows has never seen arrives extended, and the app's own clone
// request decides the pair (and saves it, so the next arrival is paired right by Windows itself).
static UINT32 MakeIdent(UINT32 panel)
{
    static UINT32 bump = 0;
    LARGE_INTEGER qpc;
    QueryPerformanceCounter(&qpc);
    UINT32 h = 2166136261u;
    const UINT32 parts[4] = { panel, (UINT32)qpc.LowPart, (UINT32)qpc.HighPart, ++bump };
    for (UINT32 v : parts)
    {
        for (int i = 0; i < 4; i++) { h = (h ^ ((v >> (8 * i)) & 0xFF)) * 16777619u; }
    }
    if ((h & 0xFFFF0000u) == 0x4C4B0000u || h == 0) { h ^= 0x5A5A5A5Au; }   // never an old slot identity
    return h;
}

static CloneTry* TryFor(UINT32 panel)
{
    for (int i = 0; i < gTryCount; i++) { if (gTry[i].panel == panel) { return &gTry[i]; } }
    if (gTryCount >= (int)ARRAYSIZE(gTry)) { return nullptr; }
    gTry[gTryCount] = CloneTry();
    gTry[gTryCount].panel = panel;
    return &gTry[gTryCount++];
}

static void ResetTry(UINT32 panel)
{
    EnterCriticalSection(&gState);
    CloneTry* t = TryFor(panel);
    if (t != nullptr) { t->fails = 0; t->next = 0; t->gaveUp = false; }
    LeaveCriticalSection(&gState);
}

// ------------------------------------------------ the pairing memory ([pairs] in lktray.ini)

static void SaveMemory(void);

static void LoadMemory(void)
{
    bool fresh = false;
    for (int s = 0; s < kVirtSlotBase; s++)
    {
        wchar_t key[16];
        wchar_t raw[200] = L"";
        StringCchPrintfW(key, ARRAYSIZE(key), L"slot%d", s);
        GetPrivateProfileStringW(L"pairs", key, L"", raw, ARRAYSIZE(raw), g_ini);
        SlotMem m;
        unsigned id = 0, w = 0, h = 0, hz = 0, cw = 0, ch = 0, ne = 0;
        unsigned long long used = 0;
        unsigned ident = 0;
        if (swscanf_s(raw, L"%u,%u,%u,%u,%u,%u,%u,%llu,%x", &id, &w, &h, &hz, &cw, &ch, &ne, &used, &ident) >= 4 &&
            id != 0)
        {
            m.panel = (UINT32)id;
            m.w = w; m.h = h; m.hz = hz;
            m.cmW = cw; m.cmH = ch;
            m.noEdid = (ne != 0);
            m.used = used;
            m.ident = (UINT32)ident;
            if (m.ident == 0)
            {
                // Written by 0.2.2/0.2.3: those identities may have pairings in Windows' database that
                // belong to another panel, so the slot starts over with one of its own.
                m.ident = MakeIdent(m.panel);
                fresh = true;
            }
            const wchar_t* bar = wcschr(raw, L'|');
            if (bar != nullptr) { StringCchCopyW(m.name, ARRAYSIZE(m.name), bar + 1); }
            Log(L"memory: slot %d belongs to %s (t=%u, %ux%u@%u, identity %08X)", s, m.name, m.panel, m.w,
                m.h, m.hz, m.ident);
        }
        gMem[s] = m;
    }
    if (fresh) { SaveMemory(); }
}

static void SaveMemory(void)
{
    if (g_view) { return; }
    for (int s = 0; s < kVirtSlotBase; s++)
    {
        wchar_t key[16];
        StringCchPrintfW(key, ARRAYSIZE(key), L"slot%d", s);
        const SlotMem& m = gMem[s];
        if (m.panel == 0)
        {
            WritePrivateProfileStringW(L"pairs", key, nullptr, g_ini);
            continue;
        }
        wchar_t val[200];
        StringCchPrintfW(val, ARRAYSIZE(val), L"%u,%u,%u,%u,%u,%u,%u,%llu,%08X|%s", m.panel, m.w, m.h, m.hz,
                         m.cmW, m.cmH, m.noEdid ? 1u : 0u, (unsigned long long)m.used, m.ident, m.name);
        WritePrivateProfileStringW(L"pairs", key, val, g_ini);
    }
}

static int MemSlotOf(UINT32 panel)
{
    for (int s = 0; s < kVirtSlotBase; s++) { if (gMem[s].panel == panel) { return s; } }
    return -1;
}

static bool IsLinkedIn(const UINT32* list, int count, UINT32 id)
{
    for (int i = 0; i < count; i++) { if (list[i] == id) { return true; } }
    return false;
}

// A panel that has never been linked gets a slot nobody owns; with all four owned, the one whose
// panel was unlinked longest ago. A linked panel's slot is never taken.
static int AssignSlot(UINT32 panel, const UINT32* linked, int linkedCount, UINT32* recreate)
{
    int s = MemSlotOf(panel);
    if (s >= 0) { return s; }
    for (int i = 0; i < kVirtSlotBase; i++)
    {
        if (gMem[i].panel == 0) { s = i; break; }
    }
    if (s < 0)
    {
        for (int i = 0; i < kVirtSlotBase; i++)
        {
            if (IsLinkedIn(linked, linkedCount, gMem[i].panel)) { continue; }
            if (s < 0 || gMem[i].used < gMem[s].used) { s = i; }
        }
        if (s < 0) { return -1; }
        Log(L"memory: slot %d passes from %s (t=%u, not linked) to t=%u", s, gMem[s].name,
            gMem[s].panel, panel);
    }
    gMem[s] = SlotMem();
    gMem[s].panel = panel;
    gMem[s].ident = MakeIdent(panel);
    *recreate |= (1u << s);
    return s;
}

// ------------------------------------------------ generated EDIDs

// The panel's physical size in cm, out of its own EDID (`lkctl display edid <t>` prints it). Copied
// into the generated EDID so Windows sees a monitor of the same size, and recommends the same scale.
static void PanelSizeCm(const Panel& p, UINT* cmW, UINT* cmH)
{
    *cmW = 0; *cmH = 0;
    wchar_t args[64];
    StringCchPrintfW(args, ARRAYSIZE(args), L"display edid %u", p.id);
    wchar_t out[4096] = L"";
    int rc = 1;
    if (RunLkctl(args, out, ARRAYSIZE(out), &rc) && rc == 0)
    {
        const wchar_t* q = wcsstr(out, L"physical size: ");
        unsigned a = 0, b = 0;
        if (q != nullptr && swscanf_s(q, L"physical size: %u x %u cm", &a, &b) == 2 && a > 0 && b > 0)
        {
            *cmW = a; *cmH = b;
            return;
        }
    }
    // No EDID to read: assume a desktop monitor of about 110 pixels per inch.
    *cmW = (UINT)((p.w * 254u) / 11000u);
    *cmH = (UINT)((p.h * 254u) / 11000u);
}

// One 128-byte EDID 1.4 block for a LinkLock monitor: our vendor id (LLK), product 0x4C00+slot and
// serial 0x4C4B0000+slot (the identity lk_disp's PatchEdidIdentity uses), the slot's own mode as the
// first detailed timing - LkParseMonitorDescription in the driver reads exactly that one - and the
// name "LinkLock N". Reduced blanking keeps the pixel clock inside the 16-bit field; a mode that
// still does not fit (7680 wide, 4K above ~120 Hz) gets no EDID at all.
static bool BuildEdid(BYTE e[128], UINT slot, UINT32 ident, UINT w, UINT h, UINT hz, UINT cmW, UINT cmH,
                      const wchar_t* name)
{
    memset(e, 0, 128);
    if (hz < 20 || hz > 240 || w == 0 || h == 0 || w > 4095 || h > 4095) { return false; }

    static const BYTE header[8] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
    memcpy(e, header, 8);
    e[8] = 0x31; e[9] = 0x8B;                              // "LLK"
    const UINT product = 0x4C00u + slot;
    const UINT serial = (ident != 0) ? ident : 0x4C4B0000u + slot;   // MakeIdent; virtual displays keep the slot
    e[10] = (BYTE)(product & 0xFF); e[11] = (BYTE)(product >> 8);
    e[12] = (BYTE)(serial & 0xFF); e[13] = (BYTE)((serial >> 8) & 0xFF);
    e[14] = (BYTE)((serial >> 16) & 0xFF); e[15] = (BYTE)(serial >> 24);
    e[16] = 1; e[17] = (BYTE)(2026 - 1990);               // week 1 of 2026
    e[18] = 1; e[19] = 4;                                  // EDID 1.4
    e[20] = 0xA5;                                          // digital, 8 bits per colour, DisplayPort
    e[21] = (BYTE)(cmW > 255 ? 255 : cmW);
    e[22] = (BYTE)(cmH > 255 ? 255 : cmH);
    e[23] = 120;                                           // gamma 2.2
    e[24] = 0x06;                                          // RGB 4:4:4, sRGB, preferred timing is native
    static const BYTE srgb[10] = { 0xEE, 0x91, 0xA3, 0x54, 0x4C, 0x99, 0x26, 0x0F, 0x50, 0x54 };
    memcpy(e + 25, srgb, 10);
    for (int i = 38; i < 54; i++) { e[i] = 0x01; }         // no standard timings

    // Detailed timing 1: the slot's mode, CVT reduced blanking (160 px; >= 460 us of vertical blank).
    const UINT hBlank = 160, hFront = 48, hSync = 32;
    const UINT vFront = 3, vSync = 5;
    double vbl = 460e-6 * hz * h / (1.0 - 460e-6 * hz);
    UINT vBlank = (UINT)vbl + 1;
    if (vBlank < vFront + vSync + 6) { vBlank = vFront + vSync + 6; }
    const unsigned long long hT = w + hBlank, vT = h + vBlank;
    const unsigned long long clock10k = (hT * vT * hz + 5000ull) / 10000ull;
    if (clock10k == 0 || clock10k > 0xFFFF || vBlank > 0xFFF) { return false; }
    // The driver recovers the refresh by rounding clock / (hTotal * vTotal); make sure it lands.
    const unsigned long long back = (clock10k * 10000ull + hT * vT / 2) / (hT * vT);
    if (back != hz) { return false; }

    BYTE* d = e + 54;
    d[0] = (BYTE)(clock10k & 0xFF); d[1] = (BYTE)(clock10k >> 8);
    d[2] = (BYTE)(w & 0xFF); d[3] = (BYTE)(hBlank & 0xFF);
    d[4] = (BYTE)(((w >> 8) << 4) | (hBlank >> 8));
    d[5] = (BYTE)(h & 0xFF); d[6] = (BYTE)(vBlank & 0xFF);
    d[7] = (BYTE)(((h >> 8) << 4) | (vBlank >> 8));
    d[8] = (BYTE)hFront; d[9] = (BYTE)hSync;
    d[10] = (BYTE)((vFront << 4) | vSync); d[11] = 0;
    const UINT mmW = cmW * 10, mmH = cmH * 10;
    d[12] = (BYTE)(mmW & 0xFF); d[13] = (BYTE)(mmH & 0xFF);
    d[14] = (BYTE)((((mmW >> 8) & 0xF) << 4) | ((mmH >> 8) & 0xF));
    d[17] = 0x1A;                                          // digital separate sync, +h -v

    // Descriptor 2: unused (dummy). Descriptor 3: the name. Descriptor 4: a serial string.
    e[72 + 3] = 0x10;
    auto text = [&](int off, BYTE tag, const wchar_t* s) {
        e[off + 3] = tag;
        int i = 0;
        for (; i < 13 && s != nullptr && s[i] != L'\0'; i++)
        {
            wchar_t c = s[i];
            e[off + 5 + i] = (c >= 0x20 && c < 0x7F) ? (BYTE)c : (BYTE)0x20;
        }
        if (i < 13) { e[off + 5 + i++] = 0x0A; }
        for (; i < 13; i++) { e[off + 5 + i] = 0x20; }
    };
    text(90, 0xFC, name);
    wchar_t sn[16];
    if (ident != 0) { StringCchPrintfW(sn, ARRAYSIZE(sn), L"LL%08X", ident); }
    else { StringCchPrintfW(sn, ARRAYSIZE(sn), L"LLK-%04X", product); }
    text(108, 0xFF, sn);

    e[126] = 0;                                            // no extension blocks
    BYTE sum = 0;
    for (int i = 0; i < 127; i++) { sum = (BYTE)(sum + e[i]); }
    e[127] = (BYTE)(0 - sum);
    return true;
}

static void EdidPath(UINT slot, wchar_t* out, size_t chars)
{
    wchar_t dir[MAX_PATH];
    StringCchPrintfW(dir, ARRAYSIZE(dir), L"%s\\edid", g_dataDir);
    CreateDirectoryW(dir, nullptr);
    StringCchPrintfW(out, chars, L"%s\\slot%u.bin", dir, slot);
}

static UINT32 Fnv(const BYTE* p, size_t n, UINT32 h)
{
    for (size_t i = 0; i < n; i++) { h = (h ^ p[i]) * 16777619u; }
    return h;
}

// Writes the slot's EDID file (only when its bytes change) and returns its path, or "" when the slot
// arrives without one. *key gets the identity the slot is made with: mode plus EDID bytes.
static void PrepareIdentity(UINT slot, UINT32 ident, UINT w, UINT h, UINT hz, UINT cmW, UINT cmH, bool noEdid,
                            const wchar_t* name, wchar_t* path, size_t pathChars, UINT32* key)
{
    UINT32 k = 2166136261u;
    UINT mode[3] = { w, h, hz };
    k = Fnv((const BYTE*)mode, sizeof(mode), k);
    path[0] = L'\0';

    BYTE e[128];
    if (!noEdid && BuildEdid(e, slot, ident, w, h, hz, cmW, cmH, name))
    {
        EdidPath(slot, path, pathChars);
        BYTE have[128];
        bool same = false;
        FILE* f = _wfopen(path, L"rb");
        if (f != nullptr)
        {
            same = (fread(have, 1, 128, f) == 128) && memcmp(have, e, 128) == 0;
            fclose(f);
        }
        if (!same)
        {
            f = _wfopen(path, L"wb");
            bool ok = (f != nullptr) && fwrite(e, 1, 128, f) == 128;
            if (f != nullptr) { fclose(f); }
            if (!ok)
            {
                Log(L"edid: cannot write %s - slot %u arrives without an EDID", path, slot);
                path[0] = L'\0';
            }
            else
            {
                Log(L"edid: generated %s (%ux%u@%u, %ux%u cm, '%s', serial %08X)", path, w, h, hz, cmW, cmH,
                    name, ident);
            }
        }
        if (path[0] != L'\0') { k = Fnv(e, 128, k); }
    }
    *key = (k == 0) ? 1 : k;
}

// ------------------------------------------------ one pass

static bool ReadSlotsOk(Slot* out, UINT max, UINT* count)
{
    wchar_t buf[8192];
    int rc = 1;
    *count = 0;
    if (!RunLkctl(L"query", buf, ARRAYSIZE(buf), &rc) || rc != 0) { return false; }
    UINT n = 0;
    wchar_t* line = wcstok(buf, L"\r\n");
    while (line != nullptr && n < max)
    {
        const wchar_t* s = wcsstr(line, L"slot ");
        if (s != nullptr)
        {
            unsigned slot = 0, w = 0, h = 0, r = 0, arrived = 0, tid = 0;
            if (swscanf_s(s + 5, L"%u %ux%u@%u arrived=%u target id=%u", &slot, &w, &h, &r, &arrived, &tid) >= 5)
            {
                Slot& sl = out[n++];
                sl = Slot();
                sl.slot = slot; sl.w = w; sl.h = h; sl.refresh = r;
                sl.arrived = (arrived != 0); sl.targetId = (UINT32)tid;
            }
        }
        line = wcstok(nullptr, L"\r\n");
    }
    *count = n;
    return true;
}

static const Slot* FindSlot(const Slot* slots, UINT count, UINT number)
{
    for (UINT i = 0; i < count; i++) { if (slots[i].slot == number) { return &slots[i]; } }
    return nullptr;
}

static const Panel* FindPhysical(const Panel* panels, UINT count, UINT32 id)
{
    for (UINT i = 0; i < count; i++) { if (!panels[i].linklock && panels[i].id == id) { return &panels[i]; } }
    return nullptr;
}

static const Panel* RowOfSlot(const Panel* panels, UINT count, int slot)
{
    for (UINT i = 0; i < count; i++) { if (SlotOfRow(panels[i]) == slot) { return &panels[i]; } }
    return nullptr;
}

struct WantEntry
{
    UINT slot = 0;
    UINT w = 0, h = 0, hz = 0;
    bool mirror = false;
    wchar_t name[24] = L"";
    wchar_t edid[MAX_PATH] = L"";
    UINT32 key = 0;
};

static bool SendSet(const WantEntry* want, int n, UINT32 skipMask, const wchar_t* why)
{
    wchar_t spec[256] = L"", mirrors[64] = L"", names[256] = L"", edids[4 * MAX_PATH] = L"";
    bool anyEdid = false, first = true;
    for (int i = 0; i < n; i++)
    {
        if (skipMask & (1u << want[i].slot)) { continue; }
        wchar_t part[64];
        StringCchPrintfW(part, ARRAYSIZE(part), L"%s%u:%ux%u@%u", first ? L"" : L",",
                         want[i].slot, want[i].w, want[i].h, want[i].hz);
        StringCchCatW(spec, ARRAYSIZE(spec), part);
        if (want[i].mirror)
        {
            StringCchPrintfW(part, ARRAYSIZE(part), L"%s%u", mirrors[0] ? L"," : L"", want[i].slot);
            StringCchCatW(mirrors, ARRAYSIZE(mirrors), part);
        }
        if (!first) { StringCchCatW(names, ARRAYSIZE(names), L","); StringCchCatW(edids, ARRAYSIZE(edids), L","); }
        StringCchCatW(names, ARRAYSIZE(names), want[i].name);
        StringCchCatW(edids, ARRAYSIZE(edids), want[i].edid);
        if (want[i].edid[0] != L'\0') { anyEdid = true; }
        first = false;
    }

    wchar_t args[2400];
    if (first)
    {
        StringCchCopyW(args, ARRAYSIZE(args), L"clear");
    }
    else
    {
        StringCchPrintfW(args, ARRAYSIZE(args), L"set %s", spec);
        if (mirrors[0] != L'\0')
        {
            StringCchCatW(args, ARRAYSIZE(args), L" --mirror-slots ");
            StringCchCatW(args, ARRAYSIZE(args), mirrors);
        }
        StringCchCatW(args, ARRAYSIZE(args), L" --name \"");
        StringCchCatW(args, ARRAYSIZE(args), names);
        StringCchCatW(args, ARRAYSIZE(args), L"\"");
        if (anyEdid)
        {
            StringCchCatW(args, ARRAYSIZE(args), L" --edid \"");
            StringCchCatW(args, ARRAYSIZE(args), edids);
            StringCchCatW(args, ARRAYSIZE(args), L"\"");
        }
    }
    wchar_t out[2048] = L"";
    int rc = 1;
    RunLkctl(args, out, ARRAYSIZE(out), &rc);
    for (wchar_t* c = out; *c; c++) { if (*c == L'\r' || *c == L'\n') { *c = L' '; } }
    Log(L"set (%s): lkctl %s -> %d  %s", why, first ? L"clear" : spec, rc, out);
    return rc == 0;
}

// Keep the standalone displays from the "Virtual displays" page in their row to the right of every
// physical panel, in the mode and at the scale that was asked for. Only touched when not already so.
// Standalone virtual displays. 0.2.4 put each one back to the right of the panels on every pass
// whenever it stood anywhere else, so a display the user dragged somewhere else in Settings > Display
// jumped back within five seconds. Now the app places a display once, when it arrives, and after that
// the position is the user's and is only remembered.
//
// A display that is on the adapter but not on the desktop was switched off by somebody else (Settings,
// or another program applying a display layout it saved earlier - seen with a Parsec session that
// started before the display was added). 0.2.5 switched it back on, up to three times; that fought the
// user and the other program, and it did not even work, so 0.2.6 leaves it off and only logs, once,
// when it went off and when it came back.
static void TendVirtual(const VirtReq* virt, int virtN)
{
    static int appliedScale[kVirtMax] = {};
    static UINT appliedW[kVirtMax] = {}, appliedH[kVirtMax] = {};
    static UINT32 memoTarget[kVirtMax] = {};
    static bool placed[kVirtMax] = {};
    static bool havePos[kVirtMax] = {};
    static long lastX[kVirtMax] = {}, lastY[kVirtMax] = {};
    static bool wasOff[kVirtMax] = {};
    if (virtN <= 0) { return; }

    Panel panels[24];
    UINT pc = ReadPanels(panels, ARRAYSIZE(panels));
    Slot slots[16];
    UINT sc = 0;
    if (!ReadSlotsOk(slots, ARRAYSIZE(slots), &sc)) { return; }

    long right = 0, top = 0;
    for (UINT j = 0; j < pc; j++)
    {
        if (panels[j].linklock) { continue; }
        if (panels[j].x + (long)panels[j].rw > right) { right = panels[j].x + (long)panels[j].rw; }
        if (panels[j].y < top) { top = panels[j].y; }
    }
    long cx = right;
    for (int j = 0; j < virtN; j++)
    {
        const Slot* s = FindSlot(slots, sc, (UINT)(kVirtSlotBase + j));
        const Panel* row = RowOfSlot(panels, pc, kVirtSlotBase + j);
        if (s == nullptr || !s->arrived) { cx += (long)virt[j].w; continue; }
        if (row == nullptr)
        {
            // On the adapter but not on the desktop: switched off by somebody else. Left as it is.
            if (!wasOff[j] && placed[j])
            {
                Log(L"virtual display slot %u t=%u is no longer on the desktop (switched off outside LinkLock; "
                    L"left off - Settings > Display can extend to it again)", kVirtSlotBase + j, s->targetId);
            }
            if (placed[j]) { wasOff[j] = true; }
            cx += (long)virt[j].w;
            continue;
        }
        if (wasOff[j])
        {
            Log(L"virtual display slot %u t=%u is on the desktop again at (%ld,%ld)", kVirtSlotBase + j, row->id,
                row->x, row->y);
            wasOff[j] = false;
        }

        if (memoTarget[j] != row->id)
        {
            memoTarget[j] = row->id;
            appliedW[j] = appliedH[j] = 0;
            appliedScale[j] = 0;
            placed[j] = false;
        }
        if (!placed[j])
        {
            // Once, on arrival: next to the panels, unless it already stood somewhere this session.
            long ax = havePos[j] ? lastX[j] : cx, ay = havePos[j] ? lastY[j] : top;
            if (row->x != ax || row->y != ay)
            {
                wchar_t args[128];
                StringCchPrintfW(args, ARRAYSIZE(args), L"display place %u %ld %ld", row->id, ax, ay);
                int rc = 1;
                RunLkctl(args, nullptr, 0, &rc);
                Log(L"virtual display slot %u t=%u arrived -> (%ld,%ld): place -> %d", kVirtSlotBase + j, row->id,
                    ax, ay, rc);
            }
            placed[j] = true;
        }
        else
        {
            // Wherever the user (or Windows) put it is where it belongs from now on.
            lastX[j] = row->x;
            lastY[j] = row->y;
            havePos[j] = true;
        }
        if ((row->w != virt[j].w || row->h != virt[j].h) && (appliedW[j] != virt[j].w || appliedH[j] != virt[j].h))
        {
            wchar_t args[128];
            StringCchPrintfW(args, ARRAYSIZE(args), L"display mode %u %ux%u@%u", row->id, virt[j].w, virt[j].h,
                             virt[j].refresh);
            int rc = 1;
            RunLkctl(args, nullptr, 0, &rc);
            Log(L"virtual display slot %u t=%u: %ux%u -> %ux%u@%u: mode -> %d", kVirtSlotBase + j, row->id,
                row->w, row->h, virt[j].w, virt[j].h, virt[j].refresh, rc);
            if (rc == 0) { appliedW[j] = virt[j].w; appliedH[j] = virt[j].h; appliedScale[j] = 0; }
        }
        if (virt[j].scale >= 100 && appliedScale[j] != virt[j].scale &&
            SetDisplayScale(row->id, virt[j].scale))
        {
            appliedScale[j] = virt[j].scale;
        }
        cx += (long)virt[j].w;
    }
}

static void PostTip(bool changed);

// Windows, not the app, decides which LinkLock display it pairs with which panel when a display
// arrives: it replays its own display database, and with two panels of the same size it can pair
// them crosswise (0.2.2, 13:00:17 in the report: LinkLock 1 rode the right Samsung and LinkLock 2 the
// left one). Both panels were protected, but the engine insisted on its own slot for each, called it
// a refusal three times and removed both displays - so the cable pull a minute later found nothing to
// hold the area. A pair Windows made is as good as one the app asked for, and fighting it only moves
// windows: the slot follows the pair. Only the owner changes hands; the slot keeps its mode, size and
// EDID, so nothing has to be re-created. Engine thread only.
static int MirrorSlotOfPanel(const Panel* panels, UINT pc, const Panel& p, int prefer)
{
    int got = -1;
    for (UINT k = 0; k < pc; k++)
    {
        if (!MirroredWith(panels[k], p)) { continue; }
        const int ss = SlotOfRow(panels[k]);
        if (ss < 0 || ss >= kVirtSlotBase) { continue; }
        if (ss == prefer) { return ss; }
        if (got < 0) { got = ss; }
    }
    return got;
}

static bool AdoptPairs(const Panel* panels, UINT pc, const UINT32* linked, int linkedCount)
{
    bool changed = false;
    for (int i = 0; i < linkedCount; i++)
    {
        const UINT32 id = linked[i];
        const Panel* p = FindPhysical(panels, pc, id);
        if (p == nullptr || p->w == 0) { continue; }
        const int s = MemSlotOf(id);
        const int got = MirrorSlotOfPanel(panels, pc, *p, s);
        if (got < 0 || got == s) { continue; }
        SlotMem& a = gMem[got];
        if (a.w != 0 && (a.w != p->w || a.h != p->h)) { continue; }   // a clone is one size; be sure
        const UINT32 prev = a.panel;
        wchar_t prevName[64];
        StringCchCopyW(prevName, ARRAYSIZE(prevName), a.name);
        const ULONGLONG prevUsed = a.used;
        if (s < 0) { Log(L"engine: %s (t=%u) is already mirrored with LinkLock %d - that is its slot now", p->name, id, got + 1); }
        else
        {
            Log(L"engine: Windows paired %s (t=%u) with LinkLock %d instead of LinkLock %d - the slot follows "
                L"the pair", p->name, id, got + 1, s + 1);
        }
        if (s >= 0)
        {
            // The two swap owners (or the old slot becomes free when the adopted one had nobody).
            gMem[s].panel = prev;
            StringCchCopyW(gMem[s].name, ARRAYSIZE(gMem[s].name), prev != 0 ? prevName : L"");
            gMem[s].used = prev != 0 ? prevUsed : 0;
        }
        a.panel = id;
        StringCchCopyW(a.name, ARRAYSIZE(a.name), p->name);
        a.used = NowSeconds();
        ResetTry(id);
        if (prev != 0) { ResetTry(prev); }
        changed = true;
    }
    return changed;
}

// ------------------------------------------------ who a linked panel is (0.2.9)
//
// Everything above names a panel by its target id, which is a connector on a GPU: after the GPU was
// changed on 2026-12-07 the Samsungs went from 37125/37123 to 33027/33029, and LinkLock had two links
// to panels that no longer existed and two strangers on the desk. The ids stay the working names, but
// the app now also remembers WHO was on each linked id (Panel::mon, kept in lktray.ini [monitors]) and
// moves its records when that monitor turns up under another id. All moves are made at once, because
// monitors can trade places: 33027 has been either Samsung on this machine.
//
// Careful on purpose, because a wrong move puts a LinkLock on a screen nobody asked for:
//  - only monitors with a serial of their own have a Panel::mon; the others go by connector as before;
//  - a monitor seen on two ids at once (two cables, or two units sharing a serial) is a "twin" and is
//    never moved again;
//  - when a linked id now carries a different monitor and the linked one is nowhere to be seen, the
//    record is parked under an id no connector can have, so the newcomer does not inherit the link.
struct Known
{
    UINT32 id = 0;
    wchar_t mon[40] = L"";
};
static Known gKnown[20];
static int gKnownCount = 0;
static wchar_t gTwins[512] = L"";             // ";SAM:X;SAM:Y;"
static bool gPruneOnce = false;               // the settings are from before 0.2.9 (no [monitors] yet)

static Known* KnownFor(UINT32 id)
{
    for (int i = 0; i < gKnownCount; i++) { if (gKnown[i].id == id) { return &gKnown[i]; } }
    return nullptr;
}

static bool IsTwin(const wchar_t* mon)
{
    wchar_t k[44];
    StringCchPrintfW(k, ARRAYSIZE(k), L";%s;", mon);
    return wcsstr(gTwins, k) != nullptr;
}

static UINT32 ParkedId(const wchar_t* mon)
{
    UINT32 h = 2166136261u;
    for (const wchar_t* c = mon; *c; c++) { h = (h ^ (UINT32)*c) * 16777619u; }
    return 0xFE000000u | (h & 0x00FFFFFFu);
}

static void SaveKnown(void)
{
    if (g_view) { return; }
    WritePrivateProfileStringW(L"monitors", nullptr, nullptr, g_ini);
    WritePrivateProfileStringW(L"monitors", L"format", L"1", g_ini);
    for (int i = 0; i < gKnownCount; i++)
    {
        wchar_t key[16];
        StringCchPrintfW(key, ARRAYSIZE(key), L"%u", gKnown[i].id);
        WritePrivateProfileStringW(L"monitors", key, gKnown[i].mon, g_ini);
    }
    // (an empty value would delete the key, and a missing key reads back as "no twins")
    if (gTwins[0] != L'\0') { WritePrivateProfileStringW(L"monitors", L"twins", gTwins, g_ini); }
}

static void LoadKnown(void)
{
    gKnownCount = 0;
    gPruneOnce = (GetPrivateProfileIntW(L"monitors", L"format", 0, g_ini) == 0);
    GetPrivateProfileStringW(L"monitors", L"twins", L"", gTwins, ARRAYSIZE(gTwins), g_ini);
    wchar_t keys[1024] = L"";
    GetPrivateProfileStringW(L"monitors", nullptr, L"", keys, ARRAYSIZE(keys), g_ini);
    for (const wchar_t* k = keys; *k != L'\0' && gKnownCount < (int)ARRAYSIZE(gKnown); k += wcslen(k) + 1)
    {
        const UINT32 id = (UINT32)wcstoul(k, nullptr, 10);
        if (id == 0) { continue; }
        Known& n = gKnown[gKnownCount];
        n = Known();
        n.id = id;
        GetPrivateProfileStringW(L"monitors", k, L"", n.mon, ARRAYSIZE(n.mon), g_ini);
        if (n.mon[0] != L'\0') { gKnownCount++; }
    }
}

// Bring the records in line with the monitors that are here. Engine thread only; returns true when a
// link or a slot changed its panel id.
static bool FollowMonitors(const Panel* panels, UINT pc)
{
    bool dirty = false;

    // Two ids with one identity at the same moment: a twin from now on.
    for (UINT i = 0; i < pc; i++)
    {
        if (panels[i].linklock || panels[i].id == 0 || panels[i].mon[0] == L'\0' || IsTwin(panels[i].mon)) { continue; }
        for (UINT k = i + 1; k < pc; k++)
        {
            if (panels[k].linklock || panels[k].id == 0 || panels[k].id == panels[i].id ||
                wcscmp(panels[k].mon, panels[i].mon) != 0)
            {
                continue;
            }
            if (gTwins[0] == L'\0') { StringCchCopyW(gTwins, ARRAYSIZE(gTwins), L";"); }
            StringCchCatW(gTwins, ARRAYSIZE(gTwins), panels[i].mon);
            StringCchCatW(gTwins, ARRAYSIZE(gTwins), L";");
            Log(L"monitors: %s is connected twice (t=%u and t=%u) - it goes by its connector", panels[i].mon,
                panels[i].id, panels[k].id);
            dirty = true;
            break;
        }
    }

    // Where does each known monitor sit now?
    UINT32 from[20], to[20];
    int n = 0;
    for (int i = 0; i < gKnownCount; i++)
    {
        const Known& kn = gKnown[i];
        const Panel* here = FindPhysical(panels, pc, kn.id);
        if (IsTwin(kn.mon) || (here != nullptr && (here->mon[0] == L'\0' || wcscmp(here->mon, kn.mon) == 0)))
        {
            continue;
        }
        UINT32 target = 0;
        for (UINT k = 0; k < pc; k++)
        {
            if (!panels[k].linklock && panels[k].id != 0 && wcscmp(panels[k].mon, kn.mon) == 0) { target = panels[k].id; }
        }
        if (target == 0)
        {
            if (here == nullptr) { continue; }          // simply away
            // Surely another unit: both show a serial text, or the maker differs. Anything less can be
            // the same monitor describing itself differently on another input, and keeps its link.
            const bool bothText = (wcschr(here->mon, L':') != nullptr && wcschr(kn.mon, L':') != nullptr);
            if (!bothText && wcsncmp(here->mon, kn.mon, 3) == 0) { continue; }
            target = ParkedId(kn.mon);
        }
        Log(target >= 0xFE000000u ? L"monitors: t=%u is another monitor now; the link of %s waits for it (as t=%u)"
                                  : L"monitors: t=%u was %s, which is on t=%u now - its LinkLock moves with it",
            kn.id, kn.mon, target);
        from[n] = kn.id; to[n] = target; n++;
    }

    bool moved = false;
    if (n > 0)
    {
        auto map = [&](UINT32 id) { for (int i = 0; i < n; i++) { if (from[i] == id) { return to[i]; } } return id; };

        EnterCriticalSection(&gState);
        int c = 0;
        for (int i = 0; i < g_set.linkedCount; i++)
        {
            const UINT32 id = map(g_set.linked[i]);
            if (!IsLinkedIn(g_set.linked, c, id)) { g_set.linked[c++] = id; }
        }
        g_set.linkedCount = c;
        gTryCount = 0;                                  // attempts belonged to the old ids
        LeaveCriticalSection(&gState);

        for (int s = 0; s < kVirtSlotBase; s++) { if (gMem[s].panel != 0) { gMem[s].panel = map(gMem[s].panel); } }
        // The same monitor can have been linked under both ids: the slot used last is its slot.
        for (int s = 0; s < kVirtSlotBase; s++)
        {
            for (int q = s + 1; q < kVirtSlotBase; q++)
            {
                if (gMem[s].panel == 0 || gMem[s].panel != gMem[q].panel) { continue; }
                gMem[gMem[s].used >= gMem[q].used ? q : s] = SlotMem();
            }
        }
        for (int i = 0; i < gKnownCount; i++) { gKnown[i].id = map(gKnown[i].id); }
        moved = true;
    }

    // A link without a slot whose panel is not here and was never identified is a leftover of an older
    // version (a port of a GPU that is gone). It can do nothing but make the tooltip say "2 of 4".
    // Looked for once, when the settings come from before 0.2.9.
    const bool prune = gPruneOnce;
    if (gPruneOnce) { gPruneOnce = false; dirty = true; }
    EnterCriticalSection(&gState);
    int c = 0;
    for (int i = 0; i < g_set.linkedCount; i++)
    {
        const UINT32 id = g_set.linked[i];
        if (prune && MemSlotOf(id) < 0 && KnownFor(id) == nullptr && FindPhysical(panels, pc, id) == nullptr)
        {
            Log(L"monitors: dropped the link to t=%u - no such display, no slot and no identity", id);
            moved = true;
            continue;
        }
        g_set.linked[c++] = id;
    }
    g_set.linkedCount = c;
    UINT32 linked[16];
    memcpy(linked, g_set.linked, sizeof(linked));
    LeaveCriticalSection(&gState);

    // Remember who is on every linked id and every slot's id; forget the rest.
    Known next[20];
    int nn = 0;
    auto keep = [&](UINT32 id)
    {
        if (id == 0 || nn >= (int)ARRAYSIZE(next)) { return; }
        for (int i = 0; i < nn; i++) { if (next[i].id == id) { return; } }
        const Panel* p = FindPhysical(panels, pc, id);
        const Known* k = KnownFor(id);
        const wchar_t* mon = (p != nullptr && p->mon[0] != L'\0') ? p->mon : (k != nullptr ? k->mon : L"");
        if (mon[0] == L'\0') { return; }
        next[nn].id = id;
        StringCchCopyW(next[nn].mon, ARRAYSIZE(next[nn].mon), mon);
        nn++;
    };
    for (int i = 0; i < c; i++) { keep(linked[i]); }
    for (int s = 0; s < kVirtSlotBase; s++) { keep(gMem[s].panel); }
    if (nn != gKnownCount) { dirty = true; }
    for (int i = 0; i < nn && !dirty; i++)
    {
        dirty = (next[i].id != gKnown[i].id || wcscmp(next[i].mon, gKnown[i].mon) != 0);
    }
    for (int i = 0; i < nn; i++) { gKnown[i] = next[i]; }
    gKnownCount = nn;

    if (moved) { SaveSettings(); SaveMemory(); }
    if (moved || dirty) { SaveKnown(); }
    return moved;
}

// Does the adapter answer? Written by the engine, read by the window, which says so instead of letting
// a click look ignored (2026-12-08 07:32: "Turn LinkLock on" while the driver was restarting).
static volatile bool gAdapterDown = false;
bool LinkLockDriverDown(void) { return gAdapterDown; }

// ------------------------------------------------ the layout keeper (0.2.7)
//
// Windows keeps one layout per set of connected monitors and builds a default for a set it has not
// seen: switching a linked panel off then dissolved the OTHER LinkLock pair, moved the TV and switched
// the PVM the user had turned off back on (2026-12-04 19:32), and every clone request after that was
// made inside the broken layout. `lkctl display layout tend` remembers the settled layout per set and,
// when the set changes, puts back the remembered one - or the previous one minus the panels that left,
// when each of those was mirrored by a display that stayed - saved to Windows' own database so the
// next time Windows replays it itself. See tools\lk_layout_core.h.
//
// The app decides WHEN: the current layout is recorded only after a pass in which nothing changed and
// not within 20 s of the keeper's own apply (Windows can re-lay the desktop once more right after a
// plug; in that window the keeper puts its layout back, at most twice, instead of learning Windows').
static UINT32 gLayoutKey = 0;               // the connected set seen at the last pass (0 = none yet)
static ULONGLONG gLayoutAppliedAt = 0;      // tick of the keeper's last apply
static int gLayoutEnforced = 0;             // re-applies since that apply
static int gLayoutFailed = 0;               // refused applies in a row for the change being handled
static bool gLayoutHalf = false;            // the last look found a display without a monitor
static bool gLastPassQuiet = false;         // the previous pass changed nothing

static void LayoutDir(wchar_t* out, size_t chars)
{
    StringCchPrintfW(out, chars, L"%s\\layouts", g_dataDir);
}

// Layout files are only good for one boot (adapter LUIDs, tagged target ids): start empty.
static void ForgetLayouts(void)
{
    wchar_t dir[MAX_PATH], pat[MAX_PATH], f[MAX_PATH];
    LayoutDir(dir, ARRAYSIZE(dir));
    StringCchPrintfW(pat, ARRAYSIZE(pat), L"%s\\*.lay", dir);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) { return; }
    do
    {
        StringCchPrintfW(f, ARRAYSIZE(f), L"%s\\%s", dir, fd.cFileName);
        DeleteFileW(f);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

// Returns true when the keeper changed the desktop, or is not done with it.
static bool TendLayout(void)
{
    const ULONGLONG now = GetTickCount64();
    const bool recent = (gLayoutAppliedAt != 0 && now - gLayoutAppliedAt < 20000);
    const bool record = gLastPassQuiet && !recent;
    const bool enforce = recent && gLayoutEnforced < 2;

    wchar_t dir[MAX_PATH], prev[16], args[MAX_PATH + 96];
    LayoutDir(dir, ARRAYSIZE(dir));
    if (gLayoutKey != 0) { StringCchPrintfW(prev, ARRAYSIZE(prev), L"%08X", gLayoutKey); }
    else { StringCchCopyW(prev, ARRAYSIZE(prev), L"-"); }
    StringCchPrintfW(args, ARRAYSIZE(args), L"display layout tend \"%s\" %s%s%s", dir, prev,
                     record ? L" --record" : L"", enforce ? L" --enforce" : L"");
    wchar_t out[8192] = L"";
    int rc = 1;
    if (!RunLkctl(args, out, ARRAYSIZE(out), &rc)) { return false; }

    const wchar_t* k = wcsstr(out, L"key=");
    if (k == nullptr) { return false; }
    const UINT32 key = (UINT32)wcstoul(k + 4, nullptr, 16);
    gLayoutHalf = (key == 0);
    if (gLayoutHalf) { return false; }  // a desktop in the middle of a change: look again next pass
    const bool failed = (wcsstr(k, L" failed") != nullptr);
    const bool setChanged = (gLayoutKey != 0 && key != gLayoutKey);
    const bool applied = (wcsstr(k, L" applied") != nullptr || wcsstr(k, L" derived") != nullptr);
    const bool quietLine = (wcsstr(k, L" same") != nullptr) && !setChanged;
    // Refused: Windows was still moving (2026-12-08 07:31:42, validate -> 87 while the adapter went
    // down; the same layout was accepted later). The old set is kept as the previous one, so the next
    // two passes try again before Windows' layout is accepted and remembered.
    const bool again = failed && setChanged && ++gLayoutFailed < 3;
    if (!again) { gLayoutKey = key; gLayoutFailed = 0; }

    if (applied)
    {
        if (enforce && !setChanged) { gLayoutEnforced++; }
        else { gLayoutEnforced = 0; }
        gLayoutAppliedAt = now;
    }
    if (!quietLine)
    {
        for (wchar_t* c = out; *c; c++) { if (*c == L'\r') { *c = L' '; } if (*c == L'\n') { *c = L'|'; } }
        Log(L"layout: %s%s", out, again ? L" - trying again" : L"");
    }
    return applied || again;
}

// One pass of the engine. Runs on the engine thread only.
static void Reconcile(const wchar_t* why)
{
    bool anyChange = false;
    {
        EnterCriticalSection(&gState);
        const bool on = g_set.enabled && !gQuit;
        LeaveCriticalSection(&gState);
        if (on && TendLayout()) { anyChange = true; }
    }
    for (int round = 0; round < 3; round++)
    {
        // What is wanted, copied once so the window can change it while this pass runs.
        EnterCriticalSection(&gState);
        const bool enabled = g_set.enabled && !gQuit;
        UINT32 linked[16];
        int linkedCount = g_set.linkedCount;
        memcpy(linked, g_set.linked, sizeof(linked));
        VirtReq virt[kVirtMax];
        int virtN = g_set.virtCount;
        memcpy(virt, g_set.virt, sizeof(virt));
        LeaveCriticalSection(&gState);

        Panel panels[24];
        UINT pc = ReadPanels(panels, ARRAYSIZE(panels));
        Slot slots[16];
        UINT sc = 0;
        if (!ReadSlotsOk(slots, ARRAYSIZE(slots), &sc))
        {
            gLastPassQuiet = false;     // a desktop without its LinkLock displays is nothing to remember
            if (!gAdapterDown)
            {
                Log(L"engine: the LinkLock adapter does not answer (lkctl query) - waiting for the driver");
                gAdapterDown = true;
                PostTip(true);
            }
            return;
        }
        if (gAdapterDown)
        {
            Log(L"engine: the LinkLock adapter answers again");
            gAdapterDown = false;
            anyChange = true;
        }
        if (pc == 0) { return; }        // a display query during logon can come back empty
        if (enabled && FollowMonitors(panels, pc))
        {
            anyChange = true;
            EnterCriticalSection(&gState);
            linkedCount = g_set.linkedCount;
            memcpy(linked, g_set.linked, sizeof(linked));
            LeaveCriticalSection(&gState);
        }
        if (enabled && AdoptPairs(panels, pc, linked, linkedCount)) { SaveMemory(); }

        // ---- 1. the wanted set
        WantEntry want[16];
        int n = 0;
        UINT32 recreate = 0;
        bool memChanged = false;
        if (enabled)
        {
            for (int i = 0; i < linkedCount && n < kVirtSlotBase; i++)
            {
                const UINT32 id = linked[i];
                const Panel* p = FindPhysical(panels, pc, id);
                EnterCriticalSection(&gState);
                CloneTry* t = TryFor(id);
                const bool gaveUp = (t != nullptr && t->gaveUp);
                LeaveCriticalSection(&gState);
                if (gaveUp) { continue; }

                int s = MemSlotOf(id);
                if (p != nullptr && p->w != 0)
                {
                    if (s < 0)
                    {
                        s = AssignSlot(id, linked, linkedCount, &recreate);
                        if (s < 0) { Log(L"engine: no free LinkLock slot for %s (t=%u)", p->name, id); continue; }
                        memChanged = true;
                    }
                    SlotMem& m = gMem[s];
                    if (m.w != p->w || m.h != p->h || m.hz != p->refresh || m.cmW == 0)
                    {
                        if (m.w != 0) { Log(L"engine: %s (t=%u) now runs %ux%u@%u", p->name, id, p->w, p->h, p->refresh); }
                        m.w = p->w; m.h = p->h; m.hz = p->refresh;
                        if (m.cmW == 0) { PanelSizeCm(*p, &m.cmW, &m.cmH); }
                        memChanged = true;
                    }
                    if (wcscmp(m.name, p->name) != 0) { StringCchCopyW(m.name, ARRAYSIZE(m.name), p->name); memChanged = true; }
                    ULONGLONG now = NowSeconds();
                    if (now > m.used + 3600) { m.used = now; memChanged = true; }
                }
                else
                {
                    // The panel is not on the desktop (asleep, switched off, cable out). Its display
                    // stays if it is there - holding that desktop area is the whole point - but a
                    // display is not created for a panel that is not there.
                    if (s < 0) { continue; }
                    const Slot* live = FindSlot(slots, sc, (UINT)s);
                    if (live == nullptr) { continue; }
                }

                const SlotMem& m = gMem[s];
                WantEntry& e = want[n++];
                e.slot = (UINT)s;
                e.w = m.w; e.h = m.h; e.hz = m.hz ? m.hz : 60;
                e.mirror = true;
                StringCchPrintfW(e.name, ARRAYSIZE(e.name), L"LinkLock %d", s + 1);
                PrepareIdentity(e.slot, m.ident, e.w, e.h, e.hz, m.cmW, m.cmH, m.noEdid, e.name, e.edid,
                                ARRAYSIZE(e.edid), &e.key);
            }
            for (int j = 0; j < virtN && n < 16; j++)
            {
                WantEntry& e = want[n++];
                e.slot = (UINT)(kVirtSlotBase + j);
                e.w = virt[j].w; e.h = virt[j].h; e.hz = virt[j].refresh ? virt[j].refresh : 60;
                StringCchPrintfW(e.name, ARRAYSIZE(e.name), L"LinkLock V%d", j + 1);
                // A standalone display has no panel to copy a size from: 96 pixels per inch, which is
                // what makes Windows recommend 100 % - the page sets the scale it was asked for.
                UINT cmW = (e.w * 254u) / 9600u, cmH = (e.h * 254u) / 9600u;
                PrepareIdentity(e.slot, 0, e.w, e.h, e.hz, cmW, cmH, gVirtNoEdid[j], e.name, e.edid, ARRAYSIZE(e.edid), &e.key);
            }
        }
        if (memChanged) { SaveMemory(); }

        // ---- 2. bring the adapter to exactly that set
        bool differs = false;
        UINT32 present = 0;
        for (UINT i = 0; i < sc; i++) { present |= (1u << slots[i].slot); }
        for (int i = 0; i < n; i++)
        {
            const Slot* s = FindSlot(slots, sc, want[i].slot);
            if (s == nullptr) { differs = true; continue; }
            const bool sameMode = (s->w == want[i].w && s->h == want[i].h && s->refresh == want[i].hz);
            const UINT32 had = gLiveKey[want[i].slot];
            if (!sameMode || (had != 0 && had != want[i].key)) { recreate |= (1u << want[i].slot); differs = true; }
        }
        for (UINT i = 0; i < sc; i++)
        {
            bool wanted = false;
            for (int k = 0; k < n; k++) { if (want[k].slot == slots[i].slot) { wanted = true; break; } }
            if (!wanted) { differs = true; }
        }
        recreate &= present;

        bool changed = false;
        if (differs)
        {
            if (recreate != 0)
            {
                // A live monitor keeps the identity it arrived with, so a slot whose mode or EDID has
                // to change leaves first and comes back in the second call.
                SendSet(want, n, recreate, L"take out what has to be re-made");
                for (int s = 0; s < 16; s++) { if (recreate & (1u << s)) { gLiveKey[s] = 0; } }
                Sleep(1000);
            }
            SendSet(want, n, 0, why);
            for (int i = 0; i < n; i++) { gLiveKey[want[i].slot] = want[i].key; }
            changed = true;

            // Wait for the monitors to arrive (the driver answers before the OS has modelled them).
            UINT32 missing = 0;
            for (int tries = 0; tries < 40; tries++)
            {
                Sleep(250);
                if (!ReadSlotsOk(slots, ARRAYSIZE(slots), &sc)) { continue; }
                missing = 0;
                for (int i = 0; i < n; i++)
                {
                    const Slot* s = FindSlot(slots, sc, want[i].slot);
                    if (s == nullptr || !s->arrived) { missing |= (1u << want[i].slot); }
                }
                if (missing == 0) { break; }
            }
            if (missing != 0)
            {
                bool retry = false;
                for (int i = 0; i < n; i++)
                {
                    if (!(missing & (1u << want[i].slot))) { continue; }
                    Log(L"engine: slot %u (%s) did not arrive", want[i].slot, want[i].name);
                    if (want[i].edid[0] == L'\0') { continue; }
                    // Fall back to the EDID-less monitor 0.2.1 proved, and remember that this slot
                    // needs it.
                    if (want[i].slot < (UINT)kVirtSlotBase) { gMem[want[i].slot].noEdid = true; }
                    else { gVirtNoEdid[want[i].slot - kVirtSlotBase] = true; }
                    Log(L"engine: slot %u will arrive without its generated EDID from now on", want[i].slot);
                    retry = true;
                }
                if (retry) { SaveMemory(); continue; }    // next round makes it again, without
            }
            DoSync(why);
        }

        // ---- 3. pair each linked panel with its slot's display
        bool again = false;
        if (enabled)
        {
            if (changed) { pc = ReadPanels(panels, ARRAYSIZE(panels)); }
            for (int i = 0; i < linkedCount; i++)
            {
                const UINT32 id = linked[i];
                const int s = MemSlotOf(id);
                if (s < 0) { continue; }
                const Panel* p = FindPhysical(panels, pc, id);
                if (p == nullptr) { continue; }
                EnterCriticalSection(&gState);
                CloneTry* t = TryFor(id);
                CloneTry copy = (t != nullptr) ? *t : CloneTry();
                LeaveCriticalSection(&gState);
                if (copy.gaveUp) { continue; }

                const Panel* row = RowOfSlot(panels, pc, s);
                if (row == nullptr && FindSlot(slots, sc, (UINT)s) != nullptr)
                {
                    // Arrived on the adapter, not yet a path on the desktop: give Windows a moment.
                    for (int tries = 0; tries < 12 && row == nullptr; tries++)
                    {
                        Sleep(500);
                        pc = ReadPanels(panels, ARRAYSIZE(panels));
                        p = FindPhysical(panels, pc, id);
                        row = RowOfSlot(panels, pc, s);
                    }
                    if (p == nullptr) { continue; }
                }
                if (row == nullptr) { continue; }
                if (MirroredWith(*row, *p))
                {
                    if (copy.fails != 0)
                    {
                        EnterCriticalSection(&gState);
                        if (t != nullptr) { t->fails = 0; t->next = 0; }
                        LeaveCriticalSection(&gState);
                    }
                    continue;
                }
                if (MirrorSlotOfPanel(panels, pc, *p, s) >= 0)
                {
                    // Paired with another LinkLock display: the next round adopts it (AdoptPairs).
                    again = true;
                    continue;
                }
                // The slot's display already rides another screen. If LinkLock is on for that one, the
                // next round's AdoptPairs hands the slot over; if it is not, Windows replayed a pairing
                // from its database that nobody asked for, and no clone request can take a display out
                // of a pair. The slot is made again under a new identity, which arrives unpaired.
                const Panel* stranger = nullptr;
                for (UINT k = 0; k < pc && stranger == nullptr; k++)
                {
                    if (panels[k].id != p->id && MirroredWith(*row, panels[k])) { stranger = &panels[k]; }
                }
                if (stranger != nullptr)
                {
                    if (IsLinkedIn(linked, linkedCount, stranger->id)) { again = true; continue; }
                    EnterCriticalSection(&gState);
                    int tries = 0;
                    if (t != nullptr)
                    {
                        tries = ++t->fails;
                        if (tries > 3) { t->gaveUp = true; }
                    }
                    LeaveCriticalSection(&gState);
                    if (tries > 3)
                    {
                        Log(L"engine: LinkLock %d keeps arriving paired with %s (t=%u) instead of %s - it is "
                            L"taken out until LinkLock is turned on again", s + 1, stranger->name, stranger->id,
                            p->name);
                    }
                    else
                    {
                        gMem[s].ident = MakeIdent(id);
                        SaveMemory();
                        Log(L"engine: Windows paired LinkLock %d with %s (t=%u), which LinkLock is not on for - "
                            L"it is made again under a new identity (%08X) to be paired with %s", s + 1,
                            stranger->name, stranger->id, gMem[s].ident, p->name);
                    }
                    again = true;
                    changed = true;
                    continue;
                }
                if (GetTickCount64() < copy.next) { continue; }

                wchar_t args[96];
                StringCchPrintfW(args, ARRAYSIZE(args), L"display clone %u %u", p->id, row->id);
                wchar_t out[4096] = L"";
                int rc = 1;
                RunLkctl(args, out, ARRAYSIZE(out), &rc);
                // The last line lk_clone prints is the verdict; the whole transcript goes to the log.
                for (wchar_t* c = out; *c; c++) { if (*c == L'\r') { *c = L' '; } if (*c == L'\n') { *c = L'|'; } }
                Log(L"clone %s (t=%u) with LinkLock %d (t=%u) -> %d  %s", p->name, p->id, s + 1, row->id, rc, out);

                Panel check[24];
                UINT cc = ReadPanels(check, ARRAYSIZE(check));
                const Panel* p2 = FindPhysical(check, cc, id);
                const Panel* r2 = RowOfSlot(check, cc, s);
                const bool paired = (p2 != nullptr && r2 != nullptr && MirroredWith(*r2, *p2));
                // Any LinkLock pair on the panel counts: a crosswise one is adopted next round and is
                // never a reason to take displays away.
                const bool pairedOther = (!paired && p2 != nullptr && MirrorSlotOfPanel(check, cc, *p2, s) >= 0);
                // Nor is a slot whose display already mirrors some other screen: removing it would
                // drop that screen's protection.
                bool rowBusy = false;
                for (UINT k = 0; r2 != nullptr && k < cc && !rowBusy; k++)
                {
                    rowBusy = MirroredWith(*r2, check[k]) && IsLinkedIn(linked, linkedCount, check[k].id);
                }
                EnterCriticalSection(&gState);
                if (t != nullptr)
                {
                    if (paired || pairedOther) { t->fails = 0; t->next = 0; }
                    else
                    {
                        t->fails++;
                        t->next = GetTickCount64() + (5000ull << (t->fails < 4 ? t->fails : 4));
                        if (t->fails >= 3 && !rowBusy)
                        {
                            t->gaveUp = true;
                            again = true;
                        }
                    }
                }
                LeaveCriticalSection(&gState);
                if (pairedOther) { again = true; }
                if (paired) { Log(L"LinkLock %d is mirrored with %s", s + 1, p->name); }
                else if (t != nullptr && t->gaveUp)
                {
                    Log(L"engine: Windows refused to pair %s three times - its LinkLock display is taken "
                        L"out until LinkLock is turned on for it again", p->name);
                }
                changed = true;
            }
        }

        if (enabled) { TendVirtual(virt, virtN); }
        if (changed) { anyChange = true; }
        if (!again) { break; }
    }
    gLastPassQuiet = !anyChange && !gLayoutHalf;
    PostTip(anyChange);
}

// ------------------------------------------------ the engine thread

#pragma warning(push)
#pragma warning(disable : 4702)
static DWORD WINAPI EngineThread(LPVOID)
{
    // Give the shell a moment: a display query during logon can come back empty.
    Sleep(2000);
    for (;;)
    {
        LONG seq = gReqSeq;
        if (gQuit)
        {
            int rc = 1;
            RunLkctl(L"clear", nullptr, 0, &rc);
            Log(L"exit: every LinkLock display removed (the requests stay for the next start) -> %d", rc);
            InterlockedExchange(&gDoneSeq, seq);
            SetEvent(gDone);
            return 0;
        }
        Reconcile(L"engine");
        InterlockedExchange(&gDoneSeq, seq);
        SetEvent(gDone);
        WaitForSingleObject(gWake, 5000);
    }
    return 0;
}
#pragma warning(pop)

// Ask the engine for a pass and wait for it, keeping this (the window) thread's messages moving: a
// SetDisplayConfig call in lkctl broadcasts WM_DISPLAYCHANGE, and a window thread stuck in a wait
// would stall that broadcast.
static void RunPass(void)
{
    if (g_view || gWorker == nullptr) { return; }
    LONG want = InterlockedIncrement(&gReqSeq);
    SetEvent(gWake);
    if (GetCurrentThreadId() == gWorkerTid) { return; }
    ULONGLONG until = GetTickCount64() + 90000;
    while (gDoneSeq < want && GetTickCount64() < until)
    {
        DWORD r = MsgWaitForMultipleObjects(1, &gDone, FALSE, 200, QS_ALLINPUT);
        if (r == WAIT_OBJECT_0 + 1)
        {
            MSG m;
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE))
            {
                if (m.message == WM_QUIT) { PostQuitMessage((int)m.wParam); return; }
                TranslateMessage(&m);
                DispatchMessageW(&m);
            }
        }
    }
}

void EnsureMirrors(void) { RunPass(); }

// The window asks the engine to look again (after a display was added or removed by hand).
void Rebaseline(void)
{
    if (gWake != nullptr) { SetEvent(gWake); }
}

// ------------------------------------------------ what the window calls

bool LinkLockRequested(UINT32 id)
{
    EnterCriticalSection(&gState);
    bool on = IsLinkedIn(g_set.linked, g_set.linkedCount, id);
    LeaveCriticalSection(&gState);
    return on;
}

// On when the panel shares its desktop surface with its LinkLock display, or - while the panel is
// away - when its slot's display is on the desktop holding the panel's area.
bool LinkLockLive(const Panel* panels, UINT count, UINT32 id)
{
    const Panel* p = FindPhysical(panels, count, id);
    if (p != nullptr)
    {
        for (UINT i = 0; i < count; i++) { if (MirroredWith(panels[i], *p)) { return true; } }
        return false;
    }
    int s = MemSlotOf(id);
    return s >= 0 && RowOfSlot(panels, count, s) != nullptr;
}

static void SetLinked(UINT32 id, bool on)
{
    EnterCriticalSection(&gState);
    int k = 0;
    for (int i = 0; i < g_set.linkedCount; i++)
    {
        if (g_set.linked[i] != id) { g_set.linked[k++] = g_set.linked[i]; }
    }
    g_set.linkedCount = k;
    if (on && g_set.linkedCount < (int)ARRAYSIZE(g_set.linked)) { g_set.linked[g_set.linkedCount++] = id; }
    // `no_link` and `link_all_displays` belong to the 0.1 model; 0.2.2 links only what is named.
    g_set.noLinkCount = 0;
    g_set.linkAllDisplay = 0;
    LeaveCriticalSection(&gState);
    SaveSettings();
}

void LinkLockPanel(const Panel& p)
{
    if (p.linklock || g_view) { return; }
    Log(L"LinkLock on for %s (t=%u, %ux%u at %ld,%ld)", p.name, p.id, p.w, p.h, p.x, p.y);
    SetLinked(p.id, true);
    ResetTry(p.id);
    RunPass();
}

void UnlinkPanel(UINT32 panelId)
{
    if (g_view) { return; }
    Log(L"LinkLock off for t=%u (its slot and EDID are kept for the next time)", panelId);
    SetLinked(panelId, false);
    ResetTry(panelId);
    RunPass();
}

bool CreateVirtualDisplays(int count, UINT w, UINT h, UINT refresh, int scalePercent,
                           wchar_t* note, size_t noteChars)
{
    if (note != nullptr && noteChars > 0) { note[0] = L'\0'; }
    auto refuse = [&](const wchar_t* text) {
        if (note != nullptr && noteChars > 0) { lstrcpynW(note, text, (int)noteChars); }
        Log(L"virtual displays: %s", text);
        return false;
    };
    if (count <= 0 || count > kVirtMax) { return refuse(L"Pick 1 to 4 displays."); }
    if (w < 640 || w > 7680 || h < 480 || h > 4320) { return refuse(L"That resolution is outside 640x480 to 7680x4320."); }
    if (refresh != 0 && (refresh < 20 || refresh > 240)) { return refuse(L"That refresh rate is outside 20 to 240 Hz."); }

    EnterCriticalSection(&gState);
    if (g_set.virtCount + count > kVirtMax)
    {
        int room = kVirtMax - g_set.virtCount;
        LeaveCriticalSection(&gState);
        wchar_t text[128];
        StringCchPrintfW(text, ARRAYSIZE(text), L"The adapter has room for %d more virtual display(s).", room);
        return refuse(text);
    }
    for (int i = 0; i < count; i++)
    {
        VirtReq& v = g_set.virt[g_set.virtCount++];
        v.w = w; v.h = h;
        v.refresh = (refresh != 0) ? refresh : 60;
        v.scale = (scalePercent >= 100 && scalePercent <= 200) ? scalePercent : 100;
    }
    int total = g_set.virtCount;
    LeaveCriticalSection(&gState);
    SaveSettings();
    Log(L"virtual displays: now asking for %d (last %ux%u@%u at %d%%)", total, w, h, refresh, scalePercent);

    RunPass();

    Slot slots[16];
    UINT sc = 0;
    ReadSlotsOk(slots, ARRAYSIZE(slots), &sc);
    int present = 0;
    for (int j = 0; j < total; j++)
    {
        const Slot* s = FindSlot(slots, sc, (UINT)(kVirtSlotBase + j));
        if (s != nullptr && s->arrived) { present++; }
    }
    if (present < total)
    {
        wchar_t text[128];
        StringCchPrintfW(text, ARRAYSIZE(text), L"Windows only brought in %d of %d virtual displays.", present, total);
        return refuse(text);
    }
    return true;
}

// Take one LinkLock display out: a standalone one leaves the "virtual" list, a mirror switches
// LinkLock off for the panel that owns its slot (the slot and its EDID stay remembered).
void ReleaseDisplay(UINT32 targetId)
{
    if (g_view) { return; }
    UINT low = targetId & 0xFFFFu;
    int slot = (low >= 0x100u && low < 0x100u + 16u) ? (int)(low - 0x100u) : -1;
    if (slot < 0)
    {
        Log(L"release: t=%u is not a LinkLock display", targetId);
        return;
    }
    if (slot >= kVirtSlotBase)
    {
        int idx = slot - kVirtSlotBase;
        EnterCriticalSection(&gState);
        bool known = (idx < g_set.virtCount);
        if (known)
        {
            for (int j = idx; j + 1 < g_set.virtCount; j++) { g_set.virt[j] = g_set.virt[j + 1]; }
            g_set.virtCount--;
        }
        LeaveCriticalSection(&gState);
        if (known) { SaveSettings(); }
        Log(L"release: standalone display slot %d (t=%u)%s", slot, targetId, known ? L" removed" : L" - not in the list");
        RunPass();
        return;
    }
    UINT32 owner = gMem[slot].panel;
    if (owner != 0 && LinkLockRequested(owner))
    {
        Log(L"release: LinkLock %d (t=%u) belongs to %s (t=%u) -> LinkLock off for it", slot + 1, targetId,
            gMem[slot].name, owner);
        UnlinkPanel(owner);
        return;
    }
    Log(L"release: LinkLock %d (t=%u) is wanted by nobody -> removed", slot + 1, targetId);
    RunPass();
}

// Windows' per-monitor scale for one of our monitors. The mechanism lives in lkctl.
bool SetDisplayScale(UINT32 targetId, int scalePercent)
{
    wchar_t args[64];
    StringCchPrintfW(args, ARRAYSIZE(args), L"display scale %u %d", targetId, scalePercent);
    int rc = 1;
    RunLkctl(args, nullptr, 0, &rc);
    Log(L"display scale t=%u -> %d%% : %d", targetId, scalePercent, rc);
    return rc == 0;
}

// "Remove all virtual displays": every request goes, and with them every display. The pairing
// memory stays, so turning LinkLock on for a panel again brings back the same slot and EDID.
void RestoreEverything(void)
{
    if (g_view) { return; }
    EnterCriticalSection(&gState);
    g_set.linkedCount = 0;
    g_set.noLinkCount = 0;
    g_set.virtCount = 0;
    g_set.linkAllDisplay = 0;
    gTryCount = 0;
    LeaveCriticalSection(&gState);
    SaveSettings();
    Log(L"remove all: every LinkLock request dropped");
    RunPass();
}

// The window's "which LinkLock display holds this rectangle" (the details card).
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
    // NIF_SHOWTIP: with NOTIFYICON_VERSION_4 the shell shows the standard tooltip only when asked to.
    // 0.2.1 set the text without it, which is why hovering the icon showed nothing.
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    nid.uCallbackMessage = kTrayMsg;
    nid.hIcon = LoadTrayIcon();
    StringCchCopyW(nid.szTip, ARRAYSIZE(nid.szTip), L"LinkLock " LK_VERSION_LABEL_W);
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

// The tooltip says what LinkLock is doing right now. Worked out on the engine thread after every
// pass and handed to the window thread, which owns the icon.
static wchar_t gTip[128] = L"";

// The tooltip, and the open window, hear from the engine only when something changed. 0.2.4 posted
// after every five-second pass, and each post made the window re-read the displays and re-place every
// control - the buttons flashed white every five seconds.
static void PostTip(bool changed)
{
    Panel panels[24];
    UINT pc = ReadPanels(panels, ARRAYSIZE(panels));
    EnterCriticalSection(&gState);
    bool enabled = g_set.enabled;
    int linkedCount = g_set.linkedCount;
    UINT32 linked[16];
    memcpy(linked, g_set.linked, sizeof(linked));
    int virtN = g_set.virtCount;
    LeaveCriticalSection(&gState);

    int live = 0;
    for (int i = 0; i < linkedCount; i++) { if (LinkLockLive(panels, pc, linked[i])) { live++; } }
    wchar_t tip[128];
    if (!enabled)
    {
        StringCchCopyW(tip, ARRAYSIZE(tip), L"LinkLock " LK_VERSION_TEXT_W L" - switched off");
    }
    else if (gAdapterDown)
    {
        StringCchCopyW(tip, ARRAYSIZE(tip), L"LinkLock " LK_VERSION_TEXT_W L" - the driver is restarting");
    }
    else if (linkedCount == 0 && virtN == 0)
    {
        StringCchCopyW(tip, ARRAYSIZE(tip), L"LinkLock " LK_VERSION_TEXT_W L" - no display linked");
    }
    else
    {
        StringCchPrintfW(tip, ARRAYSIZE(tip), L"LinkLock " LK_VERSION_TEXT_W L" - %d of %d display(s) linked", live,
                         linkedCount);
        if (virtN > 0)
        {
            wchar_t more[48];
            StringCchPrintfW(more, ARRAYSIZE(more), L", %d virtual", virtN);
            StringCchCatW(tip, ARRAYSIZE(tip), more);
        }
    }
    EnterCriticalSection(&gState);
    const bool same = (wcscmp(gTip, tip) == 0);
    StringCchCopyW(gTip, ARRAYSIZE(gTip), tip);
    LeaveCriticalSection(&gState);
    if (gWnd != nullptr && (changed || !same)) { PostMessageW(gWnd, kTipMsg, 0, 0); }
}

static void UpdateTip(void)
{
    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = gWnd;
    nid.uID = kTrayId;
    nid.uFlags = NIF_TIP | NIF_SHOWTIP;
    EnterCriticalSection(&gState);
    StringCchCopyW(nid.szTip, ARRAYSIZE(nid.szTip), gTip);
    LeaveCriticalSection(&gState);
    if (nid.szTip[0] != L'\0') { Shell_NotifyIconW(NIM_MODIFY, &nid); }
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
// The requests stay in lktray.ini, so the next start (or the next logon) brings the same LinkLocks
// back with the same slots and EDIDs.
static void QuitApp(void)
{
    if (!g_view && gWorker != nullptr)
    {
        Log(L"exit: removing every LinkLock display");
        gQuit = true;
        RunPass();
        WaitForSingleObject(gWorker, 30000);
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
            Log(L"LinkLock %s from the tray menu", g_set.enabled ? L"enabled" : L"disabled");
            RunPass();               // off removes every LinkLock display, on brings them back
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
        Rebaseline();          // the engine looks again: a panel came or went
        UiRefresh();
        return 0;

    case kTipMsg:
        UpdateTip();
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
    // `--background` is what the logon entry passes: tray icon and engine, no window. Anything else -
    // the Start menu, a double-click, the wizard's "Start LinkLock now" - opens the window.
    const bool background = (cmdLine != nullptr && wcsstr(cmdLine, L"--background") != nullptr);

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
        // A second logon start stays quiet; a second start by hand brings the running window up.
        HWND other = FindWindowW(kWndClass, nullptr);
        if (other != nullptr && !background)
        {
            DWORD pid = 0;
            GetWindowThreadProcessId(other, &pid);
            AllowSetForegroundWindow(pid);       // so the running instance may come to the front
            PostMessageW(other, kOpenUiMsg, 0, 0);
        }
        Log(L"another tray agent is already running, this one exits%s", background ? L" (logon start)" : L" (window shown)");
        return 0;
    }

    InitializeCriticalSection(&gState);
    // First run: no settings file yet. The window opens even for a logon start, so LinkLock is never
    // installed and running with nothing on screen to say so.
    const bool firstRun = (GetFileAttributesW(g_ini) == INVALID_FILE_ATTRIBUTES);
    LoadSettings();
    LoadMemory();
    LoadKnown();
    if (g_view)
    {
        // Nothing in this process may reach the display set. Switching LinkLock off locally is the
        // cheapest guarantee - every creation path checks it - and SaveSettings refuses to write the
        // choice back, so the running agent's settings are untouched.
        g_set.enabled = false;
    }
    else
    {
        ForgetLayouts();     // remembered layouts hold for one boot only (tools\lk_layout_core.h)
    }
    Log(L"LinkLock " LK_VERSION_LABEL_W L" starting (enabled=%d, %d display(s) linked, %d virtual%s%s)",
        g_set.enabled ? 1 : 0, g_set.linkedCount, g_set.virtCount, background ? L", logon start" : L"",
        firstRun ? L", first run" : L"");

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
        // The driver holds its slots in HKLM and rebuilds them when the adapter starts, so at logon the
        // LinkLock displays are usually there already; the first engine pass only checks the pairs.
        gWake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        gDone = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        gWorker = CreateThread(nullptr, 0, EngineThread, nullptr, 0, &gWorkerTid);
        if (firstRun || !background)
        {
            UiShow();
        }
    }

    MSG msg = {};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    RemoveTrayIcon();
    if (gWorker != nullptr)
    {
        // Exit already stopped it; a WM_QUIT from anywhere else (logoff) leaves the displays alone,
        // and the driver brings them back at the next start.
        if (WaitForSingleObject(gWorker, 0) == WAIT_TIMEOUT) { TerminateThread(gWorker, 0); }
        CloseHandle(gWorker);
    }
    Log(L"tray agent stopped");
    if (gMutex != nullptr) { CloseHandle(gMutex); }
    return 0;
}
