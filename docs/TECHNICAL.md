# LinkLock - technical notes

The design, the measurements and the history behind LinkLock, for people working on it. For what
LinkLock is and how to install it, see the [README](../README.md).

**Current release: alpha 0.2.10** - `dist\LinkLock-Setup-0.2.10-alpha.exe` (0.2.10: the window describes a standalone virtual display as one, not as a mirror; 0.2.9: a GPU that is slow to wake no longer gets the driver killed, and links follow a monitor to another port or GPU; 0.2.8: the layout keeper - one layout remembered per set of connected monitors, and switching a linked monitor off keeps the rest of the layout, including the other pairs and monitors that were off; 0.2.6: a standalone virtual display switched off outside LinkLock - e.g. by Parsec restoring its saved layout - is left off and logged instead of being switched back on; 0.2.5: standalone virtual displays keep the place you give them; no more blinking window). 0.2.0 made the first verified LinkLock (clone pair) the app asked for itself, 0.2.1 shipped it end to end, and 0.2.2 rebuilds the engine around it: every linked display owns a slot with a generated, saved EDID (see "Pairing memory and EDIDs" below), any number of same-size panels link independently, and Start with Windows starts the app hidden in the tray. Release notes in `CHANGELOG.md`; the sections further below that talk about 0.1.x are history.
(sha256 `28E9B9E4EEC8FD60BEFC7E334DCC8E60299387F26B49EDBD6A3F90A3F4178CC5`, also in CHANGELOG.md).
It carries the same driver package as 0.1.0 (`DriverVer 12/03/2026,0.1.0.1`): 0.1.1 changed the window
and the guard, not `lkidd.dll`, and re-adding a driver package whose number HAS moved is what takes the
adapter down.
The wizard installs the program into `C:\Program Files\LinkLock`, puts **LinkLock** and
**LinkLock window (read only)** in a Start Menu group, starts the guard at logon and registers an
uninstaller; the English licence page (MIT) comes from `LICENSE` in the repo root.
*alpha* because the setup's install/uninstall round-trip and the window-driven link/unlink round-trips
have never been run on a machine other than the one that built this one; everything else in the table
below is verified here. The one version stamp is `app\version.h`, and `CHANGELOG.md` says what the
release contains.

Own code only: no third party virtual monitor driver, no Parsec, no USBMMID.
Two parts, built by the same script:

| part | what it is | status |
|------|------------|--------|
| `out\lkctl.exe` | command line tool: display repair now, virtual monitors, and the IOCTL client | built and verified on this machine, also against the running driver; `lkctl version` says which release it is |
| `out\lkidd.dll` + `lkidd.inf` | UMDF 2 / IddCx indirect display adapter: the monitors we ask for, in the sizes we ask for | **installed, signed and running** (UMDF 2.33, IddCx 1.10); the requested monitors appear in the OS topology and come back after the device node is re-created |
| `out\lktray.exe` | the LinkLock window and the notification-area agent: one tile per display, turn LinkLock on per display, add LinkLock displays of your own size | built; the window is verified, the live link/unlink round-trips are verified from the CLI and once through the window |

## How a proper LinkLock is made (measured 2026-12-04, 0.2.0/0.2.1)

A LinkLock is a **cross-adapter clone pair**: the physical panel's target and a LinkLock (IddCx) target
driven by the panel's ONE source on the GPU. While the pair exists, the LinkLock display shows exactly
what the panel shows, and the source - with every window on it - survives the panel sleeping or
dropping off. This is the recipe that produced the first pair the app ever asked for:

1. **Create the LinkLock display at the panel's mode.** `lkctl set 3840x2160@60 --mirror --slot 0`.
   Without an EDID it arrives with a 1920x1080 *desktop* (generic monitor INF) even though its target
   mode is 4K, and Windows parks it in the row - possibly *between* panels, pushing them right.
2. **Ask for the pair with the virtual-mode-aware path layout** (`QDC_/SDC_VIRTUAL_MODE_AWARE`). Take
   the active topology, and in ONE request: give the LinkLock path's source mode the panel's
   *size* and *position* (overlap exactly), put it in the panel path's `cloneGroupId`, and fix up its
   desktop-image mode to the panel's. Send `SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_VIRTUAL_MODE_AWARE`
   - **without `SDC_ALLOW_CHANGES`**. Validate first, then apply **with `SDC_SAVE_TO_DATABASE`**, so
   Windows restores the pair by itself at every later arrival.
