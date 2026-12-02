/* lkidd.h -- LinkLock indirect display adapter (IddCx). See lkidd.cpp for the design notes.
 * Keep this file ASCII only.
 */
#pragma once

#define NOMINMAX
#include <windows.h>
// Note: do NOT define WIN32_NO_STATUS for this build. <ntstatus.h> skips all its
// definitions when that macro is set, and the WDF/IddCx headers, <wrl.h> and our own code
// all expect the STATUS_* codes that <winnt.h> already provides.
#include <bugcodes.h>
#include <wudfwdm.h>
#include <wdf.h>
#include <iddcx.h>

#include <dxgi1_5.h>
#include <d3d11_2.h>
#include <avrt.h>
#include <wrl.h>

#include <memory>
#include <vector>

#include "lk_share.h"

namespace Microsoft
{
    namespace WRL
    {
        namespace Wrappers
        {
            // A wrapper for thread handles, added to the existing set of WRL handle
            // wrappers (the same trick the Microsoft sample uses).
            typedef HandleT<HandleTraits::HANDLENullTraits> Thread;
        }
    }
}

namespace LinkLock
{
    /// One entry of a monitor's mode list.
    struct LkMode
    {
        DWORD Width;
        DWORD Height;
        DWORD VSync;
    };

    /// A virtual monitor requested by the agent (stable per Slot).
    struct LkDesired
    {
        DWORD Slot;
        DWORD Width;
        DWORD Height;
        DWORD Refresh;
        DWORD Flags;
        DWORD EdidSize;                 // 0 or LK_EDID_BYTES
        wchar_t Name[LK_NAME_CHARS];    // monitor name for the EDID / endpoint name
        BYTE  Edid[LK_EDID_BYTES];      // the panel's EDID with LinkLock identity in it
        BOOL  InUse;
    };

    class IndirectMonitorContext;

    /// The adapter object: one per device instance. Owns the slot table.
    class IndirectDeviceContext
    {
    public:
        IndirectDeviceContext(_In_ WDFDEVICE WdfDevice);
        virtual ~IndirectDeviceContext();

        void InitAdapter();
        void OnAdapterInitFinished();

        // Control plane, implemented in lk_ctl.cpp. Set and ReloadFromRegistry take the
        // guard themselves; they are the entry points from ioctls.
        NTSTATUS Set(_In_ const LK_SET* Set, _Out_ LK_RESULT* Result);
        NTSTATUS ReloadFromRegistry(_Out_ LK_RESULT* Result);

        NTSTATUS Query(_Out_ LK_QUERY* Query);
        UINT     MonitorCount() const;
        BOOL     SlotInUse(DWORD Slot) const;

        IDDCX_ADAPTER Adapter() const { return m_Adapter; }
        WDFDEVICE     Device()  const { return m_WdfDevice; }
        BOOL          AdapterReady() const { return m_Ready; }

        void   Lock();
        void   Unlock();

        // Monitor bookkeeping. The *Locked variants require the caller to hold m_Guard.
        NTSTATUS CreateMonitorLocked(const LkDesired& Desired);
        NTSTATUS DepartMonitorLocked(DWORD Slot);
        NTSTATUS UpdateModesLocked(DWORD Slot);

        // The desired state as currently applied, for the control plane's diffing.
        const LkDesired& DesiredAt(DWORD Slot) const { return m_Desired[Slot]; }

    private:
        WDFDEVICE        m_WdfDevice;
        IDDCX_ADAPTER    m_Adapter;
        BOOL             m_Ready;
        CRITICAL_SECTION m_Guard;
        LkDesired        m_Desired[LK_MAX_MONITORS];
        IDDCX_MONITOR    m_Monitor[LK_MAX_MONITORS];
    };

    /// One virtual monitor: its own mode list and its own swap-chain thread.
    class IndirectMonitorContext
    {
    public:
        IndirectMonitorContext(_In_ IDDCX_MONITOR Monitor, const LkDesired& Desired);
        virtual ~IndirectMonitorContext();

        void AssignSwapChain(IDDCX_SWAPCHAIN SwapChain, LUID RenderAdapter, HANDLE NewFrameEvent);
        void UnassignSwapChain();

        const LkDesired& Desired() const { return m_Desired; }
        DWORD   TargetId() const { return m_TargetId; }
        BOOL    Arrived() const  { return m_Arrived; }
        void    SetArrived(BOOL v, DWORD targetId) { m_Arrived = v; m_TargetId = targetId; }

        // Mode list helpers used by the DDI callbacks
        UINT  BuildMonitorModes(IDDCX_MONITOR_MODE* Buffer, UINT BufferCount);
        UINT  BuildTargetModes(IDDCX_TARGET_MODE* Buffer, UINT BufferCount);
        UINT  ModeCount() const;

    private:
        IDDCX_MONITOR  m_Monitor;
        LkDesired      m_Desired;
        LkMode         m_Modes[LK_MAX_MODES];
        UINT           m_ModeCount;
        BOOL           m_Arrived;
        DWORD          m_TargetId;
        std::unique_ptr<class SwapChainProcessor> m_ProcessingThread;
    };

    /// D3D device on the render adapter that IddCx hands us for a swap-chain.
    struct Direct3DDevice
    {
        Direct3DDevice(LUID AdapterLuid);
        HRESULT Init();

        LUID AdapterLuid;
        Microsoft::WRL::ComPtr<IDXGIFactory5> DxgiFactory;
        Microsoft::WRL::ComPtr<IDXGIAdapter1> Adapter;
        Microsoft::WRL::ComPtr<ID3D11Device> Device;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> DeviceContext;
    };

    /// Drains the swap-chain: the OS presents the composited desktop of a virtual
    /// display here; we release the buffer and tell the OS the frame is done.
    class SwapChainProcessor
    {
    public:
        SwapChainProcessor(IDDCX_SWAPCHAIN hSwapChain, std::shared_ptr<Direct3DDevice> Device, HANDLE NewFrameEvent);
        ~SwapChainProcessor();

    private:
        static DWORD CALLBACK RunThread(LPVOID Argument);
        void Run();
        void RunCore();

        IDDCX_SWAPCHAIN m_hSwapChain;
        std::shared_ptr<Direct3DDevice> m_Device;
        HANDLE m_hAvailableBufferEvent;
        Microsoft::WRL::Wrappers::Thread m_hThread;
        Microsoft::WRL::Wrappers::Event m_hTerminateEvent;
    };

    // ---------------------------------------------------------------------------
    // WDF context areas. Declared here rather than in one translation unit so that
    // both lkidd.cpp (the callbacks) and lk_ctl.cpp (the IOCTL path) reach the device
    // through the same accessor.
    // ---------------------------------------------------------------------------
    struct DeviceContextWrapper
    {
        IndirectDeviceContext* pContext;
        void Cleanup() { delete pContext; pContext = nullptr; }
    };

    struct MonitorContextWrapper
    {
        IndirectMonitorContext* pContext;
        void Cleanup() { delete pContext; pContext = nullptr; }
    };

    WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DeviceContextWrapper, GetDeviceWrapper)
    WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MonitorContextWrapper, GetMonitorWrapper)
}

// ---- logging ring, readable from user mode through IOCTL_LK_LOG (no debugger needed) ----
void LkLog(const wchar_t* Fmt, ...);
void LkLogHex(const wchar_t* Prefix, NTSTATUS Status);
void LkGetLog(_Out_ LK_LOG* Out);
