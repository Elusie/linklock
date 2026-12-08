/*++
    lkidd.cpp -- LinkLock virtual display adapter (IddCx / UMDF 2).

    IddCx gives us an adapter object and, for every monitor we report, the OS treats it
    as a real desktop display with its own swap-chain. We do not synthesise content: the
    desktop is composited into the swap-chain by the OS and we only drain it, which is
    what makes the virtual display a first-class member of the desktop.

    Added over the Microsoft IddSampleDriver this derives from
    (vendor/wds/video/IndirectDisplay, Microsoft Public License):

      * Monitors are created and removed at run time from a control plane
        (IOCTL_LK_SET / IOCTL_LK_RELOAD, see lk_ctl.cpp) instead of a hard-coded count
        fixed at D0 entry.
      * Every virtual monitor gets its own mode list taken from the request, so a
        virtual display can be made to look exactly like the physical DisplayPort panel
        that mirrors it: same width, height and refresh rate.
      * Slot identity is stable and the desired set is persisted in the registry, so the
        same virtual displays come back by themselves at every boot, before anyone logs
        on. The desktop the user works on lives on these displays, which never unplug,
        so a DisplayPort panel dropping HPD in deep sleep can no longer collapse the
        desktop or shuffle anyone's windows.
      * A log ring inside the driver, readable with IOCTL_LK_LOG, because a display
        driver that breaks the desktop cannot be debugged from the desktop.

    Derived work under the Microsoft Public License (MS-PL); see vendor/wds/LICENSE.
    Keep this file ASCII only: the sources declare no code page.
--*/

#include "lkidd.h"
#include <strsafe.h>

using namespace std;
using namespace LinkLock;
using namespace Microsoft::WRL;

#pragma region logging

static CRITICAL_SECTION g_LogLock;
static wchar_t g_LogLines[LK_LOG_LINES][LK_LOG_LINE_CHARS];
static unsigned g_LogSeq  = 0;
static unsigned g_LogNext = 0;

// The ring in the driver is read through the control device, which is exactly the thing
// that is not reachable when the driver dies during start. So every line also goes to a
// plain file: a UMDF crash loop can then be followed from outside the desktop.
// The directory has to exist and be writable by the account hosting the UMDF process
// (LocalService by default); install-admin.ps1 creates and grants it.
static const wchar_t* const LK_LOG_FILE = L"C:\\ProgramData\\LinkLock\\driver.log";

