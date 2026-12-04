// lkctl.cpp -- command line control for the LinkLock virtual display adapter.
//
//   lkctl device add [--seconds N]     create the software device (holds it for N s)
//   lkctl ping                         is the driver loaded and the adapter ready?
//   lkctl set 1920x1080@60,...         ask for an exact monitor set (persists it)
//   lkctl clear                        remove every virtual monitor
//   lkctl reload                       make the driver re-read the registry
//   lkctl query                        report the driver's slots
//   lkctl log                          print the driver's internal log ring
//   lkctl targets                      print the OS display topology (sources/targets)
//
// "device add" needs no elevation once the driver package is in the driver store; the
// created device lives only as long as this process (or the agent) holds it.
#include <windows.h>
#include <swdevice.h>
#include <strsafe.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#pragma comment(lib, "cfgmgr32.lib")
#include <initguid.h>
#include <conio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lk_share.h"
#include "../app/version.h"   // the one version stamp of the whole product

// Implemented in lk_disp.cpp: display topology verbs that work without our driver.
int DispMain(int argc, wchar_t** argv);

// {9a5f1f6c-3b2e-4a1f-9c3f-7d6b2a8f4e11}
DEFINE_GUID(GUID_LkCtl, 0x9a5f1f6c, 0x3b2e, 0x4a1f, 0x9c, 0x3f, 0x7d, 0x6b, 0x2a, 0x8f, 0x4e, 0x11);

static void PrintWin32(const wchar_t* what)
{
    DWORD e = GetLastError();
    wchar_t buf[512] = { 0 };
    FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, e, 0, buf, ARRAYSIZE(buf) - 1, nullptr);
    wprintf(L"%s: %lu (%s)\n", what, e, buf);
}

static void PrintNt(const wchar_t* what, NTSTATUS status)
{
    wprintf(L"%s: 0x%08lx\n", what, (unsigned long)status);
}

// ---------------------------------------------------------------- open the driver

static HANDLE OpenByInterface(void)
{
    HDEVINFO info = SetupDiGetClassDevsW(&GUID_LkCtl, nullptr, nullptr,
                                         DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (info == INVALID_HANDLE_VALUE)
    {
        return INVALID_HANDLE_VALUE;
    }

    HANDLE result = INVALID_HANDLE_VALUE;
    for (DWORD i = 0; i < 8; i++)
    {
        SP_DEVICE_INTERFACE_DATA iface = {};
        iface.cbSize = sizeof(iface);
        if (!SetupDiEnumDeviceInterfaces(info, nullptr, &GUID_LkCtl, i, &iface))
        {
            break;
        }

        DWORD needed = 0;
        SetupDiGetDeviceInterfaceDetailW(info, &iface, nullptr, 0, &needed, nullptr);
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || needed == 0)
        {
            continue;
        }

        auto* detail = (SP_DEVICE_INTERFACE_DETAIL_DATA_W*)malloc(needed);
        if (detail == nullptr)
        {
            break;
        }
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);

        if (SetupDiGetDeviceInterfaceDetailW(info, &iface, detail, needed, nullptr, nullptr))
        {
            result = CreateFileW(detail->DevicePath, GENERIC_READ | GENERIC_WRITE, 0,
                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (result != INVALID_HANDLE_VALUE)
            {
                wprintf(L"(control interface: %s)\n", detail->DevicePath);
                free(detail);
                break;
            }
        }
        free(detail);
    }

    SetupDiDestroyDeviceInfoList(info);
    return result;
}

static HANDLE OpenCtl(bool quiet)
{
    HANDLE h = CreateFileW(LK_WIN32_NAME, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE)
    {
        return h;
    }
    h = OpenByInterface();
    if (h == INVALID_HANDLE_VALUE && !quiet)
    {
        PrintWin32(L"cannot reach the LinkLock control device");
        wprintf(L"is the driver installed and the device created? (lkctl device add)\n");
    }
    return h;
}

