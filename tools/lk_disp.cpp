// lk_disp.cpp -- the "black screen after sleep" repair path.
//
// This code does not need our driver at all: it talks to whatever adapter the machine has,
// through the documented Windows display configuration API. It is the tool that gets a
// desktop back when the GPU reports no active path (the symptom we keep hitting after the
// machine wakes from sleep with the DisplayPort link half up).
#include "lk_disp.h"
#include <conio.h>
#include <strsafe.h>
#include <math.h>
#include "../driver/include/lk_share.h"   // LK_EDID_BYTES, LK_NAME_CHARS: same contract as the driver

// The cable, spelled out. The tray window shows this text as the answer to "how is this monitor
// hooked up", and "DP" leaves half the answer to the reader. The table column is 24 wide, which
// holds every name here.
static const wchar_t* TechName(DISPLAYCONFIG_VIDEO_OUTPUT_TECHNOLOGY tech)
{
    switch (tech)
    {
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EXTERNAL:   return L"DisplayPort";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EMBEDDED:   return L"DisplayPort (built in)";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_USB_TUNNEL: return L"DisplayPort over USB-C";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HDMI:                   return L"HDMI";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DVI:                    return L"DVI";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HD15:                   return L"VGA (analogue)";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_MIRACAST:               return L"Miracast";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INDIRECT_VIRTUAL:       return L"virtual";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL:               return L"built in";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_OTHER:                  return L"other";
    default:                                                     return L"unknown";
    }
}

// The colour format the path is actually carrying. Windows reports this per target, so it is the
// only honest way to say 8-bit vs 10-bit and RGB vs YCbCr - neither is written anywhere readable.
static const wchar_t* EncodingName(DISPLAYCONFIG_COLOR_ENCODING enc)
{
    switch (enc)
    {
    case DISPLAYCONFIG_COLOR_ENCODING_RGB:      return L"RGB";
    case DISPLAYCONFIG_COLOR_ENCODING_YCBCR444: return L"YCbCr 4:4:4";
    case DISPLAYCONFIG_COLOR_ENCODING_YCBCR422: return L"YCbCr 4:2:2";
    case DISPLAYCONFIG_COLOR_ENCODING_YCBCR420: return L"YCbCr 4:2:0";
    case DISPLAYCONFIG_COLOR_ENCODING_INTENSITY:return L"intensity";
    default:                                    return L"unknown";
    }
}

// bits/enc for one OS target. false when the OS has nothing to say, which the callers must show as
// "unknown" rather than as a plausible 8-bit RGB.
static bool AdvancedColor(LUID adapterId, UINT32 targetId, UINT* bits, const wchar_t** enc)
{
    DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO ci = {};
    ci.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
    ci.header.size = sizeof(ci);
    // Both halves of the identity are required; a zero adapter id is refused with 87 and the answer
    // looks like "this Windows has nothing to say".
    ci.header.adapterId = adapterId;
    ci.header.id = targetId;
    if (DisplayConfigGetDeviceInfo(&ci.header) != ERROR_SUCCESS) { return false; }
    if (ci.bitsPerColorChannel == 0) { return false; }
    *bits = ci.bitsPerColorChannel;
    *enc = EncodingName(ci.colorEncoding);
    return true;
}

bool LkQueryTopo(UINT32 flags, LK_TOPO* topo)
{
    topo->Paths = nullptr;
    topo->Modes = nullptr;
    topo->PathCount = 0;
    topo->ModeCount = 0;

    LONG rc = GetDisplayConfigBufferSizes(flags, &topo->PathCount, &topo->ModeCount);
    if (rc != ERROR_SUCCESS)
    {
        wprintf(L"GetDisplayConfigBufferSizes: %ld\n", rc);
        return false;
    }
    if (topo->PathCount == 0)
    {
        // Not a failure: zero active paths is exactly the broken state we are chasing.
        return true;
    }

    topo->Paths = (DISPLAYCONFIG_PATH_INFO*)calloc(topo->PathCount, sizeof(DISPLAYCONFIG_PATH_INFO));
    topo->Modes = (DISPLAYCONFIG_MODE_INFO*)calloc(topo->ModeCount, sizeof(DISPLAYCONFIG_MODE_INFO));
    if (topo->Paths == nullptr || topo->Modes == nullptr)
    {
        LkFreeTopo(topo);
        return false;
    }

    rc = QueryDisplayConfig(flags, &topo->PathCount, topo->Paths, &topo->ModeCount, topo->Modes,
                            nullptr);
    if (rc != ERROR_SUCCESS)
    {
        wprintf(L"QueryDisplayConfig: %ld\n", rc);
        LkFreeTopo(topo);
        return false;
    }
    return true;
}

void LkFreeTopo(LK_TOPO* topo)
{
    free(topo->Paths);
    free(topo->Modes);
    topo->Paths = nullptr;
    topo->Modes = nullptr;
}

bool LkTargetName(const DISPLAYCONFIG_PATH_INFO& path, wchar_t* out, size_t cch)
{
    DISPLAYCONFIG_TARGET_DEVICE_NAME n = {};
    n.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
    n.header.size = sizeof(n);
    n.header.adapterId = path.targetInfo.adapterId;
    n.header.id = path.targetInfo.id;
    if (DisplayConfigGetDeviceInfo(&n.header) != ERROR_SUCCESS)
    {
        return false;
    }
    wcsncpy_s(out, cch, n.monitorFriendlyDeviceName, _TRUNCATE);
    return true;
}

bool LkSourceName(const DISPLAYCONFIG_PATH_INFO& path, wchar_t* out, size_t cch)
{
    DISPLAYCONFIG_SOURCE_DEVICE_NAME n = {};
    n.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
    n.header.size = sizeof(n);
    n.header.adapterId = path.sourceInfo.adapterId;
    n.header.id = path.sourceInfo.id;
    if (DisplayConfigGetDeviceInfo(&n.header) != ERROR_SUCCESS)
    {
        return false;
    }
    wcsncpy_s(out, cch, n.viewGdiDeviceName, _TRUNCATE);
    return true;
}

static unsigned RefreshHz(const DISPLAYCONFIG_VIDEO_SIGNAL_INFO& v)
{
    if (v.vSyncFreq.Denominator == 0)
    {
        return 0;
    }
    return (unsigned)((double)v.vSyncFreq.Numerator / (double)v.vSyncFreq.Denominator + 0.5);
}

static void DescribeMode(const DISPLAYCONFIG_MODE_INFO& mode, wchar_t* out, size_t cch)
{
    if (mode.infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
    {
        swprintf_s(out, cch, L"source %ux%u", mode.sourceMode.width, mode.sourceMode.height);
    }
    else if (mode.infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET)
    {
        const DISPLAYCONFIG_VIDEO_SIGNAL_INFO& v = mode.targetMode.targetVideoSignalInfo;
        swprintf_s(out, cch, L"target %ux%u@%u", v.activeSize.cx, v.activeSize.cy, RefreshHz(v));
    }
    else
    {
        swprintf_s(out, cch, L"(desktop image)");
    }
}

// The all-paths query is huge on a machine with several adapters: every monitor the OS has
// ever seen keeps its own path history, and a virtual adapter adds an output per slot. Reading
// 284 lines tells you nothing, so collapse to one line per monitor name.
void LkPrintTopoSummary(const LK_TOPO& topo)
{
    struct Row
    {
        wchar_t name[128];
        int out;
        UINT32 total, active, available;
    };
    Row rows[64] = {};
    UINT32 rowCount = 0;

    for (UINT32 i = 0; i < topo.PathCount; i++)
    {
        const DISPLAYCONFIG_PATH_INFO& p = topo.Paths[i];
        wchar_t name[128] = L"";
        LkTargetName(p, name, ARRAYSIZE(name));
        if (name[0] == L'\0')
        {
            wcscpy_s(name, ARRAYSIZE(name), L"(no name reported)");
        }

        Row* row = nullptr;
        for (UINT32 r = 0; r < rowCount; r++)
        {
            if (rows[r].out == (int)p.targetInfo.outputTechnology &&
                _wcsicmp(rows[r].name, name) == 0)
            {
                row = &rows[r];
                break;
            }
        }
        if (row == nullptr && rowCount < ARRAYSIZE(rows))
        {
            row = &rows[rowCount++];
            wcscpy_s(row->name, ARRAYSIZE(row->name), name);
            row->out = (int)p.targetInfo.outputTechnology;
        }
        if (row == nullptr)
        {
            continue;
        }
        row->total++;
        if (p.flags & DISPLAYCONFIG_PATH_ACTIVE)
        {
            row->active++;
        }
        if (p.targetInfo.targetAvailable)
        {
            row->available++;
        }
    }

    wprintf(L"%u path(s), %u mode(s), %u monitor entry(ies):\n", topo.PathCount, topo.ModeCount,
            rowCount);
    for (UINT32 r = 0; r < rowCount; r++)
    {
        wprintf(L"  %-34s out=%-3d paths=%-4u active=%-3u available=%u\n", rows[r].name,
                rows[r].out, rows[r].total, rows[r].active, rows[r].available);
    }
}

void LkPrintTopo(const LK_TOPO& topo)
{
    wprintf(L"%u path(s), %u mode(s)\n", topo.PathCount, topo.ModeCount);
    for (UINT32 i = 0; i < topo.PathCount; i++)
    {
        const DISPLAYCONFIG_PATH_INFO& p = topo.Paths[i];
        wchar_t target[128] = L"?";
        wchar_t source[128] = L"?";
        LkTargetName(p, target, ARRAYSIZE(target));
        LkSourceName(p, source, ARRAYSIZE(source));

        wchar_t mode[64];
        UINT32 idx = p.targetInfo.modeInfoIdx;
        if (idx != DISPLAYCONFIG_PATH_MODE_IDX_INVALID && idx < topo.ModeCount)
        {
            DescribeMode(topo.Modes[idx], mode, ARRAYSIZE(mode));
        }
        else
        {
            mode[0] = L'\0';
            wcscpy_s(mode, ARRAYSIZE(mode), L"(no mode)");
        }

        wprintf(L"  path %u %-9s target=%-34s source=%-10s %s  out=%d avail=%d forcible=%d\n",
                i,
                (p.flags & DISPLAYCONFIG_PATH_ACTIVE) ? L"ACTIVE" : L"inactive",
                target, source, mode,
                (int)p.targetInfo.outputTechnology,
                p.targetInfo.targetAvailable ? 1 : 0,
                (p.targetInfo.statusFlags & DISPLAYCONFIG_TARGET_FORCIBLE) ? 1 : 0);
    }
}

// ------------------------------------------------------------------ verbs

static LONG Apply(UINT32 pc, DISPLAYCONFIG_PATH_INFO* p, UINT32 mc, DISPLAYCONFIG_MODE_INFO* m,
                  UINT32 flags, const wchar_t* label)
{
    LONG rc = SetDisplayConfig(pc, p, mc, m, flags);
    wprintf(L"  %s -> %ld\n", label, rc);
    return rc;
}

static int CmdDisplayStatus(bool verbose)
{
    LK_TOPO topo = {};
    if (!LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &topo))
    {
        return 1;
    }
    wprintf(L"active paths:\n");
    LkPrintTopo(topo);
    LkFreeTopo(&topo);

    LK_TOPO all = {};
    if (LkQueryTopo(QDC_ALL_PATHS, &all))
    {
        if (verbose)
        {
            wprintf(L"all known paths:\n");
            LkPrintTopo(all);
        }
        else
        {
            wprintf(L"all known paths (use --all for the full list):\n");
            LkPrintTopoSummary(all);
        }
        LkFreeTopo(&all);
    }
    return 0;
}

// The GDI name of the surface (\\.\DISPLAY1) is how EnumDisplayDevices and QueryDisplayConfig
// describe the same thing, and EnumDisplayDevices is where the PRIMARY bit lives: wingdi.h has no
// user-mode primary flag in the QDC status bits, so this is the honest way to find it.
static bool LkPrimaryBySurface(wchar_t* primaryOut, UINT32 max)
{
    for (UINT32 a = 0; a < max && a < 8; a++)
    {
        DISPLAY_DEVICEW ad = {};
        ad.cb = sizeof(ad);
        if (!EnumDisplayDevicesW(nullptr, a, &ad, 0))
        {
            break;
        }
        for (UINT32 m = 0; m < 8; m++)
        {
            DISPLAY_DEVICEW mon = {};
            mon.cb = sizeof(mon);
            if (!EnumDisplayDevicesW(ad.DeviceName, m, &mon, 0))
            {
                break;
            }
            if (mon.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE)
            {
                wcsncpy_s(primaryOut, max, ad.DeviceName, _TRUNCATE);
                return true;
            }
        }
    }
    return false;
}

