// dpi_probe.cpp - read-only survey of what Windows applies as per-monitor scale.
// Prints one line per active display: device path, connector type, PnP instance id, the mode in
// effect and the panel's preferred mode, the DPI Windows applies (effective + raw), and the scale
// range from the undocumented GET_SCALING packet (relative steps around the recommended scale).
// Then dumps both registry scale stores. The packet numbers are what decode DpiValue - the
// encoding is not documented, so it has to be measured.
//   out\dpi_probe.exe                                  (no arguments, no side effects)
//   out\dpi_probe.exe scale <targetId> <percent>       SET_SCALING (-4) on one display, then read
//                                                      it back. This is the write half the tray's
//                                                      scaling control needs; targetId comes from
//                                                      `lkctl display panels`.
#define WIN32_LEAN_AND_MEAN
// shellscalingapi.h hides GetDpiForMonitor unless the NTDDI level is Win8 or newer.
#define WINVER 0x0A00
#define _WIN32_WINNT 0x0A00
#define NTDDI_VERSION 0x0A000000
#include <windows.h>
#include <shellscalingapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>
#include <string>
#include <vector>

#pragma comment(lib, "shcore.lib")
#pragma comment(lib, "advapi32.lib")

// Per-monitor scale is kept in two undocumented DisplayConfig packets that the Settings app uses.
// The 10.0.26100 SDK header stops at device-info type 17, so the shapes are declared here; measured
// on this machine, -3 answers for every active path including LockLink's own virtual targets.
// Both are keyed on the SOURCE id, so a clone pair (a panel and its LockLink mirror) shares one
// value and a standalone virtual display has its own. A step indexes the fixed ladder below and is
// relative to that display's RECOMMENDED entry, which Windows derives from the EDID physical size:
// applied = ladder[recommended + curScaleRel]. The registry DpiValue holds the same relative step.
static const int kScaleLadder[] = { 100, 125, 150, 175, 200, 225, 250, 300, 350, 400, 450, 500 };

struct LkScaleGet
{
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;   // DISPLAYCONFIG_DEVICE_INFO_TYPE -3
    INT32 minScaleRel;
    INT32 curScaleRel;
    INT32 maxScaleRel;
};

// The write half, measured shape: type -4, 24 bytes (the 20-byte header plus one relative step).
// Keyed on the SOURCE id exactly like the GET packet, so this scales a clone pair together and a
// standalone virtual display on its own.
struct LkScaleSet
{
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;   // DISPLAYCONFIG_DEVICE_INFO_TYPE -4
    INT32 scaleRel;
};

static int LadderIndex(int percent)
{
    int best = 0;
    for (int i = 0; i < (int)(sizeof(kScaleLadder) / sizeof(kScaleLadder[0])); i++)
    {
        if (kScaleLadder[i] <= percent) { best = i; }
    }
    return best;
}

static int LadderAt(int index)
{
    const int n = (int)(sizeof(kScaleLadder) / sizeof(kScaleLadder[0]));
    if (index < 0 || index >= n) { return 0; }
    return kScaleLadder[index];
}

