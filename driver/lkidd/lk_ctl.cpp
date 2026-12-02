/*++
    lk_ctl.cpp -- the LinkLock control plane: how the driver is told which virtual
    monitors to exist, and how it remembers them across boots.

    The agent (linklock.exe / linklock.py) talks to us through the device interface
    GUID_LK_CTL, or through \\.\LinkLockCtl when the symbolic link was accepted.

    Desired state is persisted under HKLM\SOFTWARE\LinkLock as REG_MULTI_SZ, one line per
    slot:  "slot;WIDTHxHEIGHT@REFRESH". The driver is the only writer of that value, which
    keeps it trustworthy: whatever the agent does or fails to do, the adapter re-creates
    exactly the same virtual displays the next time it starts, at boot, before any user
    session exists. That is the property the window-shuffling approach never had.

    Keep this file ASCII only.
--*/

#include "lkidd.h"
#include <strsafe.h>

using namespace LinkLock;

#pragma region registry

static bool LkIsDigit(wchar_t c) { return (c >= L'0' && c <= L'9'); }

// ASCII-only, case-insensitive compare of a literal against the front of p.
static bool LkKeyIs(const wchar_t* p, const wchar_t* Key)
{
    for (; *Key; ++Key, ++p)
    {
        wchar_t a = *p, b = *Key;
        if (a >= L'A' && a <= L'Z') { a = (wchar_t)(a - L'A' + L'a'); }
        if (a != b) { return false; }
    }
    return true;
}

// Parse "12;2560x1440@144" plus the optional ";name=Some text" and ";mirror=1" tail.
// Deliberately hand-rolled: no scanf format strings to get wrong inside a driver.
// An unknown key is a hard error, so a typo cannot quietly mean "no name".
static bool LkParseEntry(const wchar_t* Entry, LkDesired* Out)
{
    const wchar_t* p = Entry;
    unsigned long slot = 0, w = 0, h = 0, r = 0, mirror = 0;

    if (!LkIsDigit(*p)) { return false; }
    slot = wcstoul(p, (wchar_t**)&p, 10);

    if (*p != L';') { return false; }
    p++;
    if (!LkIsDigit(*p)) { return false; }
    w = wcstoul(p, (wchar_t**)&p, 10);

    if (*p != L'x') { return false; }
    p++;
    if (!LkIsDigit(*p)) { return false; }
    h = wcstoul(p, (wchar_t**)&p, 10);

    if (*p != L'@') { return false; }
    p++;
    if (!LkIsDigit(*p)) { return false; }
    r = wcstoul(p, (wchar_t**)&p, 10);

    while (*p == L';')
    {
        p++;
        if (LkKeyIs(p, L"name="))
        {
            p += 5;
            const wchar_t* start = p;
            while (*p != L'\0' && *p != L';') { p++; }
            size_t n = (size_t)(p - start);
            if (n == 0 || n >= LK_NAME_CHARS) { return false; }
            for (size_t i = 0; i < n; i++) { Out->Name[i] = start[i]; }
            Out->Name[n] = L'\0';
        }
        else if (LkKeyIs(p, L"mirror="))
        {
            p += 7;
            if (!LkIsDigit(*p)) { return false; }
            mirror = wcstoul(p, (wchar_t**)&p, 10);
        }
        else
        {
            return false;
        }
    }

    if (*p != L'\0') { return false; }

    Out->Slot = (DWORD)slot;
    Out->Width = (DWORD)w;
    Out->Height = (DWORD)h;
    Out->Refresh = (DWORD)r;
    Out->Flags = mirror ? LK_FLAG_MIRROR : 0u;
    Out->InUse = TRUE;
    return true;
}

static bool LkValidate(const LkDesired& d)
{
    if (d.Slot >= LK_MAX_MONITORS)            { return false; }
    if (d.Width < 640 || d.Width > 7680)      { return false; }
    if (d.Height < 480 || d.Height > 4320)    { return false; }
    if (d.Refresh < 20 || d.Refresh > 240)    { return false; }
    if (d.EdidSize != 0 && d.EdidSize != LK_EDID_BYTES) { return false; }
    return true;
}

#pragma region edid values

