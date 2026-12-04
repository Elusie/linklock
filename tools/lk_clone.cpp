// lk_clone.cpp -- probe around lk_clone_core.h (the same code `lkctl display clone` runs).
//
//   lk_clone --dump                                       active paths, virtual-mode-aware
//   lk_clone <panelTargetId> <linklockTargetId>           validate every shape; changes nothing
//   lk_clone <panelTargetId> <linklockTargetId> --apply [--allow-changes]
//                                                         pair for real: apply, verify, keep or revert
#include "lk_clone_core.h"
#include <string.h>
#include <stdlib.h>

static void Dump()
{
    lkclone::Topo t;
    if (!lkclone::Query(QDC_ONLY_ACTIVE_PATHS | QDC_VIRTUAL_MODE_AWARE, t)) { wprintf(L"query failed\n"); return; }
    wprintf(L"active paths, virtual-mode-aware (%zu)\n", t.paths.size());
    for (size_t i = 0; i < t.paths.size(); i++)
    {
        const auto& p = t.paths[i];
        UINT32 sm = lkclone::SrcModeIdx(p, true);
        LONG x = 0, y = 0; UINT32 w = 0, h = 0;
        if (sm != lkclone::kInv && sm < t.modes.size() && t.modes[sm].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
        {
            x = t.modes[sm].sourceMode.position.x; y = t.modes[sm].sourceMode.position.y;
            w = t.modes[sm].sourceMode.width;      h = t.modes[sm].sourceMode.height;
        }
        DISPLAYCONFIG_TARGET_DEVICE_NAME n = {};
        n.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        n.header.size = sizeof(n);
        n.header.adapterId = p.targetInfo.adapterId;
        n.header.id = p.targetInfo.id;
        DisplayConfigGetDeviceInfo(&n.header);
        wprintf(L"  path %zu  t=%-11u (0x%08x) on %08x  src %08x:%u  clone=%-5u at (%ld,%ld) %ux%u  %ls\n",
                i, p.targetInfo.id, p.targetInfo.id, p.targetInfo.adapterId.LowPart,
                p.sourceInfo.adapterId.LowPart, p.sourceInfo.id, (unsigned)p.sourceInfo.cloneGroupId,
                x, y, w, h, n.monitorFriendlyDeviceName);
    }
}

int wmain(int argc, wchar_t** argv)
{
    if (argc >= 2 && wcscmp(argv[1], L"--dump") == 0) { Dump(); return 0; }
    if (argc < 3)
    {
        wprintf(L"usage: lk_clone --dump | lk_clone <panelT> <linklockT> [--apply [--allow-changes]]\n");
        return 2;
    }
    bool apply = false, risky = false;
    for (int i = 3; i < argc; i++)
    {
        if (wcscmp(argv[i], L"--apply") == 0) { apply = true; }
        if (wcscmp(argv[i], L"--allow-changes") == 0) { risky = true; }
    }
    Dump();
    int rc = lkclone::CloneInto((UINT32)wcstoul(argv[1], nullptr, 10), (UINT32)wcstoul(argv[2], nullptr, 10), !apply, risky);
    if (apply) { Dump(); }
    return rc;
}