static bool Ioctl(HANDLE& h, DWORD code, void* in, DWORD inSize, void* out, DWORD outSize)
{
    // 1291 = "the process hosting the driver for this device has been terminated". The
    // device survives; WUDFHost comes back in a couple of seconds and the open handle does
    // not. Every caller that has to talk to a freshly restarted device (the tray app after
    // a device restart, for one) would otherwise fail its first command.
    const DWORD HOST_GONE = 1291;

    for (int attempt = 0; attempt < 6; attempt++)
    {
        DWORD returned = 0;
        if (DeviceIoControl(h, code, in, inSize, out, outSize, &returned, nullptr))
        {
            return true;
        }

        DWORD e = GetLastError();
        if (e != HOST_GONE)
        {
            PrintWin32(L"DeviceIoControl");
            return false;
        }

        wprintf(L"the driver host is restarting, retrying (%d of 6)\n", attempt + 1);
        CloseHandle(h);
        Sleep(1500);
        h = OpenCtl(true);
        if (h == INVALID_HANDLE_VALUE)
        {
            PrintWin32(L"cannot reach the LinkLock control device");
            return false;
        }
    }
    PrintWin32(L"DeviceIoControl");
    return false;
}

static void PrintResult(const LK_RESULT& r)
{
    wprintf(L"status=0x%08x created=%u removed=%u count=%u\n",
            r.NTStatus, r.Created, r.Removed, r.Count);
}

// ---------------------------------------------------------------- device creation

struct CreateNotify
{
    HANDLE Event;
    HRESULT Hresult;
    wchar_t InstanceId[512];
};

static void WINAPI CreationCallback(_In_ HSWDEVICE hSwDevice, _In_ HRESULT hr,
                                    _In_opt_ PVOID context, _In_opt_ PCWSTR instanceId)
{
    UNREFERENCED_PARAMETER(hSwDevice);
    auto* n = (CreateNotify*)context;
    n->Hresult = hr;
    if (instanceId != nullptr)
    {
        wcsncpy_s(n->InstanceId, ARRAYSIZE(n->InstanceId), instanceId, _TRUNCATE);
    }
    SetEvent(n->Event);
}

static int CmdDeviceAdd(int seconds, bool persist)
{
    // Double-null terminated string lists, not single strings. PnP only matches ids in
    // "ENUM\ID" form: SwDeviceCreate puts the SWD\ enumerator in front of the device id,
    // so the hardware id has to be SWD\LKIDD. A bare "LKIDD" never matches anything and
    // the node is dropped again with no driver ("Driver Name: null" in the Kernel-PnP log).
    static const wchar_t hwids[] = L"SWD\\LKIDD\0\0";
    static const wchar_t compat[] = L"SWD\\LKIDD\0SWD\\Generic\0\0";

    CreateNotify notify = {};
    notify.Event = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    SW_DEVICE_CREATE_INFO info = {};
    info.cbSize = sizeof(info);
    info.pszzCompatibleIds = compat;
    info.pszInstanceId = L"LKIDD";
    info.pszzHardwareIds = hwids;
    info.pszDeviceDescription = L"LinkLock Virtual Display Adapter";
    info.CapabilityFlags = SWDeviceCapabilitiesRemovable |
                           SWDeviceCapabilitiesSilentInstall |
                           SWDeviceCapabilitiesDriverRequired;

    HSWDEVICE device = nullptr;
    HRESULT hr = SwDeviceCreate(L"LKIDD", L"HTREE\\ROOT\\0", &info, 0, nullptr,
                                CreationCallback, &notify, &device);
    if (FAILED(hr))
    {
        wprintf(L"SwDeviceCreate failed: 0x%08lx\n", (unsigned long)hr);
        CloseHandle(notify.Event);
        // ERROR_ALREADY_EXISTS has a specific meaning here and `device ensure` needs to be able to
        // say it: PnP still holds a node for this id (seen after a user-mode driver crash that hit
        // the restart limit - the node is gone from pnputil and from the Enum key, but creating a new
        // one is refused until PnP lets go, which a reboot does). It is not a broken package.
        return (hr == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS)) ? 5 : 1;
    }

    if (WaitForSingleObject(notify.Event, 20000) != WAIT_OBJECT_0)
    {
        wprintf(L"time out waiting for PnP to finish creating the device\n");
        SwDeviceClose(device);
        CloseHandle(notify.Event);
        return 1;
    }

    wprintf(L"device created: hr=0x%08lx instance=%s\n",
            (unsigned long)notify.Hresult, notify.InstanceId);
    if (FAILED(notify.Hresult))
    {
        wprintf(L"the device node was not created; check the driver package "
                L"(pnputil /enum-drivers) and its signature\n");
        SwDeviceClose(device);
        CloseHandle(notify.Event);
        return 1;
    }

    if (seconds > 0)
    {
        wprintf(L"holding the device for %d s\n", seconds);
        Sleep((DWORD)seconds * 1000u);
    }
    else
    {
        wprintf(L"press a key to remove the device and exit\n");
        (void)_getwch();
    }
    if (persist)
    {
        // Keep the device node without a process holding it: with this lifetime the node
        // lives as long as its parent (the root enumerator), i.e. across agent restarts
        // and reboots, so the virtual adapter is present already at logon.
        HRESULT hrLife = SwDeviceSetLifetime(device, SWDeviceLifetimeParentPresent);
        wprintf(L"lifetime set to parent-present: 0x%08lx\n", (unsigned long)hrLife);
        SwDeviceClose(device);
        wprintf(L"handle closed; the device stays installed\n");
        CloseHandle(notify.Event);
        return 0;
    }
    SwDeviceClose(device);
    wprintf(L"device removed\n");

    CloseHandle(notify.Event);
    return 0;
}