static void LkLogFileLine(const wchar_t* Line)
{
    HANDLE h = CreateFileW(LK_LOG_FILE, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
    {
        return;
    }
    char utf8[LK_LOG_LINE_CHARS * 3 + 8];
    int used = WideCharToMultiByte(CP_UTF8, 0, Line, -1, utf8, sizeof(utf8) - 4, nullptr, nullptr);
    if (used > 0)
    {
        utf8[used - 1] = '\n';
        DWORD written = 0;
        WriteFile(h, utf8, (DWORD)used, &written, nullptr);
    }
    CloseHandle(h);
}

void LkLog(const wchar_t* Fmt, ...)
{
    wchar_t line[LK_LOG_LINE_CHARS];
    va_list args;
    va_start(args, Fmt);
    StringCchVPrintfW(line, ARRAYSIZE(line), Fmt, args);
    va_end(args);

    EnterCriticalSection(&g_LogLock);
    StringCchCopyW(g_LogLines[g_LogNext], LK_LOG_LINE_CHARS, line);
    g_LogSeq++;
    g_LogNext = (g_LogNext + 1) % LK_LOG_LINES;
    wchar_t stamp[LK_LOG_LINE_CHARS + 32];
    StringCchPrintfW(stamp, ARRAYSIZE(stamp), L"%6llu  %s", GetTickCount64(), line);
    LeaveCriticalSection(&g_LogLock);

    OutputDebugStringW(stamp);
    LkLogFileLine(stamp);
}

void LkLogHex(const wchar_t* Prefix, NTSTATUS Status)
{
    LkLog(L"%s status=0x%08X", Prefix, (unsigned)Status);
}

void LkGetLog(_Out_ LK_LOG* Out)
{
    RtlZeroMemory(Out, sizeof(*Out));
    EnterCriticalSection(&g_LogLock);
    for (unsigned i = 0; i < LK_LOG_LINES; i++)
    {
        unsigned idx = (g_LogNext + i) % LK_LOG_LINES;
        if (g_LogLines[idx][0] == 0) { continue; }
        StringCchCopyW(Out->Line[Out->Count], LK_LOG_LINE_CHARS, g_LogLines[idx]);
        Out->Count++;
    }
    Out->SeqLast = g_LogSeq;
    LeaveCriticalSection(&g_LogLock);
}

#pragma endregion

#pragma region prototypes

extern "C" DRIVER_INITIALIZE DriverEntry;

static EVT_WDF_DRIVER_DEVICE_ADD LkDeviceAdd;
static EVT_WDF_DEVICE_D0_ENTRY   LkDeviceD0Entry;

static EVT_IDD_CX_ADAPTER_INIT_FINISHED                 LkAdapterInitFinished;
static EVT_IDD_CX_ADAPTER_COMMIT_MODES                  LkAdapterCommitModes;
static EVT_IDD_CX_PARSE_MONITOR_DESCRIPTION             LkParseMonitorDescription;
static EVT_IDD_CX_MONITOR_GET_DEFAULT_DESCRIPTION_MODES LkMonitorGetDefaultModes;
static EVT_IDD_CX_MONITOR_QUERY_TARGET_MODES            LkMonitorQueryModes;
static EVT_IDD_CX_MONITOR_ASSIGN_SWAPCHAIN              LkMonitorAssignSwapChain;
static EVT_IDD_CX_MONITOR_UNASSIGN_SWAPCHAIN            LkMonitorUnassignSwapChain;
// defined in lk_ctl.cpp
EVT_IDD_CX_DEVICE_IO_CONTROL LkDeviceIoControl;

// The WDF context areas and their accessors live in lkidd.h, shared with lk_ctl.cpp.
static IndirectDeviceContext* AdapterContext(IDDCX_ADAPTER AdapterObject)
{
    auto* w = GetDeviceWrapper(AdapterObject);
    return (w != nullptr) ? w->pContext : nullptr;
}

static IndirectMonitorContext* MonitorContextOf(IDDCX_MONITOR MonitorObject)
{
    auto* w = GetMonitorWrapper(MonitorObject);
    return (w != nullptr) ? w->pContext : nullptr;
}

#pragma endregion

#pragma region mode helpers

static void FillSignalInfo(DISPLAYCONFIG_VIDEO_SIGNAL_INFO& Mode, DWORD Width, DWORD Height, DWORD VSync, bool bMonitorMode)
{
    // Porches, not just the active picture. With totalSize == activeSize the numbers are
    // self-consistent but not a signal any validator would call real, and on this machine a
    // 3840x2160 request silently came up as 1920x1080 while smaller ones came up as asked.
    // 4K and 1080p use the CEA porches (4400x2250 and 2200x1125 total), so the pixel clock
    // lands on 594 MHz and 148.5 MHz; everything else gets a CVT-like blanking.
    DWORD hBlank, vBlank;

    if (Width == 3840 && Height == 2160)      { hBlank = 560; vBlank = 90; }
    else if (Width == 1920 && Height == 1080) { hBlank = 280; vBlank = 45; }
    else
    {
        hBlank = (Width  >= 2560) ? 320 : 160;
        vBlank = (Height >= 1440) ?  45 :  30;
    }

    Mode.activeSize.cx = Width;
    Mode.activeSize.cy = Height;
    Mode.totalSize.cx  = Width  + hBlank;
    Mode.totalSize.cy  = Height + vBlank;

    Mode.AdditionalSignalInfo.vSyncFreqDivider = bMonitorMode ? 0 : 1;
    Mode.AdditionalSignalInfo.videoStandard = 255;

    Mode.vSyncFreq.Numerator   = VSync;
    Mode.vSyncFreq.Denominator = 1;
    Mode.hSyncFreq.Numerator   = VSync * Mode.totalSize.cy;
    Mode.hSyncFreq.Denominator = 1;

    Mode.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
    Mode.pixelRate = ((UINT64)Mode.totalSize.cx) * ((UINT64)Mode.totalSize.cy) * ((UINT64)VSync);
}

static IDDCX_MONITOR_MODE CreateIddCxMonitorMode(DWORD Width, DWORD Height, DWORD VSync)
{
    IDDCX_MONITOR_MODE Mode = {};
    Mode.Size = sizeof(Mode);
    Mode.Origin = IDDCX_MONITOR_MODE_ORIGIN_DRIVER;
    FillSignalInfo(Mode.MonitorVideoSignalInfo, Width, Height, VSync, true);
    return Mode;
}

static IDDCX_TARGET_MODE CreateIddCxTargetMode(DWORD Width, DWORD Height, DWORD VSync)
{
    IDDCX_TARGET_MODE Mode = {};
    Mode.Size = sizeof(Mode);
    FillSignalInfo(Mode.TargetVideoSignalInfo.targetVideoSignalInfo, Width, Height, VSync, false);
    return Mode;
}

#pragma endregion

#pragma region entry points

extern "C" BOOL WINAPI DllMain(_In_ HINSTANCE hInstance, _In_ UINT dwReason, _In_opt_ LPVOID lpReserved)
{
    UNREFERENCED_PARAMETER(hInstance);
    UNREFERENCED_PARAMETER(lpReserved);
    if (dwReason == DLL_PROCESS_ATTACH)
    {
        InitializeCriticalSection(&g_LogLock);
        // First proof that the image was mapped and the CRT got a chance to run; a driver
        // that dies before this line never reached user-code at all.
        LkLog(L"lkidd dll loaded");
    }
    else if (dwReason == DLL_PROCESS_DETACH)
    {
        DeleteCriticalSection(&g_LogLock);
    }
    return TRUE;
}

extern "C" NTSTATUS DriverEntry(PDRIVER_OBJECT pDriverObject, PUNICODE_STRING pRegistryPath)
{
    WDF_DRIVER_CONFIG Config;
    WDF_OBJECT_ATTRIBUTES Attributes;

    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    WDF_DRIVER_CONFIG_INIT(&Config, LkDeviceAdd);

    LkLog(L"lkidd driver entry: calling WdfDriverCreate");
    NTSTATUS Status = WdfDriverCreate(pDriverObject, pRegistryPath, &Attributes, &Config, WDF_NO_HANDLE);
    LkLogHex(L"lkidd WdfDriverCreate", Status);
    return Status;
}

static void LkCreateControlInterface(WDFDEVICE Device)
{
    static const GUID CtlGuid = GUID_LK_CTL;

    // The agent finds us through this device interface class.
    LkLogHex(L"  WdfDeviceCreateDeviceInterface", WdfDeviceCreateDeviceInterface(Device, &CtlGuid, NULL));

    // Convenience name as well. Harmless if the platform refuses it in UMDF.
    DECLARE_CONST_UNICODE_STRING(symLink, L"LinkLockCtl");
    LkLogHex(L"  WdfDeviceCreateSymbolicLink", WdfDeviceCreateSymbolicLink(Device, &symLink));
}

static NTSTATUS LkDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT pDeviceInit)
{
    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS PnpPowerCallbacks;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&PnpPowerCallbacks);
    PnpPowerCallbacks.EvtDeviceD0Entry = LkDeviceD0Entry;
    WdfDeviceInitSetPnpPowerEventCallbacks(pDeviceInit, &PnpPowerCallbacks);

    IDD_CX_CLIENT_CONFIG IddConfig = {};
    IDD_CX_CLIENT_CONFIG_INIT(&IddConfig);
    IddConfig.EvtIddCxDeviceIoControl                   = LkDeviceIoControl;
    IddConfig.EvtIddCxAdapterInitFinished               = LkAdapterInitFinished;
    IddConfig.EvtIddCxParseMonitorDescription           = LkParseMonitorDescription;
    IddConfig.EvtIddCxMonitorGetDefaultDescriptionModes = LkMonitorGetDefaultModes;
    IddConfig.EvtIddCxMonitorQueryTargetModes           = LkMonitorQueryModes;
    IddConfig.EvtIddCxAdapterCommitModes                = LkAdapterCommitModes;
    IddConfig.EvtIddCxMonitorAssignSwapChain            = LkMonitorAssignSwapChain;
    IddConfig.EvtIddCxMonitorUnassignSwapChain          = LkMonitorUnassignSwapChain;

    // Logged before the call as well: every IddCx entry is an indirect call through the
    // extension's call table, so a missing entry shows up as a crash with no return line.
    LkLog(L"lkidd device add: calling IddCxDeviceInitConfig");
    NTSTATUS Status = IddCxDeviceInitConfig(pDeviceInit, &IddConfig);
    LkLogHex(L"lkidd IddCxDeviceInitConfig", Status);
    if (!NT_SUCCESS(Status))
    {
        return Status;
    }

    WDF_OBJECT_ATTRIBUTES Attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attr, DeviceContextWrapper);
    Attr.EvtCleanupCallback = [](WDFOBJECT Object)
    {
        auto* w = GetDeviceWrapper(Object);
        if (w) { w->Cleanup(); }
    };

    WDFDEVICE Device = nullptr;
    LkLog(L"lkidd device add: calling WdfDeviceCreate");
    Status = WdfDeviceCreate(&pDeviceInit, &Attr, &Device);
    LkLogHex(L"lkidd WdfDeviceCreate", Status);
    if (!NT_SUCCESS(Status))
    {
        return Status;
    }

    LkLog(L"lkidd device add: calling IddCxDeviceInitialize");
    Status = IddCxDeviceInitialize(Device);
    LkLogHex(L"lkidd IddCxDeviceInitialize", Status);
    if (!NT_SUCCESS(Status))
    {
        return Status;
    }

    LkCreateControlInterface(Device);

    auto* w = GetDeviceWrapper(Device);
    w->pContext = new IndirectDeviceContext(Device);

    LkLog(L"lkidd device added (version %u.%u, up to %u monitors)",
          LK_VERSION_MAJOR, LK_VERSION_MINOR, LK_MAX_MONITORS);
    return STATUS_SUCCESS;
}

