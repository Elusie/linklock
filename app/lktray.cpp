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

// Mirror slots Windows will not clone-pair (bit N = slot N). See MarkUnpairedSlot for the
// measurements; the ini line 'unpairable=' carries it across restarts.
static UINT gUnpairedSlots = 0;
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

// Panels whose rectangle a LinkLock display currently holds (the takeover). The mirror is live and
// the panel's output is dark; the record is what keeps the wanted set honest about that pair and
// what survives a restart through the `taken=` key in lktray.ini.
static Panel gTaken[16];
static UINT  gTakenCount = 0;
// Which LinkLock display holds (or, after a hand-back, stands ready to retake) each taken
// panel's rectangle. The target id is what the driver's slot table names; it is carried in the
// ini record so a tray restart still knows which display belongs to which dark panel.
static UINT32 gTakenMirror[16] = {};
// The slot the armed-off display stood on (kNoSlot = held, or unknown). Re-arming a released
// display means putting that slot back into the wanted set: Windows then re-models the monitor
// and the stored rectangle of THAT slot is the panel's old place.
static const UINT32 kNoSlot = 0xFFFFFFFFu;
static UINT32 gTakenSlot[16] = { kNoSlot, kNoSlot, kNoSlot, kNoSlot, kNoSlot, kNoSlot, kNoSlot, kNoSlot,
                                 kNoSlot, kNoSlot, kNoSlot, kNoSlot, kNoSlot, kNoSlot, kNoSlot, kNoSlot };
static void  ParseTaken(const wchar_t* raw);
static void  SetPanelTaken(const Panel& p, bool on, UINT32 mirrorId = 0, UINT32 slot = kNoSlot);
static bool  IsTakenId(UINT32 id);
static UINT32 TakenMirrorId(UINT32 panelId);
static UINT32 TakenMirrorId(UINT32 panelId);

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
                unsigned src = 0xFFFFFFFF, srcad = 0;
                if (FieldU(line, L"|src=", &src)) { p.src = (UINT32)src; }
                if (FieldU(line, L"|srcad=", &srcad)) { p.srcad = (UINT32)srcad; }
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

// Which slot Windows clone-pairs with which panel, learned by measurement and kept in the ini as
// `paired=<panelT>:<slot>;...`. The pairing is Windows' own memory, keyed on the slot's monitor
// identity, and it does not follow the panel: on this desktop slot 0 pairs with the Samsung at
// (0,0) and slot 1 with the one at (3840,0), while slots 2 and 3 park in free space
// (build/slot-arrival-position.ps1 cannot move it, mech-016). So a click has to hand the panel the
// slot that pairs with IT - which is the difference between LinkLock coming up first try and a
// stray canvas appearing next to the panel.
static UINT32 gPairPanel[8] = {};
static UINT   gPairSlot[8]  = {};
static UINT   gPairCount = 0;
static bool   gPairLoaded = false;

static void LoadPairs(void)
{
    if (gPairLoaded) { return; }
    gPairLoaded = true;
    wchar_t raw[256] = L"";
    GetPrivateProfileStringW(L"linklock", L"paired", L"", raw, ARRAYSIZE(raw), g_ini);
    wchar_t* tok = wcstok(raw, L";");
    while (tok != nullptr && gPairCount < ARRAYSIZE(gPairPanel))
    {
        unsigned id = 0, slot = 0;
        if (swscanf_s(tok, L"%u:%u", &id, &slot) == 2 && slot < 32)
        {
            gPairPanel[gPairCount] = (UINT32)id;
            gPairSlot[gPairCount] = slot;
            gPairCount++;
        }
        tok = wcstok(nullptr, L";");
    }
}

static UINT RememberedSlotFor(UINT32 panelId)
{
    LoadPairs();
    for (UINT i = 0; i < gPairCount; i++)
    {
        if (gPairPanel[i] == panelId) { return gPairSlot[i]; }
    }
    return 0xFFFFFFFF;
}

static void RememberPair(UINT32 panelId, UINT slot)
{
    LoadPairs();
    if (slot >= 32) { return; }
    bool known = false;
    for (UINT i = 0; i < gPairCount; i++)
    {
        if (gPairPanel[i] != panelId) { continue; }
        known = true;
        if (gPairSlot[i] == slot) { return; }
        gPairSlot[i] = slot;
        break;
    }
    if (!known)
    {
        if (gPairCount >= ARRAYSIZE(gPairPanel)) { return; }
        gPairPanel[gPairCount] = panelId;
        gPairSlot[gPairCount] = slot;
        gPairCount++;
    }
    wchar_t list[256] = L"";
    for (UINT i = 0; i < gPairCount; i++)
    {
        wchar_t part[32];
        StringCchPrintfW(part, ARRAYSIZE(part), L"%s%u:%u",
                         (i ? L";" : L""), gPairPanel[i], gPairSlot[i]);
        StringCchCatW(list, ARRAYSIZE(list), part);
    }
    if (!g_view) { WritePrivateProfileStringW(L"linklock", L"paired", list, g_ini); }
    Log(L"learned: Windows clone-pairs slot %u with panel t=%u - later clicks hand that panel that slot",
        slot, panelId);
}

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
        WritePrivateProfileStringW(L"linklock", L"max_mirrors", L"2", g_ini);
        WritePrivateProfileStringW(L"linklock", L"auto_snap", L"1", g_ini);
        WritePrivateProfileStringW(L"linklock", L"enabled", L"1", g_ini);
        // Written out even though the code default is the same: an installed first run gets an ini that
        // says what it is doing, and reading a file that spells its state out beats one where three keys
        // are missing and every default has to be inferred.
        // 0, not 1: a fresh install has to show NO LinkLock displays. An earlier build defaulted this
        // to 1, so installing over a previous install came up with a mirror per display before anyone
        // had asked for one, and the desktop she had arranged was suddenly wider. LinkLock is turned on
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

    // Which panels are currently taken over: "id:x,y,rw,rh,w,h" entries separated by ';'.
    wchar_t takenText[512] = L"";
    GetPrivateProfileStringW(L"linklock", L"taken", L"", takenText, ARRAYSIZE(takenText), g_ini);
    ParseTaken(takenText);

    // Mirror slots Windows parked rather than clone-paired on this machine. Kept in the ini so the
    // guard does not re-attach - park - release the same display every five seconds across a restart.
    wchar_t unprText[96] = L"";
    GetPrivateProfileStringW(L"linklock", L"unpairable", L"", unprText, ARRAYSIZE(unprText), g_ini);
    for (const wchar_t* q = unprText; *q != L'\0'; )
    {
        wchar_t* end = nullptr;
        unsigned long slot = wcstoul(q, &end, 10);
        if (end == q) { break; }
        if (slot < 32) { gUnpairedSlots |= (1u << slot); }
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
    wchar_t num[16];
    StringCchPrintfW(num, ARRAYSIZE(num), L"%d", g_set.maxMirrors);
    WritePrivateProfileStringW(L"linklock", L"max_mirrors", num, g_ini);
    WritePrivateProfileStringW(L"linklock", L"auto_snap", g_set.autoSnap ? L"1" : L"0", g_ini);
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
    // Takeover records. Kept in sync with gTaken by SetPanelTaken; written here as well so any
    // settings save carries them. An empty value deletes the key, which is what "nothing is taken
    // over" means.
    WritePrivateProfileStringW(L"linklock", L"taken", g_set.takenText, g_ini);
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
    // Asked off outranks everything, and with the default on it outranks an entry in the on-list too:
    // "Turn LinkLock off for this display" has to stick even for a display that was guarded before.
    if (IsOptedOut(targetId)) { return false; }
    if (g_set.linkAllDisplay) { return true; }
    for (int i = 0; i < g_set.linkedCount; i++)
    {
        if (g_set.linked[i] == targetId) { return true; }
    }
    return false;
}

// The same question for the interface. A panel's LinkLock state is what was asked for, which is not
// what is riding its rectangle this instant: while the panel is awake its LinkLock display waits
// clear of the panels' area (EnsureMirrors has the measurements), so a mirror-on-rectangle test shows
// every awake guarded panel as off. The tiles, the chip and the button all ask this instead.
bool LinkLockRequested(UINT32 id)
{
    return IsLinked(id);
}