static NTSTATUS LkRegReadEdid(DWORD Slot, LkDesired* d)
{
    wchar_t value[16];
    StringCchPrintfW(value, ARRAYSIZE(value), L"%s%u", LK_REG_EDID_PREFIX, Slot);

    BYTE edid[LK_EDID_BYTES];
    DWORD cb = sizeof(edid);
    LSTATUS ls = RegGetValueW(HKEY_LOCAL_MACHINE, LK_REG_PATH, value,
                              RRF_RT_REG_BINARY, nullptr, edid, &cb);
    if (ls == ERROR_SUCCESS && cb == LK_EDID_BYTES)
    {
        memcpy(d->Edid, edid, LK_EDID_BYTES);
        d->EdidSize = LK_EDID_BYTES;
        return STATUS_SUCCESS;
    }
    // No EDID is normal for a plain "make me a display of this size" request.
    if (ls != ERROR_FILE_NOT_FOUND)
    {
        LkLog(L"lkidd: read %s failed (%u)", value, (unsigned)ls);
    }
    return STATUS_SUCCESS;
}

static void LkRegWriteEdid(DWORD Slot, const BYTE* Edid)
{
    wchar_t value[16];
    StringCchPrintfW(value, ARRAYSIZE(value), L"%s%u", LK_REG_EDID_PREFIX, Slot);

    HKEY hKey = NULL;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, LK_REG_PATH, 0, NULL, REG_OPTION_NON_VOLATILE,
                        KEY_WRITE, NULL, &hKey, NULL) != ERROR_SUCCESS)
    {
        return;
    }
    LSTATUS ls = RegSetKeyValueW(hKey, NULL, value, REG_BINARY, Edid, LK_EDID_BYTES);
    RegCloseKey(hKey);
    if (ls != ERROR_SUCCESS)
    {
        LkLog(L"lkidd: write %s failed (%u)", value, (unsigned)ls);
    }
}

static void LkRegDeleteEdid(DWORD Slot)
{
    wchar_t value[16];
    StringCchPrintfW(value, ARRAYSIZE(value), L"%s%u", LK_REG_EDID_PREFIX, Slot);
    RegDeleteKeyValueW(HKEY_LOCAL_MACHINE, LK_REG_PATH, value);
}

#pragma endregion

static NTSTATUS LkRegReadDesired(LK_SET* Set)
{
    RtlZeroMemory(Set, sizeof(*Set));

    DWORD type = 0;
    DWORD cb = 0;
    NTSTATUS Status = STATUS_SUCCESS;

    LSTATUS ls = RegGetValueW(HKEY_LOCAL_MACHINE, LK_REG_PATH, LK_REG_DESIRED,
                              RRF_RT_REG_MULTI_SZ, &type, nullptr, &cb);
    if (ls == ERROR_SUCCESS && cb > sizeof(wchar_t) && cb <= 8192)
    {
        wchar_t buf[4096];
        DWORD got = cb;
        ls = RegGetValueW(HKEY_LOCAL_MACHINE, LK_REG_PATH, LK_REG_DESIRED,
                          RRF_RT_REG_MULTI_SZ, &type, buf, &got);
        if (ls == ERROR_SUCCESS)
        {
            buf[ARRAYSIZE(buf) - 1] = L'\0';
            const wchar_t* p = buf;
            while (*p != L'\0' && Set->Count < LK_MAX_MONITORS)
            {
                LkDesired d = {};
                if (LkParseEntry(p, &d) && LkValidate(d))
                {
                    // The EDID belongs to the slot, not to the line: it is stored as its own
                    // binary value so a name change never has to rewrite 128 bytes of hex.
                    LkRegReadEdid(d.Slot, &d);

                    Set->Req[Set->Count].Slot      = d.Slot;
                    Set->Req[Set->Count].Width     = d.Width;
                    Set->Req[Set->Count].Height    = d.Height;
                    Set->Req[Set->Count].Refresh   = d.Refresh;
                    Set->Req[Set->Count].Flags     = d.Flags;
                    Set->Req[Set->Count].EdidSize  = d.EdidSize;
                    memcpy(Set->Req[Set->Count].Edid, d.Edid, LK_EDID_BYTES);
                    StringCchCopyW(Set->Req[Set->Count].Name, LK_NAME_CHARS, d.Name);
                    Set->Count++;
                }
                else
                {
                    LkLog(L"lkidd: ignoring bad registry entry '%s'", p);
                }
                p += wcslen(p) + 1;
            }
        }
        else
        {
            Status = STATUS_DEVICE_HARDWARE_ERROR;
        }
    }
    else if (ls != ERROR_SUCCESS)
    {
        // No value yet: that is a legal first boot, not an error.
        LkLog(L"lkidd: no desired state in registry (code %u)", (unsigned)ls);
    }

    // Master switch. Absent means enabled.
    DWORD enable = 1;
    DWORD cbEnable = sizeof(enable);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, LK_REG_PATH, LK_REG_ENABLE, RRF_RT_REG_DWORD,
                     nullptr, &enable, &cbEnable) == ERROR_SUCCESS && enable == 0)
    {
        LkLog(L"lkidd: disabled by registry (Enable=0), no virtual displays");
        RtlZeroMemory(Set, sizeof(*Set));
    }

    return Status;
}