static NTSTATUS LkDeviceD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    UNREFERENCED_PARAMETER(PreviousState);
    LkLog(L"lkidd D0 entry, previous power state=%d", (int)PreviousState);
    GetDeviceWrapper(Device)->pContext->InitAdapter();
    return STATUS_SUCCESS;
}

#pragma endregion

#pragma region Direct3DDevice

Direct3DDevice::Direct3DDevice(LUID AdapterLuid) : AdapterLuid(AdapterLuid)
{
}

HRESULT Direct3DDevice::Init()
{
    HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&DxgiFactory));
    if (FAILED(hr)) { return hr; }

    hr = DxgiFactory->EnumAdapterByLuid(AdapterLuid, IID_PPV_ARGS(&Adapter));
    if (FAILED(hr)) { return hr; }

    hr = D3D11CreateDevice(Adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                           D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                           &Device, nullptr, &DeviceContext);
    return hr;
}

#pragma endregion

#pragma region SwapChainProcessor

SwapChainProcessor::SwapChainProcessor(UINT Slot, IDDCX_SWAPCHAIN hSwapChain, LUID RenderAdapter, HANDLE NewFrameEvent)
    : m_Slot(Slot), m_hSwapChain(hSwapChain), m_RenderAdapter(RenderAdapter),
      m_hAvailableBufferEvent(NewFrameEvent), m_Draining(FALSE)
{
    m_hTerminateEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    m_hReleasedEvent  = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    InitializeCriticalSection(&m_Guard);
}

SwapChainProcessor::~SwapChainProcessor()
{
    if (m_hTerminateEvent != nullptr) { CloseHandle(m_hTerminateEvent); }
    if (m_hReleasedEvent != nullptr)  { CloseHandle(m_hReleasedEvent); }
    DeleteCriticalSection(&m_Guard);
}

shared_ptr<SwapChainProcessor> SwapChainProcessor::Start(UINT Slot, IDDCX_SWAPCHAIN hSwapChain,
                                                         LUID RenderAdapter, HANDLE NewFrameEvent)
{
    auto Self = make_shared<SwapChainProcessor>(Slot, hSwapChain, RenderAdapter, NewFrameEvent);
    HANDLE Thread = nullptr;
    HMODULE Module = nullptr;
    // Nothing waits for the thread to end, so it gets references of its own - to this object and to
    // the dll - taken here, before it exists. RunThread gives both back.
    if (Self->m_hTerminateEvent != nullptr && Self->m_hReleasedEvent != nullptr &&
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&RunThread), &Module))
    {
        auto* Ref = new shared_ptr<SwapChainProcessor>(Self);
        Thread = CreateThread(nullptr, 0, RunThread, Ref, 0, nullptr);
        if (Thread == nullptr) { delete Ref; FreeLibrary(Module); }
    }
    if (Thread == nullptr)
    {
        // Deleting the swap-chain tells the OS it may generate a new one later.
        LkLog(L"slot %u: no thread for the swap-chain (error %lu), dropping it", Slot, GetLastError());
        Self->m_hSwapChain = nullptr;
        WdfObjectDelete((WDFOBJECT)hSwapChain);
        return nullptr;
    }
    CloseHandle(Thread);
    return Self;
}

void SwapChainProcessor::Stop()
{
    SetEvent(m_hTerminateEvent);

    IDDCX_SWAPCHAIN Orphan = nullptr;
    EnterCriticalSection(&m_Guard);
    const BOOL Draining = m_Draining;
    if (!Draining)
    {
        Orphan = m_hSwapChain;
        m_hSwapChain = nullptr;
    }
    LeaveCriticalSection(&m_Guard);

    if (Draining)
    {
        WaitForSingleObject(m_hReleasedEvent, INFINITE);
    }
    else if (Orphan != nullptr)
    {
        LkLog(L"slot %u: swap-chain taken back while its device was still being created", m_Slot);
        WdfObjectDelete((WDFOBJECT)Orphan);
    }
}