// `device remove` -- delete the adapter node for good (0.2.1). `device add --persist` makes the node
// parent-present, so `pnputil /remove-device` only removes it until the next enumeration (measured
// 2026-12-04: it came back driverless, problem 28). Re-attaching with the same id, setting the
// lifetime back to the handle and closing the handle deletes it.
static int CmdDeviceRemove(void)
{
    static const wchar_t hwids[] = L"SWD\\LKIDD\0\0";
    static const wchar_t compat[] = L"SWD\\LKIDD\0SWD\\Generic\0\0";
    CreateNotify notify = {};
    notify.Event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    SW_DEVICE_CREATE_INFO info = {};
    info.cbSize = sizeof(info);
    info.pszzCompatibleIds = compat;
    info.pszInstanceId = L"LKIDD";
    info.pszzHardwareIds = hwids;
    info.pszDeviceDescription = L"LinkLock Virtual Display Adapter";
    info.CapabilityFlags = SWDeviceCapabilitiesRemovable;
    HSWDEVICE device = nullptr;
    HRESULT hr = SwDeviceCreate(L"LKIDD", L"HTREE\\ROOT\\0", &info, 0, nullptr, CreationCallback, &notify, &device);
    if (FAILED(hr))
    {
        wprintf(L"SwDeviceCreate (attach) failed: 0x%08lx\n", (unsigned long)hr);
        CloseHandle(notify.Event);
        return 1;
    }
    WaitForSingleObject(notify.Event, 10000);
    HRESULT hrLife = SwDeviceSetLifetime(device, SWDeviceLifetimeHandle);
    SwDeviceClose(device);
    CloseHandle(notify.Event);
    wprintf(L"adapter node released (lifetime -> handle: 0x%08lx); it is gone once PnP lets go\n", (unsigned long)hrLife);
    return SUCCEEDED(hrLife) ? 0 : 1;
}

