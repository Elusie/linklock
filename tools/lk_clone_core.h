// lk_clone_core.h -- clone a physical panel with a LinkLock (IddCx) display, across adapters, and
// PROVE it: shared by `lkctl display clone` and the lk_clone probe. Header-only on purpose (both
// programs are single cl.exe invocations without a project file).
//
// Why this exists (HANDOFF.md passes 28-34, TAKEOVER.md "Broken #1"):
//   * Windows does form cross-adapter clone pairs with this driver - measured at 12:50 on 12-03 and
//     on 12-02 - but only when it restored a stored arrangement on its own. Every request the app
//     made used SDC_ALLOW_CHANGES (which lets Windows resolve an overlap by MOVING the panel) and
//     copied the panel's sourceInfo with the non-virtual-mode-aware layout (87), and none was ever
//     saved to the database, so Windows had nothing to restore at the next arrival.
//   * The clone-group field only exists in the virtual-mode-aware layout (QDC/SDC_VIRTUAL_MODE_AWARE),
//     which no code here had ever used.
//
// What CloneInto does:
//   1. builds the request shapes below from the live topology, and asks SDC_VALIDATE for each -
//      validation never changes the desktop;
//   2. applies the first accepted shape WITH SDC_SAVE_TO_DATABASE (so Windows restores the pair by
//      itself at every later arrival - that is how the 12:50 pairs happened);
//   3. re-reads the topology and accepts the result only if (a) the panel now shares its source with
//      the LinkLock display and (b) no physical panel's rectangle moved and none went missing;
//   4. otherwise puts the exact previous configuration back (also saved) and tries the next shape.
//   Shapes that need SDC_ALLOW_CHANGES are only tried when the caller allows it, because those are
//   the ones that can move a live panel for a moment before step 4 undoes it.
#pragma once
#include <windows.h>
#include <stdio.h>
#include <vector>

#ifndef SDC_VIRTUAL_MODE_AWARE
#define SDC_VIRTUAL_MODE_AWARE 0x00008000
#endif
#ifndef QDC_VIRTUAL_MODE_AWARE
#define QDC_VIRTUAL_MODE_AWARE 0x00000010
#endif

namespace lkclone
{
    struct Topo
    {
        std::vector<DISPLAYCONFIG_PATH_INFO> paths;
        std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    };

    static const UINT32 kInv = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;

    inline bool Query(UINT32 flags, Topo& t)
    {
        for (int tries = 0; tries < 4; tries++)
        {
            UINT32 np = 0, nm = 0;
            if (GetDisplayConfigBufferSizes(flags, &np, &nm) != ERROR_SUCCESS) { return false; }
            t.paths.resize(np); t.modes.resize(nm);
            LONG rc = QueryDisplayConfig(flags, &np, t.paths.data(), &nm, t.modes.data(), nullptr);
            if (rc == ERROR_INSUFFICIENT_BUFFER) { continue; }
            if (rc != ERROR_SUCCESS) { return false; }
            t.paths.resize(np); t.modes.resize(nm);
            return true;
        }
        return false;
    }

    inline bool SameLuid(LUID a, LUID b) { return a.LowPart == b.LowPart && a.HighPart == b.HighPart; }

    inline UINT32 SrcModeIdx(const DISPLAYCONFIG_PATH_INFO& p, bool va)
    {
        if (!va) { return p.sourceInfo.modeInfoIdx; }
        return (p.sourceInfo.sourceModeInfoIdx == 0xFFFF) ? kInv : p.sourceInfo.sourceModeInfoIdx;
    }

    inline int FindPath(const Topo& t, UINT32 targetId)
    {
        for (size_t i = 0; i < t.paths.size(); i++)
        {
            if (t.paths[i].targetInfo.id == targetId) { return (int)i; }
        }
        return -1;
    }