DWORD CALLBACK SwapChainProcessor::RunThread(LPVOID Argument)
{
    HMODULE Module = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&RunThread), &Module);
    {
        auto* Ref = reinterpret_cast<shared_ptr<SwapChainProcessor>*>(Argument);
        shared_ptr<SwapChainProcessor> Self = *Ref;
        delete Ref;
        Self->Run();
    }
    if (Module != nullptr) { FreeLibraryAndExitThread(Module, 0); }
    return 0;
}

void SwapChainProcessor::Run()
{
    Direct3DDevice Device(m_RenderAdapter);
    const ULONGLONG Began = GetTickCount64();
    const HRESULT InitHr = Device.Init();
    const ULONGLONG Took = GetTickCount64() - Began;
    if (Took >= 2000) { LkLog(L"slot %u: the GPU took %llu ms to give a device", m_Slot, Took); }

    EnterCriticalSection(&m_Guard);
    const BOOL Mine = (m_hSwapChain != nullptr);
    if (Mine) { m_Draining = TRUE; }
    LeaveCriticalSection(&m_Guard);
    if (!Mine) { return; }                  // Stop() took the swap-chain back meanwhile

    if (FAILED(InitHr))
    {
        LkLog(L"slot %u: D3D init failed 0x%08X, dropping swap-chain", m_Slot, (unsigned)InitHr);
    }
    else
    {
        LkLog(L"slot %u: swap-chain running", m_Slot);
        // Ask for the multimedia class of scheduling: this loop has to keep up with the
        // compositor or the virtual display stalls.
        DWORD AvTask = 0;
        HANDLE AvTaskHandle = AvSetMmThreadCharacteristicsW(L"Display", &AvTask);
        RunCore(Device);
        if (AvTaskHandle != nullptr) { AvRevertMmThreadCharacteristics(AvTaskHandle); }
    }

    // Always delete the swap-chain object when the loop ends, so the OS can hand us a
    // new one if the display comes back. The D3D device goes after that, on this thread's time.
    WdfObjectDelete((WDFOBJECT)m_hSwapChain);
    m_hSwapChain = nullptr;
    SetEvent(m_hReleasedEvent);
}

void SwapChainProcessor::RunCore(Direct3DDevice& Device)
{
    ComPtr<IDXGIDevice> DxgiDevice;
    HRESULT hr = Device.Device.As(&DxgiDevice);
    if (FAILED(hr)) { return; }

    IDARG_IN_SWAPCHAINSETDEVICE SetDevice = {};
    SetDevice.pDevice = DxgiDevice.Get();

    // DXGI_ERROR_NOT_CURRENTLY_AVAILABLE (0x887A0026) is transient: the OS hands the swap-chain
    // over before the render adapter's side is ready (seen at every arrival on this machine, and
    // most of all right after a clone pair forms, when the target is re-parented onto the panel's
    // GPU). Giving up on the first answer left every LinkLock display without a drained
    // swap-chain, so DWM stalled on it. Retry for up to ~2 s before handing the swap-chain back.
    for (int attempt = 0; ; attempt++)
    {
        hr = IddCxSwapChainSetDevice(m_hSwapChain, &SetDevice);
        if (SUCCEEDED(hr))
        {
            if (attempt > 0) { LkLog(L"swapchain: SetDevice ok after %d retries", attempt); }
            else             { LkLog(L"swapchain: SetDevice ok"); }
            break;
        }
        if (hr != DXGI_ERROR_NOT_CURRENTLY_AVAILABLE || attempt >= 40)
        {
            LkLog(L"swapchain: SetDevice failed 0x%08X after %d attempts", (unsigned)hr, attempt + 1);
            return;
        }
        if (WaitForSingleObject(m_hTerminateEvent, 50) == WAIT_OBJECT_0)
        {
            return;
        }
    }

    for (;;)
    {
        // Looked at for every frame, not only when there is none: Stop() is waiting for this loop.
        if (WaitForSingleObject(m_hTerminateEvent, 0) == WAIT_OBJECT_0) { break; }

        IDARG_OUT_RELEASEANDACQUIREBUFFER Buffer = {};
        hr = IddCxSwapChainReleaseAndAcquireBuffer(m_hSwapChain, &Buffer);

        if (hr == E_PENDING)
        {
            HANDLE WaitHandles[] = { m_hAvailableBufferEvent, m_hTerminateEvent };
            DWORD WaitResult = WaitForMultipleObjects(ARRAYSIZE(WaitHandles), WaitHandles, FALSE, 16);
            if (WaitResult == WAIT_OBJECT_0 || WaitResult == WAIT_TIMEOUT)
            {
                continue;
            }
            break;
        }
        else if (SUCCEEDED(hr))
        {
            // The composited desktop of this virtual display is in this surface. Nothing
            // is scanned out from here, so the frame is complete the moment we drop our
            // reference: the OS keeps the display alive on its own.
            ComPtr<IDXGIResource> AcquiredBuffer;
            AcquiredBuffer.Attach(Buffer.MetaData.pSurface);
            AcquiredBuffer.Reset();

            hr = IddCxSwapChainFinishedProcessingFrame(m_hSwapChain);
            if (FAILED(hr)) { break; }
        }
        else
        {
            // The swap-chain was abandoned (e.g. DXGI_ERROR_ACCESS_LOST); the loop exits
            // and the object is deleted so a new one can be created.
            break;
        }
    }
}

#pragma endregion

#pragma region IndirectDeviceContext

IndirectDeviceContext::IndirectDeviceContext(_In_ WDFDEVICE WdfDevice) : m_WdfDevice(WdfDevice)
{
    m_Adapter = nullptr;
    m_Ready = FALSE;
    InitializeCriticalSection(&m_Guard);
    RtlZeroMemory(m_Desired, sizeof(m_Desired));
    RtlZeroMemory(m_Monitor, sizeof(m_Monitor));
}