// `device ensure` -- create the adapter if and only if it is not there, and never wait for input.
//
// This is the verb a SYSTEM scheduled task (installed by the setup wizard, every minute) runs, so the
// driver is loaded by the MACHINE instead of by whoever happens to start the tray window. Measured on
// 2026-12-03: a user-mode driver crash that reaches the restart limit (event 10112) leaves the node
// unreachable, pnputil and Get-PnpDevice list nothing, and the tray's every button then does nothing
// at all - the user is left with a program that looks broken while the only thing missing is an
// adapter node that comes back on its own with this verb.
//
//   0 the adapter is there (or was just created and answers)
//   5 PnP is still holding the old node (ERROR_ALREADY_EXISTS); the next round of the task, or a
//     reboot, gets past it
//   1 something else - the driver package is the thing to look at
static int CmdDeviceEnsure(void)
{
    HANDLE h = OpenCtl(false);
    if (h != INVALID_HANDLE_VALUE)
    {
        CloseHandle(h);
        wprintf(L"adapter present, nothing to do\n");
        return 0;
    }
    wprintf(L"no LinkLock control interface; creating the adapter node\n");
    int rc = CmdDeviceAdd(2, true);     // 2 s of hold, then parent-present lifetime: no key press
    if (rc == 0)
    {
        for (int tryNo = 0; tryNo < 10; tryNo++)
        {
            h = OpenCtl(false);
            if (h != INVALID_HANDLE_VALUE)
            {
                CloseHandle(h);
                wprintf(L"adapter up after %d s\n", tryNo + 1);
                return 0;
            }
            Sleep(1000);
        }
        // 0.2.0: a node created right after the old one was removed can sit unconfigured until PnP
        // re-enumerates (measured 2026-12-03 23:53: no 400/410 event, no setupapi section, and the
        // adapter answered within seconds of `pnputil /scan-devices`). Do that scan here.
        DEVINST root = 0;
        if (CM_Locate_DevNodeW(&root, nullptr, CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS)
        {
            CONFIGRET cr = CM_Reenumerate_DevNode(root, CM_REENUMERATE_SYNCHRONOUS | CM_REENUMERATE_RETRY_INSTALLATION);
            wprintf(L"re-enumerated the device tree (cr=%lu)\n", (unsigned long)cr);
            for (int tryNo = 0; tryNo < 10; tryNo++)
            {
                h = OpenCtl(false);
                if (h != INVALID_HANDLE_VALUE)
                {
                    CloseHandle(h);
                    wprintf(L"adapter up after the re-enumeration (%d s)\n", tryNo + 1);
                    return 0;
                }
                Sleep(1000);
            }
        }
        wprintf(L"the node was created but the driver has not answered yet\n");
        return 4;
    }
    return rc;
}

// ---------------------------------------------------------------- commands

static int CmdPing(void)
{
    HANDLE h = OpenCtl(false);
    if (h == INVALID_HANDLE_VALUE)
    {
        return 1;
    }
    LK_PING p = {};
    bool ok = Ioctl(h, IOCTL_LK_PING, nullptr, 0, &p, sizeof(p));
    CloseHandle(h);
    if (!ok)
    {
        return 1;
    }
    wprintf(L"driver %u.%u  adapter ready=%u  monitors=%u  WUDFHost pid=%u\n",
            p.Major, p.Minor, p.AdapterReady, p.MonitorCount, p.UmdfHostPid);
    return 0;
}

static bool ParseSet(const wchar_t* arg, LK_SET* set)
{
    set->Count = 0;
    const wchar_t* p = arg;
    while (*p != L'\0' && set->Count < LK_MAX_MONITORS)
    {
        unsigned w = 0, h = 0, r = 60;
        unsigned slot = LK_SLOT_UNSPECIFIED;
        const wchar_t* q = p;
        w = (unsigned)wcstoul(q, (wchar_t**)&q, 10);
        if (*q == L':')
        {
            // "4:1920x1080@60" - the slot is part of the entry, because the driver keys a
            // monitor's identity on its slot. A caller that wants to add one display without
            // renumbering the others (the tray adding a standalone virtual display next to the
            // mirrors it already owns) has to be able to say which slot it means.
            slot = w;
            if (slot >= LK_MAX_MONITORS) { return false; }
            q++;
            w = (unsigned)wcstoul(q, (wchar_t**)&q, 10);
        }
        if (*q != L'x' && *q != L'X')
        {
            return false;
        }
        q++;
        h = (unsigned)wcstoul(q, (wchar_t**)&q, 10);
        if (*q == L'@')
        {
            q++;
            r = (unsigned)wcstoul(q, (wchar_t**)&q, 10);
        }
        if (w == 0 || h == 0 || r == 0)
        {
            return false;
        }
        LK_REQ& req = set->Req[set->Count++];
        req.Slot = slot;
        req.Width = w;
        req.Height = h;
        req.Refresh = r;

        if (*q == L',')
        {
            q++;
        }
        else if (*q != L'\0')
        {
            return false;
        }
        p = q;
    }
    return set->Count > 0;
}

// Read one EDID file (exactly 128 bytes) into a request entry.
static bool LoadEdidFile(const wchar_t* file, LK_REQ* req)
{
    FILE* f = _wfopen(file, L"rb");
    if (f == nullptr)
    {
        wprintf(L"cannot open edid file '%s'\n", file);
        return false;
    }
    size_t got = fread(req->Edid, 1, LK_EDID_BYTES, f);
    fclose(f);
    if (got != LK_EDID_BYTES)
    {
        wprintf(L"'%s' holds %u bytes, an EDID is %u\n", file, (unsigned)got, LK_EDID_BYTES);
        return false;
    }
    req->EdidSize = LK_EDID_BYTES;
    return true;
}

static int CmdSet(int argc, wchar_t** argv)
{
    LK_SET set = {};
    if (!ParseSet(argv[2], &set))
    {
        wprintf(L"bad monitor list; use e.g. 1920x1080@60,2560x1440@120\n");
        return 1;
    }

    // Options apply to the whole list: a mirror list is normally one panel deep, and when it
    // is deeper, --edid and --name take one value per entry, comma separated.
    unsigned slotBase = 0;
    bool mirror = false;
    bool mirrorSlots[LK_MAX_MONITORS] = {};
    bool perSlotMirror = false;
    const wchar_t* nameArg = nullptr;
    const wchar_t* edidArg = nullptr;
    for (int i = 3; i < argc; i++)
    {
        if (wcscmp(argv[i], L"--mirror") == 0)                 { mirror = true; }
        else if (wcscmp(argv[i], L"--mirror-slots") == 0 && i + 1 < argc)
        {
            // "0,1" - only these slots are mirrors. A caller that owns both mirrors and
            // standalone virtual displays has to describe them in one list, because `set` is
            // an exact set: everything not in the list departs.
            perSlotMirror = true;
            const wchar_t* p = argv[++i];
            while (*p != L'\0')
            {
                wchar_t* end = nullptr;
                unsigned s = (unsigned)wcstoul(p, &end, 10);
                if (end == p) { break; }
                if (s < LK_MAX_MONITORS) { mirrorSlots[s] = true; }
                p = (*end == L',') ? end + 1 : end;
            }
        }
        else if (wcscmp(argv[i], L"--slot") == 0 && i + 1 < argc) { slotBase = (unsigned)_wtoi(argv[++i]); }
        else if (wcscmp(argv[i], L"--name") == 0 && i + 1 < argc) { nameArg = argv[++i]; }
        else if (wcscmp(argv[i], L"--edid") == 0 && i + 1 < argc) { edidArg = argv[++i]; }
    }

    // Comma separated option values are one per entry: "edid=a.bin,b.bin".
    // MAX_PATH per entry: the tray passes %LOCALAPPDATA%\LinkLock\edid\slotN.bin, which a 64-char
    // store cut short (0.2.1 never passed an EDID, so nobody noticed).
    static wchar_t nameStore[LK_MAX_MONITORS][MAX_PATH];
    static wchar_t edidStore[LK_MAX_MONITORS][MAX_PATH];
    auto SplitList = [](const wchar_t* arg, wchar_t out[LK_MAX_MONITORS][MAX_PATH])
    {
        const wchar_t* p = arg;
        for (unsigned i = 0; i < LK_MAX_MONITORS && *p != L'\0'; i++)
        {
            const wchar_t* q = wcschr(p, L',');
            size_t n = q ? (size_t)(q - p) : wcslen(p);
            if (n > MAX_PATH - 2) { n = MAX_PATH - 2; }
            memcpy(out[i], p, n * sizeof(wchar_t));
            out[i][n] = L'\0';
            if (q == nullptr) { break; }
            p = q + 1;
        }
    };
    if (nameArg != nullptr) { SplitList(nameArg, nameStore); }
    if (edidArg != nullptr) { SplitList(edidArg, edidStore); }

    const wchar_t* names[LK_MAX_MONITORS] = {};
    const wchar_t* edids[LK_MAX_MONITORS] = {};
    for (unsigned i = 0; i < set.Count; i++)
    {
        if (nameStore[i][0] != L'\0') { names[i] = nameStore[i]; }
        if (edidStore[i][0] != L'\0') { edids[i] = edidStore[i]; }
    }

    for (unsigned i = 0; i < set.Count; i++)
    {
        LK_REQ& req = set.Req[i];
        if (req.Slot == LK_SLOT_UNSPECIFIED) { req.Slot = slotBase + i; }
        if (req.Slot >= LK_MAX_MONITORS)
        {
            wprintf(L"slot %u is out of range (the adapter has %u slots)\n", req.Slot, (unsigned)LK_MAX_MONITORS);
            return 1;
        }
        for (unsigned k = 0; k < i; k++)
        {
            if (set.Req[k].Slot == req.Slot)
            {
                wprintf(L"slot %u named twice; one monitor per slot\n", req.Slot);
                return 1;
            }
        }
        if (mirror) { req.Flags |= LK_FLAG_MIRROR; }
        if (perSlotMirror && mirrorSlots[req.Slot]) { req.Flags |= LK_FLAG_MIRROR; }

        if (names[i] != nullptr && names[i][0] != L'\0')
        {
            StringCchCopyW(req.Name, LK_NAME_CHARS, names[i]);
        }
        else if (nameArg != nullptr && set.Count == 1)
        {
            StringCchCopyW(req.Name, LK_NAME_CHARS, nameArg);
        }

        const wchar_t* edidFile = edids[i];
        if (edidFile == nullptr && edidArg != nullptr && wcschr(edidArg, L',') == nullptr)
        {
            edidFile = edidArg;
        }
        if (edidFile != nullptr && edidFile[0] != L'\0')
        {
            if (!LoadEdidFile(edidFile, &req)) { return 1; }
        }
    }

    HANDLE h = OpenCtl(false);
    if (h == INVALID_HANDLE_VALUE)
    {
        return 1;
    }
    LK_RESULT result = {};
    bool ok = Ioctl(h, IOCTL_LK_SET, &set, sizeof(set), &result, sizeof(result));
    CloseHandle(h);
    if (!ok)
    {
        return 1;
    }
    PrintResult(result);
    return result.NTStatus == 0 ? 0 : 1;
}

static int CmdSimple(DWORD code, const wchar_t* name)
{
    HANDLE h = OpenCtl(false);
    if (h == INVALID_HANDLE_VALUE)
    {
        return 1;
    }
    LK_RESULT result = {};
    bool ok = Ioctl(h, code, nullptr, 0, &result, sizeof(result));
    CloseHandle(h);
    if (!ok)
    {
        return 1;
    }
    PrintResult(result);
    return result.NTStatus == 0 ? 0 : 1;
}

static int CmdQuery(void)
{
    HANDLE h = OpenCtl(false);
    if (h == INVALID_HANDLE_VALUE)
    {
        return 1;
    }
    LK_QUERY q = {};
    bool ok = Ioctl(h, IOCTL_LK_QUERY, nullptr, 0, &q, sizeof(q));
    CloseHandle(h);
    if (!ok)
    {
        return 1;
    }
    wprintf(L"%u slot(s)\n", q.Count);
    for (unsigned i = 0; i < q.Count; i++)
    {
        const LK_QUERY_SLOT& s = q.Slot[i];
        wprintf(L"  slot %u  %ux%u@%u  arrived=%u  target id=%u\n",
                s.Slot, s.Width, s.Height, s.Refresh, s.Arrived, s.TargetId);
    }
    return 0;
}

static int CmdLog(void)
{
    HANDLE h = OpenCtl(false);
    if (h == INVALID_HANDLE_VALUE)
    {
        return 1;
    }
    auto* log = (LK_LOG*)malloc(sizeof(LK_LOG));
    if (log == nullptr)
    {
        CloseHandle(h);
        return 1;
    }
    memset(log, 0, sizeof(LK_LOG));
    bool ok = Ioctl(h, IOCTL_LK_LOG, nullptr, 0, log, sizeof(LK_LOG));
    CloseHandle(h);
    if (ok)
    {
        for (unsigned i = 0; i < log->Count; i++)
        {
            wprintf(L"%s\n", log->Line[i]);
        }
    }
    free(log);
    return ok ? 0 : 1;
}

// Print the OS view of the display topology: which sources are attached to which targets.
static int CmdTargets(void)
{
    UINT32 pathCount = 0, modeCount = 0;
    LONG rc = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount);
    if (rc != ERROR_SUCCESS)
    {
        wprintf(L"GetDisplayConfigBufferSizes: %ld\n", rc);
        return 1;
    }

    auto* paths = (DISPLAYCONFIG_PATH_INFO*)malloc(sizeof(DISPLAYCONFIG_PATH_INFO) * pathCount);
    auto* modes = (DISPLAYCONFIG_MODE_INFO*)malloc(sizeof(DISPLAYCONFIG_MODE_INFO) * modeCount);
    if (paths == nullptr || modes == nullptr)
    {
        free(paths);
        free(modes);
        return 1;
    }

    rc = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths, &modeCount, modes,
                            nullptr);
    if (rc != ERROR_SUCCESS)
    {
        wprintf(L"QueryDisplayConfig: %ld\n", rc);
        free(paths);
        free(modes);
        return 1;
    }

    wprintf(L"%u path(s), %u mode(s)\n", pathCount, modeCount);
    for (UINT32 i = 0; i < pathCount; i++)
    {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME src = {};
        src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        src.header.size = sizeof(src);
        src.header.adapterId = paths[i].sourceInfo.adapterId;
        src.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&src.header) == ERROR_SUCCESS)
        {
            wprintf(L"  path %u: source=%s  target id=%llu  ", i, src.viewGdiDeviceName,
                    (unsigned long long)paths[i].targetInfo.id);
        }
        else
        {
            wprintf(L"  path %u: target id=%llu  ", i,
                    (unsigned long long)paths[i].targetInfo.id);
        }

        DISPLAYCONFIG_TARGET_DEVICE_NAME tgt = {};
        tgt.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        tgt.header.size = sizeof(tgt);
        tgt.header.adapterId = paths[i].targetInfo.adapterId;
        tgt.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&tgt.header) == ERROR_SUCCESS)
        {
            wprintf(L"monitor=\"%s\" type=%d\n", tgt.monitorFriendlyDeviceName,
                    (int)tgt.outputTechnology);
        }
        else
        {
            wprintf(L"(target name unavailable)\n");
        }
    }

    free(paths);
    free(modes);
    return 0;
}

