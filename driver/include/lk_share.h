/* lk_share.h -- shared contract between the LinkLock indirect display driver (lkidd)
 * and the user-mode agent (linklock app). Keep this file ASCII only.
 *
 * The driver is an IddCx (Indirect Display Class eXtension) adapter. It exposes a
 * control device interface so the agent can ask for N virtual monitors, each with an
 * exact resolution + refresh rate, at run time (hotplug in/out) without reinstalling.
 *
 * Desired state lives in the registry (HKLM\SOFTWARE\LinkLock, value "Desired",
 * REG_MULTI_SZ, one entry per slot:
 *   "slot;WIDTHxHEIGHT@REFRESH" or
 *   "slot;WIDTHxHEIGHT@REFRESH;name=TEXT;mirror=1"
 * plus a REG_BINARY "Edid<slot>" holding the 128-byte EDID when one was supplied) so the driver can
 * re-create the same virtual displays by itself at boot, before anyone logs on.
 * install.ps1 grants the agent's user write access to that key, so the UI can change
 * the set of virtual displays without elevation.
 */
#ifndef LK_SHARE_H
#define LK_SHARE_H

#ifdef _WIN32
#include <winioctl.h>
#endif

#define LK_VERSION_MAJOR   1
#define LK_VERSION_MINOR   0
#define LK_MAX_MONITORS    8
#define LK_MAX_MODES       4
#define LK_LOG_LINES       64
#define LK_LOG_LINE_CHARS  160

/* Registry location the driver reads. */
#define LK_REG_PATH        L"SOFTWARE\\LinkLock"
#define LK_REG_DESIRED     L"Desired"
#define LK_REG_ENABLE      L"Enable"

/* Per-slot EDID of the monitor, REG_BINARY, 128 bytes: "Edid0", "Edid1", ...
 * A mirror copies the EDID of the real panel it stands in for, with the identity
 * bytes (vendor / product code / serial number) and the monitor-name descriptor
 * replaced by LinkLock's own. Everything else in it stays the panel's: the timing
 * block, the chromaticity and the physical size. That is what makes the virtual
 * display come up at the panel's own mode and with the panel's own scale, which is
 * what a hand-over of the desktop rectangle has to look like to the OS. */
#define LK_REG_EDID_PREFIX L"Edid"
#define LK_EDID_BYTES      128
#define LK_NAME_CHARS      32

/* LK_REQ.Flags bits. */
#define LK_FLAG_MIRROR     0x00000001u  /* exactly one mode: the panel's own */

/* LK_REQ.Slot sentinel: the caller did not name a slot, so the tool numbers the entries from
 * its --slot base. A named slot keeps the monitor's identity (and therefore Windows' stored
 * position and scale for it) stable while the rest of the list changes around it. */
#define LK_SLOT_UNSPECIFIED 0xFFFFFFFFu

/* Device name passed to WdfDeviceCreateSymbolicLink, and the win32 name the agent opens.
 * The agent prefers the device interface below, since UMDF may refuse the symlink. */
#define LK_SYM_LINK        L"LinkLockCtl"
#define LK_WIN32_NAME      L"\\\\.\\LinkLockCtl"

/* Control device interface class GUID (generated once; must not change).
 * {9a5f1f6c-3b2e-4a1f-9c3f-7d6b2a8f4e11}
 */
#ifdef _WIN32
#define GUID_LK_CTL {0x9a5f1f6c,0x3b2e,0x4a1f,{0x9c,0x3f,0x7d,0x6b,0x2a,0x8f,0x4e,0x11}}

/* Per-slot monitor container id. Stable across reboots so Windows keeps the same
 * display identity (and therefore the same desktop position) for a given slot.
 * Slot 0 is {4c4b0000-11ee-4a11-9c3f-7d6b2a8f4e11}. Must never change. */