3. **Check it is real:** the panel's path and a LinkLock path share `sourceInfo` (adapter + id) in a
   plain `QDC_ONLY_ACTIVE_PATHS` query. The LinkLock target re-appears on the **GPU's adapter** with a
   **tagged id** (`0x0F000100` = tag `0x0F`, low bits `0x100 + slot`); `lkctl display panels` shows
   `shared_with=` on both rows and `tagged=tag=..`.
4. **Close the gap.** Windows removes the strip the LinkLock display stood in: panels right of it in
   the same row move left by its width (back to where they were before it arrived), and a panel that
   only overlapped the strip horizontally may be shifted too (the TV above moved -3840). Put every panel
   on its gap-closed place in one more `SDC_USE_SUPPLIED_DISPLAY_CONFIG` apply; the pair holds, because
   panel and LinkLock share one source mode.
5. **Otherwise revert** to the exact previous configuration.

What does **not** work (do not retry): copying the panel's `sourceInfo` into the LinkLock path in either
layout (87), `SDC_TOPOLOGY_SUPPLIED` (31/87), anything with `SDC_ALLOW_CHANGES` and an overlap (Windows
moves the *panel* instead), `SDC_TOPOLOGY_CLONE` (clones every display). `lkctl display clone <panelT>
<linklockT>` implements steps 2-5 (`tools\lk_clone_core.h`); the tray runs it for every panel that
Windows did not pair at arrival.

## Pairing memory and EDIDs (0.2.2)

`%LOCALAPPDATA%\LinkLock\lktray.ini` (next to the exe in a dev build):

```ini
[linklock]
enabled=1
linked=37125,37123          ; panels LinkLock is on for, by target id
virtual=1920x1080@60:100    ; standalone displays, mode:scale
[pairs]
slot0=37125,3840,2160,60,60,34,0,13410000000,8A31C2F4|LS27D70xE   ; panel,w,h,Hz,cmW,cmH,noEdid,lastLinked,identity|name
slot1=37123,3840,2160,60,60,34,0,13410000000,0F7B9E21|LS27D70xE
[monitors]                  ; 0.2.9: which monitor each target id is (maker and serial)
```

- A target id is a GPU connector, so it changes with the port or the GPU. `[monitors]` is how a link
  follows its monitor (0.2.9): when a known monitor shows up under another id, its link and slot move
  there. When another monitor takes the port, the link is parked until its own is back. Monitors
  without a usable serial, and one monitor on two cables, go by target id.

- Mirror slots are 0-3, standalone displays 4-7. A panel keeps its slot for good; a new panel takes a
  free slot, or the one whose panel was unlinked longest ago.
- Each slot's EDID is `%LOCALAPPDATA%\LinkLock\edid\slotN.bin`, generated by the app: vendor LLK,
  product `0x4C00+slot`, name `LinkLock N`, a serial number of its own per slot assignment
  (0.2.4: Windows replays saved pairings by monitor identity, so a slot made for another panel must not
  look like the monitor it was before), the panel's physical size, the slot's mode as detailed
  timing 1. `lkctl set ... --edid <files>` hands them to the driver, which keeps them in
  `HKLM\SOFTWARE\LinkLock` and re-creates the same monitors at its next start.
- The engine (one thread): wanted set -> `lkctl set` only when the adapter differs -> wait for arrival
  -> `lkctl display clone` for every linked panel whose slot's display does not share its source ->
  standalone displays placed right of the panels. A slot whose mode/EDID changes is removed first and
  made again. If Windows pairs a panel with another linked slot (it can pair same-size panels
  crosswise), the slots swap owners instead of being fought over (0.2.3); only a display paired with
  nothing is taken out after three refused clones. `lktray.log` says each
  step.
- The driver creates each swap-chain's D3D device on that swap-chain's own thread (0.2.1.0): Windows
  ends a driver whose callbacks do not return within seconds, and a GPU can be that slow after a wake.
