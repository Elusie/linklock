// raw_paths.cpp -- dump every field of the active display paths exactly as the OS reports them,
// including the packed unions in DISPLAYCONFIG_PATH_SOURCE_INFO / _TARGET_INFO (cloneGroupId,
// desktopModeInfoIdx|targetModeInfoIdx). This is what a correct SetDisplayConfig call has to
// reproduce, so it is read here before anything is written.
#include <windows.h>
#include <stdio.h>

static const wchar_t* SrcFlags(UINT32 f)
{
    static wchar_t buf[64];
    buf[0] = 0;
    if (f & DISPLAYCONFIG_SOURCE_IN_USE) wcscat_s(buf, L"IN_USE ");
    if (f == 0) wcscat_s(buf, L"-");
    return buf;
}

static const wchar_t* TgtFlags(UINT32 f)
{
    static wchar_t buf[128];
    buf[0] = 0;
    if (f & DISPLAYCONFIG_TARGET_IN_USE) wcscat_s(buf, L"IN_USE ");
    if (f & DISPLAYCONFIG_TARGET_FORCIBLE) wcscat_s(buf, L"FORCIBLE ");
    if (f & DISPLAYCONFIG_TARGET_FORCED_AVAILABILITY_BOOT) wcscat_s(buf, L"BOOT ");
    if (f & DISPLAYCONFIG_TARGET_FORCED_AVAILABILITY_PATH) wcscat_s(buf, L"PATH ");
    if (f & DISPLAYCONFIG_TARGET_FORCED_AVAILABILITY_SYSTEM) wcscat_s(buf, L"SYSTEM ");
    if (f & DISPLAYCONFIG_TARGET_IS_HMD) wcscat_s(buf, L"HMD ");
    if (f == 0) wcscat_s(buf, L"-");
    return buf;
}

static const wchar_t* Tech(UINT32 t)
{
    switch (t)
    {
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EXTERNAL: return L"DP";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HDMI: return L"HDMI";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL: return L"INTERNAL";
    case DISPLAYCONFIG_OUTPUT_TECHNOLOGY_OTHER: return L"OTHER";
    default: return L"?";
    }
}

static void Dump(UINT32 flags, const wchar_t* label)
{
    UINT32 pc = 0, mc = 0;
    LONG rc = GetDisplayConfigBufferSizes(flags, &pc, &mc);
    if (rc != ERROR_SUCCESS) { wprintf(L"%s: buffer sizes 0x%lx\n", label, rc); return; }

    DISPLAYCONFIG_PATH_INFO* paths = (DISPLAYCONFIG_PATH_INFO*)calloc(pc, sizeof(*paths));
    DISPLAYCONFIG_MODE_INFO* modes = (DISPLAYCONFIG_MODE_INFO*)calloc(mc, sizeof(*modes));
    rc = QueryDisplayConfig(flags, &pc, paths, &mc, modes, nullptr);
    if (rc != ERROR_SUCCESS) { wprintf(L"%s: query 0x%lx\n", label, rc); free(paths); free(modes); return; }

    wprintf(L"==== %s: %u path(s), %u mode(s)\n", label, pc, mc);
    for (UINT32 i = 0; i < pc; i++)
    {
        const DISPLAYCONFIG_PATH_INFO& p = paths[i];
        wprintf(L"path %u  %s\n", i, (p.flags & DISPLAYCONFIG_PATH_ACTIVE) ? L"ACTIVE" : L"inactive");
        wprintf(L"   target  adapter=%08x id=%-10u packedModeIdx=%08x desktopIdx=%u targetIdx=%u tech=%s "
                L"avail=%d rot=%u scale=%u scan=%u\n",
                p.targetInfo.adapterId.LowPart, p.targetInfo.id, p.targetInfo.modeInfoIdx,
                p.targetInfo.desktopModeInfoIdx, p.targetInfo.targetModeInfoIdx,
                Tech((UINT32)p.targetInfo.outputTechnology), p.targetInfo.targetAvailable ? 1 : 0,
                (UINT32)p.targetInfo.rotation, (UINT32)p.targetInfo.scaling,
                (UINT32)p.targetInfo.scanLineOrdering);
        wprintf(L"           targetStatus=%s refresh=%u/%u\n", TgtFlags(p.targetInfo.statusFlags),
                p.targetInfo.refreshRate.Numerator, p.targetInfo.refreshRate.Denominator);
        wprintf(L"   source  adapter=%08x id=%-10u packedModeIdx=%08x cloneGroup=%u sourceModeIdx=%u "
                L"status=%s\n",
                p.sourceInfo.adapterId.LowPart, p.sourceInfo.id, p.sourceInfo.modeInfoIdx,
                p.sourceInfo.cloneGroupId, p.sourceInfo.sourceModeInfoIdx,
                SrcFlags(p.sourceInfo.statusFlags));
        wprintf(L"   pathFlags=%08x\n", p.flags);
    }

    wprintf(L"---- modes ----\n");
    for (UINT32 i = 0; i < mc; i++)
    {
        if (modes[i].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
        {
            const DISPLAYCONFIG_SOURCE_MODE& m = modes[i].sourceMode;
            wprintf(L"mode %u SOURCE on adapter %08x id %u: %ux%u at (%ld,%ld) fmt=%u\n", i,
                    modes[i].adapterId.LowPart, modes[i].id, m.width, m.height,
                    m.position.x, m.position.y, (UINT32)m.pixelFormat);
        }
        else if (modes[i].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET)
        {
            const DISPLAYCONFIG_VIDEO_SIGNAL_INFO& v = modes[i].targetMode.targetVideoSignalInfo;
            wprintf(L"mode %u TARGET on adapter %08x id %u: active %ux%u total %ux%u "
                    L"refresh=%u/%u pixelRate=%llu\n",
                    i, modes[i].adapterId.LowPart, modes[i].id,
                    v.activeSize.cx, v.activeSize.cy, v.totalSize.cx, v.totalSize.cy,
                    v.vSyncFreq.Numerator, v.vSyncFreq.Denominator, v.pixelRate);
        }
    }

    free(paths);
    free(modes);
}

int main(void)
{
    Dump(QDC_ONLY_ACTIVE_PATHS, L"QDC_ONLY_ACTIVE_PATHS");
    return 0;
}
