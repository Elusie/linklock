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
#include "lk_clone_core.h"            // lkctl display clone (0.2.0)
#include "lk_layout_core.h"           // lkctl display layout (0.2.7)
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

bool LkQueryTopo(UINT32 flags, LK_TOPO* topo, bool quiet)
{
    topo->Paths = nullptr;
    topo->Modes = nullptr;
    topo->PathCount = 0;
    topo->ModeCount = 0;

    LONG rc = GetDisplayConfigBufferSizes(flags, &topo->PathCount, &topo->ModeCount);
    if (rc != ERROR_SUCCESS)
    {
        if (!quiet) { wprintf(L"GetDisplayConfigBufferSizes: %ld\n", rc); }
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
        if (!quiet) { wprintf(L"QueryDisplayConfig: %ld\n", rc); }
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

    edid[126] = 0;      // only the base block is handed over, so it may not announce extensions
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

// Who a monitor is, whatever GPU or port it hangs on: "SAM:ABCD123456" (maker + the serial text in
// its EDID), or "ENC3292#01369BFC" (maker, model, serial number) when there is no text. Empty when the
// monitor says nothing usable. Measured 2026-12-08: both Samsungs carry the SAME serial number
// (30413444) and differ only in the text, and one of them has shown up as model 7692 and as 768B - so
// the text decides and the model is left out of it. Serial numbers that are fillers (0, 01010101 on
// the PVM, 00010000 on the TV) name a model, not a unit, and do not count.
static void MonitorIdentity(const wchar_t* monitorPath, wchar_t* out, size_t cch)
{
    out[0] = L'\0';
    wchar_t inst[300], sub[600];
    if (!InstancePathFromMonitorPath(monitorPath, inst, ARRAYSIZE(inst))) { return; }
    StringCchPrintfW(sub, ARRAYSIZE(sub), L"SYSTEM\\CurrentControlSet\\Enum\\%s\\Device Parameters", inst);
    BYTE e[1024];
    DWORD size = sizeof(e);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, sub, L"EDID", RRF_RT_REG_BINARY, nullptr, e, &size) != ERROR_SUCCESS ||
        size < LK_EDID_BYTES)
    {
        return;
    }
    const UINT v = ((UINT)e[8] << 8) | e[9];
    const wchar_t maker[4] = { (wchar_t)(L'@' + ((v >> 10) & 31)), (wchar_t)(L'@' + ((v >> 5) & 31)),
                               (wchar_t)(L'@' + (v & 31)), 0 };
    for (int o = 54; o <= 108; o += 18)
    {
        if (e[o] != 0 || e[o + 1] != 0 || e[o + 3] != 0xFF) { continue; }
        wchar_t text[14] = L"";
        int n = 0;
        bool telling = false;          // "0000000000000" is a filler too
        for (int i = 0; i < 13 && e[o + 5 + i] != 0x0A && e[o + 5 + i] != 0; i++)
        {
            const BYTE c = e[o + 5 + i];
            const bool plain = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-';
            if (!plain) { continue; }
            if (n > 0 && text[0] != (wchar_t)c) { telling = true; }
            text[n++] = (wchar_t)c;
        }
        text[n] = L'\0';
        if (n >= 4 && telling) { StringCchPrintfW(out, cch, L"%s:%s", maker, text); return; }
    }
    const UINT32 serial = e[12] | ((UINT32)e[13] << 8) | ((UINT32)e[14] << 16) | ((UINT32)e[15] << 24);
    if ((serial & 0xFFFF) != 0 && serial > 0xFFFF && serial != 0x01010101 && serial != 0xFFFFFFFF)
    {
        StringCchPrintfW(out, cch, L"%s%04X#%08X", maker, e[10] | ((UINT)e[11] << 8), serial);
    }
}

static int CmdDisplayPanels(bool json)
{
    LK_TOPO topo = {};
    if (!LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &topo)) { return 1; }

    // A second, virtual-mode-aware query, used ONLY for the clone group. QDC_VIRTUAL_MODE_AWARE is what
    // makes cloneGroupId mean anything: without it Windows puts the source MODE INDEX in those same 16
    // bits, so every "cloneGroup" LinkLock ever printed was really an index (1,3,5,7,9 for the active
    // paths). The flag also renumbers the mode array (15 modes instead of 10 here), which is why this
    // verb keeps its normal query for everything else and borrows only the group number.
    // Measured 2026-12-03 (out/lk_pairflags.exe): with the flag every real cloneGroupId on this machine
    // reads 0xffff = DISPLAYCONFIG_PATH_CLONE_GROUP_INVALID - so a pair is NOT identified by a clone
    // group here. It is two paths sharing ONE source at the SAME desktop rectangle, where the LinkLock
    // target has been re-addressed as (panel adapter, tag<<24 | 0x100+slot).
    LK_TOPO vtopo = {};
    const bool virtualAware = LkQueryTopo(QDC_ONLY_ACTIVE_PATHS | QDC_VIRTUAL_MODE_AWARE |
                                          QDC_VIRTUAL_REFRESH_RATE_AWARE, &vtopo, true);

    if (!json) { wprintf(L"active displays (id, name, mode, desktop place, connector, who owns it, and which source drives it):\n"); }

    // A clone pair is two paths that share ONE source. Anything that has to know whether a LinkLock
    // display really mirrors a panel - the tray, chiefly - reads exactly this: same source id on the
    // same adapter means one desktop surface feeding both. Measured 2026-12-03: a merged pair shows
    // two paths with source id 0 (cloneGroup 1) for the left Samsung and source id 1 (cloneGroup 4)
    // for the right one, and the LinkLock path then reports the PANEL's adapter, not ours.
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

        // Who else is fed by this path's source?
        wchar_t shared[96] = L"";
        for (UINT32 j = 0; j < topo.PathCount; j++)
        {
            const DISPLAYCONFIG_PATH_INFO& q = topo.Paths[j];
            if (j == i) { continue; }
            if (q.sourceInfo.id == p.sourceInfo.id &&
                q.sourceInfo.adapterId.LowPart == p.sourceInfo.adapterId.LowPart &&
                q.sourceInfo.adapterId.HighPart == p.sourceInfo.adapterId.HighPart &&
                p.sourceInfo.id != 0xFFFFFFFF)
            {
                size_t used = wcslen(shared);
                if (used && used < ARRAYSIZE(shared) - 2) { shared[used++] = L'+'; shared[used] = 0; }
                StringCchPrintfW(shared + used, ARRAYSIZE(shared) - used, L"%u", q.targetInfo.id);
            }
        }

        // Clone group: only meaningful for a virtual-mode-aware query. 0xffff = "no clone group"
        // (DISPLAYCONFIG_PATH_CLONE_GROUP_INVALID), which is what every path on this machine reads.
        wchar_t clone[24] = L"n/a";
        if (virtualAware)
        {
            // Same target, read from the virtual-mode-aware query: 0xffff = "no clone group"
            // (DISPLAYCONFIG_PATH_CLONE_GROUP_INVALID), which is what every path here reads today.
            UINT32 cg = 0xFFFF;
            for (UINT32 k = 0; k < vtopo.PathCount; k++)
            {
                const DISPLAYCONFIG_PATH_INFO& v = vtopo.Paths[k];
                if (v.targetInfo.id == p.targetInfo.id &&
                    v.targetInfo.adapterId.LowPart == p.targetInfo.adapterId.LowPart &&
                    v.targetInfo.adapterId.HighPart == p.targetInfo.adapterId.HighPart)
                { cg = v.sourceInfo.cloneGroupId; break; }
            }
            if (cg == 0xFFFF) { StringCchCopyW(clone, ARRAYSIZE(clone), L"-"); }
            else { StringCchPrintfW(clone, ARRAYSIZE(clone), L"%u", cg); }
        }
        // Windows re-addresses a LinkLock slot it has merged into a panel as
        // (panel adapter, tag<<24 | 0x100+slot); the tag is per arrival and the slot's own id is gone.
        // Show both halves so a pair is visible in this line instead of being mistaken for a panel.
        wchar_t tagged[32] = L"-";
        if ((p.targetInfo.id >> 24) != 0)
        {
            // An UNPAIRED LinkLock slot answers as 0x100+slot on our own adapter (measured:
            // t=258 and t=259 for slots 2 and 3). A PAIRED one is re-addressed by Windows onto the
            // panel adapter with a tag in the top byte - 0x64000100 and 0x66000201 at 12:50 - so the low
            // 24 bits are Windows' own number, not our slot: print it as `low=`, never claim a slot.
            StringCchPrintfW(tagged, ARRAYSIZE(tagged), L"tag=%02x low=%03x",
                             p.targetInfo.id >> 24, p.targetInfo.id & 0x00FFFFFFu);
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
            wchar_t mon[40] = L"";
            if (wcscmp(owner, L"physical") == 0) { MonitorIdentity(dev, mon, ARRAYSIZE(mon)); }
            wprintf(L"t=%u|name=%s|mode=%s|x=%ld|y=%ld|w=%lu|h=%lu|conn=%s|owner=%s"
                    L"|bits=%u|enc=%s|src=%u|srcad=%08x|with=%s|clone=%s|tagged=%s|mon=%s\n",
                    p.targetInfo.id, name, mode, x, y, w, h,
                    TechName(p.targetInfo.outputTechnology), owner,
                    colour ? bits : 0, colour ? enc : L"",
                    p.sourceInfo.id, p.sourceInfo.adapterId.LowPart, shared, clone, tagged, mon);
            continue;
        }

        UINT bits = 0;
        const wchar_t* enc = L"";
        const bool colour = AdvancedColor(p.targetInfo.adapterId, p.targetInfo.id, &bits, &enc);
        wchar_t colourText[48] = L"unknown";
        if (colour) { StringCchPrintfW(colourText, ARRAYSIZE(colourText), L"%u-bit %s", bits, enc); }
        wprintf(L"  t=%-4u %-24ls %-16ls at (%5ld,%5ld) %5lux%-5lu conn=%-24ls owner=%-9ls"
                L" colour=%-13s source=%08x:%u shared_with=%s clone=%s tagged=%s\n",
                p.targetInfo.id, name, mode, x, y, w, h,
                TechName(p.targetInfo.outputTechnology), owner, colourText,
                p.sourceInfo.adapterId.LowPart, p.sourceInfo.id,
                shared[0] ? shared : L"(alone)", clone, tagged);
    }
    LkFreeTopo(&topo);
    if (virtualAware) { LkFreeTopo(&vtopo); }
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
// position written anywhere: the LinkLock path is pointed at the source the panel is already
// driven from. No source rectangle is read and none is moved, which is what `display place` does
// wrong - place swaps two rectangles, and because a mirror and a panel report the same target
// mode the OS moves the PHYSICAL panel.
//
// What the OS accepts is narrower than "point the mirror path at the panel's source id", and the
// 2026-12-03 11:20 measurement on this desktop says so exactly: a PVM-sized mirror (t=256) fully
// attached at (7680,0) beside the PVM (t=37121) at (7680,1080), pair validate ran eight times
// 1.5 s apart after polling the display set - every one returned 87 ERROR_INVALID_PARAMETER. The
// display WAS attached; the refused thing is the shape. A path's source must live on the adapter
// that owns the path's TARGET: the mirror target sits on LinkLock's adapter (536b002a) and the
// panel source on the GPU's (00015ffe), so naming that cross-adapter pair cannot validate. When
// Windows clone-attaches an indirect display itself, the mirror path then reports the PANEL's
// adapter (raw_paths, 2026-12-02), so the shapes below also re-attribute the mirror path's target
// adapter - and its target-mode entry's adapter - to the panel's, which is the only
// representation in which the pair lives inside one adapter's path list.
//
// Every shape is validated first and validation changes nothing, so the OS's answer can be
// measured on a working desktop without disturbing anybody. The first shape that validates is
// the one applied, and the output names it; if all fail, the caller (lktray) logs the codes.
// ---------------------------------------------------------------------------