- The layout keeper (0.2.8) runs first in every pass: `lkctl display layout tend`. Windows keeps one
  layout per set of connected monitors and builds a default (everything extended, pairs dissolved)
  for a set it has not seen - which is what a linked panel switching off creates. The keeper remembers
  the settled layout per set (by monitor device path, in `%LOCALAPPDATA%\LinkLock\layouts`, cleared at
  each start), puts a remembered layout back when Windows lays a known set out differently, and when
  monitors left that were each mirrored by a display that stayed, applies the previous layout minus
  them. Applies are validated first and saved to Windows' database, so Windows replays them itself
  the next time. `lkctl display layout show` prints what it sees; `layout rehearse <t>` asks Windows,
  validate-only, whether it would accept the layout without that monitor.

## The LinkLock window (`lktray.exe`)

Started from the notification area (or by double-clicking `lktray.exe`), the window has two pages:

* **LinkLock** - one tile per display, laid out the way the displays sit on the desktop, each tile
  labelled with whether LinkLock is on for that display. Click a tile (or use the arrow keys) to select
  it; the panel on the right repeats that state and says what LinkLock does there. **Turn LinkLock on /
  off** acts on the selected tile. On is the starting point for every display - a display that is turned
  off stays off (`no_link` in `lktray.ini`) until it is turned back on. **Remove all LinkLock displays**
  asks first, then releases every guarded area AND switches LinkLock off for every display, so nothing
  is rebuilt afterwards; "Turn LinkLock on" starts one again. **Start with Windows** is the logon option.
  The state in the window is what was asked for, not where a display happens to be standing: while a
  panel is awake its LinkLock display waits outside the panels' area, and if one is on the panel's
  rectangle at the moment the card adds that sentence.
* **Virtual displays** - add one to four LinkLock displays at a chosen size, refresh rate and text
  scaling, and remove the selected one. Added displays join the desktop to the right of the existing
  ones and keep their place and scale afterwards.

Linking the LinkLock displays to the panels is deliberately **not** a setting. `install-tray.ps1` writes
the wanted monitor set into `HKLM\SOFTWARE\LinkLock`, the driver rebuilds those monitors whenever the
display adapter starts - logged in or not - and Windows puts a clone pair back on the desktop rectangles
it had before, so a LinkLock display behaves like a monitor that is always there. The running agent adds
the repair for the cases the operating system cannot guess: a panel that changes mode, a pairing that
never got made, a panel that came back without its mirror.

`lktray.exe --view` opens the same window **read only**: every control that could change the desktop is
greyed out, no tray icon and no background guard are started, and closing the window ends that copy. It
is how the display situation can be looked at while LinkLock is running or while somebody is working.

The window follows Windows' light/dark setting: `AppsUseLightTheme` decides, and the title bar, the
tiles, the text, the buttons and the tray mark all change with it - a switch made while the window is
open is picked up without restarting it. The accent colour from the personalisation page is used as it
is for borders and fills, and mixed slightly towards the text colour where it *is* text, so it stays
readable on a dark background. Setting `LINKLOCK_THEME` to `dark` or `light` pins one look for one
process, which is how both are checked without changing anybody's desktop.

Settings live next to the program while it is being developed and in
`%LOCALAPPDATA%\LinkLock\lktray.ini` once installed (`max_mirrors`, `no_link`, `enabled`, `auto_snap`,
`virtual`); the log is `lktray.log` in the same place. A `start_links` key left over from an older build
is deleted on the next save - that choice does not exist any more.

Current state, the fixed bugs and the next steps are written up in `HANDOFF.md`.

## Emergency repair (works today, no driver)

From a normal window, no installation:

```
".\out\lkctl.exe" display status   # what the OS sees, always safe
                                                             # --all for every path, not the summary
".\out\lkctl.exe" display fix      # black or shuffled screen after wake
".\out\lkctl.exe" display apply 3840x2160 --keep-seconds 15
".\out\lkctl.exe" display apply 1920x1080 --target 257
".\out\lkctl.exe" display save     # snapshot before experimenting
".\out\lkctl.exe" display restore  # back to that snapshot
```