// "display detail": everything that decides where a window lands, which the plain topology dump
// leaves out on purpose. The desktop rectangle per source is what Windows throws away when a
// DisplayPort link drops, and "two targets on one surface" is what Duplicate these displays
// looks like inside the OS - that is the shape we want for a mirror, so we have to be able to
// see it and prove it.
static int CmdDisplayDetail(void)
{
    LK_TOPO topo = {};
    if (!LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &topo))
    {
        return 1;
    }
    if (topo.PathCount == 0)
    {
        wprintf(L"no active path: run 'lkctl display fix'\n");
        return 1;
    }

    wchar_t primarySurface[128] = L"(unknown)";
    LkPrimaryBySurface(primarySurface, ARRAYSIZE(primarySurface));

    wprintf(L"active paths with desktop geometry (primary surface: %s):\n", primarySurface);
    LONG minX = 0x7fffffff, minY = 0x7fffffff, maxX = -0x7fffffff, maxY = -0x7fffffff;
    for (UINT32 i = 0; i < topo.PathCount; i++)
    {
        const DISPLAYCONFIG_PATH_INFO& p = topo.Paths[i];
        wchar_t target[128] = L"?";
        wchar_t source[128] = L"?";
        LkTargetName(p, target, ARRAYSIZE(target));
        LkSourceName(p, source, ARRAYSIZE(source));

        // The source mode is the desktop surface: its position and size are where windows live.
        wchar_t surf[128] = L"(no source mode)";
        UINT32 sIdx = p.sourceInfo.modeInfoIdx;
        if (sIdx != DISPLAYCONFIG_PATH_MODE_IDX_INVALID && sIdx < topo.ModeCount &&
            topo.Modes[sIdx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
        {
            const DISPLAYCONFIG_SOURCE_MODE& s = topo.Modes[sIdx].sourceMode;
            swprintf_s(surf, ARRAYSIZE(surf), L"%ux%u at (%ld,%ld)", s.width, s.height,
                       s.position.x, s.position.y);
            if (s.position.x < minX) minX = s.position.x;
            if (s.position.y < minY) minY = s.position.y;
            if (s.position.x + (LONG)s.width > maxX) maxX = s.position.x + (LONG)s.width;
            if (s.position.y + (LONG)s.height > maxY) maxY = s.position.y + (LONG)s.height;
        }

        wchar_t mode[64] = L"(no target mode)";
        UINT32 tIdx = p.targetInfo.modeInfoIdx;
        if (tIdx != DISPLAYCONFIG_PATH_MODE_IDX_INVALID && tIdx < topo.ModeCount)
        {
            DescribeMode(topo.Modes[tIdx], mode, ARRAYSIZE(mode));
        }

        // Duplicated displays share one surface: count the active paths riding the same source.
        UINT32 riders = 0;
        for (UINT32 j = 0; j < topo.PathCount; j++)
        {
            const DISPLAYCONFIG_PATH_INFO& q = topo.Paths[j];
            if ((q.flags & DISPLAYCONFIG_PATH_ACTIVE) && q.sourceInfo.id == p.sourceInfo.id &&
                q.sourceInfo.adapterId.LowPart == p.sourceInfo.adapterId.LowPart &&
                q.sourceInfo.adapterId.HighPart == p.sourceInfo.adapterId.HighPart)
            {
                riders++;
            }
        }

        // The monitor instance path tells us which Enum\DISPLAY\... object Windows made for this
        // target, which is what has to be matched if a display is to be named or remembered.
        DISPLAYCONFIG_TARGET_DEVICE_NAME dn = {};
        dn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        dn.header.size = sizeof(dn);
        dn.header.adapterId = p.targetInfo.adapterId;
        dn.header.id = p.targetInfo.id;
        wchar_t inst[160] = L"(no instance)";
        UINT32 edid = 0;
        UINT32 conn = 0;
        if (DisplayConfigGetDeviceInfo(&dn.header) == ERROR_SUCCESS)
        {
            wcsncpy_s(inst, ARRAYSIZE(inst), dn.monitorDevicePath, _TRUNCATE);
            // The EDID identity is what Windows keys a monitor's history on: SAM7692 for the
            // Samsung panels here, and it is the reason two identical panels get confused.
            edid = ((UINT32)dn.edidManufactureId << 16) | dn.edidProductCodeId;
            conn = dn.connectorInstance;
        }

        wprintf(L"  path %u  target %-26s t=%-4u out=%d conn=%u edid=%04x %s\n", i, target,
                p.targetInfo.id, (int)p.targetInfo.outputTechnology, conn, edid, mode);
        wprintf(L"          surface %s a=%08x s=%-4u %-22s riders=%u%s\n", source,
                p.sourceInfo.adapterId.LowPart, p.sourceInfo.id, surf, riders,
                _wcsicmp(source, primarySurface) == 0 ? L"  PRIMARY" : L"");
        wprintf(L"          instance %s\n", inst);
    }
    wprintf(L"desktop bounding box: %ldx%ld at (%ld,%ld)\n", maxX - minX, maxY - minY, minX, minY);
    LkFreeTopo(&topo);
    return 0;
}

// Re-detect: ask the OS to apply the configuration it currently believes is correct.
// This is the cheap repair for "no active path after sleep" and never changes any mode.
static int CmdDisplayFix(void)
{
    LK_TOPO active = {};
    if (!LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &active))
    {
        return 1;
    }
    wprintf(L"before:\n");
    LkPrintTopo(active);
    LkFreeTopo(&active);

    wprintf(L"repair attempts:\n");
    LONG rc = Apply(0, nullptr, 0, nullptr, SDC_APPLY | SDC_USE_DATABASE_CURRENT,
                    L"apply database current");
    if (rc != ERROR_SUCCESS)
    {
        rc = Apply(0, nullptr, 0, nullptr,
                   SDC_APPLY | SDC_USE_DATABASE_CURRENT | SDC_ALLOW_CHANGES,
                   L"apply database current, allow changes");
    }
    if (rc != ERROR_SUCCESS)
    {
        rc = Apply(0, nullptr, 0, nullptr,
                   SDC_APPLY | SDC_USE_DATABASE_CURRENT | SDC_FORCE_MODE_ENUMERATION,
                   L"apply with forced mode enumeration");
    }

    LK_TOPO after = {};
    if (LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &after))
    {
        wprintf(L"after:\n");
        LkPrintTopo(after);
        bool any = after.PathCount > 0;
        LkFreeTopo(&after);
        return any ? 0 : 1;
    }
    return 1;
}

static const wchar_t* SnapshotPath(void)
{
    static wchar_t path[MAX_PATH];
    wchar_t base[MAX_PATH];
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, base)))
    {
        wcscpy_s(base, ARRAYSIZE(base), L".");
    }
    _wmkdir(base);
    wchar_t dir[MAX_PATH];
    swprintf_s(dir, ARRAYSIZE(dir), L"%s\\LinkLock", base);
    _wmkdir(dir);
    swprintf_s(path, ARRAYSIZE(path), L"%s\\topology.snapshot", dir);
    return path;
}

static int CmdDisplaySave(void)
{
    LK_TOPO topo = {};
    if (!LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &topo))
    {
        return 1;
    }
    if (topo.PathCount == 0)
    {
        wprintf(L"no active path to save\n");
        LkFreeTopo(&topo);
        return 1;
    }

    FILE* f = _wfopen(SnapshotPath(), L"wb");
    if (f == nullptr)
    {
        wprintf(L"cannot write %s\n", SnapshotPath());
        LkFreeTopo(&topo);
        return 1;
    }
    UINT32 pc = topo.PathCount, mc = topo.ModeCount;
    fwrite(&pc, sizeof(pc), 1, f);
    fwrite(&mc, sizeof(mc), 1, f);
    fwrite(topo.Paths, sizeof(DISPLAYCONFIG_PATH_INFO), pc, f);
    fwrite(topo.Modes, sizeof(DISPLAYCONFIG_MODE_INFO), mc, f);
    fclose(f);
    wprintf(L"saved %u path(s) to %s\n", pc, SnapshotPath());
    LkFreeTopo(&topo);
    return 0;
}

static int CmdDisplayRestore(void)
{
    FILE* f = _wfopen(SnapshotPath(), L"rb");
    if (f == nullptr)
    {
        wprintf(L"no snapshot in %s\n", SnapshotPath());
        return 1;
    }
    UINT32 pc = 0, mc = 0;
    fread(&pc, sizeof(pc), 1, f);
    fread(&mc, sizeof(mc), 1, f);
    auto* paths = (DISPLAYCONFIG_PATH_INFO*)calloc(pc, sizeof(DISPLAYCONFIG_PATH_INFO));
    auto* modes = (DISPLAYCONFIG_MODE_INFO*)calloc(mc, sizeof(DISPLAYCONFIG_MODE_INFO));
    if (paths == nullptr || modes == nullptr)
    {
        free(paths);
        free(modes);
        fclose(f);
        return 1;
    }
    fread(paths, sizeof(DISPLAYCONFIG_PATH_INFO), pc, f);
    fread(modes, sizeof(DISPLAYCONFIG_MODE_INFO), mc, f);
    fclose(f);

    LONG rc = Apply(pc, paths, mc, modes,
                    SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES,
                    L"restore snapshot");
    free(paths);
    free(modes);
    return rc == ERROR_SUCCESS ? 0 : 1;
}

static bool ParseMode(const wchar_t* text, unsigned* w, unsigned* h, unsigned* hz)
{
    wchar_t* end = nullptr;
    *w = (unsigned)wcstoul(text, &end, 10);
    if (end == nullptr || (*end != L'x' && *end != L'X'))
    {
        return false;
    }
    wchar_t* p = end + 1;
    *h = (unsigned)wcstoul(p, &end, 10);
    *hz = 0;
    if (end != nullptr && *end == L'@')
    {
        p = end + 1;
        *hz = (unsigned)wcstoul(p, &end, 10);
        if (*hz == 0)
        {
            return false;
        }
    }
    return *w > 0 && *h > 0 && (end != nullptr && *end == L'\0');
}

// Take a signal the monitor actually reports from the all-paths configuration: that list
// carries one target mode entry per supported mode, which is the documented way to read the
// list without dropping back to the older GDI enumeration. Invented timings are rejected by
// the adapter, so only a mode it offered is ever replayed.
static bool FindSignal(const LK_TOPO& all, unsigned w, unsigned h, unsigned hzReq,
                       DISPLAYCONFIG_VIDEO_SIGNAL_INFO* sigOut, unsigned* hzUsed)
{
    bool found = false;
    for (UINT32 i = 0; i < all.ModeCount; i++)
    {
        const DISPLAYCONFIG_MODE_INFO& mi = all.Modes[i];
        if (mi.infoType != DISPLAYCONFIG_MODE_INFO_TYPE_TARGET)
        {
            continue;
        }
        const DISPLAYCONFIG_VIDEO_SIGNAL_INFO& v = mi.targetMode.targetVideoSignalInfo;
        if (v.activeSize.cx != w || v.activeSize.cy != h)
        {
            continue;
        }
        unsigned hz = RefreshHz(v);
        if (hz == 0)
        {
            continue;
        }
        if (hzReq == 0)
        {
            if (!found)
            {
                *sigOut = v;
                *hzUsed = hz;
                found = true;
            }
            continue;
        }
        if (hz == hzReq)
        {
            *sigOut = v;
            *hzUsed = hz;
            return true;
        }
        if (!found)
        {
            *sigOut = v;
            *hzUsed = hz;
            found = true;
        }
    }
    return found;
}

// Set the resolution of the active path(s) exactly, with a safety revert: the change is
// undone unless someone confirms within N seconds (matters when you are remote).
//
// --target <id> restricts the change to one display (the target id shown by
// "lkctl targets"). Without it every active path is set to the same mode, which is what
// the repair case wants but is also what resizes real panels, so the tool says so out loud.
static int CmdDisplayApply(const wchar_t* modeText, int keepSeconds, UINT32 targetId)
{
    unsigned w = 0, h = 0, hz = 0;
    if (!ParseMode(modeText, &w, &h, &hz))
    {
        wprintf(L"bad mode; use 1920x1080@60\n");
        return 1;
    }

    LK_TOPO backup = {};
    if (!LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &backup))
    {
        return 1;
    }
    if (backup.PathCount == 0)
    {
        wprintf(L"there is no active path to change; run 'lkctl display fix' first\n");
        LkFreeTopo(&backup);
        return 1;
    }

    LK_TOPO all = {};
    if (!LkQueryTopo(QDC_ALL_PATHS, &all))
    {
        LkFreeTopo(&backup);
        return 1;
    }

    LK_TOPO desired = {};
    if (!LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &desired))
    {
        LkFreeTopo(&backup);
        LkFreeTopo(&all);
        return 1;
    }

    bool matched = false;
    bool targetSeen = false;
    unsigned hzUsed = 0;
    for (UINT32 i = 0; i < desired.PathCount; i++)
    {
        DISPLAYCONFIG_PATH_INFO& p = desired.Paths[i];
        if (targetId != 0 && p.targetInfo.id != targetId)
        {
            continue;   // --target: leave every other display exactly as it is
        }
        targetSeen = true;
        UINT32 idx = p.targetInfo.modeInfoIdx;
        if (idx == DISPLAYCONFIG_PATH_MODE_IDX_INVALID || idx >= desired.ModeCount)
        {
            continue;
        }
        DISPLAYCONFIG_VIDEO_SIGNAL_INFO sig = {};
        unsigned thisHz = 0;
        if (!FindSignal(all, w, h, hz, &sig, &thisHz))
        {
            wprintf(L"the monitors do not list %ux%u; nothing applied\n", w, h);
            LkFreeTopo(&all);
            LkFreeTopo(&desired);
            LkFreeTopo(&backup);
            return 1;
        }
        DISPLAYCONFIG_MODE_INFO& mi = desired.Modes[idx];
        wprintf(L"  path %u target %u: %ux%u@%u -> %ux%u@%u\n",
                i, p.targetInfo.id,
                mi.targetMode.targetVideoSignalInfo.activeSize.cx,
                mi.targetMode.targetVideoSignalInfo.activeSize.cy,
                RefreshHz(mi.targetMode.targetVideoSignalInfo),
                sig.activeSize.cx, sig.activeSize.cy, thisHz);
        mi.infoType = DISPLAYCONFIG_MODE_INFO_TYPE_TARGET;
        mi.targetMode.targetVideoSignalInfo = sig;
        p.targetInfo.scanLineOrdering = sig.scanLineOrdering;
        p.targetInfo.refreshRate = sig.vSyncFreq;
        hzUsed = thisHz;
        matched = true;
    }
    LkFreeTopo(&all);
    if (targetId != 0 && !targetSeen)
    {
        // Asking for a target id that is not an active path is a typo or a display that
        // went away; applying something else instead would be worse than failing.
        wprintf(L"target %u is not an active path; run 'lkctl targets'\n", targetId);
        LkFreeTopo(&desired);
        LkFreeTopo(&backup);
        return 1;
    }
    if (targetId == 0 && desired.PathCount > 1)
    {
        wprintf(L"note: no --target, so all %u active paths are set to %ux%u\n",
                desired.PathCount, w, h);
    }
    if (!matched)
    {
        wprintf(L"no path carries a target mode; nothing applied\n");
        LkFreeTopo(&desired);
        LkFreeTopo(&backup);
        return 1;
    }
    if (hz != 0 && hzUsed != hz)
    {
        wprintf(L"note: %u Hz is not offered at %ux%u, using %u Hz\n", hz, w, h, hzUsed);
    }

    LONG rc = Apply(desired.PathCount, desired.Paths, desired.ModeCount, desired.Modes,
                    SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES |
                    SDC_SAVE_TO_DATABASE,
                    L"apply mode");
    LkFreeTopo(&desired);
    if (rc != ERROR_SUCCESS)
    {
        LkFreeTopo(&backup);
        return 1;
    }

    if (keepSeconds > 0)
    {
        wprintf(L"keep this? press a key within %d s, otherwise it is reverted\n", keepSeconds);
        bool confirmed = false;
        for (int t = 0; t < keepSeconds * 10; t++)
        {
            if (_kbhit())
            {
                (void)_getwch();
                confirmed = true;
                break;
            }
            Sleep(100);
        }
        if (!confirmed)
        {
            wprintf(L"reverting\n");
            Apply(backup.PathCount, backup.Paths, backup.ModeCount, backup.Modes,
                  SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES,
                  L"revert");
        }
    }

    LkFreeTopo(&backup);
    return 0;
}