// The desktop rectangle a path's source surface occupies, found by target id.
static bool SrcRectOf(const LK_TOPO& t, UINT32 targetId, LONG* x, LONG* y, LONG* w, LONG* h)
{
    for (UINT32 i = 0; i < t.PathCount; i++)
    {
        const DISPLAYCONFIG_PATH_INFO& p = t.Paths[i];
        if (p.targetInfo.id != targetId) { continue; }
        if (p.sourceInfo.modeInfoIdx >= t.ModeCount ||
            t.Modes[p.sourceInfo.modeInfoIdx].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
        {
            return false;
        }
        const DISPLAYCONFIG_SOURCE_MODE& s = t.Modes[p.sourceInfo.modeInfoIdx].sourceMode;
        *x = (LONG)s.position.x; *y = (LONG)s.position.y;
        *w = (LONG)s.width; *h = (LONG)s.height;
        return true;
    }
    return false;
}

// One candidate description of the clone pair: which extra re-attribution to apply to the
// mirror path, and whether the two paired paths go to the front of the array (panel first, so
// Windows gives the source's priority to the panel and keeps it showing its own picture).
struct PairShape {
    const wchar_t* name;
    bool reattributeTarget;   // mirror path's targetInfo.adapterId := panel's
    bool reattributeMode;     // mirror's target-mode entry id.adapterId := panel's
    bool panelFirst;          // reorder: panel path then mirror path
    bool reverse;             // the other direction: the PANEL path rides the mirror's surface,
                              // so the LinkLock display drives both targets (a true clone the
                              // other way round, measured orientation 2026-12-03)
    bool reattributePanel;    // with reverse: the panel's target/mode entries follow the source
                              // onto the LinkLock adapter
};

// Build the candidate's path and mode arrays; returns the index the mirror path ended up at.
static UINT32 BuildPairPaths(const LK_TOPO& topo, int panelIdx, int mirrorIdx, const PairShape& sh,
                             DISPLAYCONFIG_PATH_INFO* paths, DISPLAYCONFIG_MODE_INFO* modes)
{
    for (UINT32 i = 0; i < topo.ModeCount; i++) { modes[i] = topo.Modes[i]; }
    UINT32 np = 0, mirrorSlot = 0;
    if (sh.panelFirst)
    {
        paths[np++] = topo.Paths[panelIdx];           // first of the source: keeps priority
        mirrorSlot = np;
        paths[np++] = topo.Paths[mirrorIdx];
        for (UINT32 i = 0; i < topo.PathCount; i++)
        {
            if ((int)i == panelIdx || (int)i == mirrorIdx) { continue; }
            paths[np++] = topo.Paths[i];
        }
    }
    else
    {
        for (UINT32 i = 0; i < topo.PathCount; i++) { paths[i] = topo.Paths[i]; }
        mirrorSlot = (UINT32)mirrorIdx;
    }
    if (sh.reverse)
    {
        UINT32 panelSlot = sh.panelFirst ? 0 : (UINT32)panelIdx;
        // Keep the mirror path exactly as queried (it already rides its own surface) and move the
        // PANEL path onto that surface. The panel's old source entry is retyped to NONE, because a
        // SOURCE entry no path references is what the validator keeps refusing.
        paths[panelSlot].sourceInfo = topo.Paths[mirrorIdx].sourceInfo;
        UINT32 orphan = topo.Paths[panelIdx].sourceInfo.modeInfoIdx;
        if (orphan < topo.ModeCount &&
            modes[orphan].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
        {
            modes[orphan].infoType = (DISPLAYCONFIG_MODE_INFO_TYPE)0;
        }
        if (sh.reattributePanel)
        {
            paths[panelSlot].targetInfo.adapterId = topo.Paths[mirrorIdx].targetInfo.adapterId;
            if (topo.Paths[panelIdx].targetInfo.modeInfoIdx < topo.ModeCount)
            {
                modes[topo.Paths[panelIdx].targetInfo.modeInfoIdx].adapterId =
                    topo.Paths[mirrorIdx].targetInfo.adapterId;
            }
        }
        if (sh.reattributeTarget)
        {
            paths[mirrorSlot].targetInfo.adapterId = topo.Paths[panelIdx].targetInfo.adapterId;
        }
        if (sh.reattributeMode &&
            topo.Paths[mirrorIdx].targetInfo.modeInfoIdx < topo.ModeCount)
        {
            modes[topo.Paths[mirrorIdx].targetInfo.modeInfoIdx].adapterId =
                topo.Paths[panelIdx].targetInfo.adapterId;
        }
        return mirrorSlot;
    }
    paths[mirrorSlot].sourceInfo = topo.Paths[panelIdx].sourceInfo;   // one surface, two paths
    if (sh.reattributeTarget)
    {
        paths[mirrorSlot].targetInfo.adapterId = topo.Paths[panelIdx].targetInfo.adapterId;
    }
    if (sh.reattributeMode &&
        topo.Paths[mirrorIdx].targetInfo.modeInfoIdx < topo.ModeCount)
    {
        modes[topo.Paths[mirrorIdx].targetInfo.modeInfoIdx].adapterId =
            topo.Paths[panelIdx].targetInfo.adapterId;
    }
    return mirrorSlot;
}

static UINT32 PairShapeFlags(const PairShape& sh, UINT32 base)
{
    UINT32 flags = base | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES;
    if (sh.panelFirst) { flags |= SDC_ALLOW_PATH_ORDER_CHANGES; }
    return flags;
}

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
    wprintf(L"mirror target adapter %08x%08x, panel target adapter %08x%08x\n",
            mp.targetInfo.adapterId.HighPart, mp.targetInfo.adapterId.LowPart,
            pp.targetInfo.adapterId.HighPart, pp.targetInfo.adapterId.LowPart);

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

    // One adapter per path is the rule the 87s keep proving, so the re-attributed shapes go
    // first; the plain source rename (0.1.0..0.1.4) is tried last and still kept, because a
    // future pair inside one adapter would not need the re-attribution at all.
    const PairShape shapes[] = {
        { L"panel rides the mirror surface (reverse)",               false, false, true,  true,  false },
        { L"reverse + panel target on the LinkLock adapter",         false, false, true,  true,  true  },
        { L"reverse, kept order",                                    false, false, false, true,  false },
        { L"source rename + target on the panel's adapter",          true,  false, true,  false, false },
        { L"source rename + target and mode entry, panel first",     true,  true,  true,  false, false },
        { L"source rename + target on the panel's adapter, kept order",     true,  false, false, false, false },
        { L"source rename + target and mode entry, kept order",      true,  true,  false, false, false },
        { L"source rename only (0.1.4 shape)",                       false, false, true,  false, false },
    };

    int okShape = -1;
    for (UINT si = 0; si < ARRAYSIZE(shapes) && okShape < 0; si++)
    {
        DISPLAYCONFIG_PATH_INFO* paths = new DISPLAYCONFIG_PATH_INFO[topo.PathCount];
        DISPLAYCONFIG_MODE_INFO* modes = new DISPLAYCONFIG_MODE_INFO[topo.ModeCount];
        BuildPairPaths(topo, panelIdx, mirrorIdx, shapes[si], paths, modes);
        LONG rc = Apply(topo.PathCount, paths, topo.ModeCount, modes,
                        PairShapeFlags(shapes[si], SDC_VALIDATE), shapes[si].name);
        if (rc == ERROR_SUCCESS) { okShape = (int)si; }
        delete[] paths;
        delete[] modes;
    }

    if (okShape < 0)
    {
        wprintf(L"the OS refuses this pairing; every shape above answered with the code printed "
                L"beside it. Nothing was changed: validate is free.\n");
        wprintf(L"t=%u keeps its own surface and t=%u keeps showing its own picture.\n",
                mirrorTargetId, panelTargetId);
        delete[] before;
        LkFreeTopo(&topo);
        return 1;
    }
    const PairShape& sh = shapes[okShape];
    wprintf(L"the OS ACCEPTS this pairing (shape: %s)\n", sh.name);
    if (validateOnly)
    {
        wprintf(L"--validate asked for the answer only, so nothing was applied.\n");
        delete[] before;
        LkFreeTopo(&topo);
        return 0;
    }

    // Rebuild the winning candidate exactly as validated.
    DISPLAYCONFIG_PATH_INFO* paths = new DISPLAYCONFIG_PATH_INFO[topo.PathCount];
    DISPLAYCONFIG_MODE_INFO* modes = new DISPLAYCONFIG_MODE_INFO[topo.ModeCount];
    BuildPairPaths(topo, panelIdx, mirrorIdx, sh, paths, modes);

    // No save yet: a pair that turns out wrong must not be written into the driver-store database,
    // so persistence is a second call after the live pair has been read back.
    LONG rc = Apply(topo.PathCount, paths, topo.ModeCount, modes,
                    PairShapeFlags(sh, SDC_APPLY), L"pair apply");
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
        LONG px = 0, py = 0, pw = 0, ph = 0, mx = 0, my = 0, mw = 0, mh = 0;
        bool haveP = SrcRectOf(after, panelTargetId, &px, &py, &pw, &ph);
        bool haveM = SrcRectOf(after, mirrorTargetId, &mx, &my, &mw, &mh);
        paired = (srcPanel != 0 && srcPanel == srcMirror) ||
                 (haveP && haveM && px == mx && py == my && pw == mw && ph == mh && pw > 0);
        wprintf(L"after: t=%u source=%u at (%ld,%ld), t=%u source=%u at (%ld,%ld) -> %s\n",
                panelTargetId, srcPanel, px, py, mirrorTargetId, srcMirror, mx, my,
                paired ? L"ONE rectangle, the pair is live" : L"still two surfaces");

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
                            before[b].id, before[b].x, before[b].y,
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
              PairShapeFlags(sh, SDC_APPLY) | SDC_SAVE_TO_DATABASE, L"pair save");
    }

    delete[] paths; delete[] modes; delete[] before;
    LkFreeTopo(&topo);
    return paired ? 0 : 1;
}

