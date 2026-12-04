// lk_disp.h -- display topology helpers that need no driver of our own: they use only
// the documented Windows display configuration API (QueryDisplayConfig/SetDisplayConfig),
// so they work on any adapter. Used for the "black screen after sleep" repair path.
#pragma once
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <shlobj.h>
#include <direct.h>
#include <shellscalingapi.h>   // GetDpiForMonitor: the scale Windows really applies

typedef struct LK_TOPO
{
    UINT32 PathCount;
    UINT32 ModeCount;
    DISPLAYCONFIG_PATH_INFO* Paths;
    DISPLAYCONFIG_MODE_INFO* Modes;
} LK_TOPO;

// flags: QDC_ONLY_ACTIVE_PATHS or QDC_ALL_PATHS
// quiet = true: no message on failure, for a secondary query whose absence is cosmetic.
bool LkQueryTopo(UINT32 flags, LK_TOPO* topo, bool quiet = false);
void LkFreeTopo(LK_TOPO* topo);

void LkPrintTopo(const LK_TOPO& topo);
void LkPrintTopoSummary(const LK_TOPO& topo);

// Resolve the friendly names once, for nicer output.
bool LkTargetName(const DISPLAYCONFIG_PATH_INFO& path, wchar_t* out, size_t cch);
bool LkSourceName(const DISPLAYCONFIG_PATH_INFO& path, wchar_t* out, size_t cch);