// "display mirror <virtualTargetId> <physicalTargetId>" - the experiment the whole product hangs
// on. Windows shows two displays as duplicated when two active target paths ride ONE surface
// (source id + source mode), so mirroring a real panel with one of our virtual monitors means
// rewriting the virtual path to ride the physical panel's surface. If the OS accepts that across
// two adapters, the virtual monitor keeps the desktop geometry alive when the DisplayPort link
// drops, which is the entire point of this project. If it refuses, we know now instead of
// designing on top of a wish.
//
// Nothing is written to the display database here: the change is applied, shown, and then the
// pre-change topology is put back, unless --keep says otherwise.
static int CmdDisplayMirror(UINT32 virtualTargetId, UINT32 physicalTargetId, int keepSeconds,
                            bool keep)
{
    LK_TOPO backup = {};
    if (!LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &backup))
    {
        return 1;
    }
    LK_TOPO desired = {};
    if (!LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &desired))
    {
        LkFreeTopo(&backup);
        return 1;
    }

    int idxV = -1, idxP = -1;
    for (UINT32 i = 0; i < desired.PathCount; i++)
    {
        if (desired.Paths[i].targetInfo.id == virtualTargetId) idxV = (int)i;
        if (desired.Paths[i].targetInfo.id == physicalTargetId) idxP = (int)i;
    }
    if (idxV < 0 || idxP < 0)
    {
        wprintf(L"both target ids must be active paths (virtual=%u physical=%u); run 'lkctl targets'\n",
                virtualTargetId, physicalTargetId);
        LkFreeTopo(&backup);
        LkFreeTopo(&desired);
        return 1;
    }

    DISPLAYCONFIG_PATH_INFO& pv = desired.Paths[idxV];
    const DISPLAYCONFIG_PATH_INFO& pp = desired.Paths[idxP];
    wchar_t nameV[128] = L"?", nameP[128] = L"?";
    LkTargetName(pv, nameV, ARRAYSIZE(nameV));
    LkTargetName(pp, nameP, ARRAYSIZE(nameP));
    wprintf(L"mirror: put %s (t=%u, adapter %08x) on the surface of %s (t=%u, adapter %08x)\n",
            nameV, pv.targetInfo.id, pv.targetInfo.adapterId.LowPart, nameP, pp.targetInfo.id,
            pp.targetInfo.adapterId.LowPart);

    // A duplicated pair is represented as two paths that reference the SAME source-mode entry.
    // Measured on this desktop after duplicating in Windows settings: the panel path and its mirror
    // both carry the panel's source id and the same source mode index, each with its own target mode
    // entry (path 0/1 share source 0 + mode 1, path 2/3 share source 1 + mode 4). So the edit is
    // small: hand the mirror the panel's sourceInfo and keep the mode array exactly as queried.
    // (An earlier version appended a copy of the panel's target mode; that entry carried the
    // *panel's* target id, and every validate/apply came back ERROR_INVALID_PARAMETER 87 - the
    // refusal was our own malformed array, not a limit of the OS.)
    UINT32 vMode = pv.targetInfo.modeInfoIdx;
    if (vMode == DISPLAYCONFIG_PATH_MODE_IDX_INVALID || vMode >= desired.ModeCount ||
        desired.Modes[vMode].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_TARGET ||
        desired.Modes[vMode].id != pv.targetInfo.id)
    {
        wprintf(L"the virtual path has no target mode of its own; cannot duplicate it\n");
        LkFreeTopo(&backup);
        LkFreeTopo(&desired);
        return 1;
    }

    // Both halves of a duplicate show one picture, so they must run the same size. If the mirror was
    // created at a different resolution, recreate it at the panel's mode instead of letting the OS
    // pick one silently - a wrong mode here is exactly the "goes black" case this project refuses.
    const DISPLAYCONFIG_VIDEO_SIGNAL_INFO& panelMode =
        desired.Modes[pp.targetInfo.modeInfoIdx].targetMode.targetVideoSignalInfo;
    const DISPLAYCONFIG_VIDEO_SIGNAL_INFO& mirrorMode =
        desired.Modes[vMode].targetMode.targetVideoSignalInfo;
    if (panelMode.activeSize.cx != mirrorMode.activeSize.cx ||
        panelMode.activeSize.cy != mirrorMode.activeSize.cy)
    {
        wprintf(L"size mismatch: the panel shows %ux%u, the virtual display is %ux%u.\n",
                panelMode.activeSize.cx, panelMode.activeSize.cy,
                mirrorMode.activeSize.cx, mirrorMode.activeSize.cy);
        wprintf(L"recreate the virtual display at the panel's mode first (lkctl set <modes>).\n");
        LkFreeTopo(&backup);
        LkFreeTopo(&desired);
        return 1;
    }

    pv.sourceInfo = pp.sourceInfo;         // one surface, one desktop mode entry, two targets
    pv.targetInfo.modeInfoIdx = vMode;     // the mirror's own target mode entry
    pv.targetInfo.refreshRate = pp.targetInfo.refreshRate;
    pv.targetInfo.scanLineOrdering = pp.targetInfo.scanLineOrdering;
    pv.flags = DISPLAYCONFIG_PATH_ACTIVE;

    // Validate first: the OS tells us whether this topology is acceptable without touching a
    // single pixel, which is what an unattended machine needs.
    Apply(desired.PathCount, desired.Paths, desired.ModeCount, desired.Modes,
          SDC_VALIDATE | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES,
          L"mirror validate");

    LONG rc = Apply(desired.PathCount, desired.Paths, desired.ModeCount, desired.Modes,
                    SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES,
                    L"mirror apply");
    if (rc != ERROR_SUCCESS)
    {
        // Same attempt with a freer path order, so a plain "invalid parameter" is not mistaken
        // for "cross adapter duplication is impossible".
        rc = Apply(desired.PathCount, desired.Paths, desired.ModeCount, desired.Modes,
                   SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES |
                   SDC_ALLOW_PATH_ORDER_CHANGES,
                   L"mirror apply, allow path order changes");
    }

    LK_TOPO after = {};
    if (LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &after))
    {
        wprintf(L"topology after the attempt:\n");
        LkPrintTopo(after);
        LkFreeTopo(&after);
    }

    if (rc == ERROR_SUCCESS && !keep)
    {
        wprintf(L"holding %d s, then putting the previous topology back\n", keepSeconds);
        Sleep((DWORD)(keepSeconds * 1000));
        Apply(backup.PathCount, backup.Paths, backup.ModeCount, backup.Modes,
              SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES, L"un-mirror");
    }
    if (rc == ERROR_SUCCESS && keep)
    {
        wprintf(L"kept: the two displays now share one surface\n");
    }

    LkFreeTopo(&desired);
    LkFreeTopo(&backup);
    return rc == ERROR_SUCCESS ? 0 : 1;
}

// ---------------------------------------------------------------------------
// panels: what is plugged in, where it sits on the desktop, and what mode it is in.
// This is the input the mirror list is built from, so the output is meant to be read
// by a program as well as by a person.
// ---------------------------------------------------------------------------

static bool LkTargetDevicePath(const DISPLAYCONFIG_PATH_INFO& path, wchar_t* out, size_t cch)
{
    DISPLAYCONFIG_TARGET_DEVICE_NAME name = {};
    name.header.size = sizeof(name);
    name.header.id = path.targetInfo.id;
    name.header.adapterId = path.targetInfo.adapterId;
    name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
    out[0] = L'\0';
    if (DisplayConfigGetDeviceInfo(&name.header) != ERROR_SUCCESS) { return false; }
    StringCchCopyW(out, cch, name.monitorDevicePath);
    return true;
}

static void EdidHex(BYTE* edid, DWORD cb, FILE* f)
{
    for (DWORD i = 0; i < cb; i++) { fprintf(f, "%02x", edid[i]); }
}

// The instance path of the monitor device, taken from the "\?\DISPLAY#VID#xxx#{guid}"
// string the OS gives us, in the form the registry uses (backslash separated).
static bool InstancePathFromMonitorPath(const wchar_t* monitorPath, wchar_t* out, size_t cch)
{
    const wchar_t* p = wcsstr(monitorPath, L"\\?\\");
    if (p == nullptr) { return false; }
    p += 3;

    // The class guid comes after "#{"; everything before that is the device instance, whose
    // levels are separated by '#'.
    const wchar_t* end = wcsstr(p, L"#{");
    if (end == nullptr || end == p) { return false; }

    size_t n = 0;
    for (const wchar_t* q = p; q < end && n + 1 < cch; ++q)
    {
        out[n++] = (*q == L'#') ? L'\\' : *q;
    }
    out[n] = L'\0';
    return n > 0;
}

static bool ReadMonitorEdid(UINT32 targetId, BYTE* edid, DWORD* cb, wchar_t* instance, size_t instChars)
{
    LK_TOPO topo = {};
    if (!LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &topo)) { return false; }

    bool found = false;
    wchar_t monPath[512] = L"";
    for (UINT32 i = 0; i < topo.PathCount && !found; i++)
    {
        if (topo.Paths[i].targetInfo.id == targetId)
        {
            found = LkTargetDevicePath(topo.Paths[i], monPath, ARRAYSIZE(monPath));
        }
    }
    LkFreeTopo(&topo);

    if (!found || monPath[0] == L'\0')
    {
        wprintf(L"display %u is not an active path, or its monitor device is unknown\n", targetId);
        return false;
    }
    if (!InstancePathFromMonitorPath(monPath, instance, instChars))
    {
        wprintf(L"cannot read a device instance out of '%s'\n", monPath);
        return false;
    }

    wchar_t sub[600];
    StringCchPrintfW(sub, ARRAYSIZE(sub), L"SYSTEM\\CurrentControlSet\\Enum\\%s\\Device Parameters", instance);

    // The stored EDID can be longer than one block (a CTA extension block is common). The
    // base block is the one holding the identity, the timings we keep and the name, so that
    // is what a mirror gets.
    DWORD type = 0;
    BYTE blob[1024];
    DWORD size = sizeof(blob);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, sub, L"EDID", RRF_RT_REG_BINARY, &type, blob, &size) != ERROR_SUCCESS ||
        size < LK_EDID_BYTES)
    {
        wprintf(L"no EDID of at least %u bytes under HKLM\\%s (the monitor was not enumerated with one)\n",
                LK_EDID_BYTES, sub);
        return false;
    }
    memcpy(edid, blob, LK_EDID_BYTES);
    *cb = LK_EDID_BYTES;
    if (size > LK_EDID_BYTES)
    {
        wprintf(L"(the stored EDID is %u bytes; using its first %u)\n", size, LK_EDID_BYTES);
    }
    return true;
}

// Copy the panel's own EDID but make it ours: our vendor id, product code and serial, and
// our name in the monitor-name descriptor. Everything else stays the panel's, on purpose -
// the timing block and the physical size are exactly what makes the virtual display come up
// at the panel's mode and the panel's scale.
// The three vendor letters behind these bytes stay LLK even though the product is called
// LinkLock: the letters are inside every LinkLock monitor's PnP id, so changing them would
// make Windows treat all of our monitors as new hardware and rebuild the desktop layout -
// the one thing this product exists to prevent.
#define LK_EDID_VENDOR_HIGH 0x31   // 'L','L','K' packed 5 bits each, as an EDID wants it
#define LK_EDID_VENDOR_LOW  0x8B

static void PatchEdidIdentity(BYTE* edid, DWORD cb, unsigned product, unsigned serial, const wchar_t* name)
{
    edid[8]  = LK_EDID_VENDOR_HIGH;
    edid[9]  = LK_EDID_VENDOR_LOW;
    edid[10] = (BYTE)(product & 0xFF);
    edid[11] = (BYTE)(product >> 8);
    edid[12] = (BYTE)(serial & 0xFF);
    edid[13] = (BYTE)((serial >> 8) & 0xFF);
    edid[14] = (BYTE)((serial >> 16) & 0xFF);
    edid[15] = (BYTE)((serial >> 24) & 0xFF);

    wchar_t shortName[24] = L"";
    if (name != nullptr && name[0] != L'\0')
    {
        StringCchCopyW(shortName, ARRAYSIZE(shortName), name);
        shortName[12] = L'\0';      // an EDID name descriptor holds 13 characters at most
    }

    int slot = -1;
    for (int off = 54; off <= 108; off += 18)
    {
        if (edid[off] == 0 && edid[off + 1] == 0 && edid[off + 2] == 0 && edid[off + 3] == 0xFC)
        {
            slot = off;
            break;
        }
    }
    if (slot < 0)
    {
        // No name descriptor: claim the last descriptor block, which is the one a monitor
        // least needs (real monitors put an unused or range-limits block there).
        slot = 108;
        memset(edid + slot, 0, 18);
        edid[slot + 3] = 0xFC;
        edid[slot + 4] = 0x00;
    }
    for (int i = 0; i < 13; i++)
    {
        wchar_t c = shortName[i];
        // EDID text is ASCII; anything else becomes a space rather than a control code.
        edid[slot + 5 + i] = (c >= 0x20 && c < 0x7F) ? (BYTE)c : (c == L'\0' ? 0x0A : 0x20);
    }

    BYTE sum = 0;
    for (DWORD i = 0; i < 127; i++) { sum = (BYTE)(sum + edid[i]); }
    edid[127] = (BYTE)(0 - sum);
    UNREFERENCED_PARAMETER(cb);
}