// takeover / release. A takeover parks the mirror's source rectangle on the panel's rectangle and
// deactivates the panel's path in the same call, so the canvas does not change and no window moves -
// and the panel's real output goes dark behind the display standing on its rectangle. That is the
// state one of the Samsungs was left in dead-linked on 2026-12-03 13:55, and the rule for LinkLock is
// now explicit: TAKEOVER IS A FAILURE, never a fallback. The verb refuses from 0.1.7 (see the
// dispatch below); the code below it stays so the measured shape can be re-run deliberately in a
// probe, and `release` stays because it undoes a takeover a 0.1.5 install left behind.
//
// What LinkLock asks for instead is Windows' own clone pair: one surface, two paths, both displays
// live. `display pair`/`collide` measure the limits of the userspace call (87 for a cross-adapter
// source rename, and a collide that resolves by displacing the display instead of merging it), so the
// pair has to come from the OS in its arrival path - see MirroredWith() in app/lktray.cpp.
//
// The panel path is deactivated by clearing PATH_ACTIVE. Two shapes are tried, and validation is
// free, so the OS picks: (0) the panel keeps its source record and surface entry in the supplied
// array - only the PATH_ACTIVE bit changes - which leaves `release` everything it needs from the
// queried topology; (1) the source record is zeroed and its SOURCE entry retyped to NULL, in
// case the validator refuses two same-rectangle SOURCE entries while one path is inactive.
// ---------------------------------------------------------------------------

