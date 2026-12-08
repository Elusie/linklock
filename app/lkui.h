// lkui.h -- the model shared by the guard (lktray.cpp) and the window (lkui.cpp).
//
// Only one copy of these structures exists: the guard fills them from `lkctl display panels
// --json` and the window draws what it is given, so the UI can never show a display that is not
// really there.

#pragma once

#include <windows.h>

// One entry per active display, physical panel or LinkLock monitor alike.
struct Panel
{
    UINT32 id = 0;
    wchar_t name[64] = L"";
    // w/h is the mode the target is driven at; rw/rh is the desktop rectangle Windows gave it.
    // For a LinkLock monitor these two disagree whenever Windows falls back to the generic
    // 1080p monitor INF, which is what makes the desktop smaller than the mirror can draw.
    UINT32 w = 0, h = 0, refresh = 60;
    UINT32 rw = 0, rh = 0;
    long x = 0, y = 0;
    wchar_t conn[24] = L"";       // "DisplayPort", "HDMI", ... straight from the path info
    // What the path is actually carrying, read from the OS per target: 8 or 10 bits per channel and
    // RGB vs YCbCr. Neither is guessable from the cable, and the OS has an opinion worth showing.
    UINT bits = 0;                // 0 = the OS had nothing to say
    wchar_t enc[16] = L"";        // "RGB", "YCbCr 4:2:2", ...
    bool linklock = false;        // our own driver owns this target
    wchar_t mon[40] = L"";        // who the monitor is on any GPU or port ("SAM:ABCD123456"); may be empty
    bool hasMode = false;
    // Which desktop surface feeds this path: the source id and the adapter that owns it, as
    // `lkctl display panels` prints them (source=/shared_with=, raw_paths.exe calls it cloneGroup).
    // Two paths with the same (srcad,src) are ONE surface driving two displays - a mirror. This is
    // the only honest test for "is this LinkLock display really mirrored with that panel": equal
    // desktop rectangles is not, because a substituted display sits on the same rectangle with a
    // surface of its own, and that is the shape 0.1.5 left a monitor dead-linked behind.
    UINT32 src = 0xFFFFFFFF;      // 0xFFFFFFFF = the path has no source (no desktop area)
    UINT32 srcad = 0;
    // A remembered panel whose own output is off because its LinkLock display took the desktop
    // rectangle. The panel is not on the desktop right now; the record is what keeps its mirror.
    bool phantom = false;
};

// A driver slot: what we asked the LinkLock adapter to host, and what OS target it became.
struct Slot
{
    UINT slot = 0;
    UINT w = 0, h = 0, refresh = 0;
    UINT32 targetId = 0;
    bool arrived = false;
};

// A standalone LinkLock monitor asked for on the "Virtual displays" page: the mode, and the Windows
// scale to put on it. These are pinned to slots kVirtSlotBase..7 while mirrors own slots
// 0..maxMirrors-1. The pinning is not cosmetic: the driver keys a monitor's identity on its slot
// (GUID_LK_CONTAINER(slot)), so Windows keeps remembering the desktop position and the scale of a
// virtual display even when mirrors come and go around it.
struct VirtReq
{
    UINT w = 1920, h = 1080, refresh = 60;
    int scale = 100;              // 100, 125, 150, 175 or 200 percent
};
static const int kVirtSlotBase = 4;
static const int kVirtMax      = 4;   // slots 4..7 of the adapter's 8