#define GUID_LK_CONTAINER(slot) { (0x4C4B0000u + (unsigned)(slot)), 0x11ee, 0x4a11, \
                                  {0x9c,0x3f,0x7d,0x6b,0x2a,0x8f,0x4e,0x11} }
#endif

#define LK_IOCTL_BASE      0x8000

/* Ping the driver: get version + adapter readiness. METHOD_BUFFERED, in=0 out=LK_PING */
#define IOCTL_LK_PING      CTL_CODE(LK_IOCTL_BASE, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
/* Re-read HKLM\SOFTWARE\LinkLock and reconcile the monitor set. in=0 out=LK_RESULT */
#define IOCTL_LK_RELOAD    CTL_CODE(LK_IOCTL_BASE, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
/* Ask for an exact monitor set (also persists it to the registry). in=LK_SET out=LK_RESULT */
#define IOCTL_LK_SET       CTL_CODE(LK_IOCTL_BASE, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)
/* Report current slots. in=0 out=LK_QUERY */
#define IOCTL_LK_QUERY     CTL_CODE(LK_IOCTL_BASE, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)
/* Return the driver's internal log ring (no debugger needed). in=0 out=LK_LOG */
#define IOCTL_LK_LOG       CTL_CODE(LK_IOCTL_BASE, 0x804, METHOD_BUFFERED, FILE_ANY_ACCESS)
/* Kick the OS into re-reading display topology (diagnostics helper). in=0 out=LK_RESULT */
#define IOCTL_LK_REDETECT  CTL_CODE(LK_IOCTL_BASE, 0x805, METHOD_BUFFERED, FILE_ANY_ACCESS)

typedef struct _LK_REQ
{
    unsigned int Slot;      /* stable 0-based slot; identity is keyed on this */
    unsigned int Width;
    unsigned int Height;
    unsigned int Refresh;   /* Hz, integer */
    unsigned int Flags;     /* LK_FLAG_* */
    unsigned int EdidSize;  /* 0, or LK_EDID_BYTES when Edid holds an EDID */
    wchar_t Name[LK_NAME_CHARS];  /* monitor name reported to the OS (ASCII characters) */
    unsigned char Edid[LK_EDID_BYTES];
} LK_REQ;                   /* 220 bytes */

typedef struct _LK_SET
{
    unsigned int Count;
    LK_REQ Req[LK_MAX_MONITORS];
} LK_SET;                   /* 1764 bytes */

typedef struct _LK_RESULT
{
    unsigned int NTStatus;  /* 0 == ok */
    unsigned int Created;   /* monitors created by this call */
    unsigned int Removed;   /* monitors departed by this call */
    unsigned int Count;     /* monitors now present */
} LK_RESULT;                /* 16 bytes */

typedef struct _LK_QUERY_SLOT
{
    unsigned int Slot;
    unsigned int Width;     /* preferred/requested mode */
    unsigned int Height;
    unsigned int Refresh;
    unsigned int Arrived;   /* 1 = reported to the OS right now */
    unsigned int TargetId;  /* IddCx target id (matches DISPLAYCONFIG target id) */
    unsigned int Reserved;
} LK_QUERY_SLOT;            /* 28 bytes */

typedef struct _LK_QUERY
{
    unsigned int Count;
    LK_QUERY_SLOT Slot[LK_MAX_MONITORS];
} LK_QUERY;                 /* 228 bytes */

typedef struct _LK_PING
{
    unsigned int Major;
    unsigned int Minor;
    unsigned int AdapterReady;
    unsigned int MonitorCount;
    unsigned int UmdfHostPid;
    unsigned int Reserved;
} LK_PING;                  /* 24 bytes */

typedef struct _LK_LOG
{
    unsigned int Count;                 /* lines returned, oldest first */
    unsigned int SeqLast;               /* sequence number of the last line */
    wchar_t Line[LK_LOG_LINES][LK_LOG_LINE_CHARS];
} LK_LOG;

#endif /* LK_SHARE_H */