// Put one path's source surface on the desktop rectangle (x,y,w,h). Only allowed when the path's
// source surface already is w x h - resizing a surface is the mode's business, not the caller's.
static bool PutSource(DISPLAYCONFIG_PATH_INFO* paths, DISPLAYCONFIG_MODE_INFO* modes, int idx,
                      LONG x, LONG y, LONG w, LONG h)
{
    UINT32 m = paths[idx].sourceInfo.modeInfoIdx;
    if (m == DISPLAYCONFIG_PATH_MODE_IDX_INVALID ||
        modes[m].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
    {
        return false;
    }
    if ((LONG)modes[m].sourceMode.width != w || (LONG)modes[m].sourceMode.height != h)
    {
        return false;
    }
    modes[m].sourceMode.position.x = x;
    modes[m].sourceMode.position.y = y;
    return true;
}

// Deactivate one path: PATH_ACTIVE cleared. With scrub, the source record is also zeroed and its
// SOURCE entry retyped to NULL, so no two entries claim one source id at one rectangle.
static void DropPath(DISPLAYCONFIG_PATH_INFO* paths, DISPLAYCONFIG_MODE_INFO* modes, int idx,
                     bool scrub)
{
    paths[idx].flags &= ~DISPLAYCONFIG_PATH_ACTIVE;
    if (!scrub) { return; }
    memset(&paths[idx].sourceInfo, 0, sizeof(paths[idx].sourceInfo));
    paths[idx].sourceInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
}

// collide: park one display's desktop rectangle exactly on top of another LIVE display's rectangle
// and move NOTHING else. Two active paths that want one rectangle is the state Windows resolves into
// a clone pair: measured 2026-12-02, it answers with two paths on one source id and the mirror path
// then reports the panel's adapter. The two verbs that exist cannot produce this state. `place`
// swaps the other path out to the mirror's old rectangle, which drags a physical panel - and the
// windows on it - across the desktop. `takeover` deactivates the panel's path in the same call, so
// the panel goes dark: a hand-over, not a mirror. The difference is exactly one step: the panel's
// path stays ACTIVE here.
//
// One field changes: the mirror path's source position. The sizes must be equal, because a source
// rectangle that disagrees with its target mode makes EVERY supplied apply return 87 for the whole
// topology, not just this call. The apply saves to the database, which is where Windows keeps a pair
// for the next arrival.
// One collide attempt: copy the live topology, move the mirror's surface onto the panel's rectangle
// and - for shape B - empty the mirror's source record so the OS has to fill it in. validateOnly
// means the call carries SDC_VALIDATE and the desktop is not touched.
//
// 0.1.7: this used to be inline in a loop that stopped at the first shape answering 0. Shape A
// always answers 0, so shape B - the only collide request that does NOT name a source, and the one
// left untested by every pair experiment ever run - had never been asked. Each shape now gets its
// own validated answer before anything applies.
static LONG CollideApply(const LK_TOPO& topo, int panelIdx, int mirrorIdx,
                         LONG px, LONG py, LONG pw, LONG ph, int shape, bool validateOnly)
{
    DISPLAYCONFIG_PATH_INFO* paths = new DISPLAYCONFIG_PATH_INFO[topo.PathCount];
    DISPLAYCONFIG_MODE_INFO* modes = new DISPLAYCONFIG_MODE_INFO[topo.ModeCount];
    for (UINT32 i = 0; i < topo.PathCount; i++) { paths[i] = topo.Paths[i]; }
    for (UINT32 i = 0; i < topo.ModeCount; i++) { modes[i] = topo.Modes[i]; }

    LONG rc = (LONG)ERROR_INVALID_PARAMETER;
    if (!PutSource(paths, modes, mirrorIdx, px, py, pw, ph))
    {
        wprintf(L"  the mirror's surface cannot move onto the panel rectangle\n");
    }
    else
    {
        wchar_t label[64];
        if (shape == 1)
        {
            paths[mirrorIdx].sourceInfo.id          = 0;
            paths[mirrorIdx].sourceInfo.adapterId   = topo.Paths[panelIdx].sourceInfo.adapterId;
            paths[mirrorIdx].sourceInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
            paths[mirrorIdx].sourceInfo.statusFlags = 0;
            swprintf(label, 64, L"collide B, surface left to the OS");
        }
        else
        {
            swprintf(label, 64, L"collide A, display's own surface");
        }
        rc = Apply(topo.PathCount, paths, topo.ModeCount, modes,
                   SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES |
                   (validateOnly ? SDC_VALIDATE : (SDC_APPLY | SDC_SAVE_TO_DATABASE)),
                   label);
    }
    delete[] paths; delete[] modes;
    return rc;
}

static int CmdDisplayCollide(UINT32 panelTargetId, UINT32 mirrorTargetId, bool validateOnly)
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
        wprintf(L"collide needs both displays ACTIVE on the desktop: t=%u is %s, t=%u is %s\n",
                panelTargetId,  panelIdx  < 0 ? L"not in the active set" : L"in the active set",
                mirrorTargetId, mirrorIdx < 0 ? L"not in the active set" : L"in the active set");
        LkFreeTopo(&topo);
        return 1;
    }

    wchar_t panelName[128] = L"?", mirrorName[128] = L"?";
    LkTargetName(topo.Paths[panelIdx], panelName, ARRAYSIZE(panelName));
    LkTargetName(topo.Paths[mirrorIdx], mirrorName, ARRAYSIZE(mirrorName));

    LONG px = 0, py = 0, pw = 0, ph = 0, mx = 0, my = 0, mw = 0, mh = 0;
    if (!SrcRectOf(topo, panelTargetId, &px, &py, &pw, &ph) ||
        !SrcRectOf(topo, mirrorTargetId, &mx, &my, &mw, &mh))
    {
        wprintf(L"both displays need a source surface on the desktop for this\n");
        LkFreeTopo(&topo);
        return 1;
    }

    wprintf(L"collide: t=%u (%s) surface %lux%lu at (%ld,%ld) moves onto the rectangle of "
            L"t=%u (%s) at (%ld,%ld) %lux%lu - the panel is not moved anywhere\n",
            mirrorTargetId, mirrorName, mw, mh, mx, my,
            panelTargetId, panelName, px, py, pw, ph);

    if (pw != mw || ph != mh)
    {
        wprintf(L"the two surfaces are %lux%lu and %lux%lu: one rectangle cannot hold two sizes, "
                L"and a rectangle that disagrees with a mode breaks every later apply. Make the "
                L"LinkLock display the panel's size first (lkctl set).\n",
                (unsigned long)mw, (unsigned long)mh, (unsigned long)pw, (unsigned long)ph);
        LkFreeTopo(&topo);
        return 1;
    }

    // Two shapes:
    //   (A) the mirror keeps its own surface and only its desktop rectangle moves onto the panel's.
    //       Measured 2026-12-03 16:11: Windows accepts the call (-> 0) and de-conflicts by putting
    //       the display next to the panel at (-1992,-2160) instead of merging the two surfaces.
    //   (B) the mirror's source record is emptied (source id 0, no mode entry, status cleared) with
    //       the path left ACTIVE: the target then asks the OS for a surface, and the only surface at
    //       that rectangle is the panel's. Every `pair` shape named a source explicitly and measured
    //       87 across adapters; shape B is the request with no source named at all.
    const wchar_t* shapeName[2] = { L"A (own surface)", L"B (surface left to the OS)" };
    LONG rcValid[2] = { (LONG)ERROR_INVALID_PARAMETER, (LONG)ERROR_INVALID_PARAMETER };
    int okShape = -1;
    for (int shape = 0; shape < 2; shape++)
    {
        rcValid[shape] = CollideApply(topo, panelIdx, mirrorIdx, px, py, pw, ph, shape, true);
        wprintf(L"  collide shape %s validates -> %ld\n", shapeName[shape], (long)rcValid[shape]);
        if (rcValid[shape] == ERROR_SUCCESS && okShape < 0) { okShape = shape; }
    }

    if (validateOnly)
    {
        wprintf(L"--validate asked for the answer only, so nothing was applied.\n");
        LkFreeTopo(&topo);
        return okShape < 0 ? 1 : 0;
    }

    if (okShape < 0)
    {
        wprintf(L"the OS refuses this collision; the codes are printed above. Nothing was changed.\n");
        LkFreeTopo(&topo);
        return 1;
    }

    wprintf(L"applying collide shape %s\n", shapeName[okShape]);
    LONG rc = CollideApply(topo, panelIdx, mirrorIdx, px, py, pw, ph, okShape, false);
    if (rc != ERROR_SUCCESS)
    {
        wprintf(L"the apply of shape %c failed -> %ld\n", okShape ? L'B' : L'A', (long)rc);
        LkFreeTopo(&topo);
        return 1;
    }

    // Believe the readback, not the return code: what matters is whether Windows turned the two
    // surfaces into one. Equal source ids means one surface feeding both displays = a mirror.
    LK_TOPO after = {};
    if (!LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &after))
    {
        wprintf(L"the topology cannot be read back after the collide\n");
        LkFreeTopo(&topo);
        return 1;
    }
    bool paired = false;
    for (UINT32 i = 0; i < after.PathCount; i++)
    {
        for (UINT32 j = i + 1; j < after.PathCount; j++)
        {
            const DISPLAYCONFIG_PATH_INFO& a = after.Paths[i];
            const DISPLAYCONFIG_PATH_INFO& b = after.Paths[j];
            bool setAB = (a.targetInfo.id == panelTargetId && b.targetInfo.id == mirrorTargetId);
            bool setBA = (b.targetInfo.id == panelTargetId && a.targetInfo.id == mirrorTargetId);
            if (!setAB && !setBA) { continue; }
            bool sameSrc = (a.sourceInfo.id == b.sourceInfo.id &&
                            a.sourceInfo.adapterId.HighPart == b.sourceInfo.adapterId.HighPart &&
                            a.sourceInfo.adapterId.LowPart  == b.sourceInfo.adapterId.LowPart);
            paired = sameSrc;
            wprintf(L"  readback: t=%u source %08x%08x:%u, t=%u source %08x%08x:%u -> %s\n",
                    a.targetInfo.id, a.sourceInfo.adapterId.HighPart, a.sourceInfo.adapterId.LowPart,
                    a.sourceInfo.id,
                    b.targetInfo.id, b.sourceInfo.adapterId.HighPart, b.sourceInfo.adapterId.LowPart,
                    b.sourceInfo.id,
                    sameSrc ? L"ONE surface feeding both = MIRROR"
                            : L"two separate surfaces = no mirror");
        }
    }
    for (UINT32 i = 0; i < topo.PathCount; i++)
    {
        UINT32 id = topo.Paths[i].targetInfo.id;
        if (id == panelTargetId || id == mirrorTargetId) { continue; }
        LONG ox, oy, ow, oh, nx, ny, nw, nh;
        if (!SrcRectOf(topo, id, &ox, &oy, &ow, &oh)) { continue; }
        if (!SrcRectOf(after, id, &nx, &ny, &nw, &nh))
        {
            wprintf(L"  WARNING: t=%u left the desktop during the collide\n", id);
            continue;
        }
        if (nx != ox || ny != oy)
        {
            wprintf(L"  WARNING: t=%u moved from (%ld,%ld) to (%ld,%ld)\n", id, ox, oy, nx, ny);
        }
    }
    bool panelLive = false, mirrorLive = false;
    for (UINT32 i = 0; i < after.PathCount; i++)
    {
        if (after.Paths[i].targetInfo.id == panelTargetId)  { panelLive  = true; }
        if (after.Paths[i].targetInfo.id == mirrorTargetId) { mirrorLive = true; }
    }
    if (!panelLive)  { wprintf(L"  WARNING: the panel's path is no longer active\n"); }
    if (!mirrorLive) { wprintf(L"  WARNING: the mirror's path is no longer active\n"); }
    LkFreeTopo(&after);
    LkFreeTopo(&topo);
    return paired ? 0 : 2;
}