// The scale stores are keyed by an EDID-derived "monitor unique name" plus a MD5 tail, NOT by the
// PnP instance id, so a per-path lookup by PnP id can never hit. Dump both stores instead and join
// them by prefix (vendor + product + serial).
static void DumpScaleStore(HKEY root, const wchar_t* path)
{
    HKEY h = nullptr;
    if (RegOpenKeyExW(root, path, 0, KEY_READ, &h) != ERROR_SUCCESS)
    {
        wprintf(L"  (absent)\n");
        return;
    }
    for (DWORD i = 0; ; i++)
    {
        wchar_t name[512];
        DWORD nChars = (DWORD)(sizeof(name) / sizeof(name[0]));
        if (RegEnumKeyExW(h, i, name, &nChars, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) { break; }
        HKEY s = nullptr;
        if (RegOpenKeyExW(h, name, 0, KEY_READ, &s) != ERROR_SUCCESS) { continue; }
        DWORD v = 0, type = 0, size = sizeof(v);
        if (RegQueryValueExW(s, L"DpiValue", nullptr, &type, (BYTE*)&v, &size) == ERROR_SUCCESS &&
            type == REG_DWORD)
        {
            wprintf(L"  rel %+d  %ls\n", (int)v, name);
        }
        RegCloseKey(s);
    }
    RegCloseKey(h);
}

// The PnP instance id EnumDisplayDevices reports for a \\.\DISPLAYn path. It is NOT the scale-store
// key (that is an EDID-derived name, see DumpScaleStore); it joins the path to the Enum tree and to
// `lkctl display edid`.
static void InstanceIdFor(const wchar_t* gdiPath, wchar_t* out, size_t outChars)
{
    out[0] = L'\0';
    if (gdiPath[0] == L'\0') { return; }
    for (UINT32 a = 0; ; a++)
    {
        DISPLAY_DEVICEW ad = {};
        ad.cb = sizeof(ad);
        if (!EnumDisplayDevicesW(nullptr, a, &ad, 0)) { break; }
        if (wcscmp(ad.DeviceName, gdiPath) != 0) { continue; }
        for (UINT32 m = 0; ; m++)
        {
            DISPLAY_DEVICEW md = {};
            md.cb = sizeof(md);
            if (!EnumDisplayDevicesW(ad.DeviceName, m, &md, 0)) { break; }
            wcscpy_s(out, outChars, md.DeviceID);
            return;
        }
        return;
    }
}

struct MatchCtx
{
    const wchar_t* GdiPath;
    HMONITOR Out;
};

// The HMONITOR carrying the applied DPI is the one whose GDI name equals the path's source name
// ("\\.\DISPLAY2" and friends). Matching on the adapter LUID alone is ambiguous when one adapter
// drives several displays; matching on the desktop rectangle is ambiguous for mirrored displays.
static BOOL CALLBACK MonitorEnum(HMONITOR h, HDC, LPRECT, LPARAM l)
{
    MatchCtx* c = (MatchCtx*)l;
    MONITORINFOEXW mi = {};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(h, &mi)) { return TRUE; }
    if (wcscmp(mi.szDevice, c->GdiPath) == 0)
    {
        c->Out = h;
        return FALSE;
    }
    return TRUE;
}

// Connector type as the topology reports it - the GUI needs this to label a panel the way
// Windows does ("HDMI", "DisplayPort", ...).
static const wchar_t* OutTechName(UINT32 tech)
{
    switch (tech)
    {
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HDMI:            return L"HDMI";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL:        return L"Internal";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EMBEDDED: return L"DP embedded";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EXTERNAL: return L"DisplayPort";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HD15:            return L"VGA";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DVI:             return L"DVI";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_UDI_EMBEDDED:
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_UDI_EXTERNAL:    return L"UDI";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_LVDS:            return L"LVDS";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_OTHER:           return L"Other";
    default:                                              return L"unknown";
    }
}

// Resolve the target id that `lkctl display panels` prints to the source path behind it: the GDI
// name ChangeDisplaySettingsEx needs plus the adapter/source pair the device-info packets need.
// Any of the three outputs may be NULL.
static bool SourceOfTarget(UINT32 targetId, wchar_t* gdiOut, LUID* adapterOut, UINT32* srcOut)
{
    UINT32 pathCount = 0, modeCount = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS)
    {
        return false;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(),
                           nullptr) != ERROR_SUCCESS)
    {
        return false;
    }
    for (UINT32 i = 0; i < pathCount; i++)
    {
        if (paths[i].targetInfo.id != targetId) { continue; }
        if (gdiOut != nullptr)
        {
            gdiOut[0] = L'\0';
            DISPLAYCONFIG_SOURCE_DEVICE_NAME src = {};
            src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            src.header.size = sizeof(src);
            src.header.adapterId = paths[i].sourceInfo.adapterId;
            src.header.id = paths[i].sourceInfo.id;
            if (DisplayConfigGetDeviceInfo(&src.header) == ERROR_SUCCESS)
            {
                wcscpy_s(gdiOut, 64, src.viewGdiDeviceName);
            }
        }
        if (adapterOut != nullptr) { *adapterOut = paths[i].sourceInfo.adapterId; }
        if (srcOut != nullptr) { *srcOut = paths[i].sourceInfo.id; }
        return true;
    }
    return false;
}