IndirectDeviceContext::~IndirectDeviceContext()
{
    // WDF reaches this after the adapter and its monitor objects are already gone: IddCx owns the
    // objects IddCxMonitorCreate handed back and takes them down with the adapter. Calling
    // IddCxMonitorDeparture from here works on handles that no longer exist, which corrupts the
    // heap (c0000374) and kills WUDFHost - events 10111/10120 at every device removal. The monitor
    // objects and their contexts are freed by their own cleanup callbacks, so only the table is
    // ours to clear.
    for (DWORD slot = 0; slot < LK_MAX_MONITORS; slot++)
    {
        m_Monitor[slot] = nullptr;
        m_Desired[slot].InUse = FALSE;
        m_Desired[slot].Slot  = slot;
    }
    DeleteCriticalSection(&m_Guard);
}

void IndirectDeviceContext::InitAdapter()
{
    IDDCX_ADAPTER_CAPS AdapterCaps = {};
    AdapterCaps.Size = sizeof(AdapterCaps);
    AdapterCaps.MaxMonitorsSupported = LK_MAX_MONITORS;
    AdapterCaps.EndPointDiagnostics.Size = sizeof(AdapterCaps.EndPointDiagnostics);
    AdapterCaps.EndPointDiagnostics.GammaSupport = IDDCX_FEATURE_IMPLEMENTATION_NONE;
    AdapterCaps.EndPointDiagnostics.TransmissionType = IDDCX_TRANSMISSION_TYPE_WIRED_OTHER;

    AdapterCaps.EndPointDiagnostics.pEndPointFriendlyName     = L"LinkLock Virtual Display";
    AdapterCaps.EndPointDiagnostics.pEndPointManufacturerName = L"LinkLock";
    AdapterCaps.EndPointDiagnostics.pEndPointModelName        = L"LKIDD Virtual Display Adapter";

    IDDCX_ENDPOINT_VERSION Version = {};
    Version.Size = sizeof(Version);
    Version.MajorVer = LK_VERSION_MAJOR;
    Version.MinorVer = LK_VERSION_MINOR;
    AdapterCaps.EndPointDiagnostics.pFirmwareVersion = &Version;
    AdapterCaps.EndPointDiagnostics.pHardwareVersion = &Version;

    WDF_OBJECT_ATTRIBUTES Attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attr, DeviceContextWrapper);
    Attr.EvtCleanupCallback = [](WDFOBJECT Object)
    {
        auto* w = GetDeviceWrapper(Object);
        if (w) { w->Cleanup(); }
    };

    IDARG_IN_ADAPTER_INIT AdapterInit = {};
    AdapterInit.WdfDevice = m_WdfDevice;
    AdapterInit.pCaps = &AdapterCaps;
    AdapterInit.ObjectAttributes = &Attr;

    IDARG_OUT_ADAPTER_INIT AdapterInitOut = {};
    LkLog(L"lkidd adapter: calling IddCxAdapterInitAsync (max %u monitors)", LK_MAX_MONITORS);
    NTSTATUS Status = IddCxAdapterInitAsync(&AdapterInit, &AdapterInitOut);
    LkLogHex(L"lkidd IddCxAdapterInitAsync", Status);

    if (NT_SUCCESS(Status))
    {
        m_Adapter = AdapterInitOut.AdapterObject;
        auto* w = GetDeviceWrapper(m_Adapter);
        if (w != nullptr) { w->pContext = this; }
    }
}

void IndirectDeviceContext::OnAdapterInitFinished()
{
    m_Ready = TRUE;
    LkLog(L"lkidd adapter ready");

    LK_RESULT Result = {};
    NTSTATUS Status = ReloadFromRegistry(&Result);
    LkLog(L"  startup reconcile: status=0x%08X created=%u removed=%u now=%u",
          (unsigned)Status, Result.Created, Result.Removed, Result.Count);
}

// An EDID only goes to IddCx when it is a whole, self-consistent one: the magic header
// and a 128-byte block that adds up to zero. A half-written registry value is worse than
// no description at all, because a description that fails to parse fails the arrival.
static BOOLEAN LkEdidLooksValid(const BYTE* Edid, UINT Cb)
{
    static const BYTE Magic[8] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
    if (Edid == nullptr || Cb < LK_EDID_BYTES) { return FALSE; }
    for (unsigned i = 0; i < 8; i++)
    {
        if (Edid[i] != Magic[i]) { return FALSE; }
    }
    BYTE sum = 0;
    for (unsigned i = 0; i < LK_EDID_BYTES; i++) { sum = (BYTE)(sum + Edid[i]); }
    return (sum == 0) ? TRUE : FALSE;
}