static int CmdDisplayTakeover(UINT32 panelTargetId, UINT32 mirrorTargetId, bool validateOnly)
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
        wprintf(L"takeover needs both displays ACTIVE on the desktop: t=%u is %s, t=%u is %s\n",
                panelTargetId, panelIdx  < 0 ? L"not in the active set" : L"in the active set",
                mirrorTargetId, mirrorIdx < 0 ? L"not in the active set" : L"in the active set");
        LkFreeTopo(&topo);
        return 1;
    }

    wchar_t panelName[128] = L"?", mirrorName[128] = L"?";
    LkTargetName(topo.Paths[panelIdx], panelName, ARRAYSIZE(panelName));
    LkTargetName(topo.Paths[mirrorIdx], mirrorName, ARRAYSIZE(mirrorName));

    LONG px = 0, py = 0, pw = 0, ph = 0, mx = 0, my = 0, mw = 0, mh = 0;
    bool haveP = SrcRectOf(topo, panelTargetId, &px, &py, &pw, &ph);
    bool haveM = SrcRectOf(topo, mirrorTargetId, &mx, &my, &mw, &mh);
    if (!haveP || !haveM)
    {
        wprintf(L"both displays need a source surface on the desktop for this\n");
        LkFreeTopo(&topo);
        return 1;
    }

    wprintf(L"takeover: t=%u (%s) surface at (%ld,%ld) %lux%lu takes the rectangle of "
            L"t=%u (%s) at (%ld,%ld) %lux%lu\n",
            mirrorTargetId, mirrorName, mx, my, mw, mh,
            panelTargetId, panelName, px, py, pw, ph);

    if (pw != mw || ph != mh)
    {
        wprintf(L"the two surfaces are %lux%lu and %lux%lu: the sizes must match so the canvas "
                L"cannot change. Create the mirror at the panel's mode first.\n",
                (unsigned long)mw, (unsigned long)mh, (unsigned long)pw, (unsigned long)ph);
        LkFreeTopo(&topo);
        return 1;
    }

    int okShape = -1;
    for (int scrub = 0; scrub < 2 && okShape < 0; scrub++)
    {
        DISPLAYCONFIG_PATH_INFO* paths = new DISPLAYCONFIG_PATH_INFO[topo.PathCount];
        DISPLAYCONFIG_MODE_INFO* modes = new DISPLAYCONFIG_MODE_INFO[topo.ModeCount];
        for (UINT32 i = 0; i < topo.PathCount; i++) { paths[i] = topo.Paths[i]; }
        for (UINT32 i = 0; i < topo.ModeCount; i++) { modes[i] = topo.Modes[i]; }

        LONG rc = ERROR_INVALID_PARAMETER;
        wchar_t shape[64];
        swprintf(shape, 64, L"takeover %s", scrub ? L"with source scrubbed" : L"keeping the source record");
        if (PutSource(paths, modes, mirrorIdx, px, py, pw, ph))
        {
            DropPath(paths, modes, panelIdx, scrub != 0);
            rc = Apply(topo.PathCount, paths, topo.ModeCount, modes,
                       SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES |
                       (validateOnly ? SDC_VALIDATE : SDC_APPLY), shape);
        }
        else
        {
            wprintf(L"the mirror's surface cannot move onto the panel rectangle\n");
        }
        delete[] paths; delete[] modes;
        if (rc == ERROR_SUCCESS) { okShape = scrub; }
    }
    if (okShape < 0)
    {
        wprintf(L"the OS refuses this takeover; the codes are printed above. Nothing was changed.\n");
        LkFreeTopo(&topo);
        return 1;
    }
    if (validateOnly)
    {
        wprintf(L"--validate asked for the answer only, so nothing was applied.\n");
        LkFreeTopo(&topo);
        return 0;
    }

    LK_TOPO after = {};
    if (LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &after))
    {
        for (UINT32 i = 0; i < topo.PathCount; i++)
        {
            UINT32 id = topo.Paths[i].targetInfo.id;
            if (id == panelTargetId || id == mirrorTargetId) { continue; }
            LONG ox, oy, ow, oh;
            if (!SrcRectOf(topo, id, &ox, &oy, &ow, &oh)) { continue; }
            LONG nx, ny, nw, nh;
            if (!SrcRectOf(after, id, &nx, &ny, &nw, &nh))
            {
                wprintf(L"  WARNING: t=%u left the desktop during the takeover\n", id);
                continue;
            }
            if (nx != ox || ny != oy)
            {
                wprintf(L"  WARNING: t=%u moved from (%ld,%ld) to (%ld,%ld)\n", id, ox, oy, nx, ny);
            }
        }
        bool panelLive = false, mirrorLive = false;
        LONG nx, ny, nw, nh;
        SrcRectOf(after, mirrorTargetId, &nx, &ny, &nw, &nh);
        for (UINT32 i = 0; i < after.PathCount; i++)
        {
            if (after.Paths[i].targetInfo.id == panelTargetId)  { panelLive  = true; }
            if (after.Paths[i].targetInfo.id == mirrorTargetId) { mirrorLive = true; }
        }
        wprintf(L"after: t=%u %s, t=%u %s at (%ld,%ld) -> %s\n",
                panelTargetId, panelLive ? L"live" : L"off (its output sleeps)",
                mirrorTargetId, mirrorLive ? L"live" : L"off", nx, ny,
                (!panelLive && mirrorLive) ? L"the handoff is clean" : L"UNEXPECTED live set");
        LkFreeTopo(&after);
    }
    LkFreeTopo(&topo);
    return 0;
}

static void LkReleaseReport(UINT32 panelTargetId, UINT32 mirrorTargetId)
{
    LK_TOPO after = {};
    if (!LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &after)) { return; }
    bool pLive = false, mLive = false;
    for (UINT32 i = 0; i < after.PathCount; i++)
    {
        if (after.Paths[i].targetInfo.id == panelTargetId)  { pLive = true; }
        if (after.Paths[i].targetInfo.id == mirrorTargetId) { mLive = true; }
    }
    LONG nx = 0, ny = 0, nw = 0, nh = 0;
    SrcRectOf(after, panelTargetId, &nx, &ny, &nw, &nh);
    wprintf(L"after: t=%u %s at (%ld,%ld), t=%u %s -> %s\n",
            panelTargetId, pLive ? L"live" : L"OFF", nx, ny,
            mirrorTargetId, mLive ? L"still live" : L"path dropped from the desktop (the monitor "
                                   L"stays on the adapter until the wanted set drops it)",
            pLive ? L"the panel is back on its own output"
                  : L"the panel did not wake - it is unavailable (cable out or power off)");
    LkFreeTopo(&after);
}

static int CmdDisplayRelease(UINT32 panelTargetId, UINT32 mirrorTargetId, bool validateOnly)
{
    // "Give the panel's space back" is not a question of reviving the panel's old path: measured
    // 2026-12-03 12:42 (`display paths <panel>` after a takeover), the all-paths table keeps only
    // combination rows for that target - no target-mode entry anywhere and the panel's own source
    // binding gone - so there is nothing true left to describe in a supplied array. What the OS does
    // honor, measured 12:44, is its own database: `apply database current` (the fix mechanism, -> 0)
    // switched the pair by itself - the available physical target woke at its remembered rectangle
    // with the desktop position and scale Windows stored for it, and the LinkLock path stepped off
    // the desktop while the monitor stayed on the adapter. One call, no canvas change.
    LK_TOPO active = {};
    if (!LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &active)) { return 1; }
    bool panelLive = false;
    int mirrorIdx = -1;
    for (UINT32 i = 0; i < active.PathCount; i++)
    {
        if (active.Paths[i].targetInfo.id == panelTargetId)  { panelLive = true; }
        if (active.Paths[i].targetInfo.id == mirrorTargetId) { mirrorIdx = (int)i; }
    }
    if (panelLive)
    {
        wprintf(L"t=%u is already live on the desktop - nothing is taken over here\n", panelTargetId);
        LkFreeTopo(&active);
        return 0;
    }
    if (mirrorIdx < 0)
    {
        wprintf(L"t=%u is not ACTIVE on the desktop, and t=%u is dark: nothing to hand back except "
                L"the re-detect below\n", mirrorTargetId, panelTargetId);
    }
    if (validateOnly)
    {
        wprintf(L"--validate: the release is the OS re-detect (apply database current), which has "
                L"no separate validation; it was measured to -> 0 and to wake t=%u at its stored "
                L"rectangle.\n", panelTargetId);
        LkFreeTopo(&active);
        return 0;
    }

    wprintf(L"release: re-detect from the OS database so t=%u wakes on its own output while t=%u "
            L"steps down\n", panelTargetId, mirrorTargetId);
    LONG rc = Apply(0, nullptr, 0, nullptr, SDC_APPLY | SDC_USE_DATABASE_CURRENT,
                    L"release re-detect");
    if (rc != ERROR_SUCCESS)
    {
        rc = Apply(0, nullptr, 0, nullptr, SDC_APPLY | SDC_USE_DATABASE_CURRENT | SDC_ALLOW_CHANGES,
                   L"release re-detect, allow changes");
    }
    LkFreeTopo(&active);
    LkReleaseReport(panelTargetId, mirrorTargetId);

    // Fallback for the case the database could not resolve by itself: the mirror's surface still
    // physically standing where the panel wants to wake. Park the surface clear of the whole desktop
    // (the canvas grows only while parked - nothing moves, because only empty space was added),
    // re-detect, and report again.
    {
        LK_TOPO now = {};
        if (!LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &now)) { return 0; }
        bool pLive = false;
        for (UINT32 i = 0; i < now.PathCount; i++)
        {
            if (now.Paths[i].targetInfo.id == panelTargetId) { pLive = true; }
        }
        if (pLive) { LkFreeTopo(&now); return 0; }

        int mIdx = -1;
        for (UINT32 i = 0; i < now.PathCount; i++)
        {
            if (now.Paths[i].targetInfo.id == mirrorTargetId) { mIdx = (int)i; }
        }
        if (mIdx >= 0)
        {
            LONG mx = 0, my = 0, mw = 0, mh = 0;
            if (SrcRectOf(now, mirrorTargetId, &mx, &my, &mw, &mh))
            {
                LONG right = 0;
                for (UINT32 i = 0; i < now.PathCount; i++)
                {
                    LONG px = 0, py = 0, pw = 0, ph = 0;
                    if (!SrcRectOf(now, now.Paths[i].targetInfo.id, &px, &py, &pw, &ph)) { continue; }
                    if (px + pw > right) { right = px + pw; }
                }
                DISPLAYCONFIG_PATH_INFO* paths = new DISPLAYCONFIG_PATH_INFO[now.PathCount];
                DISPLAYCONFIG_MODE_INFO* modes = new DISPLAYCONFIG_MODE_INFO[now.ModeCount];
                for (UINT32 i = 0; i < now.PathCount; i++) { paths[i] = now.Paths[i]; }
                for (UINT32 i = 0; i < now.ModeCount; i++) { modes[i] = now.Modes[i]; }
                UINT32 sm = paths[mIdx].sourceInfo.modeInfoIdx;
                if (sm < now.ModeCount && modes[sm].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
                {
                    modes[sm].sourceMode.position.x = right + 64;
                    wprintf(L"fallback: parking t=%u at (%ld,%ld) and re-detecting once more\n",
                            mirrorTargetId, right + 64, my);
                    Apply(now.PathCount, paths, now.ModeCount, modes,
                          SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES | SDC_APPLY,
                          L"release park");
                    Apply(0, nullptr, 0, nullptr, SDC_APPLY | SDC_USE_DATABASE_CURRENT,
                          L"release re-detect after park");
                }
                delete[] paths; delete[] modes;
            }
        }
        LkFreeTopo(&now);
    }
    LkReleaseReport(panelTargetId, mirrorTargetId);
    return 0;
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