// Effective scale of the desktop monitor behind a GDI source path, in percent (0 = no rect).
static int EffectivePercent(const wchar_t* gdiPath)
{
    if (gdiPath[0] == L'\0') { return 0; }
    MatchCtx ctx{ gdiPath, nullptr };
    EnumDisplayMonitors(nullptr, nullptr, MonitorEnum, (LPARAM)&ctx);
    if (ctx.Out == nullptr) { return 0; }
    UINT eff = 0, raw = 0;
    if (GetDpiForMonitor(ctx.Out, MDT_EFFECTIVE_DPI, &eff, &raw) != S_OK) { return 0; }
    return (int)((double)eff * 100.0 / 96.0);
}

// Set one display's scale the way the Settings app does, then prove what actually happened:
// the -3 packet (what Windows holds) and the applied DPI (what the shell repaints).
static int CmdScale(int targetId, int percent)
{
    UINT32 pathCount = 0, modeCount = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS)
    {
        wprintf(L"GetDisplayConfigBufferSizes failed\n");
        return 1;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(),
                           nullptr) != ERROR_SUCCESS)
    {
        wprintf(L"QueryDisplayConfig failed\n");
        return 1;
    }

    DISPLAYCONFIG_PATH_INFO* hit = nullptr;
    for (UINT32 i = 0; i < pathCount; i++)
    {
        if (paths[i].targetInfo.id == (UINT32)targetId) { hit = &paths[i]; break; }
    }
    if (hit == nullptr)
    {
        wprintf(L"no active display with target id %d; active ids:\n", targetId);
        for (UINT32 i = 0; i < pathCount; i++) { wprintf(L"  t=%u\n", paths[i].targetInfo.id); }
        return 1;
    }

    DISPLAYCONFIG_PATH_TARGET_INFO& t = hit->targetInfo;
    wchar_t srcPath[64] = L"";
    DISPLAYCONFIG_SOURCE_DEVICE_NAME src = {};
    src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
    src.header.size = sizeof(src);
    src.header.adapterId = hit->sourceInfo.adapterId;
    src.header.id = hit->sourceInfo.id;
    if (DisplayConfigGetDeviceInfo(&src.header) == ERROR_SUCCESS)
    {
        wcscpy_s(srcPath, src.viewGdiDeviceName);
    }

    LkScaleGet before = {};
    before.header.type = (DISPLAYCONFIG_DEVICE_INFO_TYPE)-3;
    before.header.size = sizeof(before);
    before.header.adapterId = t.adapterId;
    before.header.id = hit->sourceInfo.id;
    LONG rc = DisplayConfigGetDeviceInfo(&before.header);
    if (rc != ERROR_SUCCESS)
    {
        wprintf(L"GET_SCALING (-3) failed rc=%ld\n", rc);
        return 1;
    }

    int effPct = EffectivePercent(srcPath);
    // rel 0 is the display's recommended rung; recover it from where the value sits right now.
    int recIdx = LadderIndex(effPct != 0 ? effPct : 100) - before.curScaleRel;
    int rel = LadderIndex(percent) - recIdx;
    if (rel < before.minScaleRel) { rel = before.minScaleRel; }
    if (rel > before.maxScaleRel) { rel = before.maxScaleRel; }

    wprintf(L"t=%u src=%u %ls: before rel %+d [%+d..%+d] rec %d%% eff %d%% | want %d%% -> rel %+d\n",
            t.id, hit->sourceInfo.id, srcPath, before.curScaleRel, before.minScaleRel,
            before.maxScaleRel, LadderAt(recIdx), effPct, percent, rel);

    LkScaleSet st = {};
    st.header.type = (DISPLAYCONFIG_DEVICE_INFO_TYPE)-4;
    st.header.size = sizeof(st);
    st.header.adapterId = t.adapterId;
    st.header.id = hit->sourceInfo.id;
    st.scaleRel = rel;
    rc = DisplayConfigSetDeviceInfo(&st.header);
    wprintf(L"SET_SCALING (-4, size %u) rc=%ld\n", (unsigned)sizeof(st), rc);
    if (rc != ERROR_SUCCESS) { return 1; }

    // What Windows holds now, before any notification: this is the part the GUI has to trust.
    LkScaleGet after = {};
    after.header.type = (DISPLAYCONFIG_DEVICE_INFO_TYPE)-3;
    after.header.size = sizeof(after);
    after.header.adapterId = t.adapterId;
    after.header.id = hit->sourceInfo.id;
    LONG rc2 = DisplayConfigGetDeviceInfo(&after.header);
    wprintf(L"readback (no broadcast yet): rc=%ld rel %+d  eff %d%%\n",
            rc2, rc2 == ERROR_SUCCESS ? after.curScaleRel : 0, EffectivePercent(srcPath));

    PostMessageW(HWND_BROADCAST, WM_DISPLAYCHANGE, 0, 0);
    PostMessageW(HWND_BROADCAST, WM_SETTINGCHANGE, 0, 0);
    Sleep(800);
    rc2 = DisplayConfigGetDeviceInfo(&after.header);
    wprintf(L"after WM_DISPLAYCHANGE+WM_SETTINGCHANGE broadcast: rel %+d  eff %d%%\n",
            rc2 == ERROR_SUCCESS ? after.curScaleRel : 0, EffectivePercent(srcPath));
    return 0;
}