// Both callers hold m_Guard: the ioctl path (through Set/Reload) and the destructor.
NTSTATUS IndirectDeviceContext::CreateMonitorLocked(const LkDesired& Desired)
{
    if (m_Adapter == nullptr)        { return STATUS_DEVICE_NOT_READY; }
    if (Desired.Slot >= LK_MAX_MONITORS) { return STATUS_INVALID_PARAMETER; }
    if (m_Monitor[Desired.Slot] != nullptr) { return STATUS_ALREADY_REGISTERED; }

    WDF_OBJECT_ATTRIBUTES Attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attr, MonitorContextWrapper);
    Attr.EvtCleanupCallback = [](WDFOBJECT Object)
    {
        auto* w = GetMonitorWrapper(Object);
        if (w) { w->Cleanup(); }
    };

    IDDCX_MONITOR_INFO MonitorInfo = {};
    MonitorInfo.Size = sizeof(MonitorInfo);
    MonitorInfo.MonitorType = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EXTERNAL;
    MonitorInfo.ConnectorIndex = Desired.Slot;

    // The description is what makes the display a *named* monitor to Windows, and the
    // physical size in it is what decides the scale the Settings app offers per display.
    // Every slot carries its own EDID (the agent generates it, and keeps it in the
    // registry under Edid<slot>), so two virtual displays never look like the same panel.
    // Mirrors hand in the real panel's EDID with the identity bytes replaced.
    MonitorInfo.MonitorDescription.Size = sizeof(MonitorInfo.MonitorDescription);
    MonitorInfo.MonitorDescription.Type = IDDCX_MONITOR_DESCRIPTION_TYPE_EDID;
    if (LkEdidLooksValid(Desired.Edid, Desired.EdidSize))
    {
        MonitorInfo.MonitorDescription.DataSize = LK_EDID_BYTES;
        MonitorInfo.MonitorDescription.pData = const_cast<BYTE*>(Desired.Edid);
    }
    else
    {
        // No usable EDID: an unnamed display with a mode list only. Stable, but without
        // an identity Windows cannot keep a per-monitor scale for it.
        MonitorInfo.MonitorDescription.DataSize = 0;
        MonitorInfo.MonitorDescription.pData = nullptr;
    }

    // Stable container id per slot: Windows then keeps the same display identity across
    // reboots and across our own create/depart churn, which is the whole point.
    MonitorInfo.MonitorContainerId = GUID_LK_CONTAINER(Desired.Slot);

    IDARG_IN_MONITORCREATE MonitorCreate = {};
    MonitorCreate.ObjectAttributes = &Attr;
    MonitorCreate.pMonitorInfo = &MonitorInfo;

    IDARG_OUT_MONITORCREATE MonitorCreateOut = {};
    NTSTATUS Status = IddCxMonitorCreate(m_Adapter, &MonitorCreate, &MonitorCreateOut);
    if (!NT_SUCCESS(Status))
    {
        LkLogHex(L"  IddCxMonitorCreate failed", Status);
        return Status;
    }

    auto* w = GetMonitorWrapper(MonitorCreateOut.MonitorObject);
    w->pContext = new IndirectMonitorContext(MonitorCreateOut.MonitorObject, Desired);

    IDARG_OUT_MONITORARRIVAL ArrivalOut = {};
    Status = IddCxMonitorArrival(MonitorCreateOut.MonitorObject, &ArrivalOut);
    if (!NT_SUCCESS(Status))
    {
        LkLogHex(L"  IddCxMonitorArrival failed", Status);
        WdfObjectDelete(MonitorCreateOut.MonitorObject);
        return Status;
    }

    w->pContext->SetArrived(TRUE, ArrivalOut.OsTargetId);
    m_Desired[Desired.Slot] = Desired;
    m_Monitor[Desired.Slot] = MonitorCreateOut.MonitorObject;

    LkLog(L"  slot %u arrived: %ux%u@%uHz  osTargetId=%u",
          Desired.Slot, Desired.Width, Desired.Height, Desired.Refresh, ArrivalOut.OsTargetId);
    return STATUS_SUCCESS;
}

NTSTATUS IndirectDeviceContext::DepartMonitorLocked(DWORD Slot)
{
    if (Slot >= LK_MAX_MONITORS) { return STATUS_INVALID_PARAMETER; }

    IDDCX_MONITOR Monitor = m_Monitor[Slot];
    if (Monitor == nullptr)
    {
        m_Desired[Slot].InUse = FALSE;
        return STATUS_NOT_FOUND;
    }

    NTSTATUS Status = IddCxMonitorDeparture(Monitor);
    LkLogHex(L"  IddCxMonitorDeparture", Status);

    // IddCxMonitorDeparture destroys the monitor object on our behalf: IddCx owns the object
    // returned by IddCxMonitorCreate. Calling WdfObjectDelete here as well runs the monitor's
    // cleanup callback twice, which deletes IndirectMonitorContext twice - the heap then
    // reports corruption (c0000374) at the next free and WUDFHost is killed (events 10111
    // and 10120). Nothing else may touch the handle after this point either.
    m_Monitor[Slot] = nullptr;
    m_Desired[Slot].InUse = FALSE;
    m_Desired[Slot].Slot = Slot;

    LkLog(L"  slot %u departed", Slot);
    return Status;
}

// Nudge the OS to re-evaluate an existing monitor's modes: used when the request changed
// only the mode of a slot that is already there.
NTSTATUS IndirectDeviceContext::UpdateModesLocked(DWORD Slot)
{
    if (Slot >= LK_MAX_MONITORS || m_Monitor[Slot] == nullptr) { return STATUS_NOT_FOUND; }

    IndirectMonitorContext* ctx = MonitorContextOf(m_Monitor[Slot]);
    if (ctx == nullptr) { return STATUS_DEVICE_NOT_READY; }

    IDDCX_TARGET_MODE Modes[LK_MAX_MODES];
    UINT count = ctx->BuildTargetModes(Modes, LK_MAX_MODES);

    IDARG_IN_UPDATEMODES Update = {};
    Update.Reason = IDDCX_UPDATE_REASON_OTHER;
    Update.TargetModeCount = count;
    Update.pTargetModes = Modes;

    NTSTATUS Status = IddCxMonitorUpdateModes(m_Monitor[Slot], &Update);
    LkLogHex(L"  IddCxMonitorUpdateModes", Status);
    return Status;
}

BOOL IndirectDeviceContext::SlotInUse(DWORD Slot) const
{
    return (Slot < LK_MAX_MONITORS) && (m_Monitor[Slot] != nullptr);
}

void IndirectDeviceContext::Lock()   { EnterCriticalSection(&m_Guard); }
void IndirectDeviceContext::Unlock() { LeaveCriticalSection(&m_Guard); }

NTSTATUS IndirectDeviceContext::Query(_Out_ LK_QUERY* Query)
{
    RtlZeroMemory(Query, sizeof(*Query));
    for (DWORD slot = 0; slot < LK_MAX_MONITORS; slot++)
    {
        if (m_Monitor[slot] == nullptr) { continue; }

        LK_QUERY_SLOT* Entry = &Query->Slot[Query->Count++];
        Entry->Slot    = m_Desired[slot].Slot;
        Entry->Width   = m_Desired[slot].Width;
        Entry->Height  = m_Desired[slot].Height;
        Entry->Refresh = m_Desired[slot].Refresh;

        IndirectMonitorContext* ctx = MonitorContextOf(m_Monitor[slot]);
        if (ctx != nullptr)
        {
            Entry->Arrived  = ctx->Arrived() ? 1u : 0u;
            Entry->TargetId = ctx->TargetId();
        }
        Entry->Reserved = 0;
    }
    return STATUS_SUCCESS;
}

