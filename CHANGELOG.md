# CHANGELOG

Version numbers come from one file, `app\version.h`. The copy that cannot include it and moves with
the release is `MyAppVersion` in `installer\LinkLock.iss`. The other one, `DriverVer` in
`driver\lkidd\lkidd.inf`, moves only when `lkidd.dll` itself changes: replacing a driver package whose
number HAS moved takes the adapter down once, so an app-only release deliberately ships the driver
package unchanged and `lkctl version` prints both numbers.

## alpha 0.1.1 — 2026-12-03

The whole release is the "Virtual displays" page and the opt-out, from the feedback on 2026-12-03
07:05 and 07:25. `dist\LinkLock-Setup-0.1.1-alpha.exe`, 2 298 037 bytes,
`sha256 28E9B9E4EEC8FD60BEFC7E334DCC8E60299387F26B49EDBD6A3F90A3F4178CC5`.
The driver package stayed at `DriverVer 12/03/2026,0.1.0.1`: `lkidd.dll` did not change.

### Fixed

* **Turning LinkLock off on a monitor held.** The guard in the agent rebuilt the mirrors it had just
  been asked to drop, so the displays came back on their own. Nothing is created any more unless the
  display is turned on: with nothing linked and no standalone displays wanted the agent now clears the
  adapter (`lktray.log`: `nothing linked and no standalone displays wanted -> clearing the adapter (0)`)
  and the driver answers `SET from agent (0 monitors)` / `removed=2 now=0`. Measured on the working
  desktop: 0 slots, and still 0 slots 20 s later, with the per-display LinkLock switch disabled on
  every tile because there is nothing to switch off.
* **The dropdown lists were white in a dark window.** Their rows come through `WM_DRAWITEM`
  (`ODT_COMBOBOX`) and are filled and written from the palette; `WM_CTLCOLORLISTBOX` colours the strip
  behind them. Screenshot after: dark rows, light text, the selected row in the accent colour.
* **The list text was unreadable — read as "Chinese".** `CBS_HASSTRINGS` was missing next to
  `CBS_OWNERDRAWFIXED`, so the combo kept each row as an application value and `CB_GETLBTEXT` answered
  with nonsense. `out\combo_probe.exe` now runs the same recipe and prints
  `drawitem id=1 n=11 text='2560 x 1440'`.
* **Scaling and Refresh did not open at all.** A `CBS_DROPDOWNLIST` only shows a list if its window is
  taller than its own field; these were sized to the field, so the list opened and closed on the same
  click. The layout now gives each box `field + rows x rowH`, and the row height (28 logical, index 0,
  which is what `CBS_OWNERDRAWFIXED` uses for every row) moves with the DPI of the monitor the window
  is on. Measured: Size list opened at `225x170`, `cloaked=0`, on the same monitor as the window.
* **Combobox rows were 20 px** (the class default) while everything else on the page is 28-30.

### Removed

* The tooltip text that told the reader the "agent" would not re-add a display. There is no tooltip
  machinery in the window at all now, and no user-facing sentence refers to a background agent.
* The "How many" text box. A display is added one at a time and the button says
  `Add one virtual display`.

### Tooling

`tools\ui_tool.cs` (`out\ui_tool.exe`) gained `popups [class]` (every open combobox list window, its
rectangle and whether DWM has it on a monitor — the list is a separate `ComboLBox` and PrintWindow of
the parent never shows it), `expand <title> <control> <class> [close]`, a class filter on `press`
(a combobox and the label in front of it answer to the same UIA name) and `shot hwnd=N`.

## alpha 0.1.0 — 2026-12-03

The whole application packaged for the first time:
`dist\LinkLock-Setup-0.1.0-alpha.exe`, 2 298 166 bytes,
`sha256 05512642F06EE1C4487BDDBCD6A1D4D74CEAA19E3D98B68D60A692CF441FE955`.

**Why "alpha".** The driver, the command-line tool and the window are built and verified on this
machine. What has never been done on a machine other than the one that built it is the install and
uninstall round-trip and the link/unlink round-trips driven through the window. That is the difference
between this label and beta, and the wizard itself says so on its info page before anyone clicks
Install.

### Added

* `lkctl display pair <panelTargetId> <mirrorTargetId> [--validate]` — gives a panel a LinkLock
  display by pointing the LinkLock path at the surface that panel is already driven from
  (clone-attach). No desktop rectangle is read or moved, so nothing can drag the windows of a working
  panel, which is what `display place` does when a mirror stands on empty desktop. Windows accepts
  this pairing here (`SDC_VALIDATE` → 0, measured 2026-12-03); `--validate` answers without applying.
* `lkctl display on <targetId> [--validate] [--foreign]` — puts one display back into the active set
  after `display off`, taking the mode from what the OS says the target prefers, instead of the old
  recovery (`display fix`) that takes the whole topology down and back up.
* `lkctl version` — product version, release level, build stamp, the INF and wizard numbers it has to
  agree with, and what the machine answers.
* The guard now pairs through `display pair` when `display place` would have moved a physical panel
  (`SnapMirror` reports whether it moved anything; `PairPanel` is the fallback). This closes the gap
  where a panel with no LinkLock display at its rectangle could not be given one at all.