`display fix` re-applies the last known good configuration
(`SDC_USE_DATABASE_CURRENT`), then retries with `SDC_ALLOW_CHANGES` and forced mode
enumeration, and prints the topology before and after. It is the thing to reach for when real
panels look like they disappeared: after the driver host restarts, Windows renumbers
`DISPLAYxxx` and can briefly report fewer active paths than exist.

`display apply` takes a size from the modes the OS reports
(`WxH`, optional `@Hz`); a made up timing is rejected by the adapter, so nothing is invented.
`--target <id>` (the id from `lkctl targets`) changes that one display and leaves every other
path alone; without it all active paths are set, and the tool says so. It reverts by itself after
`--keep-seconds` (default 10 s) unless a key is pressed first, so a wrong mode cannot leave the
screen unusable. Verified 2026-12-01 on one of LinkLock's own monitors: `apply mode -> 0`,
then `reverting`, `revert -> 0`, real panels untouched throughout. The catch: the mode has to be
present in the all-paths query, which on this machine carries only the modes some display is
showing right now - a size nobody is showing is refused. For our own virtual monitors the way to
change a size is `lkctl set`.

Snapshot file: `%LOCALAPPDATA%\LinkLock\topology.snapshot`.

Verified 2026-12-01 with `display status`: 4 active paths (two LS27D70xE at 3840x2160@60,
PVM-A250 at 1920x1080@60, Beyond TV at 3840x2160@60) and 348 known paths, most of them the
virtual outputs of the existing Parsec adapter, which this project does not touch.

## Virtual monitors (needs the driver installed once)

```
right-click build\install-admin.cmd -> Run as administrator
```

That script is the only elevated step. It stages the package in `C:\Program Files\LinkLock\pkg`,
creates/reuses a self-signed code signing certificate, signs `lkidd.dll`, builds and signs the
catalog with inf2cat + signtool, grants LocalService write access to `HKLM\SOFTWARE\LinkLock`
(the driver stores its desired monitor set there), publishes with `pnputil /add-driver ...
/install`, then creates the device node with `lkctl device add --persist` (lifetime
parent-present, so the adapter is there at every logon without a helper process). It logs every
step to `build\install-admin.log` and ends with its own verification: device status and problem
code, `lkctl ping`, the driver log ring, the OS topology and the recent 101xx system events.
`--TestSigning` is available as a fallback and needs a reboot.

Then, from any normal window:

```
"C:\Program Files\LinkLock\pkg\lkctl.exe" ping
"C:\Program Files\LinkLock\pkg\lkctl.exe" set 1920x1080@60,2560x1440@60
"C:\Program Files\LinkLock\pkg\lkctl.exe" query
"C:\Program Files\LinkLock\pkg\lkctl.exe" clear
"C:\Program Files\LinkLock\pkg\lkctl.exe" targets      # target ids for display apply --target
```

`set` replaces the whole desired list (comma separated), `clear` empties it; both are persisted,
so the driver re-creates exactly those monitors whenever the adapter starts - after a reinstall,
a device-node re-create, and (to be tested) a reboot.
`build\verify-persist.ps1` (run through `build\run-elevated.ps1`) proves that last part: it
removes and re-creates the device node and then shows what the driver rebuilt from the registry.

Uninstall: `build\uninstall-admin.ps1` (device, driver package, certificate, registry).

### The setup program (for a machine that has never seen LinkLock)

```
powershell -NoProfile -ExecutionPolicy Bypass -File build\make-package.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File installer\build-installer.ps1
```

`make-package.ps1` writes the installable package into `dist\driver`: the signed `lkidd.dll`, the
.inf, the `lkidd.cat` made by inf2cat and signed, and `linklock-test.cer`. The signing key is **not** in the
repository: `repo-key\linklock-test.pfx` and its password file are git-ignored. The first run of
`make-package.ps1` on a fresh clone creates a self-signed test certificate of your own there and every
later build reuses it. Keep that `.pfx` private: the installer imports its public half into the
target machine's trusted roots, so whoever holds the key can sign code those machines trust. Only
`repo-key\linklock-test.cer` (the public half the released installers carry) is in the repository. The only trust it ever receives is the trust
`installer\linklock-setup-helpers.ps1` imports on the target machine, into `LocalMachine\Root` and
`LocalMachine\TrustedPublisher`, and the uninstall removes it again. Until that import has happened,
`signtool verify /pa` on `dist\driver\lkidd.cat` fails with "terminated in a root certificate which
is not trusted by the trust provider" - that is the expected answer for a test certificate, not a
broken package.