// Is LinkLock actually UP for this panel, as opposed to merely asked for? The window asks this
// before it paints "LinkLock on": measured 2026-12-03 14:10 the ini carried `linked=37121` while
// `lkctl query` printed 0 slot(s), and the card still said LinkLock on. The panel list handed in is
// the same one the window draws, read from `lkctl display panels`, so the answer is the driver's
// own and the two can never disagree.
bool LinkLockLive(const Panel* panels, UINT count, UINT32 id)
{
    const Panel* self = nullptr;
    for (UINT i = 0; i < count; i++)
    {
        if (!panels[i].linklock && panels[i].id == id) { self = &panels[i]; break; }
    }
    if (self == nullptr)
    {
        // Not on the desktop. 0.1.6 never switches a panel off to hold its rectangle, so a panel
        // that is not on the desktop has no mirror either - a LinkLock is a second path onto the
        // panel's own surface, and when the panel's path is gone there is no surface to share.
        return false;
    }
    for (UINT i = 0; i < count; i++)
    {
        if (MirroredWith(panels[i], *self)) { return true; }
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

// "id:x,y,rw,rh,w,h;id:..." -> gTaken. Anything malformed stops the parse; a half-written entry
// is worse than a lost takeover record, and the next successful takeover rewrites the line whole.
static void ParseTaken(const wchar_t* raw)
{
    gTakenCount = 0;
    const wchar_t* q = raw;
    while (*q != L'\0' && gTakenCount < ARRAYSIZE(gTaken))
    {
        long v[9] = {};
        wchar_t* e = (wchar_t*)q;
        bool ok = true;
        for (int k = 0; k < 9; k++)
        {
            wchar_t* stop = nullptr;
            long got = wcstol(e, &stop, 10);
            if (stop == e)
            {
                if (k >= 7) { break; }              // older records stop at 7 or 8 fields
                ok = false;
                break;
            }
            v[k] = got;
            e = stop;
            if (k == 8) { break; }
            // The text RebuildTakenText writes is `%u:%ld,%ld,%u,%u,%u,%u:%u:%u` - ':' between the
            // fields, ',' inside the rectangle. 0.1.5 accepted ':' only, so a restart threw every
            // record away: the guard defended the rectangle for the rest of that session and forgot
            // it on the next one, and a panel a takeover had left dark was never woken (mech-016,
            // 2026-12-03: her leftmost Samsung slept after `t=37125 off (its output sleeps)` and
            // nothing brought it back). Accept both separators.
            if (*e == L':' || *e == L',') { e++; }
            else { if (k >= 6) { break; } ok = false; break; }
        }
        if (!ok) { break; }
        Panel& t = gTaken[gTakenCount++];
        t = Panel{};
        t.id      = (UINT32)v[0];
        t.x       = v[1];
        t.y       = v[2];
        t.rw      = (UINT32)v[3];
        t.rh      = (UINT32)v[4];
        t.w       = (UINT32)v[5];
        t.h       = (UINT32)v[6];
        t.refresh = 60;
        t.hasMode = true;
        gTakenMirror[gTakenCount - 1] = (UINT32)v[7];
        gTakenSlot[gTakenCount - 1] = (UINT32)v[8];
        q = e;
        if (*q == L';') { q++; }
    }
    g_set.takenCount = 0;
    for (UINT i = 0; i < gTakenCount; i++) { g_set.taken[g_set.takenCount++] = gTaken[i].id; }
    lstrcpynW(g_set.takenText, raw, ARRAYSIZE(g_set.takenText));
}

static void RebuildTakenText(void)
{
    wchar_t out[512] = L"";
    for (UINT i = 0; i < gTakenCount; i++)
    {
        wchar_t part[96];
        StringCchPrintfW(part, ARRAYSIZE(part), L"%s%u:%ld,%ld,%u,%u,%u,%u:%u:%u",
                         (i ? L";" : L""), gTaken[i].id, gTaken[i].x, gTaken[i].y,
                         gTaken[i].rw, gTaken[i].rh, gTaken[i].w, gTaken[i].h,
                         gTakenMirror[i], (gTakenSlot[i] == kNoSlot ? 0xFFFFu : gTakenSlot[i]));
        StringCchCatW(out, ARRAYSIZE(out), part);
    }
    lstrcpynW(g_set.takenText, out, ARRAYSIZE(g_set.takenText));
    if (!g_view) { WritePrivateProfileStringW(L"linklock", L"taken", g_set.takenText, g_ini); }
}

static bool IsTakenId(UINT32 id)
{
    for (UINT i = 0; i < gTakenCount; i++) { if (gTaken[i].id == id) { return true; } }
    return false;
}

// The display the taken record says belongs to this panel (0 = a record written before the
// mirror id existed; callers then match by slot size instead).
static UINT32 TakenMirrorId(UINT32 panelId)
{
    for (UINT i = 0; i < gTakenCount; i++) { if (gTaken[i].id == panelId) { return gTakenMirror[i]; } }
    return 0;
}

// Remember (or clear) that this panel's desktop rectangle is held by its LinkLock display. The
// record is what keeps the mirror in the wanted set while the panel's own output is off, and it is
// written to the ini straight away - a takeover that died on a tray restart would leave her panel
// dark with nothing guarding its space.
static void SetPanelTaken(const Panel& p, bool on, UINT32 mirrorId, UINT32 slot)
{
    if (on)
    {
        // 0.1.6: a LinkLock mirrors a panel; it does not take the panel's rectangle over. These
        // records exist only for that substitution, so nothing writes new ones - clearing them
        // still works, which is how a 0.1.5 state is retired (RetireTakenRecords).
        Log(L"t=%u: no taken-record written - 0.1.6 never takes a panel's rectangle over", p.id);
        return;
    }
    for (UINT i = 0; i < gTakenCount; i++)
    {
        if (gTaken[i].id != p.id) { continue; }
        if (on)
        {
            Panel rec = p;
            rec.phantom = true;
            rec.linklock = false;
            gTaken[i] = rec;
            gTakenMirror[i] = mirrorId;
            if (slot != kNoSlot) { gTakenSlot[i] = slot; }
        }
        else
        {
            for (UINT k = i; k + 1 < gTakenCount; k++)
            {
                gTaken[k] = gTaken[k + 1];
                gTakenMirror[k] = gTakenMirror[k + 1];
                gTakenSlot[k] = gTakenSlot[k + 1];
            }
            gTakenCount--;
        }
        RebuildTakenText();
        return;
    }
    if (!on || gTakenCount >= ARRAYSIZE(gTaken)) { return; }
    Panel rec = p;
    rec.phantom = true;
    rec.linklock = false;
    gTaken[gTakenCount] = rec;
    gTakenMirror[gTakenCount] = mirrorId;
    gTakenSlot[gTakenCount] = slot;
    gTakenCount++;
    RebuildTakenText();
}

// A 0.1.5 ini can still carry `taken=` records: one per panel whose rectangle a LinkLock display
// had taken over with the panel's own output switched off. 0.1.6 does not do that any more, so the
// records are retired the moment the agent starts, and a panel 0.1.5 left dark is woken first
// (the same `display release` the old hand-back used). Leaving the records in place would have kept
// the old guard re-sleeping her panels on a timer, which is the behaviour this release exists to
// remove.
static void RetireTakenRecords(void)
{
    if (gTakenCount == 0) { return; }
    UINT retired = gTakenCount;
    Panel panels[24];
    UINT pc = ReadPanels(panels, ARRAYSIZE(panels));
    for (UINT t = 0; t < gTakenCount; t++)
    {
        const Panel& tk = gTaken[t];
        bool liveNow = false;
        for (UINT j = 0; j < pc; j++) { if (panels[j].id == tk.id) { liveNow = true; break; } }
        if (liveNow)
        {
            Log(L"0.1.6 upgrade: dropping the 0.1.5 takeover record for t=%u (the panel is on the "
                L"desktop and mirroring it from here needs no record)", tk.id);
            continue;
        }
        const Panel* mm = nullptr;
        for (UINT j = 0; j < pc; j++)
        {
            if (panels[j].linklock && panels[j].id == gTakenMirror[t]) { mm = &panels[j]; break; }
        }
        if (mm == nullptr)
        {
            Log(L"0.1.6 upgrade: dropping the 0.1.5 takeover record for t=%u (no display of it "
                L"stands on the desktop either)", tk.id);
            continue;
        }
        wchar_t args[128], out[512];
        StringCchPrintfW(args, ARRAYSIZE(args), L"display release %u %u", tk.id, mm->id);
        out[0] = L'\0';
        int rc = 1;
        RunLkctl(args, out, ARRAYSIZE(out), &rc);
        Log(L"0.1.6 upgrade: t=%u was switched off by a 0.1.5 takeover - waking it now "
            L"(display release of t=%u -> %d) and dropping the record; from here LinkLock only "
            L"mirrors, it never switches a panel off", tk.id, mm->id, rc);
    }
    gTakenCount = 0;
    RebuildTakenText();
    Log(L"0.1.6: %u takeover record(s) retired; LinkLock is mirror-only from here on", retired);
}

void PreferPanel(UINT32 targetId)
{
    gPreferId = targetId;
    gPreferUntil = targetId ? (GetTickCount64() + 60000) : 0;
}

static bool IsPreferred(UINT32 targetId)
{
    return gPreferId != 0 && targetId == gPreferId && GetTickCount64() < gPreferUntil;
}

// Which mirror slot (if any) is meant for the panel the window just clicked, so the parked-mirror
// release below does not kill the display LinkLockPanel is about to take over.
static UINT gPreferSlot = 0xFFFFFFFF;

// Which mirror slots Windows will NOT clone-pair onto a live panel. Measured 2026-12-03
// 12:26-12:50 across six attach runs: the monitors this driver shows on slots 0/1 arrive
// CLONED onto two panel sources (shared NVIDIA source id, shared clone group, the mirror sitting
// exactly on the panel's rectangle - raw_paths line 'adapter=00015ffe id=1677721856 ... source
// id=0 cloneGroup=1', desktop bounding box unchanged), while slots 2/3 arrive parked at (9600,0)
// and further out every single time. Attach order, the monitor's mode and the stored desktop
// place in HKLM\...\GraphicsDrivers\Configuration do not change it (mech-015m/o/p/q): the
// pairing is Windows' own memory keyed on the slot's monitor identity. A parked mirror is the
// "second canvas I did not ask for" the user is complaining about, so a slot that parked is
// remembered and left out of the wanted set - retried when the user clicks the panel.
static bool IsUnpairedSlot(UINT slot)
{
    return slot < 32 && (gUnpairedSlots & (1u << slot)) != 0;
}

static void MarkUnpairedSlot(UINT slot)
{
    if (slot >= 32) { return; }
    if (gUnpairedSlots & (1u << slot)) { return; }
    gUnpairedSlots |= (1u << slot);
    wchar_t list[96] = L"";
    for (UINT c = 0; c < 32; c++)
    {
        if (!(gUnpairedSlots & (1u << c))) { continue; }
        wchar_t part[16];
        StringCchPrintfW(part, ARRAYSIZE(part), L"%s%u", (list[0] ? L"," : L""), c);
        StringCchCatW(list, ARRAYSIZE(list), part);
    }
    if (!g_view) { WritePrivateProfileStringW(L"linklock", L"unpairable", list, g_ini); }
    Log(L"slot %u marked unpairable: Windows parked its display instead of pairing it (%s so far)",
        slot, list);
}

static void ClearUnpairedSlots(const wchar_t* why)
{
    if (gUnpairedSlots == 0) { return; }
    Log(L"unpairable slots cleared (%s) - Windows gets another chance", why);
    gUnpairedSlots = 0;
    if (!g_view) { WritePrivateProfileStringW(L"linklock", L"unpairable", L"", g_ini); }
}


void EnsureMirrors(void);

static UINT AssignPanels(Panel* panels, UINT pc, UINT* outIdx, UINT maxOut)
{
    UINT phys[16];
    UINT n = 0;
    for (UINT i = 0; i < pc && n < ARRAYSIZE(phys); i++)
    {
        // Only a panel the user named gets a mirror. A panel that is merely "not switched off" is
        // not a request - that reading is what re-mirrored the two 4K panels on 2026-12-03.
        if (panels[i].linklock || !IsLinked(panels[i].id) || IsOptedOut(panels[i].id)) { continue; }

        // A requested live panel belongs to the wanted set even when nothing rides its rectangle
        // yet. Skipping such a panel is exactly the bug of 2026-12-03 14:10: the ini said
        // `linked=37121`, the adapter held 0 slots, so nothing rode the panel, so the panel was not
        // in the wanted set, so no display was ever created - while the window said LinkLock was on.
        // Asking for the display is safe because of what happens after it arrives (EnsureMirrors):
        // it is put ON the panel - Windows' own clone pair, else the measured takeover - and where
        // neither works the display is released and the request dropped, so a parked second canvas
        // never survives a tick. A display already riding the panel is still claimed first below,
        // which is what keeps Windows' own pairs exactly where they are.
        phys[n++] = i;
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

    // A panel that is not on the desktop right now but is guarded is still wanted - its remembered
    // rectangle is exactly what the windows on it need. Two sources name these: the taken records
    // (the display slept the panel, or handed it back and stands ready) and the guard's own memory
    // of every panel it has seen live (a panel that simply went to sleep was never "taken").
    // Dropping an absent guarded panel from the wanted set is what used to delete its mirror along
    // with the panel: Windows woke the panel straight back into the space, and the next tick built
    // a mirror again - a loop visible in lktray.log as a display appearing and vanishing.
    for (UINT t = 0; t < gTakenCount && n < ARRAYSIZE(phys) && pc < 24; t++)
    {
        bool liveNow = false;
        for (UINT i = 0; i < pc; i++) { if (panels[i].id == gTaken[t].id) { liveNow = true; break; } }
        if (liveNow) { continue; }
        const Panel& tk = gTaken[t];
        // Absent with a record = wanted, whatever the display is doing: while the panel is dark
        // its space is guarded by this slot, and after a hand-back it is exactly this entry that
        // puts the slot back on the adapter for the retake. (A LIVE taken panel never reaches here
        // - liveNow caught it above - so the hand-back's unpair mark, not this loop, is what
        // keeps the monitor off the adapter while the panel shows its own signal.)
        Panel& add = panels[pc];
        add = tk;
        add.linklock = false;
        add.phantom = true;
        phys[n] = pc++;
        linked[n] = false;         // may need creating or snapping - not yet serving the rectangle
        n++;
    }
    for (UINT w = 0; w < gWatchCount && n < ARRAYSIZE(phys) && pc < 24; w++)
    {
        const Panel& mem = gWatch[w];
        if (IsTakenId(mem.id) || !IsLinked(mem.id) || IsOptedOut(mem.id)) { continue; }
        bool liveNow = false;
        for (UINT i = 0; i < pc; i++) { if (panels[i].id == mem.id) { liveNow = true; break; } }
        if (liveNow) { continue; }
        // Already covered? A mirror on the remembered rectangle does it; otherwise the wanted set
        // below has to CREATE one (that is the product's promise the moment a panel sleeps).
        bool held = false;
        for (UINT i = 0; i < pc; i++)
        {
            if (panels[i].linklock && panels[i].x == mem.x && panels[i].y == mem.y &&
                panels[i].rw == mem.rw && panels[i].rh == mem.rh) { held = true; break; }
        }
        Panel& add = panels[pc];
        add = mem;
        add.linklock = false;
        add.phantom = true;
        phys[n] = pc++;
        linked[n] = held;          // not yet served when it has to be created
        n++;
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

    // One LinkLock display per guarded panel. The budget used to be the `max_mirrors` knob, which on
    // a three-panel machine silently left the smallest panel unguarded while the product promises
    // LinkLock on every display - and the knob is what LinkLockPanel had to raise behind the user's
    // back when they clicked. So the requests are the budget; `max_mirrors` only ever raises it (a
    // spare mirror someone asked for in the ini), and the adapter's four mirror slots cap it.
    UINT budget = n;
    if (budget < (UINT)g_set.maxMirrors) { budget = (UINT)g_set.maxMirrors; }
    UINT pairable = (UINT)kVirtSlotBase;
    for (UINT c = 0; c < (UINT)kVirtSlotBase; c++) { if (IsUnpairedSlot(c)) { pairable--; } }
    if (budget > pairable) { budget = pairable; }
    UINT want = n < budget ? n : budget;
    if (n > want)
    {
        static wchar_t lastCap[128] = L"";
        wchar_t note[128];
        StringCchPrintfW(note, ARRAYSIZE(note), L"LinkLock: %u displays are guarded, the adapter has "
                                                L"%u mirror slots - t=%u and up get none",
                         n, want, panels[phys[want]].id);
        if (wcscmp(lastCap, note) != 0) { Log(L"%s", note); lstrcpynW(lastCap, note, ARRAYSIZE(lastCap)); }
    }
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

// Defined below, next to the click path: a LinkLock display onto a live panel's own rectangle
// (validate, then apply), which the guard needs for a request it has to materialise by itself.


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

    // Which driver slot serves each wanted panel. A panel keeps the LinkLock display that is already
    // riding its rectangle, and the slot number is what carries that display's desktop position, so
    // the number is kept too instead of being renumbered 0..n-1. Without this, turning LinkLock off
    // on one display renumbers the survivors, and which monitor the driver then releases is the
    // driver's choice - which is how "I turned it off and it left a new canvas behind" survived up to
    // 0.1.3: the set had the right COUNT, and the display that departed was a different one.
    UINT slotFor[16];
    for (UINT i = 0; i < 16; i++) { slotFor[i] = 0xFFFFFFFF; }

    // sc counts the monitors the adapter holds, mc only the ones with a desktop path. A phantom
    // whose display stands armed off the desktop is deliberately in sc but not in mc, so the
    // per-panel claim loop below - not this pre-check - decides whether the shape is right.
    bool same = (sc == want + (UINT)virtN);
    for (UINT i = 0; same && i < want; i++)
    {
        // Bigger is allowed, smaller is not. A LinkLock display that is larger than its panel costs
        // nothing - the panel keeps its own mode and Windows uses the pixels it has - while a smaller
        // one clamps the whole pair down. So a slot at 3840x2160 against a panel currently reporting
        // 1920x1080 is the wanted shape, not a difference to chase.
        // The size check lives in the claiming loop below, against the LinkLock display that actually
        // serves the panel: the slot table's own order says nothing about which slot serves which
        // panel, and comparing them by index accepted a wrong pairing.
        // A mirror that is already riding this panel's rectangle is the one serving that panel.
        // Claiming purely by size hands a parked mirror to a panel that has its own pair, and this pass
        // then answers "already the wanted shape" while a display stands alone on the desktop - which
        // is how the stray 4K display of 2026-12-03 08:01 survived every guard tick.
        bool found = false;
        for (int pass = 0; pass < 2 && !found; pass++)
        {
            for (UINT j = 0; j < mc; j++)
            {
                if (claimed[j]) { continue; }
                // The pair, not the rectangle: a display standing on the same rectangle with a
                // surface of its own serves nothing (that is the 0.1.5 substitution).
                const bool rides = MirroredWith(mirrors[j], phys[i]);
                if ((pass == 0) != rides) { continue; }
                if (BigEnough(mirrors[j].w, mirrors[j].h, phys[i].w, phys[i].h) &&
                    mirrors[j].refresh == phys[i].refresh)
                {
                    claimed[j] = true; found = true;
                    int ms = SlotOfRow(mirrors[j]);
                    if (ms >= 0)
                    {
                        slotFor[i] = (UINT)ms;
                    }
                    else
                    {
                        for (UINT k = 0; k < sc; k++)
                        {
                            if (slots[k].targetId == mirrors[j].id) { slotFor[i] = slots[k].slot; break; }
                        }
                    }
                    break;
                }
            }
        }
        if (!found && phys[i].phantom)
        {
            // Armed but standing off the desktop: the monitor holds its slot with no desktop path,
            // which for a phantom panel is the satisfied shape (the hand-back left it there on
            // purpose). The re-arm below switches it back when the panel drops again.
            UINT32 mid = TakenMirrorId(phys[i].id);
            for (UINT k = 0; k < sc; k++)
            {
                if (!slots[k].arrived || slots[k].slot >= (UINT)kVirtSlotBase) { continue; }
                bool mine = (mid != 0 && slots[k].targetId == mid) ||
                            (slots[k].w == phys[i].w && slots[k].h == phys[i].h &&
                             slots[k].refresh == phys[i].refresh);
                if (!mine) { continue; }
                bool dup = false;
                for (UINT k2 = 0; k2 < 16; k2++) { if (slotFor[k2] == slots[k].slot) { dup = true; break; } }
                if (dup) { continue; }
                slotFor[i] = slots[k].slot;
                found = true;
                break;
            }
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

    gPreferSlot = 0xFFFFFFFF;
    if (gPreferId != 0)
    {
        for (UINT i = 0; i < want; i++)
        {
            if (panels[assign[i]].id == gPreferId) { gPreferSlot = slotFor[i]; break; }
        }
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
            // A taken-over panel is OFF the live set on purpose; its mirror is the wanted thing.
            // Marking it "gone" would schedule exactly the rewrite this record exists to prevent.
            if (IsTakenId(gWatch[w].id)) { continue; }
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

        // What each entry is asked to hold: the panel's size, raised to the slot's own size when the
        // slot is already larger. Without the raise a momentary clamp of the panel becomes permanent,
        // because the clamp is written back into the display that then holds the clamp in place.
        // Measured 2026-12-02 18:46 and again 20:57: slot 1 was written at 1920x1080 next to a 4K
        // Samsung, the Samsung stayed at 1080p, Windows re-stacked the rest of the desktop, and the
        // log's own "desired set" line defended the result.
        Panel goal[16];
        for (UINT i = 0; i < want; i++)
        {
            goal[i] = phys[i];
            if (slotFor[i] == 0xFFFFFFFF)
            {
                // Nothing serves this panel yet. Give it a slot number no other entry is using, so
                // the display that arrives for it cannot take over another panel's slot - and with it
                // that panel's desktop position. The slot Windows has been measured to pair with THIS
                // panel comes first: Windows does the cloning and it does it per slot, so the right
                // slot is what makes the click work first try instead of parking a stray display.
                UINT known = RememberedSlotFor(phys[i].id);
                if (known != 0xFFFFFFFF && known < (UINT)kVirtSlotBase && !IsUnpairedSlot(known))
                {
                    bool taken = false;
                    for (UINT k = 0; k < want; k++) { if (slotFor[k] == known) { taken = true; break; } }
                    if (!taken) { slotFor[i] = known; }
                }
                for (UINT c = 0; slotFor[i] == 0xFFFFFFFF && c < (UINT)kVirtSlotBase; c++)
                {
                    if (IsUnpairedSlot(c)) { continue; }   // Windows would park its display
                    bool free = true;
                    for (UINT k = 0; k < want; k++)
                    {
                        if (slotFor[k] == c) { free = false; break; }
                    }
                    if (free) { slotFor[i] = c; break; }
                }
                if (slotFor[i] == 0xFFFFFFFF) { slotFor[i] = i; }
            }
            if (gPreferId != 0 && phys[i].id == gPreferId) { gPreferSlot = slotFor[i]; }
            const Slot* s = SlotByNumber(slots, sc, slotFor[i]);
            if (s != nullptr && (ULONGLONG)s->w * s->h > (ULONGLONG)phys[i].w * phys[i].h)
            {
                goal[i].w = s->w;
                goal[i].h = s->h;
                goal[i].refresh = s->refresh;
                Log(L"mirror slot %u keeps %ux%u@%u although panel t=%u reports %ux%u: that size comes "
                    L"from Windows clamping the pair, not from the panel", slotFor[i], s->w, s->h,
                    s->refresh, phys[i].id, phys[i].w, phys[i].h);
            }
        }

        // Every entry names its slot. An unnamed set is read as "number these 0..n-1 in the order
        // given", and renumbering makes the driver's choice of which monitor departs a matter of
        // chance - see the slotFor[] note above for what that cost.
        wchar_t list[512];
        list[0] = L'\0';
        wchar_t ms[128];
        ms[0] = L'\0';
        for (UINT i = 0; i < want; i++)
        {
            wchar_t part[64];
            StringCchPrintfW(part, ARRAYSIZE(part), L"%s%u:%ux%u@%u", (i ? L"," : L""), slotFor[i],
                             goal[i].w, goal[i].h, goal[i].refresh);
            StringCchCatW(list, ARRAYSIZE(list), part);
            StringCchPrintfW(part, ARRAYSIZE(part), L"%s%u", (i ? L"," : L""), slotFor[i]);
            StringCchCatW(ms, ARRAYSIZE(ms), part);
        }
        for (int j = 0; j < virtN; j++)
        {
            wchar_t part[64];
            StringCchPrintfW(part, ARRAYSIZE(part), L",%u:%ux%u@%u", (UINT)(kVirtSlotBase + j),
                             g_set.virt[j].w, g_set.virt[j].h, g_set.virt[j].refresh);
            StringCchCatW(list, ARRAYSIZE(list), part);
            StringCchPrintfW(part, ARRAYSIZE(part), L",%u", (UINT)(kVirtSlotBase + j));
            StringCchCatW(ms, ARRAYSIZE(ms), part);
        }

        // No adapter means nothing can be linked, and the adapter is not this program's to create: it
        // needs administrative rights, which the tray does not run with. Ask first - `lkctl device
        // ensure` is a no-op when the adapter answers, creates the node when it does not, and says which
        // happened. The setup wizard installs a SYSTEM task that runs the same verb every minute, so a
        // reboot or a driver host that hit its restart limit (event 10112, seen 2026-12-03) no longer
        // leaves the program looking dead: the adapter comes back on its own and the wish below is
        // applied on the next check.
        {
            int ensureRc = 1;
            RunLkctl(L"device ensure", nullptr, 0, &ensureRc);
            if (ensureRc != 0)
            {
                Log(L"no LinkLock adapter and it could not be created from here (exit %d): %s",
                    ensureRc,
                    ensureRc == 5 ? L"PnP is still holding the old node; that clears by itself"
                                  : L"check the driver package with pnputil /enum-drivers");
                Log(L"'LinkLock-Ensure-Adapter' (SYSTEM) retries every minute - the request stands and "
                    L"is carried out as soon as the adapter answers");
                return;
            }
        }

        // Windows, not this program, decides where an arriving display lands: at arrival it restores
        // the monitor's saved desktop place from HKLM\...\GraphicsDrivers\Configuration, and a mirror
        // that arrives in a rectangle no live panel covers can never be cloned onto one. Measured on
        // the click at 19:36:20: the layout key that click wrote holds its LinkLock child at (9600,0),
        // the place some parked display had last time, and the click then failed exactly there. So the
        // place gets written to the panel's own rectangle first, per panel, and the arrival is what
        // pairs it (`lkctl display seed`, which also needs the placement-store permission the setup
        // wizard grants - the store denies even reads to an ordinary account).
        for (UINT i = 0; i < want; i++)
        {
            wchar_t sargs[96];
            StringCchPrintfW(sargs, ARRAYSIZE(sargs), L"display seed %u %u", phys[i].id, slotFor[i]);
            int seedRc = 1;
            RunLkctl(sargs, nullptr, 0, &seedRc);
            if (seedRc != 0)
            {
                Log(L"  placement store, panel t=%u slot %u: %s (exit %d) - Windows will place the "
                    L"arrival its own way", phys[i].id, slotFor[i],
                    seedRc == 5 ? L"write refused, the setup wizard's placement-store step is missing"
                                : L"no stored layout names this panel set", seedRc);
            }
        }

        wchar_t args[640];
        StringCchPrintfW(args, ARRAYSIZE(args), L"set %s --mirror-slots %s", list, ms);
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

    // A mirror whose rectangle has nothing under it is either protecting the space of a panel that
    // has left the display set (good - that is the product), standing in a rectangle a takeover
    // recorded (good - the dark panel's space), or PARKED with nothing under it at all: the "second
    // canvas I did not ask for". 0.1.4 parked mirrors clear of the panels on purpose and chased
    // pairing with `display pair`, which measures 87 in every shape (2026-12-03 08:29-08:34 and
    // 12:41). What pairs by itself (measured 12:26-12:50, mech-015h..r): Windows clone-attaches a
    // LinkLock monitor onto a live panel's source AT ARRIVAL - shared source id, shared clone group,
    // the mirror exactly on the panel's rectangle, desktop bounding box unchanged - for the slots it
    // has pairing memory for (on this machine slots 0/1), and parks the others at (9600,0) and
    // further out. Nothing asked for afterwards moves a parked one onto a live panel (pair: 87;
    // place: swaps the two physical panels' rectangles). So a parked stray is released now instead
    // of sitting on the desktop until the next panel drops, and its slot is remembered as unpairable
    // - which takes it out of the wanted set below.
    pc = ReadPanels(panels, ARRAYSIZE(panels));
    sc = ReadSlots(slots, ARRAYSIZE(slots));

    // ---- every requested live panel ends with a display ON it, or with no request at all ------
    // The complaint this answers (measured 14:10): the ini stored `linked=37121`, `lkctl query` had
    // 0 slot(s), the agent logged nothing but `guard baseline`, and the window said LinkLock was on.
    // A stored request is only real once a LinkLock display rides that panel's rectangle, so the
    // display the exact-set call above created is put onto the panel here - Windows' own clone pair
    // where it made one, otherwise the measured takeover. Neither: the slot is remembered as
    // unpairable (so the stray pass below releases the display and the next composition leaves it
    // off the adapter) and the request is dropped, because "LinkLock on" for a mirror that does not
    // exist is a lie the window is not allowed to tell. One click re-arms it.
    for (UINT i = 0; i < want; i++)
    {
        const Panel& asked = phys[i];
        if (asked.phantom) { continue; }        // absent panel: the taken-record passes below
        // The set above re-modelled the desktop and the panel can have moved a few pixels, and the
        // takeover has to land where the panel is now, not where it was when this pass started.
        Panel live = asked;
        for (UINT j = 0; j < pc; j++)
        {
            if (!panels[j].linklock && panels[j].id == asked.id) { live = panels[j]; break; }
        }
        bool rides = false;
        for (UINT j = 0; j < pc; j++)
        {
            if (MirroredWith(panels[j], live)) { rides = true; break; }
        }
        if (rides)
        {
            // Windows clone-paired this one by itself - it does that for the slots it has pairing
            // for. Nothing to do: the panel stays awake on its own output, with one surface feeding
            // both displays. This is the shape the whole product is built on. Note which slot did it,
            // so the next composition - and the next click on this panel - uses that slot.
            for (UINT j = 0; j < pc; j++)
            {
                if (!MirroredWith(panels[j], live)) { continue; }
                int ms = SlotOfRow(panels[j]);
                if (ms >= 0) { RememberPair(live.id, (UINT)ms); }
                break;
            }
            continue;
        }
        UINT slot = slotFor[i];
        UINT32 mt = 0;
        for (UINT k = 0; k < sc; k++) { if (slots[k].slot == slot) { mt = slots[k].targetId; break; } }
        const Panel* row = nullptr;
        if (mt != 0)
        {
            for (UINT j = 0; j < pc; j++) { if (panels[j].id == mt) { row = &panels[j]; break; } }
        }
        if (row == nullptr)
        {
            // No display for this panel yet - no free slot, or it has not arrived. The request stays
            // as it is; the note at the bottom of this function says what is missing and the next
            // pass tries again.
            continue;
        }
        // 0.2.0: ask for the clone pair instead of waiting for Windows to make one at arrival.
        // `display clone` tries each request shape validate-first, applies with save-to-database,
        // and keeps the result only when the panel then shares its source with this display and no
        // panel moved - otherwise it puts the previous layout back itself. A saved pair is what
        // Windows restores by itself at every later arrival, so this normally runs once per panel.
        {
            wchar_t cargs[96];
            StringCchPrintfW(cargs, ARRAYSIZE(cargs), L"display clone %u %u", live.id, row->id);
            wchar_t cloneOut[2048];
            cloneOut[0] = L'\0';
            int crc = 1;
            RunLkctl(cargs, cloneOut, ARRAYSIZE(cloneOut), &crc);
            Log(L"guard: clone t=%u onto LinkLock display t=%u -> %d", live.id, row->id, crc);
            if (crc == 0)
            {
                RememberPair(live.id, slot);
                pc = ReadPanels(panels, ARRAYSIZE(panels));
                continue;
            }
            Log(L"  %s", cloneOut);
        }
        // 0.1.6: there is no second shape. Windows either clone-paired the display (the `rides`
        // branch above) or it did not, and the honest outcome is to release the display and drop
        // the request. The 0.1.5 takeover - one SetDisplayConfig call that switched the panel's own
        // output off and moved the display onto its rectangle - is what left a monitor dead-linked,
        // so it is gone from this build: no takeover, no place onto a live panel, no `display
        // release` of a panel, no mode write under a paired panel.
        {
            if (slot < (UINT)kVirtSlotBase) { MarkUnpairedSlot(slot); }
            SetPanelLinked(live.id, false);
            Log(L"guard: no LinkLock display could be attached to t=%u (%s) - the request is dropped "
                L"and its display released, so nothing extra is left on the desktop and the window "
                L"stops showing a link that is not there; 'Turn LinkLock on' tries again",
                live.id, live.name);
        }
    }
    pc = ReadPanels(panels, ARRAYSIZE(panels));
    {
        bool stray = false;
        for (UINT j = 0; j < pc; j++)
        {
            const Panel& m = panels[j];
            if (!m.linklock) { continue; }
            bool standalone = false;
            for (UINT k = 0; k < sc; k++)
            {
                if (slots[k].slot >= (UINT)kVirtSlotBase && slots[k].targetId == m.id)
                { standalone = true; break; }
            }
            if (standalone) { continue; }
            bool preferred = false;
            for (UINT k = 0; k < sc; k++)
            {
                if (slots[k].targetId == m.id && slots[k].slot == gPreferSlot) { preferred = true; break; }
            }
            if (preferred) { continue; }
            bool riding = false;
            for (UINT k = 0; k < pc && !riding; k++)
            {
                if (panels[k].linklock) { continue; }
                if (panels[k].x == m.x && panels[k].y == m.y &&
                    panels[k].rw == m.rw && panels[k].rh == m.rh) { riding = true; }
            }
            for (UINT k = 0; k < gWatchCount && !riding; k++)
            {
                if (gWatch[k].x == m.x && gWatch[k].y == m.y &&
                    gWatch[k].rw == m.rw && gWatch[k].rh == m.rh) { riding = true; }
            }
            for (UINT k = 0; k < gTakenCount && !riding; k++)
            {
                if (gTaken[k].x == m.x && gTaken[k].y == m.y &&
                    gTaken[k].rw == m.rw && gTaken[k].rh == m.rh) { riding = true; }
                if (gTakenMirror[k] == m.id) { riding = true; }   // armed for a dark panel
                // ... or just created for a panel that is absent with a guard memory, on its way
                // to the remembered rectangle through the claim/snap path below.
                if (!riding && m.w >= 0)
                {
                    for (UINT k2 = 0; k2 < gWatchCount && !riding; k2++)
                    {
                        const Panel& mem = gWatch[k2];
                        if (IsTakenId(mem.id) || !IsLinked(mem.id) || IsOptedOut(mem.id)) { continue; }
                        bool liveNow = false;
                        for (UINT j2 = 0; j2 < pc; j2++)
                        {
                            if (!panels[j2].linklock && panels[j2].id == mem.id) { liveNow = true; break; }
                        }
                        if (liveNow) { continue; }
                        if (m.w >= mem.w && m.h >= mem.h && m.refresh == mem.refresh) { riding = true; }
                    }
                }
            }
            if (riding) { continue; }
            UINT slot = 0xFFFFFFFF;
            for (UINT k = 0; k < sc; k++) { if (slots[k].targetId == m.id) { slot = slots[k].slot; break; } }
            Log(L"LinkLock display t=%u stands at (%ld,%ld) %ux%u with nothing under it - releasing "
                L"it rather than leaving a second canvas on the desktop", m.id, m.x, m.y, m.rw, m.rh);
            if (slot != 0xFFFFFFFF) { MarkUnpairedSlot(slot); }
            stray = true;
        }
        if (stray) { return; }   // the next tick composes the wanted set without those slots
    }

    // Windows re-detects the topology when the desktop is reconfigured, and a dark output comes
    // back up under the very LinkLock display that holds its space. The guard used to answer by
    // taking over again, and that became a fight with the OS: every re-detect woke the panel,
    // every takeover slept it again (lktray.log 2026-12-03 13:08 - five wake/sleep pairs in thirty
    // seconds, her Sony flickering on her desk). A panel coming up under its own signal is her
    // waking the screen. The answer is to hand the area back and stay armed: `display release` is
    // the apply-database-current re-detect (measured 12:44) - the panel wakes in the place Windows
    // remembers, the LinkLock path steps off the desktop, and the monitor stays on the adapter, so
    // no second canvas appears in the meantime. The block below re-arms it the moment she lets the
    // panel go dark again.
    for (UINT t = 0; t < gTakenCount; t++)
    {
        const Panel& tk = gTaken[t];
        const Panel* awake = nullptr;
        for (UINT j = 0; j < pc; j++)
        {
            if (!panels[j].linklock && panels[j].id == tk.id) { awake = &panels[j]; break; }
        }
        if (awake == nullptr) { continue; }
        const Panel* mm = nullptr;
        for (UINT j = 0; j < pc; j++)
        {
            if (panels[j].linklock && panels[j].x == awake->x && panels[j].y == awake->y &&
                panels[j].rw == awake->rw && panels[j].rh == awake->rh) { mm = &panels[j]; break; }
        }
        if (mm == nullptr)
        {
            // The panel owns its area and no display rides it. If its display still stands on
            // the adapter (parked somewhere else), the click's takeover was interrupted - a tray
            // restart, or the display arriving after the click let go. Finish the job the same
            // way LinkLockPanel does it: one call, the panel sleeps, the display takes its place.
            UINT mid2 = TakenMirrorId(tk.id);
            Slot sl2[16];
            UINT slc2 = ReadSlots(sl2, ARRAYSIZE(sl2));
            const Slot* s2 = nullptr;
            for (UINT k = 0; k < slc2; k++)
            {
                if (!sl2[k].arrived || sl2[k].slot >= (UINT)kVirtSlotBase) { continue; }
                if (sl2[k].targetId == mid2) { s2 = &sl2[k]; break; }
                if (mid2 == 0 && sl2[k].w == awake->w && sl2[k].h == awake->h)
                {
                    bool named = false;   // some other record already owns this display
                    for (UINT q2 = 0; q2 < gTakenCount; q2++)
                    {
                        if (gTakenMirror[q2] == sl2[k].targetId) { named = true; break; }
                    }
                    if (!named) { s2 = &sl2[k]; break; }
                }
            }
            if (s2 != nullptr)
            {
                wchar_t targs[96];
                // 0.2.0: never a takeover (the program must not switch a live panel off). The panel
                // is awake beside its waiting display, so clone them - verified, or reverted.
                StringCchPrintfW(targs, ARRAYSIZE(targs), L"display clone %u %u", awake->id, s2->targetId);
                wchar_t tout[2048];
                tout[0] = L'\0';
                int trc = 1;
                RunLkctl(targs, tout, ARRAYSIZE(tout), &trc);
                if (trc == 0)
                {
                    gTakenMirror[t] = s2->targetId;
                    gTakenSlot[t] = s2->slot;
                    RebuildTakenText();
                    for (UINT k = 0; k < gWatchCount; k++)
                    {
                        if (gWatch[k].id == tk.id) { gWatch[k].phantom = false; break; }
                    }
                }
                Log(L"guard: panel t=%u is awake beside its waiting display t=%u - cloning them "
                    L"-> %d: %s", awake->id, s2->targetId, trc, tout);
            }
            continue;   // otherwise: the panel already owns its area, display armed off - quiet
        }
        // Which slot serves this display - remembered for the re-arm.
        UINT armSlot = kNoSlot;
        Slot sl[16];
        UINT slc = ReadSlots(sl, ARRAYSIZE(sl));
        for (UINT k = 0; k < slc; k++) { if (sl[k].targetId == mm->id) { armSlot = sl[k].slot; break; } }
        wchar_t pargs[128];
        StringCchPrintfW(pargs, ARRAYSIZE(pargs), L"display release %u %u", tk.id, mm->id);
        wchar_t rel[512];
        rel[0] = L'\0';
        int trc = 1;
        RunLkctl(pargs, rel, ARRAYSIZE(rel), &trc);
        // The release alone leaves the path in the OS database: the next re-detect puts the
        // display back beside the woken panel (measured mech-015j). Take the monitor off the
        // adapter too - the exact-set call below rebuilds the wanted slots without this one -
        // and the record keeps the slot for the re-arm.
        gUnpairedSlots |= (1u << armSlot);
        Panel upd = *awake;                 // the rectangle the panel woke in is the one to retake
        upd.phantom = true;
        upd.linklock = false;
        gTaken[t] = upd;
        if (trc == 0) { gTakenMirror[t] = mm->id; gTakenSlot[t] = armSlot; }
        RebuildTakenText();
        EnsureMirrors();
        Log(L"guard: t=%u woke under its display t=%u - handing the area back (release -> %d) and "
            L"parking the display off the adapter (slot %u); LinkLock retakes the space the moment "
            L"the panel goes dark again",
            tk.id, mm->id, trc, armSlot);
    }

    // The armed display whose panel has since gone dark again has to stand ON the rectangle - a
    // monitor with no desktop path holds no space. With the panel gone the rectangle is free, and
    // a free rectangle is the one apply the OS takes without an argument (`display on --at`,
    // tools/lk_disp.cpp).
    for (UINT t = 0; t < gTakenCount; t++)
    {
        const Panel& tk = gTaken[t];
        bool liveNow = false;
        for (UINT j = 0; j < pc; j++) { if (panels[j].id == tk.id) { liveNow = true; break; } }
        if (liveNow) { continue; }
        const Panel* onDesktop = nullptr;
        for (UINT j = 0; j < pc; j++)
        {
            if (panels[j].linklock && panels[j].id == gTakenMirror[t]) { onDesktop = &panels[j]; break; }
        }
        Slot sl[16];
        UINT slc = ReadSlots(sl, ARRAYSIZE(sl));
        UINT32 mid = TakenMirrorId(tk.id);
        const Slot* s = nullptr;
        for (UINT k = 0; k < slc; k++)
        {
            if (!sl[k].arrived || sl[k].slot >= (UINT)kVirtSlotBase) { continue; }
            if ((mid != 0 && sl[k].targetId == mid) ||
                (s == nullptr && sl[k].w == tk.w && sl[k].h == tk.h)) { s = &sl[k]; break; }
        }
        if (onDesktop != nullptr)
        {
            // On the desktop but slid off the rectangle (Windows parked it in a re-detect): snap
            // it back - the rectangle is free, which is the move SnapMirror allows.
            if (onDesktop->x != tk.x || onDesktop->y != tk.y ||
                onDesktop->rw != tk.rw || onDesktop->rh != tk.rh)
            {
                SnapMirror(onDesktop->id, tk.x, tk.y, L"retake after re-detect");
                gTakenMirror[t] = onDesktop->id;
            }
            continue;
        }
        if (s == nullptr)
        {
            // Off the adapter (the hand-back parked it there on purpose): the panel has gone dark
            // again, so the slot comes back. Clearing the unpaired mark and re-composing the
            // wanted set re-creates the monitor; its stored place is the panel's rectangle.
            if (gTakenSlot[t] != kNoSlot)
            {
                gUnpairedSlots &= ~(1u << gTakenSlot[t]);
                // (the phantom entry above puts the slot back into the wanted set on this call)
                Log(L"guard: panel t=%u is dark again - putting display slot %u back on the "
                    L"adapter for the retake", tk.id, gTakenSlot[t]);
                EnsureMirrors();
                pc = ReadPanels(panels, ARRAYSIZE(panels));
            }
            continue;
        }
        // On the adapter but not on the desktop (Windows kept the path out of the database):
        // put the path back on the remembered rectangle directly.
        wchar_t pargs[128];
        StringCchPrintfW(pargs, ARRAYSIZE(pargs), L"display on %u --at %ld,%ld",
                         s->targetId, tk.x, tk.y);
        wchar_t out[512];
        out[0] = L'\0';
        int trc = 1;
        RunLkctl(pargs, out, ARRAYSIZE(out), &trc);
        Log(L"guard: re-arming display t=%u on the remembered rectangle of panel t=%u -> %d",
            s->targetId, tk.id, trc);
        if (trc == 0) { gTakenMirror[t] = s->targetId; RebuildTakenText(); }
    }

    for (UINT i = 0; i < want; i++)
    {
        const Panel& p = phys[i];
        bool waiting = false;
        for (UINT j = 0; j < pc; j++)
        {
            if (panels[j].linklock && BigEnough(panels[j].w, panels[j].h, p.w, p.h))
            {
                waiting = true;
                break;
            }
        }
        if (waiting) { continue; }
        wchar_t note[128];
        StringCchPrintfW(note, ARRAYSIZE(note), L"LinkLock: nothing of a fitting size for panel t=%u "
                                                L"(%ux%u) - the adapter holds %u display(s)",
                         p.id, p.w, p.h, sc);
        static wchar_t lastNote[128] = L"";
        if (wcscmp(lastNote, note) != 0)
        {
            Log(L"%s", note);
            lstrcpynW(lastNote, note, ARRAYSIZE(lastNote));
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
// Whether a mirror may move at all is decided once, here, and the rule is about the DESTINATION. A
// mirror cannot be slid onto a rectangle a live panel is sitting on: measured again 2026-12-03 08:34
// with a 1920x1080 mirror at (7680,0) and the PVM-A250 panel at (7680,1080), `display place 256
// 7680 1080` validated and applied by SWAPPING the two - the panel ended up at (7680,0), its windows
// went with it, and the next guard tick wanted the swap back (the (0,0) / (9600,0) alternation at
// 2026-12-02 17:51). A rectangle that no panel is on is different: nothing gets displaced, and that
// is the move the app's guarantee depends on, because the rectangle of a panel that has left the
// display set is exactly a free rectangle.
static bool RectOverlap(long ax, long ay, long aw, long ah, long bx, long by, long bw, long bh)
{
    return ax < bx + bw && bx < ax + aw && ay < by + bh && by < ay + ah;
}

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
        bool taken = false;
        for (UINT i = 0; i < pc; i++)
        {
            if (panels[i].linklock) { continue; }
            if (RectOverlap(panels[i].x, panels[i].y, panels[i].rw, panels[i].rh,
                            x, y, m->rw, m->rh)) { taken = true; break; }
        }
        if (taken)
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
                Log(L"not moving mirror %s [%s]: a live panel sits on that rectangle, and Windows "
                    L"would move the panel instead of pairing", note, why);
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
// Is any LinkLock display of this mode present? Not "riding this panel's rectangle": while the panel
// is awake its LinkLock display waits clear of the panels' area on purpose (EnsureMirrors has the
// measurements), so a rectangle test answers "no" for a panel that is perfectly well guarded.
static const Panel* MirrorOfSize(const Panel* panels, UINT count, UINT w, UINT h)
{
    for (UINT i = 0; i < count; i++)
    {
        if (panels[i].linklock && panels[i].w == w && panels[i].h == h) { return &panels[i]; }
    }
    return nullptr;
}

// Put a LinkLock display onto a live panel's own rectangle: validate, then apply, and believe only
// the readback. This is the single measured shape that does it without moving the panel
// (build/logs/mech-015s.log 13:19:29: 'takeover keeping the source record -> 0', the display ends at
// the panel's rectangle, the panel's output sleeps, AllScreens and the desktop bounding box
// unchanged). `display place` onto a live panel's rectangle is NEVER used here: measured 08:34 it
// swaps the two surfaces and drags the panel - with her windows on it - across the desktop.
// Retried because the driver models the monitor a moment before the OS path for it exists; every
// refusal is logged with lk_disp's own text, so lktray.log says which step failed.
// TakeoverOntoPanel() is gone, with its forward declaration, in 0.1.6.
//
// It ran `lkctl display takeover <panelT> <displayT>`: one SetDisplayConfig call that switched the
// panel's own output off and moved the LinkLock display onto its desktop rectangle. That is NOT a
// LinkLock - the display stands on the rectangle with a desktop surface of its own, and the panel
// goes dark behind it. On 2026-12-03 13:55 that left her leftmost Samsung dead-linked with nothing
// in the window saying so, and the guard then defended the rectangle from the ini `taken` record on
// every five-second pass. A LinkLock is a second path onto the panel's own surface (one surface, two
// displays, both live) and 0.1.6 only ever asks Windows for that - see MirroredWith().

void LinkLockPanel(const Panel& p)
{
    // The window asking for LinkLock on a panel cancels an earlier "off for this panel". Under the
    // default (link_all_displays) almost every panel is already in the wanted set, so this is mostly
    // the undo of an opt-out; `linked` also covers a panel that was guarded when the default was off.
    SetPanelOptOut(p.id, false);
    SetPanelLinked(p.id, true);

    Panel panels[24];
    UINT pc = ReadPanels(panels, ARRAYSIZE(panels));
    if (MirrorOfSize(panels, pc, p.w, p.h) != nullptr)
    {
        Log(L"LinkLock %u (%s): a LinkLock display of %ux%u is already kept for it",
            p.id, p.name, p.w, p.h);
        return;
    }

    // This one click is a request for THIS display, so the allocator has to rank it first for the
    // round it is about to run. It used to be absent, and the mirror bought a few lines below went to
    // the highest-ranked panel instead - the pairing loop then placed it there, and the snap this
    // function used to do straight afterwards dragged that same mirror onto the requested panel's
    // rectangle. Two decisions about one mirror, one second apart: the OS resolved the rectangle
    // collision by swapping two physical panels' desktop positions and the user's windows moved.
    PreferPanel(p.id);

    // The click is the moment a retry is wanted: the unpairable-slot rule exists to stop the guard
    // re-creating a parked canvas every five seconds, not to refuse the user's request forever.
    ClearUnpairedSlots(L"user asked for LinkLock on this display");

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
            if (IsLinked(o.id) && !IsOptedOut(o.id)) { linked++; }   // each guarded panel keeps one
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

    // Arrival is asynchronous: the driver has to model the monitor before the display set lists it,
    // so give it the guard's own rhythm rather than declaring failure on the spot. What is waited for
    // is a LinkLock display of this panel's size, wherever it is parked.
    const Panel* m = nullptr;
    for (int tryNo = 0; tryNo < 6 && m == nullptr; tryNo++)
    {
        if (tryNo) { Sleep(1000); }
        pc = ReadPanels(panels, ARRAYSIZE(panels));
        m = MirrorOfSize(panels, pc, p.w, p.h);
    }
    if (m == nullptr)
    {
        // Nothing on the adapter. The window already says what happened, in its own words and read
        // back from the desktop ("LinkLock could not be turned on for ... - see lktray.log"), and a
        // modal box on the agent's own thread stops the tray icon, the guard and any other window
        // action until somebody clicks OK - on a machine nobody is sitting at, that wedges the app.
        Log(L"LinkLock %u (%s): no LinkLock display of %ux%u on the adapter after trying",
            p.id, p.name, p.w, p.h);
        return;
    }
    Log(L"LinkLock %u (%s): LinkLock display t=%u (%ux%u) is kept for it",
        p.id, p.name, m->id, m->w, m->h);

    // The display exists, but "kept for it" is only true once it rides THIS panel. A display that
    // waits somewhere else is a second canvas on her desktop, which is what she is asking about:
    // turning LinkLock on has to end with the pair, not with a monitor standing next to the panel.
    // Ask for the pairing here - validate first, always, because an unvalidated apply of a parked
    // display onto a live panel's rectangle swaps the two and moves the physical panel (measured
    // 2026-12-03 08:34).
    if (!MirroredWith(*m, p))
    {
        // The display is on the desktop but it is not mirrored with the clicked panel. What is NOT
        // on the table is the 0.1.5 answer (takeover: the panel's output switched off, the display
        // taking its rectangle), which is how one of her Samsungs ended up dead-linked. And the pair
        // cannot be forced afterwards: `display pair`/`display mirror` across adapters measure 87,
        // and rewriting the arrival rectangle Windows keeps for the slot (the elevated
        // build/slot-arrival-position.ps1 probe) only makes Windows displace the display instead of
        // merging it (mech-016, 2026-12-03 14:50). So the click ends one of two ways from here:
        // Windows' own pairing, or nothing on the desktop at all plus an honest status line.
        {
            // The click is answered one way or the other now; let the guard stop treating this
            // panel as the one being clicked before the 60 s preference runs out on its own.
            PreferPanel(0);
            // No takeover: keep the display only when it is doing its job - clone-paired with a
            // live panel (Windows' own pairing, shared source, one surface) or protecting a ghost
            // rectangle. A display parked with nothing under it is released instead: turning
            // LinkLock on may never leave a second canvas on the desktop, which is the whole
            // complaint this release fixes.
            bool riding = false;
            Panel rows[24];
            UINT rc = ReadPanels(rows, ARRAYSIZE(rows));
            for (UINT j = 0; j < rc && !riding; j++)
            {
                // Mirrored with SOME panel: keeping it is right (one surface, no extra canvas),
                // even though it is not the panel that was clicked - Windows pairs what it pairs.
                if (MirroredWith(*m, rows[j])) { riding = true; }
            }
            if (riding)
            {
                Log(L"LinkLock %u: display t=%u is clone-paired at (%ld,%ld) %ux%u but not with the "
                    L"clicked panel - Windows pairs what it pairs; the display stays, one surface, "
                    L"no extra canvas", p.id, m->id, m->x, m->y, m->rw, m->rh);
            }
            else
            {
                UINT slot = 0xFFFFFFFF;
                Slot sl[16];
                UINT sc2 = ReadSlots(sl, ARRAYSIZE(sl));
                for (UINT j = 0; j < sc2; j++) { if (sl[j].targetId == m->id) { slot = sl[j].slot; break; } }
                if (slot != 0xFFFFFFFF) { MarkUnpairedSlot(slot); }
                Log(L"LinkLock %u: display t=%u neither paired with a panel nor took over the clicked "
                    L"one - it has been released again, nothing extra is left on the desktop",
                    p.id, m->id);
                EnsureMirrors();
            }
        }
    }
    else
    {
        Log(L"LinkLock %u (%s): its display t=%u already sits on this display at (%ld,%ld) %ux%u - "
            L"one surface, both show the same picture", p.id, p.name, m->id, p.x, p.y, p.rw, p.rh);
    }
}

// Release the mirror that guards one panel: that panel's area becomes ordinary desktop again,
// and Windows is free to collapse it. Everything else stays guarded.
void UnlinkPanel(UINT32 panelId)
{
    Panel panels[24];
    UINT pc = ReadPanels(panels, ARRAYSIZE(panels));
    const Panel* self = nullptr;
    for (UINT i = 0; i < pc; i++) { if (panels[i].id == panelId) { self = &panels[i]; break; } }
    Panel phantomRec = {};
    if (self == nullptr)
    {
        // A taken-over panel is dark by design: its LinkLock display stands in the desktop
        // rectangle and the panel itself is the thing the user sees. "Turn LinkLock off" has to
        // work through the record, not only through a live row.
        for (UINT i = 0; i < gTakenCount; i++)
        {
            if (gTaken[i].id == panelId) { phantomRec = gTaken[i]; self = &phantomRec; break; }
        }
        if (self == nullptr) { Log(L"unlink: display %u is gone", panelId); return; }
        Log(L"unlink: t=%u is taken over (output off, display holds (%ld,%ld)) - releasing "
            L"through the record", panelId, self->x, self->y);
    }

    // Say so before the mirror goes: the guard runs on a timer, and without this it would treat the
    // missing mirror as damage and repair it a few seconds later. Taking the panel out of the wanted
    // set is what makes the choice stick; the off-mark alone only says "not now".
    SetPanelLinked(panelId, false);
    SetPanelOptOut(panelId, true);
    for (UINT i = 0; i < gTakenCount; i++)
    {
        if (gTaken[i].id == panelId && gTakenSlot[i] != kNoSlot) { gUnpairedSlots &= ~(1u << gTakenSlot[i]); }
    }
    // The panel wakes the moment the mirror leaves the adapter (measured 2026-12-03 12:15:30: the
    // exact set without the monitor put PVM-A250 back live at its old rectangle on its own), so the
    // takeover record goes with the mirror.
    SetPanelTaken(*self, false);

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

    // Three kinds of LinkLock display, and each one is kept by a different piece of state. Taking the
    // path off the live desktop - `lkctl display off <target>` - releases none of them: that command
    // removes a path from the active set while the monitor stays on the adapter, and the guard's next
    // exact-set call brings the path back inside a second. Measured 2026-12-03 08:01: pressing
    // "Remove selected display" on the stray 4K display at (9600,0) changed nothing at all, which is
    // how "I can't turn it off through the app anymore" started.
    // A display from "Add one virtual display" is held by an entry in the `virtual=` line of
    // lktray.ini, so that entry is what has to go. The scan runs from the end: standalone displays are
    // pinned to adapter slots by their position in the list (kVirtSlotBase + index), and dropping a
    // later match leaves the earlier entries on the slots Windows already remembers their position and
    // scale for.
    const Panel* vm = nullptr;
    for (UINT k = 0; k < pc; k++) { if (panels[k].id == targetId) { vm = &panels[k]; break; } }
    if (vm != nullptr)
    {
        for (int j = g_set.virtCount - 1; j >= 0; j--)
        {
            if (g_set.virt[j].w != vm->w || g_set.virt[j].h != vm->h ||
                g_set.virt[j].refresh != vm->refresh) { continue; }
            Log(L"release: t=%u is a standalone display (%ux%u @ %u Hz) -> dropped from the "
                L"standalone list (%d left)", targetId, g_set.virt[j].w, g_set.virt[j].h,
                g_set.virt[j].refresh, g_set.virtCount - 1);
            for (int k = j; k + 1 < g_set.virtCount; k++) { g_set.virt[k] = g_set.virt[k + 1]; }
            g_set.virtCount--;
            SaveSettings();
            EnsureMirrors();
            DoSync(L"after release");
            return;
        }
    }

    // A mirror the pairing never managed to attach. Such a mirror exists because one panel asked for
    // LinkLock and could not be paired with it, so the request behind it is what has to go: dropping
    // that request makes the exact set smaller, and a monitor outside the exact set departs for good.
    for (int i = 0; i < g_set.linkedCount; i++)
    {
        const UINT32 pid = g_set.linked[i];
        const Panel* pp = nullptr;
        for (UINT k = 0; k < pc; k++) { if (panels[k].id == pid) { pp = &panels[k]; break; } }
        if (pp == nullptr)
        {
            // The panel is dark because this very display holds its rectangle. "Remove this
            // display" is how that pair is switched off, so the panel's request is what goes.
            for (UINT k = 0; k < gTakenCount; k++) { if (gTaken[k].id == pid) { pp = &gTaken[k]; break; } }
            if (pp == nullptr) { continue; }
            Log(L"release: mirror t=%u holds the rectangle of a panel whose output sleeps (t=%u) -> "
                L"switching LinkLock off for it", targetId, pid);
            UnlinkPanel(pid);
            EnsureMirrors();
            DoSync(L"after release");
            return;
        }
        if (MirrorHoldingRect(panels, pc, pp->w, pp->h, pp->x, pp->y) != nullptr) { continue; }
        Log(L"release: mirror t=%u stands unpaired -> switching LinkLock off for panel t=%u (%s) "
            L"instead of only turning the path off", targetId, pid, pp->name);
        UnlinkPanel(pid);
        // The request is gone, so the set the adapter holds is one monitor too big. Nothing else in
        // the guard notices a monitor that nothing is asking for, so this is where it gets released.
        EnsureMirrors();
        DoSync(L"after release");
        return;
    }

    // No request left behind it: a spare from the mirror budget. Lower the budget so the exact set
    // stops holding it, then let the guard's own call release the monitor.
    if (g_set.maxMirrors > 0)
    {
        g_set.maxMirrors--;
        SaveSettings();
        Log(L"release: mirror t=%u had no request behind it, max_mirrors -> %d", targetId,
            g_set.maxMirrors);
    }
    EnsureMirrors();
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

// Put everything back: every virtual display goes, and the requests behind them go in the same click.
void RestoreEverything(void)
{
    // The requests have to go with the displays. `clear` alone emptied the adapter and the guard's own
    // next tick rebuilt every mirror from the wanted set: measured 2026-12-03 08:00:35
    // "clear (mirrors) -> 0" followed by 08:00:38 "desired set [set 3840x2160@60 --mirror] -> 0" - the
    // "Remove all virtual displays" button looked as if it did nothing, and the displays that came
    // back a few seconds later were the ones she had just tried to get rid of.
    g_set.linkedCount = 0;
    g_set.noLinkCount = 0;
    g_set.virtCount = 0;
    ClearUnpairedSlots(L"every LinkLock request removed");
    // The default (every real display guarded) has to go off here too. Leaving it on with empty lists
    // means the next guard tick reads "guard every panel" and rebuilds exactly the displays this click
    // was asked to remove - the 08:00:35 "clear -> 0" then 08:00:38 "desired set -> 0" loop. Turning
    // the default off is what makes "Remove all" mean what its own confirmation says: nothing is
    // rebuilt, and "Turn LinkLock on" for a display starts that one again (it lands in `linked`, which
    // IsLinked reads when the default is off). A fresh install still gets the default on.
    g_set.linkAllDisplay = 0;
    SaveSettings();
    PreferPanel(0);

    // `lkctl display restore` used to come first. It replays a topology snapshot written by
    // `lkctl display save`, which this app never takes: with no snapshot it fails (measured
    // "display restore -> 1"), and with one it re-arranges the physical panels - the opposite of what
    // a button whose promise is "the panels keep their own areas" should do.
    int rc = 1;
    RunLkctl(L"clear", nullptr, 0, &rc);
    Log(L"clear (every request and every virtual display) -> %d", rc);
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

    // LinkLock was asked for - by the window, once - and then could not be had because the adapter was
    // not there: at startup EnsureMirrors() ran against a machine whose software-device node had gone
    // (a reboot, or a driver host that hit its restart limit), and nothing in the loop below ever asks
    // again, because every watched panel is present and only a missing panel would be noticed. Ask
    // again on a minute's cadence, so a machine that genuinely cannot produce the adapter does not fill
    // its log every five seconds; the wizard's SYSTEM task recreates the node in between.
    {
        static ULONGLONG nextTry = 0;
        UINT assign[16];
        UINT wantN = AssignPanels(panels, pc, assign, ARRAYSIZE(assign));
        bool haveMirror = false;
        for (UINT i = 0; i < pc; i++) { if (panels[i].linklock) { haveMirror = true; break; } }
        if (!haveMirror && (wantN > 0 || g_set.virtCount > 0) && GetTickCount64() >= nextTry)
        {
            nextTry = GetTickCount64() + 60000;
            Log(L"LinkLock is wanted for %u display(s) and the desktop holds none - asking again "
                L"(the adapter was probably not there)", wantN);
            EnsureMirrors();
        }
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

            // A panel that is awake keeps its own rectangle, and a LinkLock display cannot share it -
            // EnsureMirrors carries the measurements for why (clone-attach validates as 87, and a
            // `display place` onto a panel's rectangle displaces the panel). So there is nothing to
            // repair while the panel is here: the mirror waits clear of the panels' area. What this
            // tick is for is the moment the panel leaves, below, when its rectangle is free.
            continue;
        }

        // The panel is gone: the rectangle it occupied is exactly what the windows on it need.
        // A panel its LinkLock display is holding (or that was handed back and stays armed) is
        // gone BY DESIGN - saying so every five seconds is what filled lktray.log at 13:08.
        if (!IsTakenId(want.id))
        {
            Log(L"panel %u (%s) is no longer in the display set", want.id, want.name);
        }
        if (!g_set.autoSnap) { continue; }

        // Is something already covering the rectangle? A mirror that was riding the panel when it
        // dropped keeps the area on its own, and that is the guarantee working. Otherwise the
        // rectangle is free and one of the waiting mirrors moves onto it.
        bool held = false;
        for (UINT i = 0; i < pc; i++)
        {
            if (panels[i].linklock && panels[i].x == want.x && panels[i].y == want.y &&
                panels[i].rw == want.rw && panels[i].rh == want.rh)
            {
                if (!IsTakenId(want.id))
                {
                    Log(L"  mirror t=%u already holds (%ld,%ld) - nothing to do",
                        panels[i].id, want.x, want.y);
                }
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
        RetireTakenRecords();     // a 0.1.5 desktop is woken before anything else is composed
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