static int CmdDisplayEdid(UINT32 targetId, const wchar_t* outFile, const wchar_t* name, int slot)
{
    BYTE edid[LK_EDID_BYTES];
    DWORD cb = 0;
    wchar_t instance[512] = L"";

    if (!ReadMonitorEdid(targetId, edid, &cb, instance, ARRAYSIZE(instance))) { return 1; }

    wprintf(L"target %u  monitor device %s\n", targetId, instance);
    wprintf(L"edidId from EDID bytes 8-9: %02X %02X, product %02X%02X, serial %02X%02X%02X%02X\n",
            edid[8], edid[9], edid[10], edid[11], edid[12], edid[13], edid[14], edid[15]);
    wprintf(L"physical size: %u x %u cm\n", edid[21], edid[22]);

    if (name != nullptr || slot >= 0)
    {
        PatchEdidIdentity(edid, cb, (unsigned)(0x4C00 + slot), (unsigned)(0x4C4B0000u + (unsigned)slot), name);
        wprintf(L"patched to LinkLock identity: vendor %02X %02X, product %04X, name '%s'\n",
                edid[8], edid[9], (unsigned)(edid[10] | (edid[11] << 8)), name ? name : L"");
    }

    if (outFile != nullptr)
    {
        FILE* f = _wfopen(outFile, L"wb");
        if (f == nullptr)
        {
            wprintf(L"cannot write '%s'\n", outFile);
            return 1;
        }
        fwrite(edid, 1, cb, f);
        fclose(f);
        wprintf(L"wrote %u EDID bytes to %s\n", cb, outFile);
    }
    else
    {
        FILE* f = stdout;
        EdidHex(edid, cb, f);
        fprintf(f, "\n");
    }
    return 0;
}

static int CmdDisplayPlace(UINT32 targetId, LONG x, LONG y)
{
    LK_TOPO topo = {};
    if (!LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &topo)) { return 1; }

    int idx = -1;
    for (UINT32 i = 0; i < topo.PathCount; i++)
    {
        if (topo.Paths[i].targetInfo.id == targetId) { idx = (int)i; break; }
    }
    if (idx < 0)
    {
        wprintf(L"display %u is not an active path\n", targetId);
        LkFreeTopo(&topo);
        return 1;
    }

    DISPLAYCONFIG_PATH_INFO& path = topo.Paths[idx];
    if (path.sourceInfo.modeInfoIdx >= topo.ModeCount ||
        topo.Modes[path.sourceInfo.modeInfoIdx].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
    {
        wprintf(L"display %u has no source mode to move\n", targetId);
        LkFreeTopo(&topo);
        return 1;
    }

    DISPLAYCONFIG_SOURCE_MODE& src = topo.Modes[path.sourceInfo.modeInfoIdx].sourceMode;
    LONG w = src.width, h = src.height;
    wprintf(L"moving display %u from (%ld,%ld) to (%ld,%ld), size stays %lux%lu\n",
            targetId, (LONG)src.position.x, (LONG)src.position.y, x, y, (ULONG)w, (ULONG)h);

    LONG x0 = (LONG)src.position.x, y0 = (LONG)src.position.y;
    src.position.x = x;
    src.position.y = y;

    // The display sitting at the requested position has to go somewhere, and it cannot just
    // be moved away on its own: the primary display is the one whose rectangle starts at
    // (0,0), and Windows refuses to move that one out from under itself (87). Swapping the
    // two rectangles in one apply is what works, and it is also the honest description of
    // what a hand-over is - the mirror takes the panel's place, the panel takes the mirror's.
    for (UINT32 i = 0; i < topo.PathCount; i++)
    {
        if (i == (UINT32)idx) { continue; }

        const DISPLAYCONFIG_PATH_INFO& other = topo.Paths[i];
        if (other.sourceInfo.modeInfoIdx >= topo.ModeCount ||
            topo.Modes[other.sourceInfo.modeInfoIdx].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
        {
            continue;
        }

        const DISPLAYCONFIG_SOURCE_MODE& osrc = topo.Modes[other.sourceInfo.modeInfoIdx].sourceMode;
        if (osrc.position.x != x || osrc.position.y != y) { continue; }

        DISPLAYCONFIG_SOURCE_MODE& swap = topo.Modes[other.sourceInfo.modeInfoIdx].sourceMode;
        wprintf(L"  display %u is sitting at (%ld,%ld); swapping places with it\n",
                other.targetInfo.id, x, y);
        swap.position.x = x0;
        swap.position.y = y0;
        break;
    }

    // The desktop rectangle of a display has to be exactly as large as its mode: a path
    // whose source rectangle and target mode disagree is rejected outright (87) by
    // SetDisplayConfig, and every apply of that topology fails after it. That bites as soon
    // as a display's mode was changed without its rectangle following - which is what a
    // mirror arriving at the panel's resolution looks like before it has been placed.
    if (path.targetInfo.modeInfoIdx < topo.ModeCount &&
        topo.Modes[path.targetInfo.modeInfoIdx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET)
    {
        const DISPLAYCONFIG_TARGET_MODE& tgt = topo.Modes[path.targetInfo.modeInfoIdx].targetMode;
        UINT32 tw = tgt.targetVideoSignalInfo.activeSize.cx;
        UINT32 th = tgt.targetVideoSignalInfo.activeSize.cy;
        if (tw != 0 && th != 0 && (tw != src.width || th != src.height))
        {
            wprintf(L"  rectangle follows the mode: %lux%lu -> %lux%u\n",
                    (ULONG)src.width, (ULONG)src.height, tw, th);
            src.width = tw;
            src.height = th;
        }
    }

    LONG rc = Apply(topo.PathCount, topo.Paths, topo.ModeCount, topo.Modes,
                    SDC_VALIDATE | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES,
                    L"place validate");
    if (rc == ERROR_SUCCESS)
    {
        rc = Apply(topo.PathCount, topo.Paths, topo.ModeCount, topo.Modes,
                   SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES,
                   L"place apply");
    }

    LK_TOPO after = {};
    if (LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &after))
    {
        for (UINT32 i = 0; i < after.PathCount; i++)
        {
            if (after.Paths[i].targetInfo.id != targetId) { continue; }
            if (after.Paths[i].sourceInfo.modeInfoIdx >= after.ModeCount) { break; }
            const DISPLAYCONFIG_MODE_INFO& m = after.Modes[after.Paths[i].sourceInfo.modeInfoIdx];
            wprintf(L"after: display %u at (%ld,%ld) size %lux%lu\n", targetId,
                    (LONG)m.sourceMode.position.x, (LONG)m.sourceMode.position.y,
                    (ULONG)m.sourceMode.width, (ULONG)m.sourceMode.height);
        }
        LkFreeTopo(&after);
    }

    LkFreeTopo(&topo);
    return rc == ERROR_SUCCESS ? 0 : 1;
}

// ---------------------------------------------------------------------------
// Per-monitor scaling
//
// ---------------------------------------------------------------------------
// The scale route that actually works: the two undocumented DisplayConfig packets the Settings page
// uses. Measured 2026-12-02 (tools/dpi_probe.cpp is the probe that established this):
//
//   GET  = device-info type -3, size 32, keyed on the SOURCE id, answers the allowed range as steps
//          relative to that display's RECOMMENDED scale.
//   SET  = device-info type -4, size 24, one INT32 relative step, same source key.
//
// Both the range and the applied scale follow the mode the display is in: a LinkLock monitor sitting
// in the 800x600 it arrives with has the ladder [+0..+0], i.e. nothing to select, and in 1920x1080 it
// has [+0..+3] (100 to 200 percent). So `display mode` has to run before `display scale` on a freshly
// created display. The old registry route below (HKCU PerMonitorSettings + a path re-detect) is kept
// behind --registry: it is what Settings' store looks like, but it needs a re-plug to repaint.
// ---------------------------------------------------------------------------

static const int kLkScaleLadder[] = { 100, 125, 150, 175, 200, 225, 250, 300, 350, 400, 450, 500 };

static int LkEffectiveScalePercent(UINT32 targetId);   // defined below, next to the registry route

struct LK_SCALE_GET
{
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;   // type -3
    INT32 minScaleRel;
    INT32 curScaleRel;
    INT32 maxScaleRel;
};

struct LK_SCALE_SET
{
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;   // type -4
    INT32 scaleRel;
};

// Index of the highest ladder rung at or below percent.
static int LkLadderIndex(int percent)
{
    int best = 0;
    for (int i = 0; i < (int)(ARRAYSIZE(kLkScaleLadder)); i++)
    {
        if (kLkScaleLadder[i] <= percent) { best = i; }
    }
    return best;
}

static int LkLadderAt(int index)
{
    if (index < 0) { index = 0; }
    if (index >= (int)ARRAYSIZE(kLkScaleLadder)) { index = (int)ARRAYSIZE(kLkScaleLadder) - 1; }
    return kLkScaleLadder[index];
}

static bool LkScaleGetPath(LUID adapter, UINT32 srcId, LK_SCALE_GET* out)
{
    out->header.type = (DISPLAYCONFIG_DEVICE_INFO_TYPE)-3;
    out->header.size = sizeof(*out);
    out->header.adapterId = adapter;
    out->header.id = srcId;
    return DisplayConfigGetDeviceInfo(&out->header) == ERROR_SUCCESS;
}

// display scale <targetId> [percent] [--no-toggle]
static int CmdDisplayScalePacket(UINT32 targetId, int percent, bool broadcast)
{
    LK_TOPO topo = {};
    if (!LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &topo)) { return 1; }

    int idx = -1;
    for (UINT32 i = 0; i < topo.PathCount; i++)
    {
        if (topo.Paths[i].targetInfo.id == targetId) { idx = (int)i; break; }
    }
    if (idx < 0)
    {
        wprintf(L"display %u is not an active display\n", targetId);
        LkFreeTopo(&topo);
        return 1;
    }
    const DISPLAYCONFIG_PATH_INFO& path = topo.Paths[idx];

    wchar_t gdi[64] = L"";
    LkSourceName(path, gdi, ARRAYSIZE(gdi));

    LK_SCALE_GET g = {};
    if (!LkScaleGetPath(path.targetInfo.adapterId, path.sourceInfo.id, &g))
    {
        wprintf(L"display %u: GET_SCALING (-3) failed for source %u\n",
                targetId, path.sourceInfo.id);
        LkFreeTopo(&topo);
        return 1;
    }

    int eff = LkEffectiveScalePercent(targetId);
    // rel 0 is the display's recommended rung. The usual way to find which ladder index that is:
    // the applied scale sits rel steps away from it. That only holds while the stored rel is actually
    // applied - Windows clamps it to what the current mode allows, and a display that was scaled in a
    // big mode and now sits in 800x600 stores a rel that its mode cannot show. When the two disagree,
    // put the display at its minimum selectable step (never clamped) and read the answer off that.
    int recIdx = LkLadderIndex(eff > 0 ? eff : 100) - g.curScaleRel;
    if (recIdx < 0 || recIdx >= (int)ARRAYSIZE(kLkScaleLadder) ||
        eff <= 0 || LkLadderAt(recIdx + g.curScaleRel) != eff)
    {
        LK_SCALE_SET probe = {};
        probe.header.type = (DISPLAYCONFIG_DEVICE_INFO_TYPE)-4;
        probe.header.size = sizeof(probe);
        probe.header.adapterId = path.targetInfo.adapterId;
        probe.header.id = path.sourceInfo.id;
        probe.scaleRel = g.minScaleRel;
        if (DisplayConfigSetDeviceInfo(&probe.header) == ERROR_SUCCESS)
        {
            Sleep(500);
            LkScaleGetPath(path.targetInfo.adapterId, path.sourceInfo.id, &g);  // now at minScaleRel
            eff = LkEffectiveScalePercent(targetId);
            recIdx = LkLadderIndex(eff > 0 ? eff : 100) - g.minScaleRel;
        }
        if (recIdx < 0 || recIdx >= (int)ARRAYSIZE(kLkScaleLadder)) { recIdx = 0; }
    }
    wprintf(L"display %u (%ls): scale in effect %d%%, rel %+d of recommended %d%%, selectable [%+d..%+d]\n",
            targetId, gdi, eff, g.curScaleRel, LkLadderAt(recIdx), g.minScaleRel, g.maxScaleRel);

    if (percent < 0)
    {
        LkFreeTopo(&topo);
        return 0;
    }

    int wantIdx = LkLadderIndex(percent);
    if (LkLadderAt(wantIdx) != percent)
    {
        wprintf(L"%d%% is not on the scale ladder (100, 125, 150, 175, 200, 225, 250, 300, ...)\n",
                percent);
        LkFreeTopo(&topo);
        return 1;
    }
    int rel = wantIdx - recIdx;
    if (rel < g.minScaleRel || rel > g.maxScaleRel)
    {
        wprintf(L"%d%% is outside what display %u offers right now (rel %+d..%+d of its recommended %d%%)\n",
                percent, targetId, g.minScaleRel, g.maxScaleRel, LkLadderAt(recIdx));
        if (g.minScaleRel == g.maxScaleRel)
        {
            // A display with one selectable step is a display Windows has no size information for,
            // which on LinkLock means it is still sitting in the 800x600 it arrived in.
            wprintf(L"  it offers only one step: put it in a real mode first, "
                    L"'lkctl display mode %u <WxH>'\n", targetId);
        }
        LkFreeTopo(&topo);
        return 1;
    }

    LK_SCALE_SET s = {};
    s.header.type = (DISPLAYCONFIG_DEVICE_INFO_TYPE)-4;
    s.header.size = sizeof(s);
    s.header.adapterId = path.targetInfo.adapterId;
    s.header.id = path.sourceInfo.id;
    s.scaleRel = rel;
    LONG rc = DisplayConfigSetDeviceInfo(&s.header);
    if (rc != ERROR_SUCCESS)
    {
        wprintf(L"SET_SCALING (-4) rel %+d failed: %ld\n", rel, rc);
        LkFreeTopo(&topo);
        return 1;
    }

    LK_SCALE_GET back = {};
    bool ok = LkScaleGetPath(path.targetInfo.adapterId, path.sourceInfo.id, &back);
    int after = LkEffectiveScalePercent(targetId);
    wprintf(L"display %u: SET rel %+d -> %d%% applied (readback rel %+d)%ls\n", targetId, rel, after,
            ok ? back.curScaleRel : 0, (after == percent ? L"" : L"  <- Windows has not repainted yet"));

    if (after != percent && broadcast)
    {
        // The packet is accepted and read back correctly even when the shell has not redrawn; the
        // broadcast is what makes open applications pick the new size up.
        PostMessageW(HWND_BROADCAST, WM_DISPLAYCHANGE, 0, 0);
        PostMessageW(HWND_BROADCAST, WM_SETTINGCHANGE, 0, 0);
        Sleep(800);
        after = LkEffectiveScalePercent(targetId);
        wprintf(L"display %u: after broadcast, scale in effect %d%%\n", targetId, after);
    }

    LkFreeTopo(&topo);
    return (ok && back.curScaleRel == rel) ? 0 : 1;
}

