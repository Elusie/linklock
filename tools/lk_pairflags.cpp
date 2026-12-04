// lk_pairflags.cpp -- read-only probe around the ONE measured pairing event (build/logs/mech-015r.log,
// 12:50:21).  In that log Windows paired two LinkLock slots with two panels by itself, and the way it
// did it is the whole story:
//
//   path 0  target adapter=00015ffe id=37125      source 00015ffe:0 cloneGroup=1     <- panel
//   path 1  target adapter=00015ffe id=1677721856 source 00015ffe:0 cloneGroup=1     <- LinkLock slot 0
//   path 2  target adapter=00015ffe id=37123      source 00015ffe:1 cloneGroup=4     <- panel
//   path 3  target adapter=00015ffe id=1711276289 source 00015ffe:1 cloneGroup=4     <- LinkLock slot 1
//   path 6  target adapter=536b002a id=258        source 536b002a:2 cloneGroup=11    <- slot 2, unpaired
//   path 7  target adapter=536b002a id=259        source 536b002a:3 cloneGroup=13    <- slot 3, unpaired
//
// A PAIRED LinkLock display is NOT addressed as (our adapter, 0x100+slot).  Windows moves that target
// onto the PANEL'S adapter and gives it a tagged id: 1677721856 = 0x64000100 and
// 1711276289 = 0x66000101 - (tag << 24) | (0x100 + slot), with a tag that changes per arrival.
// Unpaired slots keep (536b002a, 0x100+slot).  A pair is also a CLONE GROUP: the two paths report the
// same sourceInfo.cloneGroupId (1 and 1, 4 and 4), while unpaired paths get distinct ones.
//
// lk_disp.cpp never addresses that tagged id (`display pair` either keeps our adapter + 0x100+slot or,
// in its reattributeTarget shape, asks for 0x100+slot on the PANEL adapter - an id that does not exist
// there, which is a textbook 87), and LkQueryTopo never passes QDC_VIRTUAL_MODE_AWARE, the query flag
// the clone-group / virtual-mode fields belong to.
//
// This program only READS (QueryDisplayConfig) and VALIDATES (SDC_VALIDATE).  It cannot change the
// desktop: no path is applied, created, removed, moved or re-timed.
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <vector>

static bool SameLuid(LUID a, LUID b) { return a.HighPart == b.HighPart && a.LowPart == b.LowPart; }

static void DumpPaths(const char* title, UINT32 queryFlags)
{
    UINT32 pathCount = 0, modeCount = 0;
    LONG rc = GetDisplayConfigBufferSizes(queryFlags, &pathCount, &modeCount);
    if (rc) { printf("%s: buffer sizes -> %lu\n", title, (unsigned long)rc); return; }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
    rc = QueryDisplayConfig(queryFlags, &pathCount, paths.data(), &modeCount, modes.data(), nullptr);
    if (rc) { printf("%s: QueryDisplayConfig -> %lu\n", title, (unsigned long)rc); return; }
    paths.resize(pathCount); modes.resize(modeCount);
    printf("%s  (%u paths, %u modes, query=0x%x)\n", title, pathCount, modeCount, queryFlags);
    for (UINT32 i = 0; i < pathCount; ++i) {
        const DISPLAYCONFIG_PATH_TARGET_INFO& t = paths[i].targetInfo;
        const DISPLAYCONFIG_PATH_SOURCE_INFO& s = paths[i].sourceInfo;
        const bool tagged = (t.id > 0x00FFFFFF);
        printf("   %c t=%-11u (0x%08x)%s adapter=%08x:%08x  src=%08x:%08x:%-4u  cloneGroup=%-4u "
               "srcModeIdx=%-4u tgtModeIdx=%-4u %s%s\n",
               (paths[i].flags & DISPLAYCONFIG_PATH_ACTIVE) ? 'A' : '-',
               t.id, t.id, tagged ? " TAGGED" : "      ",
               t.adapterId.HighPart, t.adapterId.LowPart,
               s.adapterId.HighPart, s.adapterId.LowPart, s.id,
               s.cloneGroupId, s.sourceModeInfoIdx, t.targetModeInfoIdx,
               (t.statusFlags & DISPLAYCONFIG_TARGET_IN_USE) ? "in-use " : "",
               (s.statusFlags & DISPLAYCONFIG_SOURCE_IN_USE) ? "src-in-use" : "");
    }
    for (UINT32 m = 0; m < modeCount; ++m) {
        if (modes[m].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET) {
            const DISPLAYCONFIG_VIDEO_SIGNAL_INFO& v = modes[m].targetMode.targetVideoSignalInfo;
            printf("   TARGET mode %u on %08x:%08x id=%-11u %ux%u @%u/%u\n", m,
                   modes[m].adapterId.HighPart, modes[m].adapterId.LowPart, modes[m].id,
                   v.activeSize.cx, v.activeSize.cy, v.vSyncFreq.Numerator, v.vSyncFreq.Denominator);
        } else if (modes[m].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
            printf("   SOURCE mode %u on %08x:%08x id=%-11u %ux%u at (%ld,%ld)\n", m,
                   modes[m].adapterId.HighPart, modes[m].adapterId.LowPart, modes[m].id,
                   modes[m].sourceMode.width, modes[m].sourceMode.height,
                   modes[m].sourceMode.position.x, modes[m].sourceMode.position.y);
        }
    }
}