UINT IndirectDeviceContext::MonitorCount() const
{
    UINT n = 0;
    for (DWORD slot = 0; slot < LK_MAX_MONITORS; slot++)
    {
        if (m_Monitor[slot] != nullptr) { n++; }
    }
    return n;
}

#pragma endregion

#pragma region IndirectMonitorContext

IndirectMonitorContext::IndirectMonitorContext(_In_ IDDCX_MONITOR Monitor, const LkDesired& Desired)
    : m_Monitor(Monitor), m_Desired(Desired), m_ModeCount(0), m_Arrived(FALSE), m_TargetId(0)
{
    // The requested mode first: it becomes the preferred mode of the display. The
    // fallbacks are there so the user can drop a resolution without losing the display.
    // A mirror is the exception on purpose: a stand-in for a panel that came up at a
    // different resolution than the panel is not a stand-in, so it gets one mode only.
    DWORD refresh = Desired.Refresh ? Desired.Refresh : 60;
    m_Modes[m_ModeCount].Width = Desired.Width;
    m_Modes[m_ModeCount].Height = Desired.Height;
    m_Modes[m_ModeCount].VSync = refresh;
    m_ModeCount++;

    if (Desired.Flags & LK_FLAG_MIRROR) { return; }

    if (Desired.Width > 1920 && m_ModeCount < LK_MAX_MODES)
    {
        m_Modes[m_ModeCount].Width = 1920;
        m_Modes[m_ModeCount].Height = 1080;
        m_Modes[m_ModeCount].VSync = refresh;
        m_ModeCount++;
    }
    if (m_ModeCount < LK_MAX_MODES)
    {
        m_Modes[m_ModeCount].Width = 1280;
        m_Modes[m_ModeCount].Height = 720;
        m_Modes[m_ModeCount].VSync = 60;
        m_ModeCount++;
    }
    if (m_ModeCount < LK_MAX_MODES)
    {
        m_Modes[m_ModeCount].Width = 800;
        m_Modes[m_ModeCount].Height = 600;
        m_Modes[m_ModeCount].VSync = 60;
        m_ModeCount++;
    }
}

IndirectMonitorContext::~IndirectMonitorContext()
{
    UnassignSwapChain();
}

UINT IndirectMonitorContext::ModeCount() const
{
    return m_ModeCount;
}

UINT IndirectMonitorContext::BuildMonitorModes(IDDCX_MONITOR_MODE* Buffer, UINT BufferCount)
{
    if (Buffer != nullptr)
    {
        UINT n = (m_ModeCount < BufferCount) ? m_ModeCount : BufferCount;
        for (UINT i = 0; i < n; i++)
        {
            Buffer[i] = CreateIddCxMonitorMode(m_Modes[i].Width, m_Modes[i].Height, m_Modes[i].VSync);
        }
    }
    return m_ModeCount;
}

UINT IndirectMonitorContext::BuildTargetModes(IDDCX_TARGET_MODE* Buffer, UINT BufferCount)
{
    if (Buffer != nullptr)
    {
        UINT n = (m_ModeCount < BufferCount) ? m_ModeCount : BufferCount;
        for (UINT i = 0; i < n; i++)
        {
            Buffer[i] = CreateIddCxTargetMode(m_Modes[i].Width, m_Modes[i].Height, m_Modes[i].VSync);
        }
    }
    return m_ModeCount;
}

// Both run inside IddCx callbacks, which have about five seconds before IddCx ends the host process:
// nothing here may wait for the GPU (see SwapChainProcessor).
void IndirectMonitorContext::AssignSwapChain(IDDCX_SWAPCHAIN SwapChain, LUID RenderAdapter, HANDLE NewFrameEvent)
{
    UnassignSwapChain();

    LkLog(L"slot %u: swap-chain assigned, render adapter luid=%08X:%08X",
          m_Desired.Slot, (unsigned)RenderAdapter.HighPart, (unsigned)RenderAdapter.LowPart);
    m_Processor = SwapChainProcessor::Start(m_Desired.Slot, SwapChain, RenderAdapter, NewFrameEvent);
}

void IndirectMonitorContext::UnassignSwapChain()
{
    if (m_Processor)
    {
        m_Processor->Stop();
        m_Processor.reset();
    }
}

#pragma endregion

#pragma region DDI callbacks