// display mode <targetId> <WxH>[@Hz]
//
// Put one display into a mode Windows offers it. Only for a standalone display: a clone path's mode
// belongs to the panel it mirrors, and ChangeDisplaySettingsEx on it breaks the pairing. This is what
// opens a virtual display's scale ladder, see the note above the scale verb.
static int CmdDisplayMode(UINT32 targetId, int width, int height, int hz)
{
    LK_TOPO topo = {};
    if (!LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &topo)) { return 1; }

    int idx = -1;
    for (UINT32 i = 0; i < topo.PathCount; i++)
    {
        if (topo.Paths[i].targetInfo.id == targetId) { idx = (int)i; break; }
    }
    if (idx < 0)
    {
        wprintf(L"display %u is not an active display\n", targetId);
        LkFreeTopo(&topo);
        return 1;
    }

    wchar_t gdi[64] = L"";
    if (!LkSourceName(topo.Paths[idx], gdi, ARRAYSIZE(gdi)))
    {
        wprintf(L"display %u: no GDI source path, it may not own a desktop area\n", targetId);
        LkFreeTopo(&topo);
        return 1;
    }
    LkFreeTopo(&topo);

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
        wprintf(L"%s (display %u) does not list %dx%d@%d; it offers:\n", gdi, targetId, width, height, hz);
        for (DWORD i = 0; EnumDisplaySettingsW(gdi, i, &dm); i++)
        {
            wprintf(L"  %ux%u@%u\n", dm.dmPelsWidth, dm.dmPelsHeight, dm.dmDisplayFrequency);
        }
        return 1;
    }

    // flags 0: apply for this session only. LinkLock re-states the monitor set on every change
    // anyway, and a mode written to the registry would outlive the display it belongs to.
    LONG rc = ChangeDisplaySettingsExW(gdi, &dm, nullptr, 0, nullptr);
    wprintf(L"display %u (%ls) -> %ux%u@%u: ChangeDisplaySettingsEx rc=%ld\n",
            targetId, gdi, dm.dmPelsWidth, dm.dmPelsHeight, dm.dmDisplayFrequency, rc);
    if (rc != DISP_CHANGE_SUCCESSFUL) { return 1; }

    Sleep(1200);
    LK_TOPO again = {};
    if (LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &again))
    {
        for (UINT32 i = 0; i < again.PathCount; i++)
        {
            if (again.Paths[i].targetInfo.id != targetId) { continue; }
            LK_SCALE_GET g = {};
            if (LkScaleGetPath(again.Paths[i].targetInfo.adapterId, again.Paths[i].sourceInfo.id, &g))
            {
                wprintf(L"display %u now offers scale [%+d..%+d], in effect %d%%\n", targetId,
                        g.minScaleRel, g.maxScaleRel, LkEffectiveScalePercent(targetId));
            }
            break;
        }
        LkFreeTopo(&again);
    }
    return 0;
}

// ---------------------------------------------------------------------------
// The registry route, kept for measurement: DpiValue in HKCU\Control Panel\Desktop\PerMonitorSettings
// is what the Settings page writes, but Windows only reads it again when the monitor is re-detected.
// ---------------------------------------------------------------------------

// Windows keeps each monitor's own scale in HKCU\Control Panel\Desktop\PerMonitorSettings: one
// subkey per display device, DpiValue counting steps of 24 px (= a quarter of the 96 px base)
// relative to the scale in Control Panel\Desktop. Measured on this desktop: two 4K Samsungs carry
// DpiValue 0 and -1, i.e. the system scale and one step below it. The subkey name is the monitor's
// instance id - the two middle components of the device path QueryDisplayConfig reports - plus a
// suffix Windows chooses, so the key is matched by prefix instead of by guessing the suffix.
//
// Whether Windows reads the value again when a path is re-activated or only when the monitor itself
// arrives is measured here rather than assumed: the verb prints the scale in effect before and
// after, and --no-toggle leaves the re-detect out so the two halves can be told apart.
// ---------------------------------------------------------------------------

// The scale really in use on a target id, as a percentage of 96 dpi, or -1.
static int LkEffectiveScalePercent(UINT32 targetId)
{
    LK_TOPO topo = {};
    if (!LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &topo)) { return -1; }

    int out = -1;
    for (UINT32 i = 0; i < topo.PathCount && out < 0; i++)
    {
        if (topo.Paths[i].targetInfo.id != targetId) { continue; }
        wchar_t gdi[64] = L"";
        if (!LkSourceName(topo.Paths[i], gdi, ARRAYSIZE(gdi))) { break; }
        DEVMODEW dm = {};
        dm.dmSize = sizeof(dm);
        if (!EnumDisplaySettingsW(gdi, ENUM_CURRENT_SETTINGS, &dm)) { break; }
        HMONITOR mon = MonitorFromPoint(POINT{ (LONG)dm.dmPosition.x + 2, (LONG)dm.dmPosition.y + 2 },
                                        MONITOR_DEFAULTTONEAREST);
        UINT dx = 0, dy = 0;
        if (GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dx, &dy) != S_OK) { break; }
        out = (int)((dx * 100) / 96);
    }
    LkFreeTopo(&topo);
    return out;
}

// "\\?\DISPLAY\SAM7032\5&1a2b3c4d&0&UID4352_{guid}" -> "SAM7032\5&1a2b3c4d&0&UID4352".
static bool LkMonitorInstanceId(const wchar_t* devicePath, wchar_t* out, size_t cch)
{
    const wchar_t* model = wcsstr(devicePath, L"DISPLAY\\");
    if (model == nullptr) { return false; }
    model += wcslen(L"DISPLAY\\");
    const wchar_t* inst = wcschr(model, L'\\');
    if (inst == nullptr) { return false; }
    inst++;
    const wchar_t* instEnd = wcschr(inst, L'_');           // "...UID4352_#{guid}"
    if (instEnd == nullptr) { instEnd = wcschr(inst, L'#'); }
    if (instEnd == nullptr) { instEnd = inst + wcslen(inst); }
    return StringCchPrintfW(out, cch, L"%.*ls\\%.*ls",
                            (int)(inst - 1 - model), model, (int)(instEnd - inst), inst) == S_OK;
}

static int CmdDisplayScale(UINT32 targetId, int percent, bool toggle)
{
    LK_TOPO topo = {};
    if (!LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &topo)) { return 1; }

    int idx = -1;
    for (UINT32 i = 0; i < topo.PathCount; i++)
    {
        if (topo.Paths[i].targetInfo.id == targetId) { idx = (int)i; break; }
    }
    if (idx < 0)
    {
        wprintf(L"display %u is not an active display\n", targetId);
        LkFreeTopo(&topo);
        return 1;
    }

    DISPLAYCONFIG_TARGET_DEVICE_NAME tn = {};
    tn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
    tn.header.size = sizeof(tn);
    tn.header.adapterId = topo.Paths[idx].targetInfo.adapterId;
    tn.header.id = topo.Paths[idx].targetInfo.id;
    if (DisplayConfigGetDeviceInfo(&tn.header) != ERROR_SUCCESS)
    {
        wprintf(L"cannot read the device path of display %u\n", targetId);
        LkFreeTopo(&topo);
        return 1;
    }

    wchar_t instance[256] = L"";
    if (!LkMonitorInstanceId(tn.monitorDevicePath, instance, ARRAYSIZE(instance)))
    {
        wprintf(L"unexpected device path: %ls\n", tn.monitorDevicePath);
        LkFreeTopo(&topo);
        return 1;
    }

    HKEY root = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Control Panel\\Desktop\\PerMonitorSettings", 0,
                      KEY_READ | KEY_WRITE, &root) != ERROR_SUCCESS)
    {
        wprintf(L"cannot open HKCU\\Control Panel\\Desktop\\PerMonitorSettings\n");
        LkFreeTopo(&topo);
        return 1;
    }

    wchar_t key[256] = L"";
    DWORD keyCount = 0;
    for (DWORD i = 0; ; i++)
    {
        wchar_t sub[256];
        DWORD cch = ARRAYSIZE(sub);
        if (RegEnumKeyW(root, i, sub, cch) != ERROR_SUCCESS) { break; }   // length by value here
        DWORD v = 0;
        DWORD cb = sizeof(v);
        if (RegGetValueW(root, sub, L"DpiValue", RRF_RT_DWORD, nullptr, &v, &cb) != ERROR_SUCCESS) { v = 0; }
        bool match = (_wcsnicmp(sub, instance, wcslen(instance)) == 0);
        if (percent < 0) { wprintf(L"  %ls%-18ls DpiValue=%ld\n", sub, (match ? L"  <- this" : L""), (LONG)v); }
        if (match && key[0] == L'\0') { lstrcpynW(key, sub, ARRAYSIZE(key)); }
        keyCount++;
    }

    if (percent < 0)
    {
        // Read-only pass: show the table and the scale in effect.
        int eff = LkEffectiveScalePercent(targetId);
        wprintf(L"display %u (%ls): instance %ls, key %ls, scale in effect %d%%, %lu key(s) total\n",
                targetId, tn.monitorFriendlyDeviceName, instance,
                (key[0] ? key : L"<none>"), eff, keyCount);
        RegCloseKey(root);
        LkFreeTopo(&topo);
        return (key[0] != L'\0') ? 0 : 1;
    }

    if (percent < 100 || percent > 200 || (percent % 25) != 0)
    {
        wprintf(L"scale must be 100, 125, 150, 175 or 200 percent\n");
        RegCloseKey(root);
        LkFreeTopo(&topo);
        return 1;
    }

    // DpiValue counts steps relative to the system scale, so the system scale has to be known.
    UINT sdx = 96, sdy = 96;
    GetDpiForMonitor(MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY),
                     MDT_EFFECTIVE_DPI, &sdx, &sdy);
    int systemPercent = (int)((sdx * 100) / 96);
    LONG rel = (percent / 25) - (systemPercent / 25);

    if (key[0] == L'\0')
    {
        // Windows only creates the key when someone changes that monitor's scale in Settings.
        // Creating it is the whole question of whether an unattended scale change is possible at all.
        lstrcpynW(key, instance, ARRAYSIZE(key));
        StringCchCatW(key, ARRAYSIZE(key), L"_0");
        wprintf(L"no key for %ls yet, creating %ls\n", instance, key);
    }

    DWORD dv = (DWORD)rel;
    LSTATUS st = RegSetValueExW(root, key, 0, REG_DWORD, (const BYTE*)&dv, sizeof(dv));
    if (st != ERROR_SUCCESS)
    {
        wprintf(L"writing DpiValue under %ls failed: %ld\n", key, (LONG)st);
        RegCloseKey(root);
        LkFreeTopo(&topo);
        return 1;
    }
    int before = LkEffectiveScalePercent(targetId);
    wprintf(L"display %u (%ls): DpiValue=%ld under %ls (system %d%%, wanted %d%%), scale in effect %d%%\n",
            targetId, tn.monitorFriendlyDeviceName, rel, key, systemPercent, percent, before);

    if (toggle)
    {
        // The value is read when the monitor is detected, so take this path out of the active set and
        // put the set back. (On a mirror this drops the clone pairing - use --no-toggle there.)
        DISPLAYCONFIG_PATH_INFO* paths = new DISPLAYCONFIG_PATH_INFO[topo.PathCount];
        DISPLAYCONFIG_MODE_INFO* modes = new DISPLAYCONFIG_MODE_INFO[topo.ModeCount];
        UINT32 np = 0;
        for (UINT32 i = 0; i < topo.PathCount; i++)
        {
            if ((int)i != idx) { paths[np++] = topo.Paths[i]; }
        }
        for (UINT32 i = 0; i < topo.ModeCount; i++) { modes[i] = topo.Modes[i]; }

        LONG rc = Apply(np, paths, topo.ModeCount, modes,
                        SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES,
                        L"scale: re-detect step 1 (path out)");
        Sleep(1500);
        LONG rc2 = Apply(topo.PathCount, topo.Paths, topo.ModeCount, topo.Modes,
                         SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES,
                         L"scale: re-detect step 2 (path back in)");
        Sleep(1500);
        delete[] paths;
        delete[] modes;
        wprintf(L"re-detect: out -> %ld, back -> %ld\n", rc, rc2);
    }

    int after = LkEffectiveScalePercent(targetId);
    wprintf(L"display %u: scale in effect %d%% -> %d%% (wanted %d%%)%ls\n", targetId, before, after,
            percent, (after == percent ? L"" : L"  <- Windows did not pick it up"));

    RegCloseKey(root);
    LkFreeTopo(&topo);
    if (!toggle) { return 0; }
    return (after == percent) ? 0 : 1;
}