static NTSTATUS LkRegWriteDesired(const LK_SET* Set)
{
    HKEY hKey = NULL;
    LSTATUS ls = RegCreateKeyExW(HKEY_LOCAL_MACHINE, LK_REG_PATH, 0, NULL,
                                 REG_OPTION_NON_VOLATILE, KEY_WRITE, NULL, &hKey, NULL);
    if (ls != ERROR_SUCCESS)
    {
        LkLog(L"lkidd: RegCreateKeyExW failed (%u)", (unsigned)ls);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }

    // REG_MULTI_SZ: entry, entry, ..., double NUL. hKey stays open until the value is
    // written: the per-slot EDIDs are written through their own open/close below.
    wchar_t buf[2048];
    DWORD cb = 0;
    bool present[LK_MAX_MONITORS] = {};

    for (UINT i = 0; i < Set->Count; i++)
    {
        const LK_REQ& Req = Set->Req[i];
        if (Req.Slot < LK_MAX_MONITORS) { present[Req.Slot] = true; }

        wchar_t line[160];
        if (Req.Flags & LK_FLAG_MIRROR)
        {
            StringCchPrintfW(line, ARRAYSIZE(line), L"%u;%ux%u@%u;mirror=1",
                             Req.Slot, Req.Width, Req.Height, Req.Refresh);
            if (Req.Name[0] != L'\0')
            {
                StringCchCatW(line, ARRAYSIZE(line), L";name=");
                StringCchCatW(line, ARRAYSIZE(line), Req.Name);
            }
        }
        else
        {
            StringCchPrintfW(line, ARRAYSIZE(line), L"%u;%ux%u@%u",
                             Req.Slot, Req.Width, Req.Height, Req.Refresh);
        }

        size_t chars = 0;
        StringCchLengthW(line, ARRAYSIZE(line), &chars);
        cb += (DWORD)((chars + 1) * sizeof(wchar_t));
        if (cb >= sizeof(buf))
        {
            LkLog(L"lkidd: desired state too large to store");
            return STATUS_BUFFER_OVERFLOW;
        }
        // buf is DWORD-aligned by the compiler for a wchar_t array; copy as bytes.
        memcpy(((BYTE*)buf) + cb - (chars + 1) * sizeof(wchar_t), line, (chars + 1) * sizeof(wchar_t));

        // The EDID of a mirror travels with the slot it belongs to.
        if ((Req.Flags & LK_FLAG_MIRROR) && Req.EdidSize == LK_EDID_BYTES)
        {
            LkRegWriteEdid(Req.Slot, Req.Edid);
        }
        else if (Req.Slot < LK_MAX_MONITORS)
        {
            LkRegDeleteEdid(Req.Slot);
        }
    }
    cb += sizeof(wchar_t);            // terminating extra NUL
    RtlZeroMemory(((BYTE*)buf) + cb - sizeof(wchar_t), sizeof(wchar_t));

    ls = RegSetKeyValueW(hKey, NULL, LK_REG_DESIRED, REG_MULTI_SZ, buf, cb);
    RegCloseKey(hKey);

    // A slot that is gone must not leave an EDID behind, or a later plain monitor in that
    // slot would silently inherit it.
    for (DWORD slot = 0; slot < LK_MAX_MONITORS; slot++)
    {
        if (!present[slot]) { LkRegDeleteEdid(slot); }
    }

    if (ls != ERROR_SUCCESS)
    {
        LkLog(L"lkidd: RegSetKeyValueW failed (%u)", (unsigned)ls);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    return STATUS_SUCCESS;

}
#pragma endregion

#pragma region reconcile

// Diff the requested set against what is live, and make it so. Slot identity is what is
// compared: a slot whose mode changed is departed and re-created, because the mode list
// of a monitor is fixed at arrival time.
static NTSTATUS LkReconcile(IndirectDeviceContext* Ctx, const LK_SET* Set, _Out_ LK_RESULT* Result, bool Persist)
{
    RtlZeroMemory(Result, sizeof(*Result));

    if (!Ctx->AdapterReady())
    {
        Result->NTStatus = (unsigned)STATUS_DEVICE_NOT_READY;
        return STATUS_DEVICE_NOT_READY;
    }

    bool wanted[LK_MAX_MONITORS] = {};
    LkDesired pending[LK_MAX_MONITORS] = {};
    UINT pendingCount = 0;

    Ctx->Lock();

    for (UINT i = 0; i < Set->Count && i < LK_MAX_MONITORS; i++)
    {
        LkDesired d = {};
        d.Slot    = Set->Req[i].Slot;
        d.Width   = Set->Req[i].Width;
        d.Height  = Set->Req[i].Height;
        d.Refresh = Set->Req[i].Refresh;
        d.Flags   = Set->Req[i].Flags;
        d.EdidSize = Set->Req[i].EdidSize;
        memcpy(d.Edid, Set->Req[i].Edid, LK_EDID_BYTES);
        StringCchCopyW(d.Name, LK_NAME_CHARS, Set->Req[i].Name);
        d.InUse   = TRUE;

        if (!LkValidate(d))
        {
            LkLog(L"lkidd: rejected slot %u (%ux%u@%u)", d.Slot, d.Width, d.Height, d.Refresh);
            Result->NTStatus = (unsigned)STATUS_INVALID_PARAMETER;
            continue;
        }
        if (wanted[d.Slot])
        {
            LkLog(L"lkidd: duplicate slot %u ignored", d.Slot);
            continue;
        }
        wanted[d.Slot] = true;

        const LkDesired& cur = Ctx->DesiredAt(d.Slot);

        // The OS reads a monitor description at arrival and never again, so a name or EDID
        // can only be applied when the monitor object is created. Re-creating it for that
        // has taken the driver host down twice on this machine: the arrival of a slot whose
        // previous monitor object left only moments ago, carrying the same container id, ends
        // in a user-mode driver crash - and a crashed driver takes the operator's desktop
        // with it. So a live monitor keeps the identity it arrived with; the new one is
        // written to the registry by this very call and applied at the next driver start.
        // Only the mode is changed on the live monitor.
        bool identityDiffers = Ctx->SlotInUse(d.Slot) &&
                    (cur.Flags != d.Flags ||
                     cur.EdidSize != d.EdidSize ||
                     wcscmp(cur.Name, d.Name) != 0 ||
                     (cur.EdidSize != 0 && memcmp(cur.Edid, d.Edid, LK_EDID_BYTES) != 0));

        if (identityDiffers)
        {
            LkLog(L"lkidd: slot %u asks for a new name/EDID. That is stored and applied when "
                  L"the driver starts next; the live monitor keeps the identity it arrived with.",
                  d.Slot);
            d.Flags    = cur.Flags;
            d.EdidSize = cur.EdidSize;
            memcpy(d.Edid, cur.Edid, LK_EDID_BYTES);
            StringCchCopyW(d.Name, LK_NAME_CHARS, cur.Name);
        }

        bool same = Ctx->SlotInUse(d.Slot) &&
                    cur.Width == d.Width && cur.Height == d.Height && cur.Refresh == d.Refresh &&
                    cur.Flags == d.Flags &&
                    cur.EdidSize == d.EdidSize &&
                    wcscmp(cur.Name, d.Name) == 0 &&
                    (cur.EdidSize == 0 || memcmp(cur.Edid, d.Edid, LK_EDID_BYTES) == 0);

        if (same)
        {
            continue;   // already exactly right; do not disturb the desktop
        }

        if (Ctx->SlotInUse(d.Slot))
        {
            Ctx->DepartMonitorLocked(d.Slot);
            Result->Removed++;
        }

        if (pendingCount < LK_MAX_MONITORS)
        {
            pending[pendingCount++] = d;
        }
    }

    for (DWORD slot = 0; slot < LK_MAX_MONITORS; slot++)
    {
        if (Ctx->SlotInUse(slot) && !wanted[slot])
        {
            Ctx->DepartMonitorLocked(slot);
            Result->Removed++;
        }
    }

    if (Result->Removed > 0)
    {
        // IddCx refuses an arrival in the same breath as the departure of that slot: the
        // arrival comes back STATUS_INVALID_PARAMETER (measured on this machine, and it is
        // what makes "change a mirror's name or EDID" fail). The departure has to settle
        // first, so the arrivals wait here - off the lock, so nothing else stalls.
        Ctx->Unlock();
        Sleep(700);
        Ctx->Lock();
    }

    for (UINT i = 0; i < pendingCount; i++)
    {
        NTSTATUS s = Ctx->CreateMonitorLocked(pending[i]);
        if (NT_SUCCESS(s))
        {
            Result->Created++;
        }
        else
        {
            Result->NTStatus = (unsigned)s;
            LkLog(L"lkidd: arrival of slot %u (%ux%u@%u, edid=%u) failed status=0x%08X",
                  pending[i].Slot, pending[i].Width, pending[i].Height, pending[i].Refresh,
                  pending[i].EdidSize, (unsigned)s);
        }
    }

    Result->Count = (unsigned)Ctx->MonitorCount();
    Ctx->Unlock();

    if (Persist)
    {
        NTSTATUS s = LkRegWriteDesired(Set);
        if (!NT_SUCCESS(s) && NT_SUCCESS(Result->NTStatus))
        {
            Result->NTStatus = (unsigned)s;
        }
    }

    LkLog(L"lkidd: reconcile created=%u removed=%u now=%u",
          Result->Created, Result->Removed, Result->Count);
    for (UINT i = 0; i < Set->Count && i < LK_MAX_MONITORS; i++)
    {
        LkLog(L"  slot %u %ux%u@%u%s%s edid=%u",
              Set->Req[i].Slot, Set->Req[i].Width, Set->Req[i].Height, Set->Req[i].Refresh,
              (Set->Req[i].Flags & LK_FLAG_MIRROR) ? L" mirror" : L"",
              (Set->Req[i].Name[0] != L'\0') ? L" named" : L"",
              Set->Req[i].EdidSize);
    }
    return (NTSTATUS)Result->NTStatus;
}

NTSTATUS IndirectDeviceContext::Set(_In_ const LK_SET* Set, _Out_ LK_RESULT* Result)
{
    return LkReconcile(this, Set, Result, true);
}

NTSTATUS IndirectDeviceContext::ReloadFromRegistry(_Out_ LK_RESULT* Result)
{
    LK_SET Set = {};
    NTSTATUS Status = LkRegReadDesired(&Set);
    if (!NT_SUCCESS(Status))
    {
        RtlZeroMemory(Result, sizeof(*Result));
        Result->NTStatus = (unsigned)Status;
        return Status;
    }
    return LkReconcile(this, &Set, Result, false);
}

#pragma endregion

#pragma region ioctl

static void LkReply(WDFREQUEST Request, NTSTATUS Status, size_t bytes)
{
    // UMDF's WdfRequestCompleteWithInformation takes the status too; KMDF's takes only
    // the information. Keeping the completion in one place avoids the KMDF signature.
    WdfRequestCompleteWithInformation(Request, Status,
                                      (ULONG_PTR)(NT_SUCCESS(Status) ? bytes : 0));
}

void LkDeviceIoControl(WDFDEVICE Device, WDFREQUEST Request,
                              size_t OutputBufferLength, size_t InputBufferLength,
                              ULONG IoControlCode)
{
    auto* wrapper = GetDeviceWrapper(Device);
    IndirectDeviceContext* ctx = (wrapper != nullptr) ? wrapper->pContext : nullptr;

    if (ctx == nullptr)
    {
        LkReply(Request, STATUS_DEVICE_NOT_READY, 0);
        return;
    }

    PVOID outBuf = nullptr;
    PVOID inBuf  = nullptr;
    NTSTATUS Status = STATUS_SUCCESS;

    switch (IoControlCode)
    {
    case IOCTL_LK_PING:
    {
        if (OutputBufferLength < sizeof(LK_PING)) { Status = STATUS_BUFFER_TOO_SMALL; break; }
        Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(LK_PING), &outBuf, nullptr);
        if (!NT_SUCCESS(Status)) { break; }

        auto* Ping = (LK_PING*)outBuf;
        RtlZeroMemory(Ping, sizeof(*Ping));
        Ping->Major         = LK_VERSION_MAJOR;
        Ping->Minor         = LK_VERSION_MINOR;
        Ping->AdapterReady  = ctx->AdapterReady() ? 1u : 0u;
        Ping->MonitorCount  = (unsigned)ctx->MonitorCount();
        Ping->UmdfHostPid   = (unsigned)GetCurrentProcessId();
        LkReply(Request, STATUS_SUCCESS, sizeof(LK_PING));
        return;
    }

    case IOCTL_LK_QUERY:
    {
        if (OutputBufferLength < sizeof(LK_QUERY)) { Status = STATUS_BUFFER_TOO_SMALL; break; }
        Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(LK_QUERY), &outBuf, nullptr);
        if (!NT_SUCCESS(Status)) { break; }

        auto* Query = (LK_QUERY*)outBuf;
        ctx->Lock();
        Status = ctx->Query(Query);
        ctx->Unlock();
        LkReply(Request, Status, sizeof(LK_QUERY));
        return;
    }

    case IOCTL_LK_SET:
    {
        if (InputBufferLength < sizeof(LK_SET) || OutputBufferLength < sizeof(LK_RESULT))
        {
            Status = STATUS_INVALID_PARAMETER;
            break;
        }
        Status = WdfRequestRetrieveInputBuffer(Request, sizeof(LK_SET), &inBuf, nullptr);
        if (!NT_SUCCESS(Status)) { break; }
        Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(LK_RESULT), &outBuf, nullptr);
        if (!NT_SUCCESS(Status)) { break; }

        LkLog(L"lkidd: SET from agent (%u monitors)", ((LK_SET*)inBuf)->Count);
        LK_RESULT Result = {};
        ctx->Set((const LK_SET*)inBuf, &Result);
        *(LK_RESULT*)outBuf = Result;
        LkReply(Request, STATUS_SUCCESS, sizeof(LK_RESULT));
        return;
    }

    case IOCTL_LK_RELOAD:
    case IOCTL_LK_REDETECT:
    {
        if (OutputBufferLength < sizeof(LK_RESULT)) { Status = STATUS_BUFFER_TOO_SMALL; break; }
        Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(LK_RESULT), &outBuf, nullptr);
        if (!NT_SUCCESS(Status)) { break; }

        LK_RESULT Result = {};
        if (IoControlCode == IOCTL_LK_RELOAD)
        {
            LkLog(L"lkidd: RELOAD from agent");
            ctx->ReloadFromRegistry(&Result);
        }
        else
        {
            // Nudge the OS to re-evaluate every live monitor's modes. Useful after the
            // agent changed what the physical panel reports.
            ctx->Lock();
            for (DWORD slot = 0; slot < LK_MAX_MONITORS; slot++)
            {
                if (ctx->SlotInUse(slot))
                {
                    ctx->UpdateModesLocked(slot);
                }
            }
            ctx->Unlock();
            Result.Count = (unsigned)ctx->MonitorCount();
        }
        *(LK_RESULT*)outBuf = Result;
        LkReply(Request, STATUS_SUCCESS, sizeof(LK_RESULT));
        return;
    }

    case IOCTL_LK_LOG:
    {
        if (OutputBufferLength < sizeof(LK_LOG)) { Status = STATUS_BUFFER_TOO_SMALL; break; }
        Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(LK_LOG), &outBuf, nullptr);
        if (!NT_SUCCESS(Status)) { break; }
        LkGetLog((LK_LOG*)outBuf);
        LkReply(Request, STATUS_SUCCESS, sizeof(LK_LOG));
        return;
    }

    default:
        Status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    LkReply(Request, Status, 0);
}

#pragma endregion