    // Drop mode entries no path references any more and remap every index.
    inline void Compact(Topo& t, bool va)
    {
        std::vector<int> used(t.modes.size(), 0);
        auto mark = [&](UINT32 idx) { if (idx != kInv && idx != 0xFFFF && idx < used.size()) { used[idx] = 1; } };
        for (auto& p : t.paths)
        {
            if (va) { mark(p.sourceInfo.sourceModeInfoIdx); mark(p.targetInfo.targetModeInfoIdx); mark(p.targetInfo.desktopModeInfoIdx); }
            else    { mark(p.sourceInfo.modeInfoIdx); mark(p.targetInfo.modeInfoIdx); }
        }
        std::vector<UINT32> remap(t.modes.size(), kInv);
        std::vector<DISPLAYCONFIG_MODE_INFO> out;
        for (size_t i = 0; i < t.modes.size(); i++)
        {
            if (used[i]) { remap[i] = (UINT32)out.size(); out.push_back(t.modes[i]); }
        }
        for (auto& p : t.paths)
        {
            if (va)
            {
                if (p.sourceInfo.sourceModeInfoIdx  != 0xFFFF) { p.sourceInfo.sourceModeInfoIdx  = (UINT16)remap[p.sourceInfo.sourceModeInfoIdx]; }
                if (p.targetInfo.targetModeInfoIdx  != 0xFFFF) { p.targetInfo.targetModeInfoIdx  = (UINT16)remap[p.targetInfo.targetModeInfoIdx]; }
                if (p.targetInfo.desktopModeInfoIdx != 0xFFFF) { p.targetInfo.desktopModeInfoIdx = (UINT16)remap[p.targetInfo.desktopModeInfoIdx]; }
            }
            else
            {
                if (p.sourceInfo.modeInfoIdx != kInv && p.sourceInfo.modeInfoIdx < remap.size()) { p.sourceInfo.modeInfoIdx = remap[p.sourceInfo.modeInfoIdx]; }
                if (p.targetInfo.modeInfoIdx != kInv && p.targetInfo.modeInfoIdx < remap.size()) { p.targetInfo.modeInfoIdx = remap[p.targetInfo.modeInfoIdx]; }
            }
        }
        t.modes.swap(out);
    }

    struct Shape
    {
        const char* name;
        bool   va;          // virtual-mode-aware query and apply
        UINT32 flags;       // SDC_* besides VALIDATE / APPLY / SAVE
        int    kind;
        bool   risky;       // uses SDC_ALLOW_CHANGES: may move a panel until the check reverts it
    };

    // kind 1: LinkLock keeps its own source; its rectangle is put exactly on the panel's (overlap)
    // kind 2: kind 1 + the LinkLock path joins the panel's clone group
    // kind 3: LinkLock path takes the panel's source (adapter, id, source mode)
    // kind 4: kind 3 + clone group
    // kind 5: topology only (no mode array), LinkLock path names the panel's source
    static const Shape kShapes[] = {
        { "VA overlap + clone group",                true,  SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_VIRTUAL_MODE_AWARE,                     2, false },
        { "VA panel source + clone group",           true,  SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_VIRTUAL_MODE_AWARE,                     4, false },
        { "VA panel source",                         true,  SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_VIRTUAL_MODE_AWARE,                     3, false },
        { "VA overlap, own source",                  true,  SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_VIRTUAL_MODE_AWARE,                     1, false },
        { "overlap, own source",                     false, SDC_USE_SUPPLIED_DISPLAY_CONFIG,                                              1, false },
        { "topology: panel source",                  false, SDC_TOPOLOGY_SUPPLIED,                                                        5, false },
        { "VA overlap + clone group, allow-changes", true,  SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_VIRTUAL_MODE_AWARE | SDC_ALLOW_CHANGES, 2, true  },
        { "VA panel source + clone group, allow",    true,  SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_VIRTUAL_MODE_AWARE | SDC_ALLOW_CHANGES, 4, true  },
        { "overlap, own source, allow-changes",      false, SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES,                          1, true  },
        { "panel source (classic), allow-changes",   false, SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES,                          3, true  },
        { "topology: panel source, allow-changes",   false, SDC_TOPOLOGY_SUPPLIED | SDC_ALLOW_CHANGES,                                    5, true  },
    };
    static const int kShapeCount = (int)(sizeof(kShapes) / sizeof(kShapes[0]));