// Settings, mirrored in lktray.ini. Defaults fit any machine: two mirrors, snap on drop.
// There is deliberately no "keep the screens awake" option: the entire point of LinkLock is that
// the real panels may sleep or be switched off, and the desktop still does not rearrange because
// the mirrors stay connected. Holding the panels awake would hide the very thing this guarantees.
struct Settings
{
    int maxMirrors = 2;
    bool autoSnap = true;      // move a mirror onto a panel the moment its link drops
    bool enabled = true;       // master switch; off = the guard does nothing at all
    // Linking the LinkLock displays onto the panels is not a setting. There used to be a
    // "start_links" here and a checkbox for it; a display that is only sometimes there is not a
    // guarantee at all, so linking is now unconditional whenever enabled is on.
    VirtReq virt[kVirtMax];
    int virtCount = 0;         // standalone virtual displays to keep present
    UINT32 noLink[16] = {};    // panels the user switched LinkLock off for, by target id
    int noLinkCount = 0;
    // A panel is mirrored only when the user asked for that panel by name. "Not switched off" is not
    // a request: on 2026-12-03 the guard handed mirrors back to panels its owner had just switched
    // off, and the ruling was "mirror nothing unless I turn it on". `linked` is the wanted set;
    // `noLink` stays as the explicit off-mark, so a panel that comes back does not return by itself.
    UINT32 linked[16] = {};     // panels the user turned LinkLock on for, by target id
    int linkedCount = 0;
    // Panels whose desktop rectangle is currently held over by their LinkLock display (the panel's
    // output is off, the mirror stands in its space). `takenText` carries the rectangle as well -
    // "id:x,y,rw,rh,w,h;..." - so a tray restart can rebuild the phantom panel without the panel
    // being live, and the mirror is never mistaken for a stray.
    UINT32 taken[16] = {};
    int takenCount = 0;
    wchar_t takenText[512] = L"";
    // LinkLock for every real display is the default the product sells: the manual says LinkLock
    // "automatically generates a virtual display for each screen". A fresh install therefore guards
    // every panel without anybody clicking; `noLink` is the way a single display is switched off.
    // `linked` stays for a display that was opted out and then asked for by name again.
    int linkAllDisplay = 1;     // 1 = every real panel is guarded unless it is in noLink
};

// ------------------------------------------------------------ guard side (lktray.cpp)

extern Settings g_set;
extern HINSTANCE g_hInst;

void Log(const wchar_t* fmt, ...);
bool IsStandalone(const Panel& row);      // a display from the "Virtual displays" page, not a mirror
bool RunLkctl(const wchar_t* args, wchar_t* out, size_t outChars, int* exitCode);
UINT ReadPanels(Panel* out, UINT max);
UINT ReadSlots(Slot* out, UINT max);
const Panel* MirrorHoldingRect(const Panel* panels, UINT count, UINT w, UINT h, long x, long y);
void EnsureMirrors(void);                 // ask the engine for a pass and wait for it
bool LinkLockRequested(UINT32 id);          // is LinkLock on for this panel (what was asked for)
bool LinkLockLive(const Panel* panels, UINT count, UINT32 id);
                                            // and is a LinkLock display really riding that panel?
                                            // The window paints "on" only when both are true.
bool LinkLockDriverDown(void);              // the adapter does not answer (the driver is restarting)
void LinkLockPanel(const Panel& panel);       // make the request true for this panel
void UnlinkPanel(UINT32 panelId);         // release the mirror that guards this panel
bool CreateVirtualDisplays(int count, UINT w, UINT h, UINT refresh, int scalePercent,
                           wchar_t* note, size_t noteChars);  // add standalone monitors; note = why not
void ReleaseDisplay(UINT32 targetId);     // remove one LinkLock monitor (mirror or standalone)
bool SetDisplayScale(UINT32 targetId, int scalePercent);      // Windows per-monitor scale, 100..200
void RestoreEverything(void);             // drop every LinkLock monitor, panels get their areas back
void DoSync(const wchar_t* why);          // put each desktop rectangle back in line with its mode
void SaveSettings(void);                  // write g_set back to lktray.ini
extern bool g_view;                       // started as `lktray.exe --view`: look, never change
bool AutoStartGet(void);                  // is there a per-user logon entry?
void AutoStartSet(bool on);
void Rebaseline(void);                    // wake the engine (it looks again, does not wait)

// ------------------------------------------------------------ window side (lkui.cpp)

void UiShow(void);            // create the window if needed, then bring it to the front
// The Windows light/dark decision (Settings > Personalization > Colors). The tray needs it for its
// shell mark: the navy plate in the ordinary mark is the same value as a dark taskbar, so a dark
// machine gets linklock-dark.ico and a light machine linklock.ico - both come from make_logo.py.
bool UiDarkMode(void);         // the palette the window is drawing with
bool UiThemeWantsDark(void);   // what the setting says right now
bool UiIsOpen(void);
void UiRefresh(void);         // topology changed: repaint if the window is up
void UiClose(void);           // used on Exit