`build-installer.ps1` runs Inno Setup's `ISCC.exe` over `installer\LinkLock.iss` and writes
`dist\LinkLock-Setup-<version>-<channel>.exe`; the setup itself is not signed. `MyAppVersion` in the
.iss is the release number from `app\version.h` (three parts, `0.1.1` today); the driver package keeps
its own number in `DriverVer` (four parts, `0.1.0.1` today) and moves only when `lkidd.dll` changes.
`lkctl version` prints both, so a stale `C:\Program Files` copy is visible from one command. This ISCC knows no
`VersionVersion`/`VersionCompany` directive, so `AppVersion` only fills `ProductVersion` in the setup's
own version resource - the file version field stays empty and the number has to be read from the file
name, the wizard or the programs inside. Things learned while getting it to compile:

* Inno Setup 6 installs with `winget install --id JRSoftware.InnoSetup --exact`, but on this machine
  that reported success and left no `ISCC.exe` anywhere, not even an uninstall entry. The official
  installer from the project's GitHub release (`innosetup-6_7_3.exe`) works and lands in
  `%LOCALAPPDATA%\Programs\Inno Setup 6`, which `build-installer.ps1` looks in before Program Files.
* The wizard is English and uses Inno Setup's own `Default.isl`; nothing language-related is vendored
  in the repo. An earlier pass shipped `installer\languages\Swedish.isl` for a Swedish wizard - this
  is a general program and not one company's Swedish tool, so that was dropped. The UI text of the
  product, the wizard and the docs are English.
* `LinkLock.iss` stays UTF-8 **with a BOM**. Without the BOM ISCC reads the file as ANSI and every
  non-ASCII character shows up in the wizard as mojibake.
* `[Setup]` has no `VersionProductVersion`/`VersionProductNumber`/`VersionText` in Inno 6 - those
  directives are made up, and ISCC stops on them. `[Tasks]` has no `checked` flag either; tasks are
  ticked unless declared `unchecked`.

The wizard asks for one thing to be read: the license page, from the repo root `LICENSE` (MIT).
`LICENSE`, `README.md` and `CHANGELOG.md` are installed under `{app}\docs` as well. The Start Menu
gets `LinkLock` (the agent), `LinkLock window (read only)` (`lktray.exe --view`), `Read me` and
`Uninstall LinkLock`; the tasks are "start with Windows" (the HKLM Run key, on by default) and a
desktop shortcut (off by default). `installer\run-setup-silent.ps1` runs the built setup silently
through `build\run-elevated.ps1` - useful for an unattended install, and it prints the helper's
status file afterwards. A silent run skips the pages, including the license page, which is why the
license also ships as a file.

The wizard's elevated half is the same `installer\linklock-setup-helpers.ps1` that answers the
uninstall. It does what `build\install-admin.ps1` does - certificate into the machine stores,
`HKLM\SOFTWARE\LinkLock` permissions for LocalService, `pnputil /add-driver ... /install`, device
node, autostart - so both routes leave the machine in the same state. **Status: compiled, never
installed.** Installing replaces the driver package the running mirrors come from, so that round-trip
waits for a live test on the development machine.

### Where a display's place is kept, and why that decides pairing

A LinkLock display pairs with a panel only where the monitor's **stored** desktop position already
equals the panel's rectangle, so changing a pairing means changing the stored position, not calling
`display place` afterwards. Measured 2026-12-02 with `build\probe-slot-position.ps1` (read-only, has
to run elevated because `GraphicsDrivers` denies even reads to a normal window):

```
HKLM\SYSTEM\CurrentControlSet\Control\GraphicsDrivers\Configuration\<names joined with +>\<nn>
    Position.cx, Position.cy            DWORD; negative places are two's complement
    PrimSurfSize.cx, PrimSurfSize.cy    the surface that source drives
HKLM\SYSTEM\CurrentControlSet\Control\GraphicsDrivers\Configuration\<names joined with +>\<nn>\<path nn>
    DwmClipBox.left/top/right/bottom    the clip inside that surface, not a desktop place
```