    inline bool Build(const Topo& in, UINT32 panelId, UINT32 llId, const Shape& s, Topo& out)
    {
        out = in;
        int pi = FindPath(out, panelId), vi = FindPath(out, llId);
        if (pi < 0 || vi < 0) { return false; }
        DISPLAYCONFIG_PATH_INFO& P = out.paths[pi];
        DISPLAYCONFIG_PATH_INFO& V = out.paths[vi];
        UINT32 pm = SrcModeIdx(P, s.va), vm = SrcModeIdx(V, s.va);
        if (pm == kInv || pm >= out.modes.size()) { return false; }

        switch (s.kind)
        {
        case 1:
        case 2:
            if (vm == kInv || vm >= out.modes.size()) { return false; }
            // A display that arrived without an EDID comes up with a 1080p desktop even when its
            // target mode is the panel's (generic monitor INF). Ask for the panel's size in the same
            // request; the desktop image (virtual-mode-aware) follows the source size.
            out.modes[vm].sourceMode.width  = out.modes[pm].sourceMode.width;
            out.modes[vm].sourceMode.height = out.modes[pm].sourceMode.height;
            out.modes[vm].sourceMode.position = out.modes[pm].sourceMode.position;
            if (s.va)
            {
                UINT32 dm = V.targetInfo.desktopModeInfoIdx;
                UINT32 pdm = P.targetInfo.desktopModeInfoIdx;
                if (dm != 0xFFFF && dm < out.modes.size() && pdm != 0xFFFF && pdm < out.modes.size() &&
                    out.modes[dm].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_DESKTOP_IMAGE)
                {
                    out.modes[dm].desktopImageInfo.PathSourceSize = out.modes[pdm].desktopImageInfo.PathSourceSize;
                    out.modes[dm].desktopImageInfo.DesktopImageRegion = out.modes[pdm].desktopImageInfo.DesktopImageRegion;
                    out.modes[dm].desktopImageInfo.DesktopImageClip = out.modes[pdm].desktopImageInfo.DesktopImageClip;
                }
            }
            if (s.kind == 2) { V.sourceInfo.cloneGroupId = P.sourceInfo.cloneGroupId; }
            return true;
        case 3:
        case 4:
            V.sourceInfo.adapterId = P.sourceInfo.adapterId;
            V.sourceInfo.id = P.sourceInfo.id;
            if (s.va)
            {
                V.sourceInfo.sourceModeInfoIdx = P.sourceInfo.sourceModeInfoIdx;
                if (s.kind == 4) { V.sourceInfo.cloneGroupId = P.sourceInfo.cloneGroupId; }
            }
            else
            {
                V.sourceInfo.modeInfoIdx = P.sourceInfo.modeInfoIdx;
            }
            Compact(out, s.va);
            return true;
        case 5:
            V.sourceInfo.adapterId = P.sourceInfo.adapterId;
            V.sourceInfo.id = P.sourceInfo.id;
            for (auto& p : out.paths) { p.sourceInfo.modeInfoIdx = kInv; p.targetInfo.modeInfoIdx = kInv; }
            out.modes.clear();
            return true;
        }
        return false;
    }

    inline LONG Send(Topo& t, UINT32 flags)
    {
        return SetDisplayConfig((UINT32)t.paths.size(), t.paths.data(), (UINT32)t.modes.size(),
                                t.modes.empty() ? nullptr : t.modes.data(), flags);
    }

    // The physical panels' rectangles, keyed by target id - the invariant every apply must keep.
    struct Rect { UINT32 id; LONG x, y; UINT32 w, h; };
    inline std::vector<Rect> PanelRects(LUID llAdapter, bool haveLl)
    {
        std::vector<Rect> out;
        Topo t;
        if (!Query(QDC_ONLY_ACTIVE_PATHS, t)) { return out; }
        for (auto& p : t.paths)
        {
            if (haveLl && SameLuid(p.targetInfo.adapterId, llAdapter)) { continue; }
            if (p.targetInfo.id > 0x00FFFFFF) { continue; }            // a tagged (cloned) LinkLock target
            UINT32 m = p.sourceInfo.modeInfoIdx;
            if (m == kInv || m >= t.modes.size()) { continue; }
            const auto& sm = t.modes[m].sourceMode;
            out.push_back({ p.targetInfo.id, sm.position.x, sm.position.y, sm.width, sm.height });
        }
        return out;
    }