static int CmdDisplayPanels(bool json)
{
    LK_TOPO topo = {};
    if (!LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &topo)) { return 1; }

    if (!json) { wprintf(L"active displays (id, name, mode, desktop place, connector, who owns it):\n"); }
    for (UINT32 i = 0; i < topo.PathCount; i++)
    {
        const DISPLAYCONFIG_PATH_INFO& p = topo.Paths[i];

        wchar_t name[128] = L"?";
        wchar_t dev[512] = L"";
        LkTargetName(p, name, ARRAYSIZE(name));
        LkTargetDevicePath(p, dev, ARRAYSIZE(dev));

        wchar_t mode[64] = L"-";
        if (p.targetInfo.modeInfoIdx < topo.ModeCount)
        {
            DescribeMode(topo.Modes[p.targetInfo.modeInfoIdx], mode, ARRAYSIZE(mode));
        }

        LONG x = 0, y = 0, w = 0, h = 0;
        if (p.sourceInfo.modeInfoIdx < topo.ModeCount &&
            topo.Modes[p.sourceInfo.modeInfoIdx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
        {
            const DISPLAYCONFIG_SOURCE_MODE& s = topo.Modes[p.sourceInfo.modeInfoIdx].sourceMode;
            x = (LONG)s.position.x; y = (LONG)s.position.y;
            w = (LONG)s.width; h = (LONG)s.height;
        }

        // Ours = a monitor carrying LinkLock's vendor id (or, before an EDID was ever given
        // to it, the Windows stand-in name for "monitor without an EDID"). A mirror that
        // carries a panel's own EDID looks exactly like that panel here - which is the
        // point of copying it - so anything that has to know for sure asks the driver
        // which slots it owns (lkctl query), not this column.
        const wchar_t* owner = L"physical";
        if (wcsstr(dev, L"LLK") != nullptr || wcsstr(dev, L"Default_Monitor") != nullptr)
        {
            owner = L"linklock";
        }

        if (json)
        {
            // One line per display for the tray app to read. Names can contain spaces, so
            // the separator is '|' and nothing else is.
            UINT bits = 0;
            const wchar_t* enc = L"";
            const bool colour = AdvancedColor(p.targetInfo.adapterId, p.targetInfo.id, &bits, &enc);
            wprintf(L"t=%u|name=%s|mode=%s|x=%ld|y=%ld|w=%lu|h=%lu|conn=%s|owner=%s"
                    L"|bits=%u|enc=%s\n",
                    p.targetInfo.id, name, mode, x, y, w, h,
                    TechName(p.targetInfo.outputTechnology), owner,
                    colour ? bits : 0, colour ? enc : L"");
            continue;
        }

        UINT bits = 0;
        const wchar_t* enc = L"";
        const bool colour = AdvancedColor(p.targetInfo.adapterId, p.targetInfo.id, &bits, &enc);
        wchar_t colourText[48] = L"unknown";
        if (colour) { StringCchPrintfW(colourText, ARRAYSIZE(colourText), L"%u-bit %s", bits, enc); }
        wprintf(L"  t=%-4u %-24ls %-16ls at (%5ld,%5ld) %5lux%-5lu conn=%-24ls owner=%-9ls"
                L" colour=%s\n",
                p.targetInfo.id, name, mode, x, y, w, h,
                TechName(p.targetInfo.outputTechnology), owner, colourText);
    }
    LkFreeTopo(&topo);
    return 0;
}

// ---------------------------------------------------------------------------
// off: take one display out of the active set. This is the "the operator's screen has
// to go dark while the mirror carries the desktop" half of a hand-over: the mirror is
// already active at the same desktop rectangle, so the total desktop does not change
// when the physical path leaves.
// ---------------------------------------------------------------------------

static int CmdDisplayOff(UINT32 targetId)
{
    LK_TOPO topo = {};
    if (!LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &topo)) { return 1; }

    int drop = -1;
    for (UINT32 i = 0; i < topo.PathCount; i++)
    {
        if (topo.Paths[i].targetInfo.id == targetId) { drop = (int)i; break; }
    }
    if (drop < 0)
    {
        wprintf(L"display %u is not an active path, nothing to turn off\n", targetId);
        LkFreeTopo(&topo);
        return 1;
    }
    if (topo.PathCount <= 1)
    {
        wprintf(L"refusing to turn off display %u: it is the only active display\n", targetId);
        LkFreeTopo(&topo);
        return 1;
    }

    wchar_t name[128] = L"?";
    LkTargetName(topo.Paths[drop], name, ARRAYSIZE(name));

    DISPLAYCONFIG_PATH_INFO* paths = new DISPLAYCONFIG_PATH_INFO[topo.PathCount];
    DISPLAYCONFIG_MODE_INFO* modes = new DISPLAYCONFIG_MODE_INFO[topo.ModeCount];

    // Variant A: leave the path out entirely, but keep the mode array exactly as it was
    // queried. Re-packing the mode array renumbers indices under the remaining paths and
    // that is read as a bad parameter; an entry nothing refers to is allowed.
    UINT32 np = 0;
    for (UINT32 i = 0; i < topo.PathCount; i++)
    {
        if ((int)i != drop) { paths[np++] = topo.Paths[i]; }
    }
    for (UINT32 i = 0; i < topo.ModeCount; i++) { modes[i] = topo.Modes[i]; }
    UINT32 nm = topo.ModeCount;

    wprintf(L"turning off display %u (%s), %u path(s) left active\n", targetId, name, np);

    LONG rc = Apply(np, paths, nm, modes,
                    SDC_VALIDATE | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES,
                    L"turn off validate");
    if (rc == ERROR_SUCCESS)
    {
        rc = Apply(np, paths, nm, modes,
                   SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES,
                   L"turn off apply");
    }
    else
    {
        // Variant B: the path stays in the list but carries no mode and is not active.
        // Some builds of the OS only accept the deactivation that way.
        wprintf(L"variant A refused (%ld), trying the path-present-but-inactive shape\n", rc);
        np = 0;
        for (UINT32 i = 0; i < topo.PathCount; i++)
        {
            DISPLAYCONFIG_PATH_INFO p = topo.Paths[i];
            if ((int)i == drop)
            {
                p.flags = 0;                                    // not active
                p.sourceInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
                p.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
            }
            paths[np++] = p;
        }

        rc = Apply(np, paths, nm, modes,
                   SDC_VALIDATE | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES,
                   L"turn off inactive validate");
        if (rc == ERROR_SUCCESS)
        {
            rc = Apply(np, paths, nm, modes,
                       SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES,
                       L"turn off inactive apply");
        }
        else
        {
            wprintf(L"turning display %u off was refused: A said 87, B said %ld\n", targetId, rc);
        }
    }

    delete[] paths;
    delete[] modes;

    if (rc != ERROR_SUCCESS)
    {
        wprintf(L"turning display %u off failed: %ld\n", targetId, rc);
        LkFreeTopo(&topo);
        return 1;
    }

    LK_TOPO after = {};
    if (LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &after))
    {
        bool still = false;
        for (UINT32 i = 0; i < after.PathCount; i++)
        {
            if (after.Paths[i].targetInfo.id == targetId) { still = true; }
        }
        LkFreeTopo(&after);
        wprintf(L"display %u %s after the apply\n", targetId, still ? L"is STILL active" : L"is off");
    }
    LkFreeTopo(&topo);
    return 0;
}