// What release this is, and what the machine actually has. A version printed by the tool is the
// only way to tell a stale C:\Program Files copy from the one that was just built, so all three
// copies of the number are named here: the programs, the driver package and the setup wizard.
static int CmdVersion(void)
{
    wprintf(L"LinkLock %s (%s)\n", LK_VERSION_TEXT_W, L"alpha");
    wprintf(L"  product version  : %s\n", LK_VERSION_TEXT_W);
    wprintf(L"  release level    : %s\n", L"alpha");
    wprintf(L"  built            : %hs %hs\n", __DATE__, __TIME__);
    wprintf(L"  driver package   : DriverVer %hs  (driver\\lkidd\\lkidd.inf; its date moves "
            L"together with this number)\n",
            LK_DRIVER_VERSION);
    wprintf(L"  setup wizard     : MyAppVersion %hs  (installer\\LinkLock.iss; it moves with the "
            L"release, the driver number above only with a driver change)\n",
            LK_VERSION_STRING);
    wprintf(L"what the machine reports:\n");
    CmdPing();
    return 0;
}

static int Usage(void)
{
    wprintf(L"LinkLock %s control tool\n\n", LK_VERSION_TEXT_W);
    wprintf(L"  lkctl device add [--seconds N] [--persist]   create the adapter device\n");
    wprintf(L"  lkctl version                    product version, build stamp, driver state\n");
    wprintf(L"  lkctl ping                       driver version and adapter state\n");
    wprintf(L"  lkctl set 1920x1080@60,...       request an exact monitor set\n");
    wprintf(L"  set <[N:]WxH@Hz[,...]>  (--mirror | --mirror-slots 0,1)  [--slot N] [--name TEXT[,..]] [--edid FILE[,..]]\n");
    wprintf(L"      an entry may be written as 'N:WxH@Hz' to pin it to slot N; a monitor's identity,\n");
    wprintf(L"      and Windows' stored position and scale for it, is keyed on that slot\n");
    wprintf(L"  lkctl clear                      remove all virtual monitors\n");
    wprintf(L"  lkctl reload                     re-read HKLM\\SOFTWARE\\LinkLock\n");
    wprintf(L"  lkctl query                      report the driver's monitor slots\n");
    wprintf(L"  lkctl log                        driver log ring\n");
    wprintf(L"  lkctl targets                    active display topology from the OS\n");
    wprintf(L"  lkctl display status|fix|apply|save|restore   the no-driver repair tools\n");
    wprintf(L"  lkctl display apply WxH[@Hz] --target N       change one display only\n");
    return 2;
}

