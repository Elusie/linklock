// lk_swdremove.cpp -- remove the persistent software device SWD\LKIDD\LKIDD for good.
// `lkctl device add --persist` sets the lifetime to parent-present, so pnputil /remove-device only
// removes the devnode until the next enumeration. Re-attaching with SwDeviceCreate (same enumerator and
// instance id), setting the lifetime back to "handle" and closing the handle deletes it.
#include <windows.h>
#include <swdevice.h>
#include <stdio.h>
#pragma comment(lib, "onecoreuap.lib")

static HANDLE gEvt;
static void WINAPI Cb(HSWDEVICE, HRESULT hr, PVOID, PCWSTR id)
{
    wprintf(L"attached: hr=0x%08lx %s\n", (unsigned long)hr, id ? id : L"");
    SetEvent(gEvt);
}

int wmain()
{
    gEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    static const wchar_t hwids[] = L"SWD\\LKIDD\0\0";
    SW_DEVICE_CREATE_INFO info = {};
    info.cbSize = sizeof(info);
    info.pszInstanceId = L"LKIDD";
    info.pszzHardwareIds = hwids;
    info.pszDeviceDescription = L"LinkLock Virtual Display Adapter";
    info.CapabilityFlags = SWDeviceCapabilitiesRemovable;
    HSWDEVICE dev = nullptr;
    HRESULT hr = SwDeviceCreate(L"LKIDD", L"HTREE\\ROOT\\0", &info, 0, nullptr, Cb, nullptr, &dev);
    wprintf(L"SwDeviceCreate -> 0x%08lx\n", (unsigned long)hr);
    if (FAILED(hr)) { return 1; }
    WaitForSingleObject(gEvt, 10000);
    hr = SwDeviceSetLifetime(dev, SWDeviceLifetimeHandle);
    wprintf(L"lifetime -> handle: 0x%08lx\n", (unsigned long)hr);
    SwDeviceClose(dev);
    wprintf(L"closed: the device is removed\n");
    return 0;
}