static void PrintRc(const char* what, LONG rc)
{
    char buf[200] = {};
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
                   (DWORD)rc, 0, buf, sizeof(buf) - 1, nullptr);
    while (buf[0] && (buf[0] == ' ' || buf[0] == '\r' || buf[0] == '\n')) memmove(buf, buf + 1, strlen(buf));
    printf("   %-64s -> %lu  %s%s\n", what, (unsigned long)rc, buf, rc == 0 ? "  <<< VALIDATES" : "");
}

int wmain(int argc, wchar_t** argv)
{
    UINT32 panelTarget  = (argc > 1) ? (UINT32)_wtoi(argv[1]) : 37125;   // Samsung LS27D70xE at (0,0)
    UINT32 mirrorTarget = (argc > 2) ? (UINT32)_wtoi(argv[2]) : 256;     // LinkLock slot 0 as queried today

    DumpPaths("== QDC_ONLY_ACTIVE_PATHS ==", QDC_ONLY_ACTIVE_PATHS);
    DumpPaths("== QDC_ALL_PATHS ==", QDC_ALL_PATHS);
    DumpPaths("== QDC_ALL_PATHS | QDC_VIRTUAL_MODE_AWARE | QDC_VIRTUAL_REFRESH_RATE_AWARE ==",
              QDC_ALL_PATHS | QDC_VIRTUAL_MODE_AWARE | QDC_VIRTUAL_REFRESH_RATE_AWARE);

    UINT32 pathCount = 0, modeCount = 0;
    if (GetDisplayConfigBufferSizes(QDC_ALL_PATHS, &pathCount, &modeCount)) { return 1; }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
    if (QueryDisplayConfig(QDC_ALL_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr)) { return 1; }
    paths.resize(pathCount); modes.resize(modeCount);

    int panelIdx = -1, mirrorIdx = -1;
    for (UINT32 i = 0; i < pathCount; ++i) {
        if (paths[i].targetInfo.id == panelTarget)  { panelIdx  = (int)i; }
        if (paths[i].targetInfo.id == mirrorTarget) { mirrorIdx = (int)i; }
    }
    if (panelIdx < 0 || mirrorIdx < 0) { printf("\nboth targets must exist for the validate matrix\n"); return 1; }

    // Windows' tagged id for slot N: the low 24 bits are ours, the tag is what it stamped at 12:50.
    // The tags below are the two seen in that log; whether such an id exists BEFORE a pair is what
    // this probe is here to find out.
    UINT32 slotLow = (mirrorTarget & 0x00FFFFFFu);
    UINT32 tagged[2] = { (0x64u << 24) | slotLow, (0x66u << 24) | slotLow };
    for (int k = 0; k < 2; ++k) {
        bool seen = false;
        for (UINT32 i = 0; i < pathCount; ++i) { if (paths[i].targetInfo.id == tagged[k]) { seen = true; } }
        printf("\ntagged id 0x%08x (%u) for slot 0x%02x: %s in the queried path list\n",
               tagged[k], tagged[k], slotLow, seen ? "FOUND" : "NOT FOUND");
    }

    printf("\npanel path target mode idx %u, mirror path target mode idx %u (modeCount=%u)\n",
           paths[panelIdx].targetInfo.targetModeInfoIdx, paths[mirrorIdx].targetInfo.targetModeInfoIdx, modeCount);

    const UINT32 SUP = SDC_USE_SUPPLIED_DISPLAY_CONFIG;
    struct FlagSet { const char* name; UINT32 flags; };
    const FlagSet flagSets[] = {
        { "SUPPLIED|ALLOW_CHANGES  (all lkctl pair shapes so far)", SUP | SDC_ALLOW_CHANGES },
        { "+ SDC_VIRTUAL_MODE_AWARE",   SUP | SDC_ALLOW_CHANGES | SDC_VIRTUAL_MODE_AWARE },
        { "+ SDC_VIRTUAL_REFRESH_RATE_AWARE", SUP | SDC_ALLOW_CHANGES | SDC_VIRTUAL_REFRESH_RATE_AWARE },
        { "+ both VIRTUAL flags",       SUP | SDC_ALLOW_CHANGES | SDC_VIRTUAL_MODE_AWARE | SDC_VIRTUAL_REFRESH_RATE_AWARE },
        { "+ NO_OPTIMIZATION",          SUP | SDC_ALLOW_CHANGES | SDC_NO_OPTIMIZATION },
        { "+ PATH_PERSIST_IF_REQUIRED", SUP | SDC_ALLOW_CHANGES | SDC_PATH_PERSIST_IF_REQUIRED },
        { "+ VIRTUAL + FORCE_MODE_ENUMERATION",
          SUP | SDC_ALLOW_CHANGES | SDC_VIRTUAL_MODE_AWARE | SDC_FORCE_MODE_ENUMERATION },
    };

    printf("\n== validate matrix (SDC_VALIDATE: nothing is applied) ==\n");
    char label[220];
    for (int variant = 0; variant < 4; ++variant) {
        // variant 0: mirror keeps its own adapter/id, panel's source  (what lkctl does today)
        // variant 1: same + explicit clone group
        // variant 2: mirror addressed as (panel adapter, tagged id), its target mode retyped too
        // variant 3: variant 2 + explicit clone group
        const char* vname[4] = {
            "own adapter/id, panel source (lkctl's shape)",
            "own adapter/id, panel source, same cloneGroupId",
            "(panel adapter, TAGGED id), panel source, mode retyped",
            "(panel adapter, TAGGED id), panel source, same cloneGroupId",
        };
        UINT32 useTag = (variant >= 2) ? tagged[0] : mirrorTarget;
        std::vector<DISPLAYCONFIG_PATH_INFO> p = paths;
        std::vector<DISPLAYCONFIG_MODE_INFO> mo = modes;
        p[panelIdx].flags |= DISPLAYCONFIG_PATH_ACTIVE;
        p[mirrorIdx].flags |= DISPLAYCONFIG_PATH_ACTIVE;
        // one surface, two paths: the mirror rides the panel's source
        p[mirrorIdx].sourceInfo = p[panelIdx].sourceInfo;
        if (variant == 1 || variant == 3) {
            p[panelIdx].sourceInfo.cloneGroupId = 1;
            p[mirrorIdx].sourceInfo.cloneGroupId = 1;
        }
        if (variant >= 2) {
            p[mirrorIdx].targetInfo.adapterId = p[panelIdx].targetInfo.adapterId;
            p[mirrorIdx].targetInfo.id = useTag;
            UINT32 mm = p[mirrorIdx].targetInfo.targetModeInfoIdx;
            if (mm < modeCount) {
                mo[mm].adapterId = p[panelIdx].targetInfo.adapterId;
                mo[mm].id = useTag;
            }
        }
        printf("\nvariant %d: %s\n", variant, vname[variant]);
        for (const FlagSet& f : flagSets) {
            snprintf(label, sizeof(label), "validate  %s", f.name);
            PrintRc(label, SetDisplayConfig(pathCount, p.data(), modeCount, mo.data(), SDC_VALIDATE | f.flags));
        }
    }

    // ---- pass 29: the topology-supplied route and the clone-group-leader reading ----
    // SDC_TOPOLOGY_SUPPLIED (0x10) is a *topology selector*, in the same family as CLONE/EXTEND and as
    // SDC_USE_DATABASE_CURRENT: the caller names the paths, Windows picks the modes. LinkLock has only
    // ever used SDC_USE_SUPPLIED_DISPLAY_CONFIG. And cloneGroupId is the high 16 bits of the SAME 32-bit
    // field as sourceModeInfoIdx; the untried reading is "index of the group leader's path in the
    // supplied array", not an opaque id we invent.
    const UINT32 TOP = SDC_TOPOLOGY_SUPPLIED;
    const FlagSet topoSets[] = {
        { "TOPOLOGY_SUPPLIED",                       TOP },
        { "TOPOLOGY_SUPPLIED|VIRTUAL_MODE_AWARE",    TOP | SDC_VIRTUAL_MODE_AWARE },
        { "TOPOLOGY_SUPPLIED|ALLOW_CHANGES",         TOP | SDC_ALLOW_CHANGES },
        { "TOPOLOGY_SUPPLIED|ALLOW_CHANGES|VIRTUAL", TOP | SDC_ALLOW_CHANGES | SDC_VIRTUAL_MODE_AWARE },
        { "TOPOLOGY_SUPPLIED|PATH_ORDER|VIRTUAL",    TOP | SDC_ALLOW_PATH_ORDER_CHANGES | SDC_VIRTUAL_MODE_AWARE },
        { "TOPOLOGY_SUPPLIED|PERSIST|VIRTUAL",       TOP | SDC_PATH_PERSIST_IF_REQUIRED | SDC_VIRTUAL_MODE_AWARE },
    };
    const UINT32 SUPV = SUP | SDC_ALLOW_CHANGES | SDC_VIRTUAL_MODE_AWARE;

    printf("\n== pass 29: shared source MODE, clone-group leader, topology-supplied ==\n");
    const char* mname[5] = {
        "A mirror.sourceModeInfoIdx = panel's (one surface, two paths by mode index)",
        "B both paths use the SAME target mode entry",
        "C mirror.cloneGroupId = panel path index (group leader)",
        "D mirror target mode entry = panel's mode entry, source shared",
        "E identical target modes + shared source + shared source mode index",
    };
    for (int v = 0; v < 5; ++v) {
        std::vector<DISPLAYCONFIG_PATH_INFO> p = paths;
        std::vector<DISPLAYCONFIG_MODE_INFO> mo = modes;
        p[panelIdx].flags |= DISPLAYCONFIG_PATH_ACTIVE;
        p[mirrorIdx].flags |= DISPLAYCONFIG_PATH_ACTIVE;
        UINT32 mt = p[mirrorIdx].targetInfo.targetModeInfoIdx;
        UINT32 mp = p[panelIdx].targetInfo.targetModeInfoIdx;
        bool okModes = (mt < modeCount && mp < modeCount);
        switch (v) {
        case 0:
            p[mirrorIdx].sourceInfo.sourceModeInfoIdx = p[panelIdx].sourceInfo.sourceModeInfoIdx;
            break;
        case 1:
            if (okModes) { p[mirrorIdx].targetInfo.targetModeInfoIdx = mp; }
            break;
        case 2:
            p[mirrorIdx].sourceInfo.cloneGroupId = (UINT16)panelIdx;
            break;
        case 3:
            if (okModes) { mo[mt] = mo[mp]; }
            p[mirrorIdx].sourceInfo = p[panelIdx].sourceInfo;
            break;
        default:
            if (okModes) { mo[mt] = mo[mp]; }
            p[mirrorIdx].sourceInfo = p[panelIdx].sourceInfo;
            p[mirrorIdx].sourceInfo.sourceModeInfoIdx = p[panelIdx].sourceInfo.sourceModeInfoIdx;
            break;
        }
        printf("\nshape %s\n", mname[v]);
        snprintf(label, sizeof(label), "validate  SUPPLIED|ALLOW_CHANGES|VIRTUAL (modes supplied)");
        PrintRc(label, SetDisplayConfig(pathCount, p.data(), modeCount, mo.data(), SDC_VALIDATE | SUPV));
        for (const FlagSet& f : topoSets) {
            snprintf(label, sizeof(label), "validate  %s (modes supplied)", f.name);
            PrintRc(label, SetDisplayConfig(pathCount, p.data(), modeCount, mo.data(), SDC_VALIDATE | f.flags));
        }
        for (const FlagSet& f : topoSets) {
            snprintf(label, sizeof(label), "validate  %s (no modes supplied)", f.name);
            PrintRc(label, SetDisplayConfig(pathCount, p.data(), 0, nullptr, SDC_VALIDATE | f.flags));
        }
    }

    printf("\n== the store's own topology ids (nothing supplied) ==\n");
    PrintRc("validate  SDC_TOPOLOGY_CLONE", SetDisplayConfig(0, nullptr, 0, nullptr, SDC_VALIDATE | SDC_TOPOLOGY_CLONE));
    PrintRc("validate  SDC_TOPOLOGY_CLONE | SDC_VIRTUAL_MODE_AWARE",
            SetDisplayConfig(0, nullptr, 0, nullptr, SDC_VALIDATE | SDC_TOPOLOGY_CLONE | SDC_VIRTUAL_MODE_AWARE));
    PrintRc("validate  SDC_USE_DATABASE_CURRENT",
            SetDisplayConfig(0, nullptr, 0, nullptr, SDC_VALIDATE | SDC_USE_DATABASE_CURRENT));
    printf("\nre-query to confirm the desktop is exactly as it was:\n");
    DumpPaths("== after (QDC_ONLY_ACTIVE_PATHS) ==", QDC_ONLY_ACTIVE_PATHS);
    return 0;
}
