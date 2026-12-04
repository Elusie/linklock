// lk_swdprobe.cpp -- does PnP create and KEEP a software device node on this machine at all?
//
//   lk_swdprobe generic [seconds]   enumerator LKTEST, hardware id SWD\LKTEST, compatible id
//                                   SWD\Generic, NO DriverRequired: a node that needs no driver.
//   lk_swdprobe lkidd   [seconds]   enumerator LKIDD, instance LKPROBE, hardware id SWD\LKIDD,
//                                   DriverRequired: the same request lkctl makes, only under a
//                                   different instance id.
//
// Why this exists: after the 0.1.6 -> 0.1.7 swap `lkctl device add --persist` answers
// SwDeviceCreate hr=0x00000000 and the callback hr=0, yet `pnputil /enum-devices /instanceid
// SWD\LKIDD\LKIDD` reports "No devices were found" - not even while the creating process still
// holds the handle - with no Kernel-PnP event and no driver.log line. Either PnP cannot create a
// node any more (the machine is wedged: two WUDFHost heap-corruption crashes during the uninstall)
// or it creates ours and throws it away because of the package. "generic" separates the two:
// it persists -> our package; it vanishes -> PnP state.
//
// Compiled by build\build-swdprobe.ps1; run it elevated (build\swdprobe-run-017.ps1).
#include <windows.h>
#include <swdevice.h>
#include <strsafe.h>
#include <stdio.h>
#include <stdlib.h>

struct Notify
{
    HANDLE Event;
    HRESULT Hresult;
    wchar_t InstanceId[512];
};

static void WINAPI CreationCallback(_In_ HSWDEVICE hSwDevice, _In_ HRESULT hr,
                                    _In_opt_ PVOID context, _In_opt_ PCWSTR instanceId)
{
    UNREFERENCED_PARAMETER(hSwDevice);
    Notify* n = (Notify*)context;
    n->Hresult = hr;
    if (instanceId != nullptr)
    {
        StringCchCopyW(n->InstanceId, ARRAYSIZE(n->InstanceId), instanceId);
    }
    SetEvent(n->Event);
}

int wmain(int argc, wchar_t** argv)
{
    const wchar_t* mode = (argc > 1) ? argv[1] : L"generic";
    int seconds = (argc > 2) ? _wtoi(argv[2]) : 24;
    bool lkidd = (wcscmp(mode, L"lkidd") == 0);

    // Both lists are double-null terminated. The hardware id is what the INF matches on, and PnP
    // only matches "ENUM\ID" form, hence the SWD\ prefix.
    static wchar_t hwid[128]   = L"\0\0";
    static wchar_t compat[128] = L"\0\0";
    const wchar_t* enumerator = L"LKTEST";
    const wchar_t* instance   = L"LKTEST";
    DWORD caps = SWDeviceCapabilitiesRemovable | SWDeviceCapabilitiesSilentInstall;

    if (lkidd)
    {
        enumerator = L"LKIDD";
        instance   = L"LKPROBE";
        StringCchCopyW(hwid, ARRAYSIZE(hwid), L"SWD\\LKIDD");
        StringCchCopyW(compat, ARRAYSIZE(compat), L"SWD\\LKIDD");
        caps |= SWDeviceCapabilitiesDriverRequired;
    }
    else
    {
        StringCchCopyW(hwid, ARRAYSIZE(hwid), L"SWD\\LKTEST");
        StringCchCopyW(compat, ARRAYSIZE(compat), L"SWD\\Generic");
    }

    printf("mode=%s enumerator=%S instance=%S hwid=%S caps=0x%lx (DriverRequired=%d)\n",
           lkidd ? "lkidd" : "generic", enumerator, instance, hwid, caps,
           (caps & SWDeviceCapabilitiesDriverRequired) ? 1 : 0);

    Notify notify = {};
    notify.Event = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    SW_DEVICE_CREATE_INFO info = {};
    info.cbSize = sizeof(info);
    info.pszzCompatibleIds = compat;
    info.pszInstanceId = instance;
    info.pszzHardwareIds = hwid;
    info.pszDeviceDescription = L"LinkLock swdprobe";
    info.CapabilityFlags = caps;

    HSWDEVICE device = nullptr;
    HRESULT hr = SwDeviceCreate(enumerator, L"HTREE\\ROOT\\0", &info, 0, nullptr,
                                CreationCallback, &notify, &device);
    if (FAILED(hr))
    {
        printf("SwDeviceCreate failed: 0x%08lx\n", (unsigned long)hr);
        return 1;
    }
    printf("SwDeviceCreate call accepted: 0x%08lx\n", (unsigned long)hr);

    DWORD wait = WaitForSingleObject(notify.Event, 20000);
    if (wait != WAIT_OBJECT_0)
    {
        printf("no creation callback within 20 s (wait=%lu)\n", wait);
        SwDeviceClose(device);
        return 1;
    }
    printf("creation callback: hr=0x%08lx instance=%S\n",
           (unsigned long)notify.Hresult, notify.InstanceId);
    if (FAILED(notify.Hresult))
    {
        SwDeviceClose(device);
        return 1;
    }

    printf("holding the handle for %d s so the node can be polled while it is alive\n", seconds);
    Sleep((DWORD)seconds * 1000u);

    // Same as lkctl --persist: keep the node without a process holding it.
    HRESULT hrLife = SwDeviceSetLifetime(device, SWDeviceLifetimeParentPresent);
    printf("lifetime parent-present: 0x%08lx\n", (unsigned long)hrLife);
    SwDeviceClose(device);
    printf("handle closed\n");
    return 0;
}