* The release states its version: `0.1.0 alpha` in the window title and beside the wordmark, in the
  tray menu, in the file resources of `lktray.exe` and `lkctl.exe`, and in the wizard
  (Add/Remove Programs shows `LinkLock 0.1.0 alpha`).

### Changed

* Version numbering 1.0.3.0 → **0.1.0 alpha**, from one header (`app\version.h`); the installer file
  name carries the channel (`LinkLock-Setup-0.1.0-alpha.exe`).
* `DriverVer` → `12/03/2026,0.1.0.1` (the date moves with every driver change: pnputil keeps the
  older package when the number does not). The fourth field is the driver rebuild counter, now written
  down in `app\version.h`.
* The wizard is English-only and shows an open-source licence page (`LICENSE`, MIT) instead of a
  read-me page; the vendored Swedish `.isl` is gone. The product is not tied to any one company.
* The driver protocol version (`LK_VERSION_MAJOR/MINOR` in `driver\include\lk_share.h`, still 1.0) and
  the release version (`LK_RELEASE_*` in `app\version.h`) are now clearly separate names; they used to
  collide.

### Fixed

* **WUDFHost died at every device teardown** (heap corruption `c0000374`, System events 10111/10120,
  39 WER reports on this machine between 12/01 and 12/03). `~IndirectDeviceContext` called
  `IddCxMonitorDeparture` for every slot; at device teardown WDF has already destroyed those monitor
  objects with the adapter, so the call worked on dead handles. The destructor now only clears the
  table (`driver\lkidd\lkidd.cpp`). Removing the device node with two live monitors afterwards produced
  no crash event and no WER report.
* The install half of the setup helper replaced the driver package while the adapter was still running;
  it now stops the agent and takes the device down first, the way the uninstall half already did, and
  gives the host 10 s to shut down. (A module scan that looks like the right wait condition does not
  work: `Get-Process WUDFHost | Where Modules ...` comes back empty even elevated.)
* `lkctl version` printed `DriverVer ,0.1.0.0` - a stray comma in its own format string.
* `installer\run-setup-silent.ps1` passed `/DIR=C:\Program Files\LinkLock` as one unquoted token, so
  Inno split it at the space and installed into `C:\Program`. It no longer passes `/DIR` at all and
  uses the wizard default `{autopf}\LinkLock`; it also finds the uninstall entry by DisplayName
  (Inno's key is `{AppId}_is1`) and re-creates `C:\ProgramData\LinkLock` after the uninstaller's
  `[UninstallDelete]` has removed it, otherwise setup aborts with exit code 1 because its `/LOG`
  directory is missing.

### Known issue

* Swapping the driver package while the adapter is live still takes WUDFHost down once per swap: a
  pair of System events 10111/10120 and one WER `AppCrash_WUDFHost.exe_2bb2c5658d7045eefda6d9fe34ada0ac1265f12_*`
  report, exception `c0000374` (heap corruption), faulting module reported as `StackHash_2a15`. Windows
  restarts the adapter within seconds and the mirrors come back on their own, so the visible effect is a
  one-second flicker during install/upgrade. A single removal of the device node is clean since 0.1.0.1;
  the remaining crash is in the package-swap path. Next diagnostic step: run the driver under a debug
  host with page heap on (`wdfcmd.exe appverify` / `UMDF_HOST` debugging) and reproduce with
  `pnputil /delete-driver oemNN.inf /uninstall`, watching for a double free of the swap-chain or
  monitor context.

### Verified in this release

* Pair route accepted by the OS for a real cross-adapter pairing (`--validate` only).
* The new verbs leave the desktop exactly as they found it: `lkctl display panels` byte-identical
  before and after (`md5sum 7d601dfd84030723fa9790f52d55a41c`).
* Read-only window still disables every control that can reach the display set
  (`ui_tool dump`: `Turn LinkLock off` / `Remove all virtual displays` → `enabled=False`).
* Installed and uninstalled **on this machine**: `C:\Program Files\LinkLock` with the four Start Menu
  shortcuts, `HKLM ...\Run\LinkLock` autostart, `LinkLock 0.1.0 alpha` in Add/Remove Programs, driver
  `oem57.inf` at `12/03/2026 0.1.0.1`, device `SWD\LKIDD\LKIDD` status OK, and both mirrors back on
  their panels after the agent started. Three install/uninstall round-trips this release.
* The driver package in `dist\driver` (INF `12/03/2026,0.1.0.1`) signs with the repository test
  certificate; `Get-AuthenticodeSignature` reports `UnknownError` until the wizard imports it, which
  is the expected state for a test certificate.

### Not yet verified (the alpha list)

* Install + uninstall round-trip of this setup on a second machine.
* An **apply** of `display pair` on a live panel, and `display on` on a target that is really off.
* Link/unlink and add/remove through the window, `Exit`, and a boot with a wanted monitor set present.
* The dropdown colours of the three comboboxes in dark mode.

### Before this release

Builds up to 2026-12-02 numbered themselves `1.0.3.0`, and that package stayed the one installed on this
machine until this release replaced it. `dist\LinkLock-Setup-1.0.3.0.exe` is kept as the previous
artifact.
