# CHANGELOG

Version numbers come from one file, `app\version.h`. The two copies that cannot include it —
`DriverVer` in `driver\lkidd\lkidd.inf` and `MyAppVersion` in `installer\LinkLock.iss` — are bumped
with it every time.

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