// Put one display into a mode Windows offers it. Needed for virtual displays: a LinkLock monitor
// arrives in 800x600 even though its own preferred mode is the requested one, and the scale ladder
// Windows offers depends on the mode that is actually current. Only ever used on a standalone
// display - ChangeDisplaySettingsEx on a clone path is forbidden, see the header note.
static int CmdMode(int targetId, int width, int height, int hz)
{
    wchar_t gdi[64] = L"";
    if (!SourceOfTarget(targetId, gdi, nullptr, nullptr))
    {
        wprintf(L"no active display with target id %d\n", targetId);
        return 1;
    }

    DEVMODEW dm = {};
    dm.dmSize = sizeof(dm);
    bool found = false;
    for (DWORD i = 0; EnumDisplaySettingsW(gdi, i, &dm); i++)
    {
        if ((int)dm.dmPelsWidth == width && (int)dm.dmPelsHeight == height &&
            (hz == 0 || (int)dm.dmDisplayFrequency == hz))
        {
            found = true;
            break;
        }
    }
    if (!found)
    {
        wprintf(L"%s does not offer %dx%d@%d; modes on offer:\n", gdi, width, height, hz);
        for (DWORD i = 0; EnumDisplaySettingsW(gdi, i, &dm); i++)
        {
            wprintf(L"  %ux%u@%u\n", dm.dmPelsWidth, dm.dmPelsHeight, dm.dmDisplayFrequency);
        }
        return 1;
    }
    // flags 0 = apply for this session only, nothing written to the registry: a virtual display is
    // recreated by lkctl set anyway, and an experiment should not leave mode settings behind.
    LONG l = ChangeDisplaySettingsExW(gdi, &dm, nullptr, 0, nullptr);
    wprintf(L"%s -> %dx%d@%u: ChangeDisplaySettingsEx rc=%ld\n", gdi, width, height,
            dm.dmDisplayFrequency, l);
    Sleep(1200);

    LUID adapter = {};
    UINT32 srcId = 0;
    if (!SourceOfTarget(targetId, gdi, &adapter, &srcId)) { return 1; }
    LkScaleGet sc = {};
    sc.header.type = (DISPLAYCONFIG_DEVICE_INFO_TYPE)-3;
    sc.header.size = sizeof(sc);
    sc.header.adapterId = adapter;
    sc.header.id = srcId;
    LONG rc = DisplayConfigGetDeviceInfo(&sc.header);
    wprintf(L"after the mode change: GET_SCALING rc=%ld rel %+d [%+d..%+d]  eff %d%%\n",
            rc, rc == ERROR_SUCCESS ? sc.curScaleRel : 0, rc == ERROR_SUCCESS ? sc.minScaleRel : 0,
            rc == ERROR_SUCCESS ? sc.maxScaleRel : 0, EffectivePercent(gdi));
    return l == DISP_CHANGE_SUCCESSFUL ? 0 : 1;
}