static NTSTATUS LkAdapterInitFinished(IDDCX_ADAPTER AdapterObject, const IDARG_IN_ADAPTER_INIT_FINISHED* pInArgs)
{
    LkLog(L"lkidd adapter init finished, status=0x%08X", (unsigned)pInArgs->AdapterInitStatus);

    if (NT_SUCCESS(pInArgs->AdapterInitStatus))
    {
        IndirectDeviceContext* ctx = AdapterContext(AdapterObject);
        if (ctx != nullptr)
        {
            ctx->OnAdapterInitFinished();
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS LkAdapterCommitModes(IDDCX_ADAPTER AdapterObject, const IDARG_IN_COMMITMODES* pInArgs)
{
    UNREFERENCED_PARAMETER(AdapterObject);

    for (UINT i = 0; i < pInArgs->PathCount; i++)
    {
        const IDDCX_PATH& Path = pInArgs->pPaths[i];
        LkLog(L"lkidd commit: active=%d mode=%ux%u@%uHz flags=0x%X",
              (Path.Flags & IDDCX_PATH_FLAGS_ACTIVE) ? 1 : 0,
              Path.TargetVideoSignalInfo.activeSize.cx,
              Path.TargetVideoSignalInfo.activeSize.cy,
              Path.TargetVideoSignalInfo.vSyncFreq.Numerator,
              (unsigned)Path.Flags);
    }
    return STATUS_SUCCESS;
}

// The first four bytes of an 18-byte EDID descriptor are a pixel clock for a detailed
// timing and zero for a text descriptor, so a nonzero clock is what marks one. The EDIDs
// the agent generates put the slot's own mode in the first detailed timing, which is how
// this callback knows what is arriving: it gets no monitor object, but the description
// it is handed says what the monitor is.
static BOOLEAN LkEdidDetailedTiming(const BYTE* Edid, WORD* Width, WORD* Height, WORD* Refresh)
{
    for (unsigned off = 54; off <= 108; off += 18)
    {
        unsigned clock10k = (unsigned)Edid[off] | ((unsigned)Edid[off + 1] << 8);
        if (clock10k == 0) { continue; }

        unsigned hActive = Edid[off + 2] | ((unsigned)(Edid[off + 4] >> 4) << 8);
        unsigned hBlank  = Edid[off + 3] | ((unsigned)(Edid[off + 4] & 0x0F) << 8);
        unsigned vActive = Edid[off + 5] | ((unsigned)(Edid[off + 7] >> 4) << 8);
        unsigned vBlank  = Edid[off + 6] | ((unsigned)(Edid[off + 7] & 0x0F) << 8);
        if (hActive == 0 || vActive == 0) { continue; }

        unsigned long long hTotal = (unsigned long long)hActive + hBlank;
        unsigned long long vTotal = (unsigned long long)vActive + vBlank;
        unsigned long long hz = (unsigned long long)clock10k * 10000ull;
        if (hTotal == 0 || vTotal == 0) { continue; }

        // The generated EDID picks the pixel clock from the refresh rate, so the decoded
        // rate is within a rounding step of it; rounding recovers the exact integer.
        unsigned refresh = (unsigned)((hz + hTotal * vTotal / 2) / (hTotal * vTotal));
        if (refresh < 20 || refresh > 240) { continue; }

        *Width = (WORD)hActive;
        *Height = (WORD)vActive;
        *Refresh = (WORD)refresh;
        return TRUE;
    }
    return FALSE;
}

static NTSTATUS LkParseMonitorDescription(const IDARG_IN_PARSEMONITORDESCRIPTION* pInArgs, IDARG_OUT_PARSEMONITORDESCRIPTION* pOutArgs)
{
    pOutArgs->MonitorModeBufferOutputCount = 0;
    pOutArgs->PreferredMonitorModeIdx = 0;

    const IDDCX_MONITOR_DESCRIPTION* Desc = &pInArgs->MonitorDescription;
    if (Desc->Type != IDDCX_MONITOR_DESCRIPTION_TYPE_EDID ||
        Desc->pData == nullptr || Desc->DataSize < LK_EDID_BYTES)
    {
        // A display without an EDID has nothing to parse; the mode list still comes from
        // EvtIddCxMonitorGetDefaultModes / EvtIddCxMonitorQueryModes.
        return STATUS_NOT_IMPLEMENTED;
    }

    WORD width = 0, height = 0, refresh = 0;
    if (!LkEdidDetailedTiming((const BYTE*)Desc->pData, &width, &height, &refresh))
    {
        LkLog(L"  parse: EDID has no usable detailed timing; leaving it to IddCx");
        return STATUS_NOT_IMPLEMENTED;
    }

    if (pInArgs->MonitorModeBufferInputCount < 1)
    {
        pOutArgs->MonitorModeBufferOutputCount = 1;
        return (pInArgs->MonitorModeBufferInputCount > 0) ? STATUS_BUFFER_TOO_SMALL : STATUS_SUCCESS;
    }

    pInArgs->pMonitorModes[0] = CreateIddCxMonitorMode(width, height, refresh);
    pOutArgs->MonitorModeBufferOutputCount = 1;
    pOutArgs->PreferredMonitorModeIdx = 0;

    LkLog(L"  parse: EDID preferred mode %ux%u@%uHz", (unsigned)width, (unsigned)height, (unsigned)refresh);
    return STATUS_SUCCESS;
}

static NTSTATUS LkMonitorGetDefaultModes(IDDCX_MONITOR MonitorObject, const IDARG_IN_GETDEFAULTDESCRIPTIONMODES* pInArgs, IDARG_OUT_GETDEFAULTDESCRIPTIONMODES* pOutArgs)
{
    IndirectMonitorContext* ctx = MonitorContextOf(MonitorObject);
    if (ctx == nullptr) { return STATUS_DEVICE_NOT_READY; }

    UINT need = ctx->BuildMonitorModes(pInArgs->pDefaultMonitorModes, pInArgs->DefaultMonitorModeBufferInputCount);

    pOutArgs->DefaultMonitorModeBufferOutputCount = need;
    pOutArgs->PreferredMonitorModeIdx = 0;

    if (pInArgs->DefaultMonitorModeBufferInputCount < need)
    {
        return (pInArgs->DefaultMonitorModeBufferInputCount > 0) ? STATUS_BUFFER_TOO_SMALL : STATUS_SUCCESS;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS LkMonitorQueryModes(IDDCX_MONITOR MonitorObject, const IDARG_IN_QUERYTARGETMODES* pInArgs, IDARG_OUT_QUERYTARGETMODES* pOutArgs)
{
    IndirectMonitorContext* ctx = MonitorContextOf(MonitorObject);
    if (ctx == nullptr) { return STATUS_DEVICE_NOT_READY; }

    UINT need = ctx->BuildTargetModes(pInArgs->pTargetModes, pInArgs->TargetModeBufferInputCount);
    pOutArgs->TargetModeBufferOutputCount = need;

    if (pInArgs->TargetModeBufferInputCount < need)
    {
        return (pInArgs->TargetModeBufferInputCount > 0) ? STATUS_BUFFER_TOO_SMALL : STATUS_SUCCESS;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS LkMonitorAssignSwapChain(IDDCX_MONITOR MonitorObject, const IDARG_IN_SETSWAPCHAIN* pInArgs)
{
    IndirectMonitorContext* ctx = MonitorContextOf(MonitorObject);
    if (ctx == nullptr) { return STATUS_DEVICE_NOT_READY; }

    ctx->AssignSwapChain(pInArgs->hSwapChain, pInArgs->RenderAdapterLuid, pInArgs->hNextSurfaceAvailable);
    return STATUS_SUCCESS;
}

static NTSTATUS LkMonitorUnassignSwapChain(IDDCX_MONITOR MonitorObject)
{
    IndirectMonitorContext* ctx = MonitorContextOf(MonitorObject);
    if (ctx != nullptr) { ctx->UnassignSwapChain(); }
    return STATUS_SUCCESS;
}

#pragma endregion