The `<nn>` children are *sources*, not monitors: a clone pair occupies one source reached by two paths,
which is why six live displays fit in a key with four children. There are no `SM<target-id>` blobs and
no `CM_*` values on this build (that was the Vista-to-Windows-10 layout), and the OS target ids
(`905969920`, `922747137`) appear in no stored value - they are assigned per boot. The stable identity
is the monitor id, buckets `NOEDID_1414_008B_00000000_FFFFFFFF_100` and `_101`, whose `_100`/`_101`
suffix is exactly slot 0 and 1 as `lkctl query` numbers them.

On this desktop the current key reads `child 00 Position=0,0` and `child 01 Position=3840,0` - the two
LinkLock mirrors - then `child 02 Position=1893,4294965136` (the TV at 1893,-2160; 4294965136 is -2160
as a DWORD) and `child 03 Position=7680,1080` (the PVM). Those are the live rectangles, which is why
slots 0 and 1 pair with the two Samsungs while a slot parked on empty desktop pairs with nothing.
Nothing in this project writes there, and a normal window cannot - but the route now favoured for
following a panel does not need that write at all (see open item 6).

## Build

```
powershell -NoProfile -ExecutionPolicy Bypass -File build\build.ps1
```

Needs only the VS 2022 BuildTools MSVC toolset plus the SDK/WDK
(10.0.26100.0, UMDF **2.33**, IddCx 1.10 from `<wdk>\Include\<ver>\um\iddcx\1.10` and the matching
`iddcxstub.lib`). No Visual Studio project files, no WDK build machinery. Logs per run in
`build\logs\`.

The `$umdf` variable in `build.ps1` is not free: the WDK also ships 2.35, but the inbox UMDF
runtime on this build rejects a driver built with it (system log event 10117, "compiled using a
pre-release version of the WDK") and the driver then never runs. 2.33 is the release version this
build accepts; the variable drives the compile define, the include and lib paths and the INF's
`UmdfVersionNumber` in one go.

The `IddCx` calls do not appear in the import table of `lkidd.dll` - that is expected:
`iddcxstub.lib` hands over a call table, which is why the DLL shows no `IddCx` dependency.

The tray agent and its window build on their own, without the WDK:
`powershell -NoProfile -ExecutionPolicy Bypass -File build\build-tray.ps1` (user32, gdi32, shell32,
comctl32, uxtheme, advapi32, dwmapi). Its logo comes from `python build\make_logo.py pixel`, which
writes `assets\linklock-mark-pixel.ico` and `assets\linklock-mark-pixel-dark.ico`, ships them as
`app\linklock.ico` and `app\linklock-dark.ico`, and `app\linklock.rc` compiles those as resources 1
and 2 - light mark and dark mark, the same glyph with the two plates swapped. Re-run the script after
changing the logo, or the build keeps the old one.

The DLL must keep the C runtime as its image entry point and export `FxDriverEntryUm`
separately (`driver\lkidd\lkidd.def`). Linking with `/ENTRY:FxDriverEntryUm` makes the loader
call the driver entry as a `DllMain`, which crashes inside the module before WUDF ever talks
to it - compare `dumpbin /headers` and `/exports` of `C:\Windows\System32\drivers\umdf\UcmCx.dll`.

Same ownership rule on the monitor side: `IddCxMonitorDeparture` destroys the monitor object, so
nothing may call `WdfObjectDelete` on it afterwards. Doing both deletes the monitor context twice
and takes WUDFHost down with heap corruption (c0000374, events 10111/10120) - `lkctl clear` used
to fail with `DeviceIoControl: 1291` because of it.

## Things this machine taught us

* `UAC` is present (the `LUAGS` service runs) but `EnableLUA = 0`, so every member of
  Administrators is elevated by default and there is no consent prompt to click. Nothing here
  can self-elevate: the install has to be started from a window that is already elevated.
* `SetDisplayConfig` refuses a mode the monitor does not list. Only a signal taken from the
  all-paths query is replayed, and paths that are not marked forcible need
  `SDC_ALLOW_CHANGES`.
* In practice `QueryDisplayConfig(QDC_ALL_PATHS)` on this machine returns only the modes some
  display is currently showing (12 mode entries for 348 paths), so it is not a usable per-monitor
  mode list. A real mode list means OPM or `DisplayConfigGetDeviceInfo`, not more querying.
* LocalService cannot write `HKLM\SOFTWARE\LinkLock` out of the box - the install script grants
  it, otherwise the desired monitor set is silently lost at the next start.
* There are two LinkLock test certificates on this machine and only one of them is trusted. The
  stores (`Root`, `TrustedPublisher`, `My`) hold the one the installed driver was signed with
  (hash `3b916370683f0c8e5fb080b7a542498d46f4872f`, valid 2026-12-02 to 2031-12-02). Everything
  `make-package.ps1` writes now is signed by the repository key
  (hash `74502A79D09FDC64813B755736E7050CC103E1F7`, valid to 2036-12-02), which is in no store yet,
  so `Get-AuthenticodeSignature` reports `UnknownError` on `dist\driver\lkidd.dll` and `.cat`.
  `bcdedit /enum {current}` has no `testsigning` entry, so nothing loads from a self-signed
  certificate unless a helper puts it in `Root` and `TrustedPublisher` first - which is exactly what
  `installer\linklock-setup-helpers.ps1` does, and what its uninstall half takes back out.
* `pnputil /enum-drivers` shows the package published as `oem57.inf` (Provider `LinkLock`,
  `12/02/2026 1.0.3.0`, signer `LinkLock Test Certificate`) and the store folder
  `lkidd.inf_amd64_bee19ba8c41df1ae`. A new install therefore has an older package to displace, and
  the helper's `pnputil /delete-driver` step is not a no-op here.
* Native tools (`link.exe`, `dumpbin.exe`, `cdb.exe`, `pnputil`) get no MSYS path translation
  from a bash shell here; pass them `C:/...` forward-slash paths.

## Open items

1. A boot has never been tested with a desired monitor set present (a device-node re-create
   works). See `HANDOFF.md` §5 item 1.
2. Nothing re-creates the device node if a Windows update removes it. `lktray.exe` (the tray agent,
   `app\`) keeps the desired monitor set in place and repairs panels that came back without their
   mirror, but it only runs while somebody is logged in; `lkctl device add --persist` covers the
   driver's own start.
3. `display apply` cannot step a display to a size nothing is currently showing (§Emergency
   repair). Decided for now: use `lkctl set` for our own monitors; leave `apply` for repair of
   real panels.
4. `monitor_enable` (the driver's master switch in the registry) has no `lkctl` command yet; it
   is edited with `reg` today.
5. Cosmetic and self-healing, listed so nobody chases them as bugs:
   `WdfDeviceCreateSymbolicLink 0x800700A1` on a re-start, and one
   `swapchain: SetDevice failed 0x887A0026` per monitor before its swap chain reports running.
6. LinkLock cannot yet follow a panel to a place no mirror slot is stored at (see
   §Where a display's place is kept): `SnapMirror` refuses instead of moving a slot there, because
   moving a slot means writing `Position.cx/cy` under
   `HKLM\SYSTEM\CurrentControlSet\Control\GraphicsDrivers\Configuration`, which neither `lktray.exe`
   (a normal window) nor the driver (LocalService) may write. Measured 2026-12-02: the place does not
   have to be moved at all. A clone pair is *two paths on one source*, so pointing a LinkLock path at
   the panel's existing source id pairs them without touching any source position - nothing can move.
   Planned as `lkctl display pair <panelTarget> <mirrorTarget>`: query the live topology, re-point the
   mirror path's source at the panel's source (panel path first, so it keeps priority),
   `SDC_VALIDATE` first, then apply with `SDC_USE_SUPPLIED|SDC_ALLOW_CHANGES|SDC_SAVE_TO_DATABASE`.
   `SDC_VALIDATE` changes nothing, so the accept/reject answer costs no desktop movement; the apply
   still needs one live round-trip on the development machine (30 s on the TV: pair, read back six rectangles, undo
   with `display off`). Fallbacks if Windows refuses clone-attach for an IddCx target: the elevated
   `lkctl` position verb, or a narrow ACL grant plus a driver-side write before arrival - both write
   system keys outside LinkLock's own and are kept as plan B/plan C.