// ---------------------------------------------------------------------------
// pair: give a panel a LinkLock display by clone-attach, not by moving rectangles
//
// A clone pair is ONE source reached by TWO paths. So the pairing does not need a stored desktop
// position written anywhere (which is what the 2026-12-02 pass thought it would need): the LinkLock
// path is pointed at the source the panel is already driven from. No source rectangle is read and
// none is moved, which is exactly what `display place` does wrong - place swaps two rectangles, and
// because a mirror and a panel report the same target mode the OS moves the PHYSICAL panel.
//
// The panel's path goes first in the array. Windows gives the first path of a source the priority,
// and the panel has to keep it: the whole point is that the panel keeps showing its own picture.
// The mirror keeps its own target identity and its own target mode, so it stays recognisable as a
// LinkLock monitor with its own scale bucket.
//
// Validate always runs first and changes nothing, so the OS's answer can be measured on a working
// desktop without disturbing anybody.
// ---------------------------------------------------------------------------
static int CmdDisplayPair(UINT32 panelTargetId, UINT32 mirrorTargetId, bool validateOnly)
{
    LK_TOPO topo = {};
    if (!LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &topo)) { return 1; }

    int panelIdx = -1, mirrorIdx = -1;
    for (UINT32 i = 0; i < topo.PathCount; i++)
    {
        if (topo.Paths[i].targetInfo.id == panelTargetId)  { panelIdx  = (int)i; }
        if (topo.Paths[i].targetInfo.id == mirrorTargetId) { mirrorIdx = (int)i; }
    }
    if (panelIdx < 0 || mirrorIdx < 0 || panelIdx == mirrorIdx)
    {
        wprintf(L"pair needs two different ACTIVE displays: t=%u is %s, t=%u is %s\n",
                panelTargetId, panelIdx  < 0 ? L"not in the active set" : L"in the active set",
                mirrorTargetId, mirrorIdx < 0 ? L"not in the active set" : L"in the active set");
        LkFreeTopo(&topo);
        return 1;
    }

    wchar_t panelName[128] = L"?", mirrorName[128] = L"?";
    LkTargetName(topo.Paths[panelIdx], panelName, ARRAYSIZE(panelName));
    LkTargetName(topo.Paths[mirrorIdx], mirrorName, ARRAYSIZE(mirrorName));

    const DISPLAYCONFIG_PATH_INFO& pp = topo.Paths[panelIdx];
    const DISPLAYCONFIG_PATH_INFO& mp = topo.Paths[mirrorIdx];

    if (pp.sourceInfo.id == mp.sourceInfo.id &&
        pp.sourceInfo.adapterId.LowPart == mp.sourceInfo.adapterId.LowPart &&
        pp.sourceInfo.adapterId.HighPart == mp.sourceInfo.adapterId.HighPart)
    {
        wprintf(L"t=%u (%s) already rides the surface of t=%u (%s): the pair exists\n",
                mirrorTargetId, mirrorName, panelTargetId, panelName);
        LkFreeTopo(&topo);
        return 0;
    }
    if (pp.sourceInfo.modeInfoIdx >= topo.ModeCount ||
        topo.Modes[pp.sourceInfo.modeInfoIdx].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
    {
        wprintf(L"t=%u (%s) has no source surface: there is nothing to share with it\n",
                panelTargetId, panelName);
        LkFreeTopo(&topo);
        return 1;
    }

    const DISPLAYCONFIG_SOURCE_MODE& surf = topo.Modes[pp.sourceInfo.modeInfoIdx].sourceMode;
    wprintf(L"pairing t=%u (%s) onto the surface of t=%u (%s): source id %u at (%ld,%ld) %lux%lu\n",
            mirrorTargetId, mirrorName, panelTargetId, panelName, pp.sourceInfo.id,
            (LONG)surf.position.x, (LONG)surf.position.y,
            (ULONG)surf.width, (ULONG)surf.height);

    // Snapshot every other path's rectangle so the read-back can prove that the apply moved
    // nothing but the pair. A clone set pins its rectangle, so anything else shifting is a bug.
    struct Rect { UINT32 id; LONG x, y; };
    Rect* before = new Rect[topo.PathCount];
    UINT beforeCount = 0;
    for (UINT32 i = 0; i < topo.PathCount; i++)
    {
        const DISPLAYCONFIG_PATH_INFO& p = topo.Paths[i];
        if (p.sourceInfo.modeInfoIdx >= topo.ModeCount ||
            topo.Modes[p.sourceInfo.modeInfoIdx].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
        {
            continue;
        }
        const DISPLAYCONFIG_SOURCE_MODE& s = topo.Modes[p.sourceInfo.modeInfoIdx].sourceMode;
        before[beforeCount++] = { p.targetInfo.id, (LONG)s.position.x, (LONG)s.position.y };
    }

    DISPLAYCONFIG_PATH_INFO* paths = new DISPLAYCONFIG_PATH_INFO[topo.PathCount];
    DISPLAYCONFIG_MODE_INFO* modes = new DISPLAYCONFIG_MODE_INFO[topo.ModeCount];

    UINT np = 0;
    paths[np++] = topo.Paths[panelIdx];                  // first of the source: keeps priority
    DISPLAYCONFIG_PATH_INFO clone = topo.Paths[mirrorIdx];
    clone.sourceInfo = topo.Paths[panelIdx].sourceInfo;  // one surface, two paths
    paths[np++] = clone;
    for (UINT32 i = 0; i < topo.PathCount; i++)
    {
        if ((int)i == panelIdx || (int)i == mirrorIdx) { continue; }
        paths[np++] = topo.Paths[i];
    }
    // The mode array is replayed verbatim. Re-packing it renumbers the indices under the remaining
    // paths and that reads as a bad parameter; an entry nothing points at is allowed.
    for (UINT32 i = 0; i < topo.ModeCount; i++) { modes[i] = topo.Modes[i]; }

    LONG rc = Apply(topo.PathCount, paths, topo.ModeCount, modes,
                    SDC_VALIDATE | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES,
                    L"pair validate");
    if (rc != ERROR_SUCCESS)
    {
        wprintf(L"the OS refuses this pairing (%ld). Nothing was changed: validate is free.\n", rc);
        wprintf(L"t=%u keeps its own surface and t=%u keeps showing its own picture.\n",
                mirrorTargetId, panelTargetId);
        delete[] paths; delete[] modes; delete[] before;
        LkFreeTopo(&topo);
        return 1;
    }
    if (validateOnly)
    {
        wprintf(L"the OS ACCEPTS this pairing. --validate asked for the answer only, so nothing "
                L"was applied.\n");
        delete[] paths; delete[] modes; delete[] before;
        LkFreeTopo(&topo);
        return 0;
    }

    // No save yet: a pair that turns out wrong must not be written into the driver-store database,
    // so persistence is a second call after the live pair has been read back.
    rc = Apply(topo.PathCount, paths, topo.ModeCount, modes,
               SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES,
               L"pair apply");
    if (rc != ERROR_SUCCESS)
    {
        wprintf(L"applying the pair failed: %ld\n", rc);
        delete[] paths; delete[] modes; delete[] before;
        LkFreeTopo(&topo);
        return 1;
    }

    bool paired = false;
    LK_TOPO after = {};
    if (LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &after))
    {
        UINT32 srcPanel = 0, srcMirror = 0;
        for (UINT32 i = 0; i < after.PathCount; i++)
        {
            const DISPLAYCONFIG_PATH_INFO& p = after.Paths[i];
            if (p.targetInfo.id == panelTargetId)  { srcPanel  = p.sourceInfo.id; }
            if (p.targetInfo.id == mirrorTargetId) { srcMirror = p.sourceInfo.id; }
        }
        paired = (srcPanel != 0 && srcPanel == srcMirror);
        wprintf(L"after: t=%u source=%u, t=%u source=%u -> %s\n",
                panelTargetId, srcPanel, mirrorTargetId, srcMirror,
                paired ? L"ONE surface, the pair is live" : L"still two surfaces");

        for (UINT32 b = 0; b < beforeCount; b++)
        {
            if (before[b].id == panelTargetId || before[b].id == mirrorTargetId) { continue; }
            for (UINT32 i = 0; i < after.PathCount; i++)
            {
                const DISPLAYCONFIG_PATH_INFO& p = after.Paths[i];
                if (p.targetInfo.id != before[b].id) { continue; }
                if (p.sourceInfo.modeInfoIdx >= after.ModeCount ||
                    after.Modes[p.sourceInfo.modeInfoIdx].infoType !=
                        DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
                {
                    wprintf(L"  WARNING: display %u lost its source rectangle\n", p.targetInfo.id);
                    break;
                }
                const DISPLAYCONFIG_SOURCE_MODE& s =
                    after.Modes[p.sourceInfo.modeInfoIdx].sourceMode;
                if ((LONG)s.position.x != before[b].x || (LONG)s.position.y != before[b].y)
                {
                    wprintf(L"  WARNING: display %u moved from (%ld,%ld) to (%ld,%ld)\n",
                            p.targetInfo.id, before[b].x, before[b].y,
                            (LONG)s.position.x, (LONG)s.position.y);
                }
                break;
            }
        }
        LkFreeTopo(&after);
    }

    if (paired)
    {
        // Only persist a pair the OS confirmed, and say it when the save is refused: the pair is
        // live either way, it just is not remembered for the next boot.
        Apply(topo.PathCount, paths, topo.ModeCount, modes,
              SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES |
              SDC_SAVE_TO_DATABASE, L"pair save");
    }

    delete[] paths; delete[] modes; delete[] before;
    LkFreeTopo(&topo);
    return paired ? 0 : 1;
}

// ---------------------------------------------------------------------------
// on: put a target back into the active set - the inverse of `display off`
//
// Until now the only way back from `display off` was `display fix`, which re-detects every path on
// every adapter in the machine, and `display restore`, which replays the physical snapshot and
// leaves our own monitor out. Both are bigger operations than the user asked for.
//
// The inactive path is taken from QDC_ALL_PATHS, where the OS keeps the paths it is not driving.
// That query does NOT promise a mode: it reports only modes some display is showing right now, so
// the idle path usually arrives with modeInfoIdx invalid. The target's own preferred mode (the
// documented type 3 packet) fills the gap. The source rectangle is made exactly as large as that
// mode, because a path whose rectangle and mode disagree is refused outright - and poisons every
// later apply of the same topology.
//
// A target on somebody else's adapter needs --allow-foreign: turning on a stranger's virtual
// output (a Parsec adapter has hundreds of them) is not what a user means by `display on`.
// ---------------------------------------------------------------------------
static bool LkPreferredTargetMode(LUID adapter, UINT32 targetId, DISPLAYCONFIG_TARGET_MODE* out)
{
    DISPLAYCONFIG_TARGET_PREFERRED_MODE q = {};   // the header, a width/height and the mode
    q.header.type   = (DISPLAYCONFIG_DEVICE_INFO_TYPE)DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_PREFERRED_MODE;
    q.header.size   = sizeof(q);
    q.header.adapterId = adapter;      // header.id alone is not an identity: 87 without this
    q.header.id     = targetId;
    LONG rc = DisplayConfigGetDeviceInfo(&q.header);
    if (rc != ERROR_SUCCESS)
    {
        wprintf(L"  preferred mode of t=%u -> %ld\n", targetId, rc);
        return false;
    }
    *out = q.targetMode;
    return true;
}

static int CmdDisplayOn(UINT32 targetId, bool validateOnly, bool allowForeign)
{
    LK_TOPO active = {};
    if (!LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &active)) { return 1; }
    for (UINT32 i = 0; i < active.PathCount; i++)
    {
        if (active.Paths[i].targetInfo.id == targetId)
        {
            wchar_t name[128] = L"?";
            LkTargetName(active.Paths[i], name, ARRAYSIZE(name));
            wprintf(L"display %u (%s) is already active\n", targetId, name);
            LkFreeTopo(&active);
            return 0;
        }
    }

    LK_TOPO all = {};
    if (!LkQueryTopo(QDC_ALL_PATHS, &all)) { LkFreeTopo(&active); return 1; }

    int pick = -1;
    for (UINT32 i = 0; i < all.PathCount; i++)
    {
        if (all.Paths[i].targetInfo.id != targetId) { continue; }
        if (all.Paths[i].sourceInfo.id == 0) { continue; }
        pick = (int)i;
        break;
    }
    if (pick < 0)
    {
        wprintf(L"the OS has no path for display %u at all: it is not a target this machine "
                L"knows, so there is nothing to turn on\n", targetId);
        LkFreeTopo(&active); LkFreeTopo(&all);
        return 1;
    }

    const DISPLAYCONFIG_PATH_INFO& want = all.Paths[pick];
    wchar_t name[128] = L"?", adapter[128] = L"?";
    LkTargetName(want, name, ARRAYSIZE(name));
    LkSourceName(want, adapter, ARRAYSIZE(adapter));
    if (!allowForeign && wcsstr(adapter, L"LinkLock") == nullptr)
    {
        wprintf(L"display %u (%s) sits on the adapter '%s', which is not LinkLock's own. "
                L"Use --allow-foreign if that is really what you mean.\n",
                targetId, name, adapter);
        LkFreeTopo(&active); LkFreeTopo(&all);
        return 1;
    }

    // The mode: whatever the OS already had for that path, otherwise the target's own preference.
    DISPLAYCONFIG_TARGET_MODE mode = {};
    bool haveMode = false;
    if (want.targetInfo.modeInfoIdx < all.ModeCount &&
        all.Modes[want.targetInfo.modeInfoIdx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET)
    {
        mode = all.Modes[want.targetInfo.modeInfoIdx].targetMode;
        haveMode = (mode.targetVideoSignalInfo.activeSize.cx != 0 &&
                    mode.targetVideoSignalInfo.activeSize.cy != 0);
    }
    if (!haveMode &&
        LkPreferredTargetMode(want.targetInfo.adapterId, targetId, &mode))
    {
        haveMode = (mode.targetVideoSignalInfo.activeSize.cx != 0 &&
                    mode.targetVideoSignalInfo.activeSize.cy != 0);
    }
    if (!haveMode)
    {
        wprintf(L"display %u (%s) has no mode to be driven at: the OS will not say what it can "
                L"show, so turning it on would be a guess\n", targetId, name);
        LkFreeTopo(&active); LkFreeTopo(&all);
        return 1;
    }

    UINT32 mw = mode.targetVideoSignalInfo.activeSize.cx;
    UINT32 mh = mode.targetVideoSignalInfo.activeSize.cy;

    // A place of its own, to the right of everything that is on the desktop today. Placing it on
    // top of a live display would start a rectangle argument with the OS, and the point of this
    // verb is to add a display, not to rearrange the ones that work.
    LONG right = 0;
    for (UINT32 i = 0; i < active.PathCount; i++)
    {
        const DISPLAYCONFIG_PATH_INFO& p = active.Paths[i];
        if (p.sourceInfo.modeInfoIdx >= active.ModeCount ||
            active.Modes[p.sourceInfo.modeInfoIdx].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
        {
            continue;
        }
        const DISPLAYCONFIG_SOURCE_MODE& s = active.Modes[p.sourceInfo.modeInfoIdx].sourceMode;
        LONG edge = (LONG)s.position.x + (LONG)s.width;
        if (edge > right) { right = edge; }
    }

    wprintf(L"turning display %u (%s) on at %ux%u, placed at (%ld,0), adapter '%s'\n",
            targetId, name, mw, mh, right, adapter);

    // active paths verbatim, then the revived one with two new mode entries appended.
    UINT32 pc = active.PathCount + 1;
    UINT32 mc = active.ModeCount + 2;
    DISPLAYCONFIG_PATH_INFO* paths = new DISPLAYCONFIG_PATH_INFO[pc];
    DISPLAYCONFIG_MODE_INFO* modes = new DISPLAYCONFIG_MODE_INFO[mc];
    for (UINT32 i = 0; i < active.PathCount; i++) { paths[i] = active.Paths[i]; }
    for (UINT32 i = 0; i < active.ModeCount; i++) { modes[i] = active.Modes[i]; }

    UINT32 tgtIdx = active.ModeCount;
    UINT32 srcIdx = active.ModeCount + 1;
    modes[tgtIdx] = {};
    modes[tgtIdx].infoType   = DISPLAYCONFIG_MODE_INFO_TYPE_TARGET;
    modes[tgtIdx].adapterId  = want.targetInfo.adapterId;
    modes[tgtIdx].id         = want.targetInfo.id;   // MODE_INFO has one `id`: the target here
    modes[tgtIdx].targetMode = mode;

    modes[srcIdx] = {};
    modes[srcIdx].infoType = DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE;
    modes[srcIdx].adapterId = want.sourceInfo.adapterId;
    modes[srcIdx].id        = want.sourceInfo.id;    // and the source id for a source entry
    modes[srcIdx].sourceMode.position.x = right;
    modes[srcIdx].sourceMode.position.y = 0;
    // The rectangle is exactly the mode: disagreeing sizes are the 87 that poisons an apply.
    modes[srcIdx].sourceMode.width  = (UINT16)mw;
    modes[srcIdx].sourceMode.height = (UINT16)mh;

    DISPLAYCONFIG_PATH_INFO revived = want;
    revived.flags |= DISPLAYCONFIG_PATH_ACTIVE;
    revived.targetInfo.modeInfoIdx = tgtIdx;
    revived.sourceInfo.modeInfoIdx = srcIdx;
    paths[active.PathCount] = revived;

    LONG rc = Apply(pc, paths, mc, modes,
                    SDC_VALIDATE | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES,
                    L"turn on validate");
    if (rc != ERROR_SUCCESS)
    {
        wprintf(L"the OS refuses to bring display %u back (%ld). Nothing changed.\n", targetId, rc);
        wprintf(L"For a whole-desktop re-detect instead, use: lkctl display fix\n");
        delete[] paths; delete[] modes;
        LkFreeTopo(&active); LkFreeTopo(&all);
        return 1;
    }
    if (validateOnly)
    {
        wprintf(L"the OS ACCEPTS turning display %u on. --validate applied nothing.\n", targetId);
        delete[] paths; delete[] modes;
        LkFreeTopo(&active); LkFreeTopo(&all);
        return 0;
    }

    // Deliberately no SDC_SAVE_TO_DATABASE: this verb brings back one display for this session.
    // What LinkLock's own monitors persist is the driver's business (HKLM\SOFTWARE\LinkLock), and
    // writing someone else's path into the driver-store database is not ours to do.
    rc = Apply(pc, paths, mc, modes,
               SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES,
               L"turn on apply");

    bool back = false;
    LK_TOPO after = {};
    if (LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &after))
    {
        for (UINT32 i = 0; i < after.PathCount; i++)
        {
            if (after.Paths[i].targetInfo.id == targetId) { back = true; }
        }
        wprintf(L"display %u %s in the active set (%u path(s) active)\n",
                targetId, back ? L"is" : L"is NOT", after.PathCount);
        LkFreeTopo(&after);
    }

    delete[] paths; delete[] modes;
    LkFreeTopo(&active); LkFreeTopo(&all);
    return back ? 0 : 1;
}

// The panels on this machine power down after five minutes without input. That takes the desktop
// away in the middle of a topology test - and a display that is asleep reports its path
// differently, so results stop meaning anything. Two documented mechanisms, used together:
// SetThreadExecutionState tells the power manager a display is required for as long as this
// process lives, and SendInput nudges the pointer one pixel out and back, which is exactly what
// the inactivity timers see from a person.
static int CmdKeepAwake(int minutes, bool jiggle)
{
    if (minutes <= 0) { minutes = 30; }

    if (SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED) == 0)
    {
        wprintf(L"SetThreadExecutionState: %lu\n", (unsigned long)GetLastError());
        return 1;
    }
    wprintf(L"keeping the displays awake for %d minute(s)%s\n",
            minutes, jiggle ? L", pointer nudged every minute" : L"");
    fflush(stdout);

    const ULONGLONG stop = GetTickCount64() + (ULONGLONG)minutes * 60ull * 1000ull;
    for (;;)
    {

        if (SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED) == 0)
        {
            wprintf(L"SetThreadExecutionState: %lu\n", (unsigned long)GetLastError());
            return 1;
        }

        if (jiggle)
        {
            INPUT in[2] = {};
            in[0].type = in[1].type = INPUT_MOUSE;
            in[0].mi.dx = 1;   in[0].mi.dy = 0;  in[0].mi.dwFlags = MOUSEEVENTF_MOVE;
            in[1].mi.dx = -1;  in[1].mi.dy = 0;  in[1].mi.dwFlags = MOUSEEVENTF_MOVE;
            if (SendInput(2, in, sizeof(INPUT)) != 2)
            {
                wprintf(L"SendInput: %lu\n", (unsigned long)GetLastError());
            }
        }

        wprintf(L"  awake, %lld s left\n",
                (long long)((long long)stop - (long long)GetTickCount64()) / 1000);
        fflush(stdout);   // the tray app and any shell watching a log file want the ticks live

        if (GetTickCount64() >= stop) { break; }
        Sleep(60000);
    }

    // Give the power manager back the freedom it had before we asked.
    SetThreadExecutionState(ES_CONTINUOUS);
    return 0;
}

