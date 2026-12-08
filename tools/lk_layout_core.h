// lk_layout_core.h -- the layout keeper (0.2.7): `lkctl display layout ...`.
//
// Why: Windows keeps one display layout per SET of connected monitors (the GraphicsDrivers
// Configuration database). Switching a linked panel off makes a set Windows has never seen - the
// other panels, the LinkLock displays and anything else plugged in - and for a set it has no entry
// for, Windows builds a default: every connected monitor extended (a display the user had switched
// off comes back on), clone pairs dissolved (the OTHER LinkLock lost its panel), rectangles moved.
// Measured 2026-12-04 19:32 on the dev desktop: the left Samsung off -> LinkLock 2 unpaired from the
// right one, the TV above shifted, the PVM that was off switched on; every clone request after that
// was made inside the broken layout and was rejected.
//
// What the keeper does instead:
//   * It remembers the user's settled layout for every set it has seen (one file per set, in the
//     directory the app passes; the app empties it at each start because adapter LUIDs and tagged
//     target ids only hold for one boot).
//   * When the set changes and a layout for the new set is remembered, that layout is put back if
//     the current one differs (the set came back: the panel woke up again).
//   * When the set lost monitors and every monitor that left was either off or mirrored with a
//     display that is still there (a linked panel whose LinkLock display stays), the layout of the
//     previous set minus the monitors that left is applied - every remaining rectangle, every pair,
//     and every display that was off stays off.
//   * Every apply is validated first and saved to Windows' own database, so the next time the same
//     set appears Windows replays it by itself, before the app even looks.
//   * Any other change (a new monitor, a monitor that was on by itself leaving) is left to Windows;
//     what it settles on is remembered like anything else.
//
// Monitors are named by their monitor device path (DISPLAYCONFIG_TARGET_DEVICE_NAME), not by target
// id: a LinkLock display shows up under a different target id while it is cloned (tagged) than while
// it is on its own, and the set must not change just because a pair formed.
#pragma once
#include <windows.h>
#include <stdio.h>
#include <vector>
#include <string>
#include <algorithm>
#include "lk_clone_core.h"

namespace lklayout
{
    using lkclone::Topo;
    using lkclone::kInv;

    static const UINT32 kMagic = 0x3159414C;   // "LAY1"

