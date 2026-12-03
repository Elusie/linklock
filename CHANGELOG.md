# CHANGELOG

Version numbers come from one file, `app\version.h`. The two copies that cannot include it —
`DriverVer` in `driver\lkidd\lkidd.inf` and `MyAppVersion` in `installer\LinkLock.iss` — are bumped
with it every time.

## alpha 0.1.0 — 2026-12-03

The whole application packaged for the first time:
`dist\LinkLock-Setup-0.1.0-alpha.exe`, 2 294 377 bytes,
`sha256 E71DA972093942D918A2A85AB2C2FB0D1693F19D4CBE0F46F156EFB7F750C6FB`.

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
* `DriverVer` → `12/03/2026,0.1.0.0` (the date moves with every driver change: pnputil keeps the
  older package when the number does not).
* The driver protocol version (`LK_VERSION_MAJOR/MINOR` in `driver\include\lk_share.h`, still 1.0) and
  the release version (`LK_RELEASE_*` in `app\version.h`) are now clearly separate names; they used to
  collide.

### Verified in this release

* Pair route accepted by the OS for a real cross-adapter pairing (`--validate` only).
* The new verbs leave the desktop exactly as they found it: `lkctl display panels` byte-identical
  before and after (`md5sum 7d601dfd84030723fa9790f52d55a41c`).
* Read-only window still disables every control that can reach the display set
  (`ui_tool dump`: `Turn LinkLock off` / `Remove all virtual displays` → `enabled=False`).
* The driver package in `dist\driver` (INF `12/03/2026,0.1.0.0`) signs with the repository test
  certificate; `Get-AuthenticodeSignature` reports `UnknownError` until the wizard imports it, which
  is the expected state for a test certificate.

### Not yet verified (the alpha list)

* Install + uninstall round-trip of this setup on a second machine.
* An **apply** of `display pair` on a live panel, and `display on` on a target that is really off.
* Link/unlink and add/remove through the window, `Exit`, and a boot with a wanted monitor set present.
* The dropdown colours of the three comboboxes in dark mode.

### Before this release

Builds numbered themselves `1.0.3.0`; that is still the package installed on this machine
(`pnputil` shows it as `oem57.inf`, `12/02/2026 1.0.3.0`), because replacing a running driver takes
the monitors down mid-install and was not done without the owner present. `dist\LinkLock-Setup-1.0.3.0.exe`
is kept as the previous artifact.