int wmain(int argc, wchar_t** argv)
{
    // Nothing here paints, so awareness costs nothing and buys correct numbers: an unaware process
    // gets virtualised monitor rectangles from GDI, and `display scale` used that to read the scale
    // of the wrong monitor.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    if (argc < 2)
    {
        return Usage();
    }

    const wchar_t* verb = argv[1];
    if (wcscmp(verb, L"device") == 0)
    {
        if (argc >= 3 && wcscmp(argv[2], L"add") == 0)
        {
            int seconds = 0;
            bool persist = false;
            for (int i = 3; i < argc; i++)
            {
                if (wcscmp(argv[i], L"--seconds") == 0 && i + 1 < argc)
                {
                    seconds = _wtoi(argv[++i]);
                }
                else if (wcscmp(argv[i], L"--persist") == 0)
                {
                    persist = true;
                }
            }
            return CmdDeviceAdd(seconds, persist);
        }
        if (argc >= 3 && wcscmp(argv[2], L"ensure") == 0)
        {
            return CmdDeviceEnsure();
        }
        if (argc >= 3 && wcscmp(argv[2], L"remove") == 0)
        {
            return CmdDeviceRemove();
        }
        wprintf(L"lkctl device add [--seconds N] [--persist]\n");
        wprintf(L"lkctl device remove      delete the adapter node for good (elevated; uninstall)\n");
        wprintf(L"lkctl device ensure      create the adapter only when it is missing (a SYSTEM task\n");
        wprintf(L"                         runs this every minute; safe to run by hand any time)\n");
        return 2;
    }
    if (wcscmp(verb, L"version") == 0)
    {
        return CmdVersion();
    }
    if (wcscmp(verb, L"ping") == 0)
    {
        return CmdPing();
    }
    if (wcscmp(verb, L"set") == 0)
    {
        return (argc >= 3) ? CmdSet(argc, argv) : Usage();
    }
    if (wcscmp(verb, L"clear") == 0)
    {
        // "clear" is an empty desired set: same IOCTL, Count = 0.
        LK_SET empty = {};
        LK_RESULT result = {};
        HANDLE h = OpenCtl(false);
        if (h == INVALID_HANDLE_VALUE)
        {
            return 1;
        }
        bool ok = Ioctl(h, IOCTL_LK_SET, &empty, sizeof(empty), &result, sizeof(result));
        CloseHandle(h);
        if (ok)
        {
            PrintResult(result);
        }
        return (ok && result.NTStatus == 0) ? 0 : 1;
    }
    if (wcscmp(verb, L"reload") == 0)
    {
        return CmdSimple(IOCTL_LK_RELOAD, L"reload");
    }
    if (wcscmp(verb, L"query") == 0)
    {
        return CmdQuery();
    }
    if (wcscmp(verb, L"log") == 0)
    {
        return CmdLog();
    }
    if (wcscmp(verb, L"targets") == 0)
    {
        return CmdTargets();
    }
    if (wcscmp(verb, L"display") == 0)
    {
        return DispMain(argc, argv);
    }
    return Usage();
}