int wmain(int argc, wchar_t** argv)
{
    // GetDpiForMonitor reports 96 DPI and virtualised rectangles from a DPI-UNAWARE process: an
    // earlier run of this tool claimed 100% for two panels actually running at 150% and called a
    // 3840x2160 panel 2560x1440. Nothing read here is trustworthy before the awareness is set.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    if (argc >= 4 && wcscmp(argv[1], L"scale") == 0)
    {
        return CmdScale(_wtoi(argv[2]), _wtoi(argv[3]));
    }
    if (argc >= 4 && wcscmp(argv[1], L"mode") == 0)
    {
        int w = 0, h = 0, hz = 0;
        if (swscanf(argv[3], L"%dx%d@%d", &w, &h, &hz) < 2)
        {
            wprintf(L"bad mode '%s'; use WxH or WxH@Hz\n", argv[3]);
            return 1;
        }
        return CmdMode(_wtoi(argv[2]), w, h, hz);
    }

    // Topology first: paths give us the LUID + source id that the physical-monitor API needs.
    UINT32 pathCount = 0, modeCount = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS)
    {
        wprintf(L"GetDisplayConfigBufferSizes failed\n");
        return 1;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(),
                           nullptr) != ERROR_SUCCESS)
    {
        wprintf(L"QueryDisplayConfig failed\n");
        return 1;
    }

    for (UINT32 i = 0; i < pathCount; i++)
    {
        DISPLAYCONFIG_PATH_INFO& p = paths[i];
        DISPLAYCONFIG_PATH_TARGET_INFO& t = p.targetInfo;

        DISPLAYCONFIG_TARGET_DEVICE_NAME tgt = {};
        tgt.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        tgt.header.size = sizeof(tgt);
        tgt.header.adapterId = t.adapterId;
        tgt.header.id = t.id;
        BOOL haveTgt = (DisplayConfigGetDeviceInfo(&tgt.header) == ERROR_SUCCESS);

        wchar_t srcPath[64] = L"";
        DISPLAYCONFIG_SOURCE_DEVICE_NAME src = {};
        src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        src.header.size = sizeof(src);
        src.header.adapterId = p.sourceInfo.adapterId;
        src.header.id = p.sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&src.header) == ERROR_SUCCESS)
        {
            wcscpy_s(srcPath, src.viewGdiDeviceName);
        }

        // Mode in effect. The desktop (source) resolution is the pixel count scaling is
        // computed against; the target mode is what the panel actually runs at.
        UINT32 w = 0, h = 0, refresh = 0;
        if (p.sourceInfo.modeInfoIdx != DISPLAYCONFIG_PATH_MODE_IDX_INVALID)
        {
            const DISPLAYCONFIG_MODE_INFO& m = modes[p.sourceInfo.modeInfoIdx];
            if (m.infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
            {
                w = m.sourceMode.width;
                h = m.sourceMode.height;
            }
        }
        if (w == 0 && p.targetInfo.modeInfoIdx != DISPLAYCONFIG_PATH_MODE_IDX_INVALID)
        {
            const DISPLAYCONFIG_MODE_INFO& m = modes[p.targetInfo.modeInfoIdx];
            if (m.infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET)
            {
                w = m.targetMode.targetVideoSignalInfo.activeSize.cx;
                h = m.targetMode.targetVideoSignalInfo.activeSize.cy;
            }
        }
        DISPLAYCONFIG_TARGET_PREFERRED_MODE pref = {};
        pref.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_PREFERRED_MODE;
        pref.header.size = sizeof(pref);
        pref.header.adapterId = t.adapterId;
        pref.header.id = t.id;
        UINT32 prefW = 0, prefH = 0;
        if (DisplayConfigGetDeviceInfo(&pref.header) == ERROR_SUCCESS)
        {
            prefW = pref.width;
            prefH = pref.height;
        }
        if (t.refreshRate.Numerator && t.refreshRate.Denominator)
        {
            refresh = (UINT32)(t.refreshRate.Numerator / t.refreshRate.Denominator);
        }

        // The scale range Windows offers for this path and where it currently sits. Keyed on the
        // SOURCE id: two paths in one clone group (a panel and its LockLink mirror) share the value.
        LkScaleGet sc = {};
        sc.header.type = (DISPLAYCONFIG_DEVICE_INFO_TYPE)-3;
        sc.header.size = sizeof(sc);
        sc.header.adapterId = t.adapterId;
        sc.header.id = p.sourceInfo.id;
        LONG scaleRc = DisplayConfigGetDeviceInfo(&sc.header);

        // Not the scale key (see DumpScaleStore) but the PnP id of the monitor behind the path -
        // useful for joining to the Enum tree and to `lkctl display edid`.
        wchar_t instId[256] = L"";
        InstanceIdFor(srcPath, instId, 256);

        int eff = 0, raw = 0;
        if (srcPath[0] != L'\0')
        {
            MatchCtx ctx{ srcPath, nullptr };
            EnumDisplayMonitors(nullptr, nullptr, MonitorEnum, (LPARAM)&ctx);
            if (ctx.Out != nullptr)
            {
                GetDpiForMonitor(ctx.Out, MDT_EFFECTIVE_DPI, (UINT*)&eff, (UINT*)&raw);
            }
        }

        UINT32 effPct = eff ? (UINT)((double)eff * 100.0 / 96.0) : 0;
        wchar_t scale[96] = L"(GET_SCALING -3 failed)";
        if (scaleRc == ERROR_SUCCESS)
        {
            // The recommended rung is whatever the applied value would sit on at rel 0.
            int recIdx = eff ? LadderIndex((int)effPct) - sc.curScaleRel : 0;
            swprintf_s(scale, (int)(sizeof(scale) / sizeof(scale[0])),
                       L"rel %+d [%+d..%+d] -> %d%% (rec %d%%)",
                       sc.curScaleRel, sc.minScaleRel, sc.maxScaleRel,
                       LadderAt(recIdx + sc.curScaleRel), LadderAt(recIdx));
        }

        wprintf(L"%-11ls | %-11ls | %-46ls | %4lux%-4lu@%-2lu | pref %4lux%-4lu | eff %3d (%3u%%) raw %3d | %-38ls | src %2u | %ls\n",
                srcPath, OutTechName(t.outputTechnology), instId[0] ? instId : L"(no id)",
                w, h, refresh, prefW, prefH,
                eff, effPct, raw, scale, p.sourceInfo.id,
                haveTgt ? tgt.monitorFriendlyDeviceName : L"(no name)");
    }

    // Both stores key on the EDID-derived monitor unique name, not the PnP id:
    //   <vendor><product><serial>_<week>_<year>_<edid tail>^MD5(prefix)
    // so join these lines to the paths above by the vendor/product/serial prefix. rel 0 = the
    // display's recommended scale.
    wprintf(L"\nHKCU Control Panel\\Desktop\\PerMonitorSettings (per user):\n");
    DumpScaleStore(HKEY_CURRENT_USER, L"Control Panel\\Desktop\\PerMonitorSettings");
    wprintf(L"HKLM SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers\\ScaleFactors (machine):\n");
    DumpScaleStore(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers\\ScaleFactors");
    return 0;
}