    inline std::wstring MonitorOf(const DISPLAYCONFIG_PATH_INFO& p)
    {
        DISPLAYCONFIG_TARGET_DEVICE_NAME n = {};
        n.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        n.header.size = sizeof(n);
        n.header.adapterId = p.targetInfo.adapterId;
        n.header.id = p.targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&n.header) != ERROR_SUCCESS) { return std::wstring(); }
        std::wstring s = n.monitorDevicePath;
        for (auto& c : s) { c = (wchar_t)towlower(c); }
        return s;
    }

    inline std::wstring FriendlyOf(const DISPLAYCONFIG_PATH_INFO& p)
    {
        DISPLAYCONFIG_TARGET_DEVICE_NAME n = {};
        n.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        n.header.size = sizeof(n);
        n.header.adapterId = p.targetInfo.adapterId;
        n.header.id = p.targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&n.header) != ERROR_SUCCESS || n.monitorFriendlyDeviceName[0] == 0)
        {
            return L"?";
        }
        return n.monitorFriendlyDeviceName;
    }

    // The connected monitors: every target Windows reports as available, by monitor device path.
    inline std::vector<std::wstring> ConnectedSet()
    {
        std::vector<std::wstring> out;
        Topo all;
        if (!lkclone::Query(QDC_ALL_PATHS, all)) { return out; }
        for (auto& p : all.paths)
        {
            if (!p.targetInfo.targetAvailable) { continue; }
            std::wstring m = MonitorOf(p);
            if (m.empty()) { continue; }
            if (std::find(out.begin(), out.end(), m) == out.end()) { out.push_back(m); }
        }
        std::sort(out.begin(), out.end());
        return out;
    }

    inline UINT32 KeyOf(const std::vector<std::wstring>& set)
    {
        UINT32 h = 2166136261u;
        for (auto& s : set)
        {
            for (wchar_t c : s) { h ^= (UINT32)c; h *= 16777619u; }
            h ^= 0x7Cu; h *= 16777619u;
        }
        return h == 0 ? 1 : h;
    }

    // A remembered layout: the virtual-mode-aware active topology plus the monitor of every path.
    struct Layout
    {
        Topo va;
        std::vector<std::wstring> mon;      // one per va.paths entry
        std::vector<std::wstring> set;      // the connected set it was taken in
    };

    inline bool Capture(Layout& L)
    {
        if (!lkclone::Query(QDC_ONLY_ACTIVE_PATHS | QDC_VIRTUAL_MODE_AWARE, L.va)) { return false; }
        L.mon.clear();
        for (auto& p : L.va.paths)
        {
            // A display on its way in or out is still a path but has no monitor any more. Compared or
            // remembered like that, it made the keeper "correct" a desktop that was only half there
            // (0.2.8 log, 19:38 and 21:33: "    : on -> off"). Look again at the next pass instead.
            L.mon.push_back(MonitorOf(p));
            if (L.mon.back().empty()) { return false; }
        }
        L.set = ConnectedSet();
        return true;
    }

    // What a layout looks like, independent of ids: per active monitor its desktop rectangle and
    // which other monitors share its surface.
    struct Seen
    {
        std::wstring mon;
        LONG x, y; UINT32 w, h;
        int group;
    };

    inline std::vector<Seen> Describe(const Layout& L)
    {
        std::vector<Seen> out;
        std::vector<std::pair<LUID, UINT32>> groups;
        for (size_t i = 0; i < L.va.paths.size(); i++)
        {
            const auto& p = L.va.paths[i];
            if (!(p.flags & DISPLAYCONFIG_PATH_ACTIVE)) { continue; }
            UINT32 sm = lkclone::SrcModeIdx(p, true);
            Seen s = {};
            s.mon = L.mon[i];
            if (sm != kInv && sm < L.va.modes.size() &&
                L.va.modes[sm].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
            {
                const auto& m = L.va.modes[sm].sourceMode;
                s.x = m.position.x; s.y = m.position.y; s.w = m.width; s.h = m.height;
            }
            // A mirror pair, seen virtual-mode-aware, is two sources with exactly the same rectangle
            // (measured 2026-12-04: the LinkLock path keeps its own adapter's source and clone group
            // 0xFFFF; only the classic view shows one shared source). Identical rectangles are what
            // Windows turns into a clone, so that is what a "surface" is here.
            int g = -1;
            for (auto& o : out)
            {
                if (o.x == s.x && o.y == s.y && o.w == s.w && o.h == s.h) { g = o.group; }
            }
            if (g < 0) { g = (int)groups.size(); groups.push_back({ p.sourceInfo.adapterId, p.sourceInfo.id }); }
            s.group = g;
            out.push_back(s);
        }
        return out;
    }

    inline const Seen* FindSeen(const std::vector<Seen>& v, const std::wstring& mon)
    {
        for (auto& s : v) { if (s.mon == mon) { return &s; } }
        return nullptr;
    }

    // Same monitors on, same rectangles, same pairs. Prints what differs (indented) when asked.
    inline bool SameLayout(const Layout& a, const Layout& b, bool tell)
    {
        std::vector<Seen> A = Describe(a), B = Describe(b);
        bool same = true;
        for (auto& s : A)
        {
            const Seen* t = FindSeen(B, s.mon);
            if (t == nullptr)
            {
                if (tell) { wprintf(L"    %s: on -> off\n", s.mon.c_str()); }
                same = false;
                continue;
            }
            if (s.x != t->x || s.y != t->y || s.w != t->w || s.h != t->h)
            {
                if (tell)
                {
                    wprintf(L"    %s: (%ld,%ld) %ux%u -> (%ld,%ld) %ux%u\n", s.mon.c_str(), s.x, s.y, s.w, s.h,
                            t->x, t->y, t->w, t->h);
                }
                same = false;
            }
        }
        for (auto& t : B)
        {
            if (FindSeen(A, t.mon) == nullptr)
            {
                if (tell) { wprintf(L"    %s: off -> on\n", t.mon.c_str()); }
                same = false;
            }
        }
        // Pairs: two monitors share a surface in one layout and not in the other.
        for (size_t i = 0; i < A.size(); i++)
        {
            for (size_t k = i + 1; k < A.size(); k++)
            {
                const Seen* ti = FindSeen(B, A[i].mon);
                const Seen* tk = FindSeen(B, A[k].mon);
                if (ti == nullptr || tk == nullptr) { continue; }
                bool wasPair = (A[i].group == A[k].group), isPair = (ti->group == tk->group);
                if (wasPair != isPair)
                {
                    if (tell)
                    {
                        wprintf(L"    %s + %s: %s -> %s\n", A[i].mon.c_str(), A[k].mon.c_str(),
                                wasPair ? L"mirrored" : L"apart", isPair ? L"mirrored" : L"apart");
                    }
                    same = false;
                }
            }
        }
        return same;
    }

    // ---- files: <dir>\<key>.lay
    inline std::wstring FileOf(const wchar_t* dir, UINT32 key)
    {
        wchar_t p[MAX_PATH];
        swprintf_s(p, ARRAYSIZE(p), L"%s\\%08X.lay", dir, key);
        return p;
    }

    inline void PutStr(FILE* f, const std::wstring& s)
    {
        UINT32 n = (UINT32)s.size();
        fwrite(&n, sizeof(n), 1, f);
        if (n) { fwrite(s.data(), sizeof(wchar_t), n, f); }
    }

    inline bool GetStr(FILE* f, std::wstring& s)
    {
        UINT32 n = 0;
        if (fread(&n, sizeof(n), 1, f) != 1 || n > 4096) { return false; }
        s.assign(n, L'\0');
        return n == 0 || fread(&s[0], sizeof(wchar_t), n, f) == n;
    }

    inline bool Save(const wchar_t* dir, UINT32 key, const Layout& L)
    {
        CreateDirectoryW(dir, nullptr);
        std::wstring tmp = FileOf(dir, key) + L".tmp";
        FILE* f = _wfopen(tmp.c_str(), L"wb");
        if (f == nullptr) { return false; }
        UINT32 pc = (UINT32)L.va.paths.size(), mc = (UINT32)L.va.modes.size(), sc = (UINT32)L.set.size();
        fwrite(&kMagic, sizeof(kMagic), 1, f);
        fwrite(&pc, sizeof(pc), 1, f);
        fwrite(&mc, sizeof(mc), 1, f);
        fwrite(&sc, sizeof(sc), 1, f);
        if (pc) { fwrite(L.va.paths.data(), sizeof(DISPLAYCONFIG_PATH_INFO), pc, f); }
        if (mc) { fwrite(L.va.modes.data(), sizeof(DISPLAYCONFIG_MODE_INFO), mc, f); }
        for (auto& m : L.mon) { PutStr(f, m); }
        for (auto& s : L.set) { PutStr(f, s); }
        bool ok = (ferror(f) == 0);
        fclose(f);
        if (!ok) { DeleteFileW(tmp.c_str()); return false; }
        return MoveFileExW(tmp.c_str(), FileOf(dir, key).c_str(), MOVEFILE_REPLACE_EXISTING) != FALSE;
    }

    inline bool Load(const wchar_t* dir, UINT32 key, Layout& L)
    {
        FILE* f = _wfopen(FileOf(dir, key).c_str(), L"rb");
        if (f == nullptr) { return false; }
        UINT32 magic = 0, pc = 0, mc = 0, sc = 0;
        bool ok = fread(&magic, 4, 1, f) == 1 && magic == kMagic && fread(&pc, 4, 1, f) == 1 &&
                  fread(&mc, 4, 1, f) == 1 && fread(&sc, 4, 1, f) == 1 && pc <= 64 && mc <= 256 && sc <= 64;
        if (ok)
        {
            L.va.paths.resize(pc); L.va.modes.resize(mc);
            ok = (pc == 0 || fread(L.va.paths.data(), sizeof(DISPLAYCONFIG_PATH_INFO), pc, f) == pc) &&
                 (mc == 0 || fread(L.va.modes.data(), sizeof(DISPLAYCONFIG_MODE_INFO), mc, f) == mc);
            L.mon.resize(pc); L.set.resize(sc);
            for (UINT32 i = 0; ok && i < pc; i++) { ok = GetStr(f, L.mon[i]); }
            for (UINT32 i = 0; ok && i < sc; i++) { ok = GetStr(f, L.set[i]); }
        }
        fclose(f);
        return ok;
    }

    // The previous layout without the monitors that are no longer connected - but only when that
    // is a layout the user would recognise: every monitor that left was off, or shared its surface
    // with a monitor that is still there (so no rectangle disappears).
    inline bool Derive(const Layout& prev, const std::vector<std::wstring>& now, Layout& out, bool tell)
    {
        for (auto& s : now)
        {
            if (std::find(prev.set.begin(), prev.set.end(), s) == prev.set.end())
            {
                if (tell) { wprintf(L"  not derived: %s is new\n", s.c_str()); }
                return false;
            }
        }
        std::vector<Seen> P = Describe(prev);
        out.va.paths.clear(); out.mon.clear();
        out.va.modes = prev.va.modes;
        bool lost = false;
        for (size_t i = 0; i < prev.va.paths.size(); i++)
        {
            const std::wstring& m = prev.mon[i];
            bool still = std::find(now.begin(), now.end(), m) != now.end();
            if (still) { out.va.paths.push_back(prev.va.paths[i]); out.mon.push_back(m); continue; }
            lost = true;
            const Seen* s = FindSeen(P, m);
            if (s == nullptr) { continue; }       // it was off: nothing to fill
            bool covered = false;
            for (auto& o : P)
            {
                if (o.mon != m && o.group == s->group &&
                    std::find(now.begin(), now.end(), o.mon) != now.end())
                {
                    covered = true;
                }
            }
            if (!covered)
            {
                if (tell) { wprintf(L"  not derived: %s was on by itself and is gone\n", m.c_str()); }
                return false;
            }
        }
        if (!lost && prev.set.size() == now.size())
        {
            if (tell) { wprintf(L"  not derived: nothing left\n"); }
            return false;
        }
        if (out.va.paths.empty()) { return false; }
        lkclone::Compact(out.va, true);
        out.set = now;
        return true;
    }

    // Validate, apply (saved to Windows' database), and check. 0 = the desktop now looks like L.
    inline int Put(Layout& L, const wchar_t* why)
    {
        const UINT32 base = SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_VIRTUAL_MODE_AWARE;
        LONG rc = lkclone::Send(L.va, SDC_VALIDATE | base);
        wprintf(L"  %s: validate -> %ld\n", why, rc);
        if (rc != ERROR_SUCCESS) { return 1; }
        rc = lkclone::Send(L.va, SDC_APPLY | SDC_SAVE_TO_DATABASE | base);
        wprintf(L"  %s: apply -> %ld\n", why, rc);
        if (rc != ERROR_SUCCESS) { return 1; }
        Sleep(1500);
        Layout now;
        if (!Capture(now)) { return 1; }
        if (SameLayout(L, now, true)) { wprintf(L"  the desktop matches\n"); return 0; }
        wprintf(L"  the desktop still differs (above)\n");
        return 2;
    }

    // One step of the keeper. prevKey 0 = no previous set known (first look).
    //   record:  remember the current layout as the one for the current set (when the set did not
    //            change - the app asks only when nothing has moved for a while)
    //   enforce: within a short time after an own apply, put the remembered layout back again if
    //            Windows re-laid the desktop once more
    // Prints "key=XXXXXXXX" and one of "same", "recorded", "applied", "derived",
    // "failed" (Windows refused or undid it: the app asks again), "left".
    inline int Tend(const wchar_t* dir, UINT32 prevKey, bool record, bool enforce)
    {
        Layout cur;
        if (!Capture(cur)) { wprintf(L"key=00000000 left (no topology)\n"); return 1; }
        const UINT32 key = KeyOf(cur.set);
        Layout mem;
        const bool have = Load(dir, key, mem);

        if (prevKey == key || prevKey == 0)
        {
            if (enforce && have && !SameLayout(mem, cur, false))
            {
                wprintf(L"Windows re-laid the desktop again; the remembered layout:\n");
                SameLayout(cur, mem, true);
                int rc = Put(mem, L"put back");
                wprintf(L"key=%08X %s\n", key, rc == 0 ? L"applied" : L"failed");
                return rc;
            }
            if (record && (!have || !SameLayout(mem, cur, false)))
            {
                Save(dir, key, cur);
                wprintf(L"key=%08X recorded (%zu monitor(s) connected, %zu path(s))\n", key, cur.set.size(),
                        cur.va.paths.size());
                return 0;
            }
            wprintf(L"key=%08X same\n", key);
            return 0;
        }

        // The set of connected monitors changed.
        wprintf(L"the connected monitors changed (%08X -> %08X)\n", prevKey, key);
        if (have)
        {
            if (SameLayout(mem, cur, false))
            {
                wprintf(L"key=%08X same (Windows put back the remembered layout itself)\n", key);
                return 0;
            }
            wprintf(L"Windows laid the desktop out differently from the remembered layout for these monitors:\n");
            SameLayout(cur, mem, true);
            int rc = Put(mem, L"remembered layout");
            wprintf(L"key=%08X %s\n", key, rc == 0 ? L"applied" : L"failed");
            return rc;
        }
        Layout prev, want;
        if (Load(dir, prevKey, prev) && Derive(prev, cur.set, want, true))
        {
            if (SameLayout(want, cur, false))
            {
                Save(dir, key, cur);
                wprintf(L"key=%08X recorded (Windows kept the layout)\n", key);
                return 0;
            }
            wprintf(L"Windows laid the desktop out differently from the layout before, minus the monitors that left:\n");
            SameLayout(cur, want, true);
            int rc = Put(want, L"layout before, minus the monitors that left");
            if (rc == 0) { Save(dir, key, want); }
            wprintf(L"key=%08X %s\n", key, rc == 0 ? L"derived" : L"failed");
            return rc;
        }
        wprintf(L"key=%08X left (a set not seen before: Windows' layout stands)\n", key);
        return 0;
    }

    // What the keeper sees: every active path (virtual-mode-aware) and the layout it reads from them.
    inline void Dump()
    {
        Layout L;
        if (!Capture(L)) { return; }
        for (size_t i = 0; i < L.va.paths.size(); i++)
        {
            const auto& p = L.va.paths[i];
            wprintf(L"  path %zu  t=%u on %08x  source %u on %08x  clone group %u  %s\n", i, p.targetInfo.id,
                    p.targetInfo.adapterId.LowPart, p.sourceInfo.id, p.sourceInfo.adapterId.LowPart,
                    (UINT32)p.sourceInfo.cloneGroupId, FriendlyOf(p).c_str());
        }
        for (auto& s : Describe(L))
        {
            wprintf(L"  surface %d  (%ld,%ld) %ux%u  %s\n", s.group, s.x, s.y, s.w, s.h, s.mon.c_str());
        }
    }

    // Validate-only rehearsal: would Windows accept the current layout without these monitors?
    // Changes nothing. Used to check the derive on a live desktop without switching anything off.
    inline int Rehearse(const std::vector<UINT32>& dropTargets)
    {
        Layout cur;
        if (!Capture(cur)) { return 1; }
        std::vector<std::wstring> now = cur.set;
        for (UINT32 t : dropTargets)
        {
            for (size_t i = 0; i < cur.va.paths.size(); i++)
            {
                if (cur.va.paths[i].targetInfo.id != t) { continue; }
                wprintf(L"pretending %s (t=%u, %s) is gone\n", FriendlyOf(cur.va.paths[i]).c_str(), t, cur.mon[i].c_str());
                now.erase(std::remove(now.begin(), now.end(), cur.mon[i]), now.end());
            }
        }
        Layout want;
        if (!Derive(cur, now, want, true)) { wprintf(L"nothing to rehearse\n"); return 1; }
        LONG rc = lkclone::Send(want.va, SDC_VALIDATE | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_VIRTUAL_MODE_AWARE);
        wprintf(L"validate (%zu path(s)) -> %ld%s\n", want.va.paths.size(), rc, rc == 0 ? L"  accepted" : L"");
        return rc == 0 ? 0 : 1;
    }
}