// A LinkLock monitor carries no EDID (see CreateMonitorLocked), so Windows binds it to the
// generic Default_Monitor INF, whose own preferred mode is 1920x1080. The target mode we hand
// IddCx is still the requested one (4K), but the *desktop rectangle* Windows gives the display
// comes out at 1080p - and it can quietly fall back to that after the topology settles. This
// repairs every active path whose rectangle and target mode disagree, which is also the shape
// that makes all other SetDisplayConfig calls fail with 87.
static int CmdDisplaySync(void)
{
    LK_TOPO topo = {};
    if (!LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &topo))
    {
        return 1;
    }

    int fixed = 0;
    for (UINT32 i = 0; i < topo.PathCount; i++)
    {
        DISPLAYCONFIG_PATH_INFO& p = topo.Paths[i];
        if (p.sourceInfo.modeInfoIdx >= topo.ModeCount ||
            topo.Modes[p.sourceInfo.modeInfoIdx].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
        {
            continue;
        }
        if (p.targetInfo.modeInfoIdx >= topo.ModeCount ||
            topo.Modes[p.targetInfo.modeInfoIdx].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_TARGET)
        {
            continue;
        }

        DISPLAYCONFIG_SOURCE_MODE& src = topo.Modes[p.sourceInfo.modeInfoIdx].sourceMode;
        const DISPLAYCONFIG_TARGET_MODE& tgt = topo.Modes[p.targetInfo.modeInfoIdx].targetMode;
        UINT32 tw = tgt.targetVideoSignalInfo.activeSize.cx;
        UINT32 th = tgt.targetVideoSignalInfo.activeSize.cy;
        if (tw == 0 || th == 0 || (src.width == tw && src.height == th)) { continue; }

        wchar_t name[128] = L"?";
        LkTargetName(p, name, ARRAYSIZE(name));
        wprintf(L"display %u (%s): rectangle %lux%lu does not match its mode %ux%u -> following the mode\n",
                p.targetInfo.id, name, (ULONG)src.width, (ULONG)src.height, tw, th);
        src.width = tw;
        src.height = th;
        fixed++;
    }

    if (fixed == 0)
    {
        wprintf(L"every active display already matches its mode, nothing to do\n");
        LkFreeTopo(&topo);
        return 0;
    }

    LONG rc = Apply(topo.PathCount, topo.Paths, topo.ModeCount, topo.Modes,
                    SDC_VALIDATE | SDC_USE_SUPPLIED_DISPLAY_CONFIG, L"sync validate");
    if (rc != ERROR_SUCCESS)
    {
        LkFreeTopo(&topo);
        return 1;
    }
    rc = Apply(topo.PathCount, topo.Paths, topo.ModeCount, topo.Modes,
               SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG, L"sync apply");
    LkFreeTopo(&topo);
    wprintf(L"sync: %d display(s) corrected, apply -> %ld\n", fixed, rc);
    return rc == ERROR_SUCCESS ? 0 : 1;
}

int DispMain(int argc, wchar_t** argv)
{
    // argv[1] == "display"; verbs start at argv[2]
    if (argc < 3)
    {
        wprintf(L"  lkctl display status [--all]              topology (active and all paths)\n");
        wprintf(L"  lkctl display detail                      active paths with geometry and primary\n");
        wprintf(L"  lkctl display mirror <virtualT> <physicalT> [--keep-seconds N] [--keep]\n");
        wprintf(L"                                        duplicate a real panel with one of ours.\n");
        wprintf(L"                                        Needs the mirror already riding the panel's\n");
        wprintf(L"                                        rectangle ('display place'), which is how the\n");
        wprintf(L"                                        OS builds the pair itself; asking for it\n");
        wprintf(L"                                        across adapters before that gives 87.\n");
        wprintf(L"  lkctl display panels                      every active display: id, mode, place, owner\n");
        wprintf(L"  lkctl display edid <targetId> [--out F] [--name T] [--slot N]\n");
        wprintf(L"                                        that monitor's EDID, optionally with\n");
        wprintf(L"                                        LinkLock's identity in it (for 'set edid=F')\n");
        wprintf(L"  lkctl display place <targetId> <x> <y>    move one display's desktop rectangle\n");
        wprintf(L"  lkctl display scale <targetId> [percent] [--no-toggle] [--registry]\n");
        wprintf(L"                                        show or set that monitor's Windows scale\n");
        wprintf(L"                                        (100, 125, 150, 175, 200), with the scale in\n");
        wprintf(L"                                        effect printed before and after. Uses the -3/-4\n");
        wprintf(L"                                        packets; --registry writes the HKCU store and\n");
        wprintf(L"                                        re-detects the path, which is the slow route.\n");
        wprintf(L"  lkctl display mode <targetId> <WxH>[@Hz]\n");
        wprintf(L"                                        put one STANDALONE display into a mode it\n");
        wprintf(L"                                        lists. A new LinkLock display arrives in\n");
        wprintf(L"                                        800x600 and only opens its scale ladder once\n");
        wprintf(L"                                        it is in the mode it was asked for.\n");
        wprintf(L"  lkctl display pair <panelT> <mirrorT> [--validate]\n");
        wprintf(L"                                        drive the LinkLock monitor from the panel's\n");
        wprintf(L"                                        own surface: a real clone pair, with no\n");
        wprintf(L"                                        desktop rectangle moved anywhere. --validate\n");
        wprintf(L"                                        only asks the OS whether it accepts it.\n");
        wprintf(L"  lkctl display on <targetId> [--validate] [--allow-foreign]\n");
        wprintf(L"                                        put a display back in the active set: the\n");
        wprintf(L"                                        inverse of `display off`, without the full\n");
        wprintf(L"                                        re-detect that `display fix` does.\n");
        wprintf(L"  lkctl display fix                       re-detect after a bad wake\n");
        wprintf(L"  lkctl display apply 1920x1080@60 [--target N] [--keep-seconds N]\n");
        wprintf(L"  lkctl display save | restore            snapshot of the active topology\n");
        return 2;
    }

    const wchar_t* verb = argv[2];
    if (wcscmp(verb, L"status") == 0)
    {
        bool verbose = false;
        for (int i = 3; i < argc; i++)
        {
            if (wcscmp(argv[i], L"--all") == 0)
            {
                verbose = true;
            }
        }
        return CmdDisplayStatus(verbose);
    }
    if (wcscmp(verb, L"detail") == 0)
    {
        return CmdDisplayDetail();
    }
    if (wcscmp(verb, L"mirror") == 0)
    {
        if (argc < 5)
        {
            wprintf(L"lkctl display mirror <virtualTargetId> <physicalTargetId> [--keep]\n");
            return 2;
        }
        int keep = 6;
        bool keepIt = false;
        for (int i = 5; i < argc; i++)
        {
            if (wcscmp(argv[i], L"--keep-seconds") == 0 && i + 1 < argc)
            {
                keep = _wtoi(argv[++i]);
            }
            else if (wcscmp(argv[i], L"--keep") == 0)
            {
                keepIt = true;
            }
        }
        return CmdDisplayMirror((UINT32)_wtoi(argv[3]), (UINT32)_wtoi(argv[4]), keep, keepIt);
    }
    if (wcscmp(verb, L"panels") == 0)
    {
        return CmdDisplayPanels(argc >= 4 && wcscmp(argv[3], L"--json") == 0);
    }
    if (wcscmp(verb, L"edid") == 0)
    {
        if (argc < 4)
        {
            wprintf(L"lkctl display edid <targetId> [--out FILE] [--name TEXT] [--slot N]\n");
            return 2;
        }
        const wchar_t* outFile = nullptr;
        const wchar_t* name = nullptr;
        int slot = -1;
        for (int i = 4; i < argc; i++)
        {
            if (wcscmp(argv[i], L"--out") == 0 && i + 1 < argc)       { outFile = argv[++i]; }
            else if (wcscmp(argv[i], L"--name") == 0 && i + 1 < argc) { name = argv[++i]; }
            else if (wcscmp(argv[i], L"--slot") == 0 && i + 1 < argc) { slot = _wtoi(argv[++i]); }
        }
        return CmdDisplayEdid((UINT32)_wtoi(argv[3]), outFile, name, slot);
    }
    if (wcscmp(verb, L"place") == 0)
    {
        if (argc < 6)
        {
            wprintf(L"lkctl display place <targetId> <x> <y>   move one display's desktop rectangle\n");
            return 2;
        }
        return CmdDisplayPlace((UINT32)_wtoi(argv[3]), (LONG)_wtoi(argv[4]), (LONG)_wtoi(argv[5]));
    }
    if (wcscmp(verb, L"off") == 0)
    {
        if (argc < 4)
        {
            wprintf(L"lkctl display off <targetId>   take one display out of the active set\n");
            return 2;
        }
        return CmdDisplayOff((UINT32)_wtoi(argv[3]));
    }
    if (wcscmp(verb, L"pair") == 0)
    {
        if (argc < 5)
        {
            wprintf(L"lkctl display pair <panelTargetId> <mirrorTargetId> [--validate]\n");
            return 2;
        }
        bool validateOnly = false;
        for (int i = 5; i < argc; i++)
        {
            if (wcscmp(argv[i], L"--validate") == 0) { validateOnly = true; }
        }
        return CmdDisplayPair((UINT32)_wtoi(argv[3]), (UINT32)_wtoi(argv[4]), validateOnly);
    }
    if (wcscmp(verb, L"on") == 0)
    {
        if (argc < 4)
        {
            wprintf(L"lkctl display on <targetId> [--validate] [--allow-foreign]\n");
            return 2;
        }
        bool validateOnly = false, allowForeign = false;
        for (int i = 4; i < argc; i++)
        {
            if (wcscmp(argv[i], L"--validate") == 0)      { validateOnly = true; }
            else if (wcscmp(argv[i], L"--allow-foreign") == 0) { allowForeign = true; }
        }
        return CmdDisplayOn((UINT32)_wtoi(argv[3]), validateOnly, allowForeign);
    }
    if (wcscmp(verb, L"scale") == 0)
    {
        if (argc < 4)
        {
            wprintf(L"lkctl display scale <targetId> [percent] [--no-toggle]\n");
            return 2;
        }
        int percent = -1;
        bool broadcast = true;
        bool registry = false;
        for (int i = 4; i < argc; i++)
        {
            if (_wcsicmp(argv[i], L"--no-toggle") == 0) { broadcast = false; continue; }
            if (_wcsicmp(argv[i], L"--registry") == 0)  { registry = true; continue; }
            percent = _wtoi(argv[i]);
            if (i + 1 < argc && argv[i + 1][0] == L'%') { i++; }   // tolerate "150%"
        }
        if (registry) { return CmdDisplayScale((UINT32)_wtoi(argv[3]), percent, broadcast); }
        return CmdDisplayScalePacket((UINT32)_wtoi(argv[3]), percent, broadcast);
    }
    if (wcscmp(verb, L"mode") == 0)
    {
        if (argc < 5)
        {
            wprintf(L"lkctl display mode <targetId> <WxH>[@Hz]   put one standalone display in a mode\n");
            return 2;
        }
        int w = 0, h = 0, hz = 0;
        if (swscanf(argv[4], L"%dx%d@%d", &w, &h, &hz) < 2)
        {
            wprintf(L"bad mode '%s'; use WxH or WxH@Hz\n", argv[4]);
            return 2;
        }
        return CmdDisplayMode((UINT32)_wtoi(argv[3]), w, h, hz);
    }
    if (wcscmp(verb, L"fix") == 0)
    {
        return CmdDisplayFix();
    }
    if (wcscmp(verb, L"apply") == 0)
    {
        int keep = 10;
        UINT32 targetId = 0;
        for (int i = 3; i < argc; i++)
        {
            if (wcscmp(argv[i], L"--keep-seconds") == 0 && i + 1 < argc)
            {
                keep = _wtoi(argv[++i]);
            }
            else if (wcscmp(argv[i], L"--target") == 0 && i + 1 < argc)
            {
                targetId = (UINT32)_wtoi(argv[++i]);
            }
        }
        const wchar_t* mode = (argc >= 4) ? argv[3] : nullptr;
        if (mode == nullptr)
        {
            wprintf(L"lkctl display apply 1920x1080@60 [--target N]\n");
            return 2;
        }
        return CmdDisplayApply(mode, keep, targetId);
    }
    if (wcscmp(verb, L"save") == 0)
    {
        return CmdDisplaySave();
    }
    if (wcscmp(verb, L"restore") == 0)
    {
        return CmdDisplayRestore();
    }
    if (wcscmp(verb, L"sync") == 0)
    {
        return CmdDisplaySync();
    }
    if (wcscmp(verb, L"keepawake") == 0)
    {
        // lkctl display keepawake [minutes] [--no-input]
        // Default: 30 minutes, execution state plus a one pixel pointer nudge every minute.
        int minutes = 30;
        bool jiggle = true;
        for (int i = 3; i < argc; i++)
        {
            if (wcscmp(argv[i], L"--minutes") == 0 && i + 1 < argc)
            {
                minutes = _wtoi(argv[++i]);
            }
            else if (wcscmp(argv[i], L"--no-input") == 0)
            {
                jiggle = false;
            }
            else
            {
                minutes = _wtoi(argv[i]);
            }
        }
        return CmdKeepAwake(minutes, jiggle);
    }
    return 2;
}