    inline bool PanelsUnchanged(const std::vector<Rect>& before, const std::vector<Rect>& after)
    {
        for (auto& b : before)
        {
            bool found = false;
            for (auto& a : after)
            {
                if (a.id != b.id) { continue; }
                found = true;
                if (a.x != b.x || a.y != b.y || a.w != b.w || a.h != b.h) { return false; }
            }
            if (!found) { return false; }
        }
        return true;
    }

    // Does the panel share its source with some other active path? Returns that path's target id.
    inline bool PanelShared(UINT32 panelId, UINT32* partner)
    {
        Topo t;
        if (!Query(QDC_ONLY_ACTIVE_PATHS, t)) { return false; }
        int pi = FindPath(t, panelId);
        if (pi < 0) { return false; }
        const auto& a = t.paths[pi].sourceInfo;
        for (size_t i = 0; i < t.paths.size(); i++)
        {
            if ((int)i == pi) { continue; }
            const auto& b = t.paths[i].sourceInfo;
            if (a.id == b.id && SameLuid(a.adapterId, b.adapterId))
            {
                if (partner) { *partner = t.paths[i].targetInfo.id; }
                return true;
            }
        }
        return false;
    }

    // 0 = paired (already, or now - and saved), 3 = no shape produced a verified pair (desktop as
    // before), 4 = validate-only and some shape validated, 1 = the targets are not both active.
    inline int CloneInto(UINT32 panelId, UINT32 llId, bool validateOnly, bool allowRisky)
    {
        UINT32 partner = 0;
        if (PanelShared(panelId, &partner))
        {
            wprintf(L"panel t=%u already shares its source with t=%u: paired\n", panelId, partner);
            return 0;
        }
        Topo plain, va;
        if (!Query(QDC_ONLY_ACTIVE_PATHS, plain) || !Query(QDC_ONLY_ACTIVE_PATHS | QDC_VIRTUAL_MODE_AWARE, va))
        {
            wprintf(L"QueryDisplayConfig failed\n");
            return 1;
        }
        int pi = FindPath(plain, panelId), vi = FindPath(plain, llId);
        if (pi < 0 || vi < 0)
        {
            wprintf(L"panel t=%u %s, LinkLock t=%u %s - both have to be on the desktop\n",
                    panelId, pi >= 0 ? L"active" : L"NOT active", llId, vi >= 0 ? L"active" : L"NOT active");
            return 1;
        }
        LUID llAdapter = plain.paths[vi].targetInfo.adapterId;
        std::vector<Rect> before = PanelRects(llAdapter, true);

        // Where the panels belong once the LinkLock display has left its own rectangle for the
        // panel's: the strip it occupied closes up. Measured 2026-12-04: on a successful pair Windows
        // closes that gap itself (panels right of it move left by its width - back to where they were
        // before the display arrived) but may also shift a panel that only overlapped the strip in x
        // (the TV above, moved -3840). So "unchanged" is the wrong test; "at the gap-closed place" is.
        {
            UINT32 vmI = plain.paths[vi].sourceInfo.modeInfoIdx;
            if (vmI != kInv && vmI < plain.modes.size())
            {
                const auto& lm = plain.modes[vmI].sourceMode;
                for (auto& b : before)
                {
                    bool sameRow = (b.y < lm.position.y + (LONG)lm.height) && (lm.position.y < b.y + (LONG)b.h);
                    if (sameRow && b.x >= lm.position.x + (LONG)lm.width) { b.x -= (LONG)lm.width; }
                }
            }
        }

        bool anyValid = false;
        for (int k = 0; k < kShapeCount; k++)
        {
            const Shape& s = kShapes[k];
            if (s.risky && !allowRisky && !validateOnly) { continue; }
            Topo req;
            if (!Build(s.va ? va : plain, panelId, llId, s, req))
            {
                wprintf(L"  shape %2d  %-40hs  not buildable here\n", k, s.name);
                continue;
            }
            LONG rc = Send(req, SDC_VALIDATE | s.flags);
            wprintf(L"  shape %2d  %-40hs  validate -> %ld%s\n", k, s.name, rc, rc == 0 ? L"  accepted" : L"");
            if (rc != 0) { continue; }
            anyValid = true;
            if (validateOnly) { continue; }

            rc = Send(req, SDC_APPLY | SDC_SAVE_TO_DATABASE | s.flags);
            wprintf(L"            apply -> %ld\n", rc);
            if (rc != 0) { continue; }
            Sleep(1500);
            bool paired = PanelShared(panelId, &partner);
            bool kept = PanelsUnchanged(before, PanelRects(llAdapter, true));
            if (paired && !kept)
            {
                // Keep the pair, put every panel on its gap-closed place in one more apply. The pair
                // shares one source mode entry, so moving the panel moves its mirror with it.
                Topo now;
                if (Query(QDC_ONLY_ACTIVE_PATHS, now))
                {
                    for (auto& p : now.paths)
                    {
                        UINT32 m = p.sourceInfo.modeInfoIdx;
                        if (m == kInv || m >= now.modes.size()) { continue; }
                        for (auto& b : before)
                        {
                            if (b.id == p.targetInfo.id) { now.modes[m].sourceMode.position.x = b.x; now.modes[m].sourceMode.position.y = b.y; }
                        }
                    }
                    LONG fix = Send(now, SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_SAVE_TO_DATABASE);
                    wprintf(L"            paired; putting the panels back on their places -> %ld\n", fix);
                    Sleep(1500);
                    paired = PanelShared(panelId, &partner);
                    kept = PanelsUnchanged(before, PanelRects(llAdapter, true));
                }
            }
            if (paired && kept)
            {
                wprintf(L"PAIRED: panel t=%u shares its source with t=%u (0x%08x); panels unmoved; saved\n",
                        panelId, partner, partner);
                return 0;
            }
            {
                std::vector<Rect> afterR = PanelRects(llAdapter, true);
                for (auto& b : before)
                {
                    for (auto& a : afterR)
                    {
                        if (a.id == b.id && (a.x != b.x || a.y != b.y || a.w != b.w || a.h != b.h))
                        {
                            wprintf(L"            panel t=%u moved (%ld,%ld) %ux%u -> (%ld,%ld) %ux%u\n",
                                    b.id, b.x, b.y, b.w, b.h, a.x, a.y, a.w, a.h);
                        }
                    }
                }
                Topo now;
                if (Query(QDC_ONLY_ACTIVE_PATHS, now))
                {
                    int ni = FindPath(now, llId);
                    if (ni < 0)
                    {
                        for (auto& p : now.paths)
                        {
                            if (p.targetInfo.id > 0x00FFFFFF) { ni = (int)(&p - &now.paths[0]); }
                        }
                    }
                    if (ni >= 0 && now.paths[ni].sourceInfo.modeInfoIdx < now.modes.size())
                    {
                        const auto& sm = now.modes[now.paths[ni].sourceInfo.modeInfoIdx].sourceMode;
                        wprintf(L"            LinkLock t=%u now src %08x:%u at (%ld,%ld) %ux%u\n",
                                now.paths[ni].targetInfo.id, now.paths[ni].sourceInfo.adapterId.LowPart,
                                now.paths[ni].sourceInfo.id, sm.position.x, sm.position.y, sm.width, sm.height);
                    }
                }
            }
            wprintf(L"            result rejected (%s%s) - restoring the previous configuration\n",
                    paired ? L"" : L"no shared source", kept ? L"" : (paired ? L"a panel moved" : L", a panel moved"));
            Topo orig = plain;
            LONG back = Send(orig, SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_SAVE_TO_DATABASE);
            if (back != 0)
            {
                orig = plain;
                back = Send(orig, SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES | SDC_SAVE_TO_DATABASE);
            }
            wprintf(L"            restore -> %ld\n", back);
            Sleep(1000);
        }
        if (validateOnly) { return anyValid ? 4 : 3; }
        wprintf(L"no shape produced a verified pair for t=%u + t=%u; the desktop is as it was\n", panelId, llId);
        return 3;
    }
}