static int CmdDisplayOn(UINT32 targetId, bool validateOnly, bool allowForeign,
                        bool haveAt, LONG atX, LONG atY)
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
    // `--at x,y` overrides that: the guard re-arms a display whose panel dropped a second later,
    // and the one rectangle that matters then is the rectangle the panel remembered - nothing else
    // on the desktop is live there, so there is no argument to start.
    LONG right = 0, top = 0;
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

    if (haveAt) { right = atX; top = atY; }

    wprintf(L"turning display %u (%s) on at %ux%u, placed at (%ld,%ld), adapter '%s'\n",
            targetId, name, mw, mh, right, top, adapter);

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
    modes[srcIdx].sourceMode.position.y = top;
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

        // Only our own displays. A physical panel whose desktop rectangle disagrees with its mode is
        // Windows' business, and resizing that rectangle moves the user's windows: `display sync`
        // used to follow the mode everywhere, which is one way an agent-driven repair ended up
        // re-stacking a working desktop. LinkLock monitors are recognised by their device path (the
        // vendor id our INF writes, or the stand-in name Windows gives a monitor with no EDID).
        wchar_t dev[512] = L"";
        LkTargetDevicePath(p, dev, ARRAYSIZE(dev));
        if (wcsstr(dev, L"LLK") == nullptr && wcsstr(dev, L"Default_Monitor") == nullptr)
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

// ---------------------------------------------------------------- the place a display arrives
//
// Neither the driver nor this tool decides WHERE a new display lands on the desktop. At arrival
// Windows restores each monitor's saved desktop place from
//   HKLM\SYSTEM\CurrentControlSet\Control\GraphicsDrivers\Configuration\<monitor names joined with '+'>
// whose children 00,01,... are the SOURCES - a clone pair is one source, so a PAIRED LinkLock monitor
// has no child of its own, it is folded into the panel's - and every child carries the values
// 'Position.cx'/'Position.cy'. The child at index i belongs to the i-th name in the key's own name.
//
// That store is the whole difference between the one pairing this machine has ever shown and every
// failure since: in the four-slot batch (build\logs\mech-015r.log) the arriving slots' saved places
// were ALREADY the panels' rectangles, so Windows clone-attached them with no pair call at all; a
// single slot asked for by a window click arrives at the place some parked display had last time -
// measured at 19:36:20, the layout key written by that very click holds its LinkLock child at
// (9600,0) - and a display that arrives where no live panel sits can never pair.
//
// `display seed <panel target id> <slot>` writes the clicked panel's rectangle into that slot's saved
// place, in every stored layout whose OTHER children already match the live panel set, and records the
// values it replaced in %LOCALAPPDATA%\LinkLock\placement-restore.txt for `--restore`. Write access to
// that key comes from the setup wizard's 'display placement store' step; without it the call fails
// with 5 and says so instead of pretending it seeded anything.
static const wchar_t* kCfgKeyPath =
    L"SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers\\Configuration";

static bool SeedGetDword(HKEY parent, const wchar_t* subKey, const wchar_t* value, DWORD* out)
{
    HKEY h = nullptr;
    if (RegOpenKeyExW(parent, subKey, 0, KEY_READ | KEY_WOW64_64KEY, &h) != ERROR_SUCCESS)
        return false;
    DWORD cb = sizeof(DWORD), type = 0;
    LSTATUS s = RegQueryValueExW(h, value, nullptr, &type, (BYTE*)out, &cb);
    RegCloseKey(h);
    return s == ERROR_SUCCESS && type == REG_DWORD && cb == sizeof(DWORD);
}

static bool SeedSetDword(HKEY parent, const wchar_t* subKey, const wchar_t* value, DWORD v,
                         LSTATUS* status)
{
    HKEY h = nullptr;
    LSTATUS s = RegOpenKeyExW(parent, subKey, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, &h);
    if (s != ERROR_SUCCESS) { if (status) *status = s; return false; }
    s = RegSetValueExW(h, value, 0, REG_DWORD, (const BYTE*)&v, sizeof(v));
    RegCloseKey(h);
    if (status) *status = s;
    return s == ERROR_SUCCESS;
}

// 'NOEDID_1414_008B' is the prefix of every LinkLock monitor's stored name (no EDID yet: the vendor
// is 0x1414 = the driver's, product 0x008B); the tail is the slot's persistent OS id, 0x100+slot.
// A long joined key name gets abbreviated by Windows to '<head>^<MD5>', which loses the tail, so a
// key with several LinkLock children and only abbreviated names cannot be attributed to one slot and
// is skipped out loud rather than guessed at.
static bool NameIsLinkLock(const wchar_t* name)
{
    // The head only: a joined layout name longer than the registry's 255-character key-name limit is
    // abbreviated by Windows to '<head>^<MD5>', and the head can stop IN THE MIDDLE of a monitor name -
    // measured 2026-12-03, where the layout written at 20:42:49 names its LinkLock monitor
    // 'NOEDID_1414_00^<MD5>'. Asking for the full 'NOEDID_1414_008B' matched nothing at all, which is
    // why `seed` reported 0 layouts while slot-key-times listed thirty.
    return wcsstr(name, L"NOEDID_1414_0") != nullptr;
}

static int CmdDisplaySeed(int argc, wchar_t** argv)
{
    // lkctl display seed <panelTargetId> <slot> [--dry] [--restore]
    // --restore takes the values back from placement-restore.txt (last write wins per entry).
    if (argc < 5)
    {
        wprintf(L"lkctl display seed <panelTargetId> <slot> [--dry] [--restore]\n");
        return 1;
    }
    bool dry = false, undo = false;
    for (int i = 5; i < argc; i++)
    {
        if (wcscmp(argv[i], L"--dry") == 0)      { dry = true; }
        else if (wcscmp(argv[i], L"--restore") == 0) { undo = true; }
    }
    UINT32 panelT = (UINT32)_wtoi(argv[3]);
    int slot = _wtoi(argv[4]);

    wchar_t restorePath[1024];
    {
        wchar_t base[MAX_PATH];
        if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, base)))
            StringCchCopyW(base, ARRAYSIZE(base), L".");
        wchar_t dir[MAX_PATH + 32];
        StringCchPrintfW(dir, ARRAYSIZE(dir), L"%s\\LinkLock", base);
        CreateDirectoryW(dir, nullptr);
        StringCchPrintfW(restorePath, ARRAYSIZE(restorePath), L"%s\\placement-restore.txt", dir);
    }

    HKEY cfg = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kCfgKeyPath, 0,
                      KEY_READ | KEY_ENUMERATE_SUB_KEYS | KEY_WOW64_64KEY, &cfg) != ERROR_SUCCESS)
    {
        wprintf(L"cannot open HKLM\\%s\n", kCfgKeyPath);
        return 1;
    }

    if (undo)
    {
        // One entry per line: <key name>|<child index>|<old x>|<old y>. Applying them in file order
        // puts the last-seen value of each entry back, which is what a second seed left standing.
        FILE* f = _wfopen(restorePath, L"r");
        if (f == nullptr)
        {
            wprintf(L"no restore file at %s - nothing to undo\n", restorePath);
            RegCloseKey(cfg);
            return 1;
        }
        wchar_t line[17000];
        int back = 0, failed = 0;
        while (fgetws(line, (int)ARRAYSIZE(line), f) != nullptr)
        {
            wchar_t* save = nullptr;
            wchar_t* pKey = wcstok_s(line, L"|", &save);
            wchar_t* pIdx = pKey ? wcstok_s(nullptr, L"|", &save) : nullptr;
            wchar_t* pX   = pIdx ? wcstok_s(nullptr, L"|", &save) : nullptr;
            wchar_t* pY   = pX   ? wcstok_s(nullptr, L"|", &save) : nullptr;
            if (pKey == nullptr || pIdx == nullptr || pX == nullptr || pY == nullptr) { continue; }
            wchar_t sub[17000];
            StringCchPrintfW(sub, ARRAYSIZE(sub), L"%s\\%02X", pKey, (unsigned)_wtoi(pIdx));
            LSTATUS s1 = 0, s2 = 0;
            if (SeedSetDword(cfg, sub, L"Position.cx", (DWORD)(LONG)_wtol(pX), &s1) &&
                SeedSetDword(cfg, sub, L"Position.cy", (DWORD)(LONG)_wtol(pY), &s2)) { back++; }
            else { failed++; wprintf(L"  could not put %s back: %lu\n", sub, (unsigned long)s1); }
        }
        fclose(f);
        RegCloseKey(cfg);
        wprintf(L"restored %d saved place(s), %d failed\n", back, failed);
        return failed ? 1 : 0;
    }

    // The rectangle we want the slot to arrive on, and the live panel set the stored layout has to
    // match before it is the one Windows will restore.
    LK_TOPO topo = {};
    if (!LkQueryTopo(QDC_ONLY_ACTIVE_PATHS, &topo)) { RegCloseKey(cfg); return 1; }
    struct Rect { LONG x, y; };
    Rect live[16];
    int liveCount = 0, panelIdx = -1;
    LONG px = 0, py = 0; ULONG pw = 0, ph = 0;
    for (UINT32 i = 0; i < topo.PathCount; i++)
    {
        const DISPLAYCONFIG_PATH_INFO& path = topo.Paths[i];
        if (path.sourceInfo.modeInfoIdx >= topo.ModeCount ||
            topo.Modes[path.sourceInfo.modeInfoIdx].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
        {
            continue;
        }
        const DISPLAYCONFIG_SOURCE_MODE& m = topo.Modes[path.sourceInfo.modeInfoIdx].sourceMode;
        if (liveCount < (int)ARRAYSIZE(live)) { live[liveCount].x = m.position.x; live[liveCount].y = m.position.y; liveCount++; }
        if (path.targetInfo.id == panelT)
        {
            panelIdx = (int)i; px = m.position.x; py = m.position.y; pw = m.width; ph = m.height;
        }
    }
    LkFreeTopo(&topo);
    if (panelIdx < 0)
    {
        wprintf(L"display %u is not an active path; nothing to seed\n", panelT);
        RegCloseKey(cfg);
        return 1;
    }
    wprintf(L"slot %d should arrive at (%ld,%ld), the rectangle display %u runs (%lux%lu)\n",
            slot, px, py, panelT, pw, ph);

    wchar_t slotTail[64];
    StringCchPrintfW(slotTail, ARRAYSIZE(slotTail), L"NOEDID_1414_008B_00000000_FFFFFFFF_%X",
                     0x100 + slot);

    FILE* rf = nullptr;
    int keysMatched = 0, seeded = 0, accessDenied = 0;
    wchar_t keyName[16384];
    // Second-choice layouts: named for the slot, but describing a different panel arrangement.
    static wchar_t pendingKey[4][16384];
    int pendingChild[4] = { -1, -1, -1, -1 }, pendingCount = 0;
    LONG pendingOldX[4] = { 0, 0, 0, 0 }, pendingOldY[4] = { 0, 0, 0, 0 };
    for (DWORD ki = 0; ; ki++)
    {
        DWORD cch = ARRAYSIZE(keyName);
        LSTATUS e = RegEnumKeyExW(cfg, ki, keyName, &cch, nullptr, nullptr, nullptr, nullptr);
        if (e == ERROR_NO_MORE_ITEMS || e != ERROR_SUCCESS) { break; }

        // The key's own name is the ordered, '+'-joined list of the monitors this layout holds.
        wchar_t* names[24];
        int nameCount = 0;
        {
            // Tokenise a COPY: wcstok_s writes NULs into the string it splits, and `keyName` is still
            // needed whole afterwards as the path to open (HKLM\...\Configuration\<keyName>\<child>).
            static wchar_t nameCopy[16384];
            StringCchCopyW(nameCopy, ARRAYSIZE(nameCopy), keyName);
            wchar_t* save = nullptr;
            for (wchar_t* t = wcstok_s(nameCopy, L"+", &save);
                 t != nullptr && nameCount < (int)ARRAYSIZE(names);
                 t = wcstok_s(nullptr, L"+", &save))
            {
                names[nameCount++] = t;
            }
        }
        bool hasLinkLock = false;
        for (int i = 0; i < nameCount; i++) { if (NameIsLinkLock(names[i])) { hasLinkLock = true; break; } }
        if (!hasLinkLock) { continue; }     // nothing of ours is stored in this layout

        HKEY hk = nullptr;
        if (RegOpenKeyExW(cfg, keyName, 0, KEY_READ | KEY_ENUMERATE_SUB_KEYS | KEY_WOW64_64KEY,
                          &hk) != ERROR_SUCCESS) { continue; }

        struct Child { int index; LONG x, y; bool ours; bool linklock; };
        Child kids[24];
        int kidCount = 0, llCount = 0, oursCount = 0;
        bool covered[16] = { false };
        for (DWORD ci = 0; ci < 24; ci++)
        {
            wchar_t childName[64];
            DWORD ccch = ARRAYSIZE(childName);
            if (RegEnumKeyExW(hk, ci, childName, &ccch, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS)
            {
                break;
            }
            int idx = (int)wcstol(childName, nullptr, 16);
            DWORD cx = 0, cy = 0;
            if (!SeedGetDword(hk, childName, L"Position.cx", &cx) ||
                !SeedGetDword(hk, childName, L"Position.cy", &cy))
            {
                continue;
            }
            const wchar_t* mname = (idx >= 0 && idx < nameCount) ? names[idx] : L"";
            bool isLL = NameIsLinkLock(mname);
            bool isOurs = isLL && wcsstr(mname, slotTail) != nullptr;
            if (isLL) { llCount++; }
            if (isOurs) { oursCount++; }
            if (!isLL)
            {
                for (int li = 0; li < liveCount; li++)
                {
                    if (live[li].x == (LONG)cx && live[li].y == (LONG)cy) { covered[li] = true; }
                }
            }
            if (kidCount < (int)ARRAYSIZE(kids))
            {
                kids[kidCount].index = idx; kids[kidCount].x = (LONG)cx; kids[kidCount].y = (LONG)cy;
                kids[kidCount].ours = isOurs; kids[kidCount].linklock = isLL;
                kidCount++;
            }
        }

        bool liveAll = true;
        for (int li = 0; li < liveCount; li++) { if (!covered[li]) { liveAll = false; break; } }
        if (!liveAll)
        {
            // A layout that names our slot but whose other entries do not line up with today's panels is
            // still the one Windows may restore - measured 2026-12-03 20:41: after a boot the adapter's
            // LUID is new, the key Windows wrote for that boot names the slot at its parked place
            // (9600,0), and `seed` found NO layout matching the live rectangles, so it seeded nothing and
            // the next arrival parked exactly where the last one did. Keep such a layout as a second
            // choice and prefer one that matches, instead of refusing outright.
            int child = -1, oldX = 0, oldY = 0;
            for (int c = 0; c < kidCount && child < 0; c++)
            {
                if (kids[c].ours || (oursCount == 0 && kids[c].linklock && llCount == 1))
                {
                    child = kids[c].index; oldX = kids[c].x; oldY = kids[c].y;
                }
            }
            if (child >= 0 && pendingCount < 4)
            {
                StringCchCopyW(pendingKey[pendingCount], ARRAYSIZE(pendingKey[0]), keyName);
                pendingChild[pendingCount] = child;
                pendingOldX[pendingCount] = oldX;
                pendingOldY[pendingCount] = oldY;
                pendingCount++;
            }
            RegCloseKey(hk);
            continue;
        }

        keysMatched++;
        if (oursCount == 0 && llCount != 1)
        {
            wprintf(L"  skipped a matching layout (%d LinkLock entries, none named for slot %d): "
                    L"its names are stored abbreviated\n", llCount, slot);
            RegCloseKey(hk);
            continue;
        }

        for (int c = 0; c < kidCount; c++)
        {
            if (!kids[c].linklock) { continue; }
            if (oursCount > 0 && !kids[c].ours) { continue; }
            wchar_t sub[17000];
            StringCchPrintfW(sub, ARRAYSIZE(sub), L"%s\\%02X", keyName, (unsigned)kids[c].index);
            wprintf(L"  layout child %02X: (%ld,%ld) -> (%ld,%ld)%s\n", (unsigned)kids[c].index,
                    kids[c].x, kids[c].y, px, py,
                    (oursCount == 0) ? L"  (the only LinkLock entry in this layout)" : L"");
            if (dry) { seeded++; continue; }
            if (rf == nullptr) { rf = _wfopen(restorePath, L"a"); }
            if (rf != nullptr)
            {
                fwprintf(rf, L"%s|%d|%ld|%ld\n", keyName, kids[c].index, kids[c].x, kids[c].y);
            }
            LSTATUS s1 = 0, s2 = 0;
            if (SeedSetDword(cfg, sub, L"Position.cx", (DWORD)px, &s1) &&
                SeedSetDword(cfg, sub, L"Position.cy", (DWORD)py, &s2))
            {
                seeded++;
            }
            else
            {
                accessDenied++;
                wprintf(L"  HKLM\\%s\\%s denies writing Position: %lu (the setup wizard's "
                        L"'display placement store' step grants it)\n",
                        kCfgKeyPath, sub, (unsigned long)s1);
            }
        }
        RegCloseKey(hk);
    }
    // Second choice: layouts that name this slot but describe a different panel arrangement. After a
    // boot the adapter's LUID is new and Windows writes a fresh layout for it, so "match today's
    // rectangles" alone seeded nothing at 20:41 while the layout naming slot 0 sat right there with its
    // parked (9600,0). Patching that one is what changes the next arrival.
    if (keysMatched == 0 && pendingCount > 0)
    {
        wprintf(L"no stored layout matches today's panel rectangles; seeding %d layout(s) that name "
                L"slot %d anyway\n", pendingCount, slot);
        for (int q = 0; q < pendingCount; q++)
        {
            wchar_t sub[17000];
            StringCchPrintfW(sub, ARRAYSIZE(sub), L"%s\\%02X", pendingKey[q], (unsigned)pendingChild[q]);
            wprintf(L"  layout child %02X: (%ld,%ld) -> (%ld,%ld)  [named for the slot, not for today's "
                    L"panels]\n", (unsigned)pendingChild[q], pendingOldX[q], pendingOldY[q], px, py);
            if (dry) { seeded++; continue; }
            if (rf == nullptr) { rf = _wfopen(restorePath, L"a"); }
            if (rf != nullptr)
            {
                fwprintf(rf, L"%s|%d|%ld|%ld\n", pendingKey[q], pendingChild[q],
                         pendingOldX[q], pendingOldY[q]);
            }
            LSTATUS s1 = 0, s2 = 0;
            if (SeedSetDword(cfg, sub, L"Position.cx", (DWORD)px, &s1) &&
                SeedSetDword(cfg, sub, L"Position.cy", (DWORD)py, &s2))
            {
                seeded++;
            }
            else
            {
                accessDenied++;
                wprintf(L"  HKLM\\%s\\%s denies writing Position: %lu\n", kCfgKeyPath, sub,
                        (unsigned long)s1);
            }
        }
    }

    if (rf != nullptr) { fclose(rf); }
    RegCloseKey(cfg);

    wprintf(L"%d stored layout(s) match the live panels, %d saved place(s) %s\n",
            keysMatched, seeded, dry ? L"would change" : L"changed");
    if (seeded == 0)
    {
        wprintf(L"nothing was seeded: either no stored layout holds a LinkLock entry for this "
                L"panel set, or the write was refused - the arrival will use Windows' own place\n");
        return accessDenied ? 5 : 3;
    }
    return 0;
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
        wprintf(L"  lkctl display seed <targetId> <slot> [--dry] [--restore]\n");
        wprintf(L"                                        write that panel's rectangle into the\n");
        wprintf(L"                                        place a LinkLock slot arrives at, in the\n");
        wprintf(L"                                        stored layout Windows restores for the\n");
        wprintf(L"                                        live panel set (arrival is what pairs it).\n");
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
        wprintf(L"  lkctl display clone <panelT> <linklockT> [--validate] [--allow-changes]\n");
        wprintf(L"                                        clone a panel onto a LinkLock display: tries\n");
        wprintf(L"                                        each request shape validate-first, keeps a\n");
        wprintf(L"                                        result only if the pair is real and no panel\n");
        wprintf(L"                                        moved, and saves it so Windows restores it\n");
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
        wprintf(L"  lkctl display layout show               the connected monitors and their set key\n");
        wprintf(L"  lkctl display layout tend <dir> <prevKey|-> [--record] [--enforce]\n");
        wprintf(L"                                        the layout keeper: one layout per set of\n");
        wprintf(L"                                        connected monitors, put back when Windows\n");
        wprintf(L"                                        lays a known set out differently\n");
        wprintf(L"  lkctl display layout rehearse <t> [t...]\n");
        wprintf(L"                                        validate only: would Windows accept the\n");
        wprintf(L"                                        layout without these monitors?\n");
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
    if (wcscmp(verb, L"seed") == 0)
    {
        return CmdDisplaySeed(argc, argv);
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
    if (wcscmp(verb, L"clone") == 0)
    {
        // 0.2.0: the pairing verb the tray uses. Tries the clone shapes validate-first, applies and
        // saves the first that Windows accepts, and keeps it only if the panel then shares its source
        // with the LinkLock display and no panel moved; otherwise the previous layout is put back.
        if (argc < 5)
        {
            wprintf(L"lkctl display clone <panelTargetId> <linklockTargetId> [--validate] [--allow-changes]\n");
            return 2;
        }
        bool validateOnly = false, risky = false;
        for (int i = 5; i < argc; i++)
        {
            if (wcscmp(argv[i], L"--validate") == 0) { validateOnly = true; }
            if (wcscmp(argv[i], L"--allow-changes") == 0) { risky = true; }
        }
        return lkclone::CloneInto((UINT32)_wtoi(argv[3]), (UINT32)_wtoi(argv[4]), validateOnly, risky);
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
            wprintf(L"lkctl display on <targetId> [--validate] [--allow-foreign] [--at x,y]\n");
            return 2;
        }
        bool validateOnly = false, allowForeign = false;
        bool haveAt = false;
        LONG atX = 0, atY = 0;
        for (int i = 4; i < argc; i++)
        {
            if (wcscmp(argv[i], L"--validate") == 0)      { validateOnly = true; }
            else if (wcscmp(argv[i], L"--allow-foreign") == 0) { allowForeign = true; }
            else if (wcscmp(argv[i], L"--at") == 0 && i + 1 < argc)
            {
                if (swscanf(argv[i + 1], L"%ld,%ld", &atX, &atY) == 2) { haveAt = true; i++; }
            }
        }
        return CmdDisplayOn((UINT32)_wtoi(argv[3]), validateOnly, allowForeign,
                            haveAt, atX, atY);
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
    if (wcscmp(verb, L"layout") == 0)
    {
        const wchar_t* sub = (argc >= 4) ? argv[3] : L"show";
        if (wcscmp(sub, L"show") == 0)
        {
            std::vector<std::wstring> set = lklayout::ConnectedSet();
            wprintf(L"key=%08X\n", lklayout::KeyOf(set));
            for (auto& m : set) { wprintf(L"  %s\n", m.c_str()); }
            lklayout::Dump();
            return 0;
        }
        if (wcscmp(sub, L"tend") == 0 && argc >= 6)
        {
            UINT32 prev = (wcscmp(argv[5], L"-") == 0) ? 0 : (UINT32)wcstoul(argv[5], nullptr, 16);
            bool record = false, enforce = false;
            for (int i = 6; i < argc; i++)
            {
                if (wcscmp(argv[i], L"--record") == 0) { record = true; }
                if (wcscmp(argv[i], L"--enforce") == 0) { enforce = true; }
            }
            return lklayout::Tend(argv[4], prev, record, enforce);
        }
        if (wcscmp(sub, L"rehearse") == 0 && argc >= 5)
        {
            std::vector<UINT32> drop;
            for (int i = 4; i < argc; i++) { drop.push_back((UINT32)wcstoul(argv[i], nullptr, 10)); }
            return lklayout::Rehearse(drop);
        }
        wprintf(L"lkctl display layout show | tend <dir> <prevKey|-> [--record] [--enforce] | rehearse <t>...\n");
        return 2;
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
    if (wcscmp(verb, L"paths") == 0)
    {
        // lkctl display paths [target-id]
        // One raw line per path-table row (optionally for one target), with the binding fields as
        // the OS keeps them. This is what answers "does the row still carry a source after X?" -
        // release's resurrection path depends on the answer, so it has to be checkable by hand.
        UINT32 filter = (argc >= 4) ? (UINT32)_wtoi(argv[3]) : 0;
        LK_TOPO all = {};
        if (!LkQueryTopo(QDC_ALL_PATHS, &all)) { return 1; }
        for (UINT32 i = 0; i < all.PathCount; i++)
        {
            const DISPLAYCONFIG_PATH_INFO& p = all.Paths[i];
            if (filter != 0 && p.targetInfo.id != filter) { continue; }
            wprintf(L"path[%u] flags=0x%04x t=%u tgtAdapter=%08x%08x tgtModeIdx=%u tgtStatus=0x%08x "
                    L"srcId=0x%08x srcAdapter=%08x%08x srcModeIdx=%u srcStatus=0x%08x\n",
                    i, p.flags, p.targetInfo.id,
                    p.targetInfo.adapterId.HighPart, p.targetInfo.adapterId.LowPart,
                    p.targetInfo.modeInfoIdx, p.targetInfo.statusFlags,
                    p.sourceInfo.id, p.sourceInfo.adapterId.HighPart, p.sourceInfo.adapterId.LowPart,
                    p.sourceInfo.modeInfoIdx, p.sourceInfo.statusFlags);
            UINT32 sm = p.sourceInfo.modeInfoIdx;
            if (sm < all.ModeCount && all.Modes[sm].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
            {
                const DISPLAYCONFIG_SOURCE_MODE& s = all.Modes[sm].sourceMode;
                wprintf(L"    srcMode %lux%lu at (%ld,%ld)\n", s.width, s.height, s.position.x, s.position.y);
            }
            UINT32 tm = p.targetInfo.modeInfoIdx;
            if (tm < all.ModeCount && all.Modes[tm].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET)
            {
                const DISPLAYCONFIG_VIDEO_SIGNAL_INFO& v = all.Modes[tm].targetMode.targetVideoSignalInfo;
                wprintf(L"    tgtMode %ux%u@%u\n", v.activeSize.cx, v.activeSize.cy, RefreshHz(v));
            }
        }
        LkFreeTopo(&all);
        return 0;
    }
    if (wcscmp(verb, L"collide") == 0)
    {
        // lkctl display collide <panel-target-id> <mirror-target-id> [--validate]
        if (argc < 5)
        {
            wprintf(L"usage: lkctl display collide <panel-target-id> <mirror-target-id> [--validate]\n");
            return 2;
        }
        bool validateOnly = false;
        for (int i = 5; i < argc; i++)
        {
            if (wcscmp(argv[i], L"--validate") == 0) { validateOnly = true; }
        }
        return CmdDisplayCollide((UINT32)_wtoi(argv[3]), (UINT32)_wtoi(argv[4]), validateOnly);
    }
    if (wcscmp(verb, L"takeover") == 0 || wcscmp(verb, L"release") == 0)
    {
        // lkctl display takeover <panel-target-id> <mirror-target-id> [--validate]
        // lkctl display release  <panel-target-id> <mirror-target-id> [--validate]
        if (argc < 5)
        {
            wprintf(L"usage: lkctl display %s <panel-target-id> <mirror-target-id> [--validate]\n",
                    verb);
            return 2;
        }
        bool validateOnly = false;
        for (int i = 5; i < argc; i++)
        {
            if (wcscmp(argv[i], L"--validate") == 0) { validateOnly = true; }
        }
        if (wcscmp(verb, L"release") == 0)
        {
            return CmdDisplayRelease((UINT32)_wtoi(argv[3]), (UINT32)_wtoi(argv[4]), validateOnly);
        }
        // 0.1.7: takeover is refused. It holds the rectangle by switching the panel's own output
        // off, which is a failure state for a product whose whole promise is a panel that keeps
        // showing the picture. Nothing in LinkLock calls this any more; the refusal is here so a
        // stale script, an old note or a copy-pasted probe cannot quietly put a panel dark again.
        wprintf(L"takeover is refused from 0.1.7: it holds a rectangle by switching the panel's own "
                L"output off,\n"
                L"  and a dark panel behind a display is a FAILURE, not a fallback.\n"
                L"  A LinkLock is Windows' clone pair instead: one surface, two paths, both live.\n"
                L"  Ask for it with `lkctl display pair <panel-target-id> <mirror-target-id>`.\n");
        return 3;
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
