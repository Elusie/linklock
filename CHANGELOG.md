# CHANGELOG

Version numbers come from one file, `app\version.h`. The wizard reads that file itself:
`installer\build-installer.ps1` pulls `LK_VERSION_STRING` and `LK_CHANNEL_A` out of it and hands them
to `LinkLock.iss`, so there is no second number to forget (0.1.1 went out with the wizard and the exe
disagreeing precisely because someone had to edit both). The other number, `DriverVer` in
`driver\lkidd\lkidd.inf`, moves only when `lkidd.dll` itself changes: replacing a driver package whose
number HAS moved takes the adapter down once, so an app-only release deliberately ships the driver
package unchanged and `lkctl version` prints both numbers.

## alpha 0.2.10 - a standalone virtual display is described as one

`dist\LinkLock-Setup-0.2.10-alpha.exe`. Driver package unchanged (`DriverVer 12/08/2026,0.2.1.0`):
window only.

Report from a PC that uses LinkLock only for a virtual display: selecting it said it was mirrored with
a real screen, and its name was just "display".

- The details card had one text for every LinkLock display. There are three now: a standalone display
  (linked to nothing, mirrors nothing), one that mirrors a linked monitor, and one keeping the place of
  a linked monitor that is off. The tile says "standalone" or "for a linked monitor".
- When Windows reports no name for a LinkLock display, the window shows LinkLock's own ("LinkLock V1").

## alpha 0.2.9 - a slow GPU no longer takes the driver down, and links follow the monitor

`dist\LinkLock-Setup-0.2.9-alpha.exe`. **New driver package** (`DriverVer 12/08/2026,0.2.1.0`).
Installing it blinks the displays once, as every install does.

Report from the dev desktop, the morning after a GPU swap: the LinkLock displays were gone after a
wake, could not be turned on, and came back by themselves about two minutes later. Afterwards a
display that was being mirrored was shown as off.

- **Why:** the crash dump shows the driver waiting inside `D3D11CreateDevice` while Windows ended it
  for not answering, about six seconds after the wake. Why the GPU was that slow is not known.
- **Driver: the GPU device is created on the swap-chain's own thread.** The calls from Windows return
  at once, however long the GPU takes. If Windows takes the display back meanwhile, the swap-chain is
  handed back and the late device is thrown away. A device that takes 2 s or more is logged. The frame
  loop now also looks for "stop" on every frame.
- **App: a link belongs to the monitor, not to the port.** Links were stored by Windows' target id,
  which is a GPU connector. The app now also remembers each monitor's maker and serial (`[monitors]` in
  `lktray.ini`) and moves the link when that monitor turns up on another port or GPU. If another
  monitor takes the port, the link waits for its own. Monitors without a usable serial, and one
  monitor connected by two cables, still go by connector.
- **App:** links left over from ports of a GPU that is gone are dropped once, at the upgrade.
- **Window:** says when the LinkLock driver is restarting, and that the link is made as soon as it is
  back. A display that is mirrored without being turned on in LinkLock is shown as mirrored, not off.
- **Layout keeper:** does not remember a desktop that is halfway through a change or whose driver is
  down, and tries a refused layout up to three times before accepting Windows' own.

Tested with the driver's swap-chain code and the app's link code compiled against stand-ins (a GPU that
takes 3 s, one that refuses, 3000 racing start/stop rounds; GPU swap, swapped cables, duplicate
serials). The new driver had not run on real hardware when this was released.

## alpha 0.2.8 - the layout keeper: one linked monitor going off no longer scrambles the rest

`dist\LinkLock-Setup-0.2.8-alpha.exe`. Driver package unchanged (`DriverVer 12/03/2026,0.2.0.0`):
app and `lkctl` only.

Report from the dev desktop (both Samsungs linked, a TV above them, a PVM switched off): switching
the left Samsung off left Windows and LinkLock unable to settle on a layout. The right Samsung's
LinkLock pair fell apart, the TV moved, and the PVM came back on. Every clone request after that ran
inside the broken layout and was rejected: `panel t=37120 moved (1848,-2160) -> (-1992,-2160)`,
`no shared source`.

- **Why:** Windows keeps one layout per *set* of connected monitors. Switching a panel off makes a set
  it has never seen (the LinkLock displays carry their own identities), and for an unknown set Windows
  builds a default layout. That default extends every connected monitor, breaks clone pairs and moves
  rectangles. This is also why a monitor you switched off comes back on when another one drops away.
- **New: the layout keeper** (`lkctl display layout ...`, `tools\lk_layout_core.h`). The app remembers
  your settled layout for every set of connected monitors it sees. When the set changes:
  - **A set it remembers** (the panel woke up again): your layout for that set is put back if Windows
    laid it out differently.
  - **Monitors left and each was mirrored by a display that stayed** (a linked panel switched off):
    the layout from before, minus the monitors that left, is applied. Every rectangle and every other
    pair stays as it was, and monitors that were off stay off.
  - **Anything else** (a new monitor, an unlinked one unplugged): Windows' layout stands, and is
    remembered once it has settled.
  Every apply is validated first and saved to Windows' own display database, so the next time the same
  set appears Windows replays it by itself. A layout you set in Settings > Display is remembered once
  nothing has changed for one pass; right after its own apply the keeper puts its layout back (at most
  twice) if Windows re-lays the desktop again. Remembered layouts are kept in
  `%LOCALAPPDATA%\LinkLock\layouts` and cleared at each start (adapter ids only hold for one boot).
- Checked on the dev desktop without switching anything off: `lkctl display layout rehearse <t>`
  (validate only) - Windows accepts the derived layout for either Samsung gone; the TV, which is not
  mirrored, is correctly left to Windows.

## alpha 0.2.7 - licence and README wording

`dist\LinkLock-Setup-0.2.7-alpha.exe`. Driver package unchanged (`DriverVer 12/03/2026,0.2.0.0`): no
change to how LinkLock works.

- Licence holder is now Elusie.
- README: not every monitor drops off the desktop when it sleeps or switches input; DisplayPort ones
  usually do.

## alpha 0.2.6 - a virtual display somebody else switched off stays off

`dist\LinkLock-Setup-0.2.6-alpha.exe`. Driver package unchanged (`DriverVer 12/03/2026,0.2.0.0`): app only.

- **0.2.5's "switch it on again" is gone.** On the second PC it failed all three times
  (`display on ... -> 1`) and, where it works, it fights whoever switched the display off. A standalone
  virtual display that leaves the desktop is now left off; the log records once when it went off and
  when it came back.
- **Why it went off (working theory, to be confirmed):** the display was added *during* a Parsec
  session. Parsec, when the host owner disconnects, puts back the display state it saw when they
  connected - a state in which this display did not exist yet - so the display drops out of the layout.
  Test: add the display with no Parsec session open, then connect and disconnect.

## alpha 0.2.5 - virtual displays stay where you put them

`dist\LinkLock-Setup-0.2.5-alpha.exe`. Driver package unchanged (`DriverVer 12/03/2026,0.2.0.0`): app only.

Report from a second PC, standalone virtual displays (Virtual displays page):

- **A virtual display moved in Settings > Display jumped back.** `TendVirtual` put every standalone
  display back to the right of the panels on every five-second pass whenever it stood anywhere else.
  It now places a display once, when it arrives; after that the position is the user's and is only
  remembered.
- **After a Parsec reconnect the virtual display was "disconnected" in Settings.** The driver log shows
  Windows switching it off (`commit: active=0`) while it stayed on the adapter, and nothing brought it
  back. A wanted display that Windows switched off is now switched on again at its last position
  (`lkctl display on <t> --at x,y`), up to three times in a row so a display that is switched off on
  purpose is not fought over.
- **The window's buttons blinked white every few seconds.** Every engine pass refreshed the open
  window, which re-read the displays and moved every control; the owner-drawn buttons let the class
  erase them to white first. The engine now refreshes the window only when something changed, controls
  are only moved when their place changes, and the buttons no longer erase.

Not changed: a report that the picture looked slightly off in gamma through Parsec. Nothing in the
driver touches colour (it hands Windows' frames on untouched, and the generated EDID declares sRGB and
gamma 2.2); it needs a side-by-side comparison before anything can be said.

## alpha 0.2.4 - every LinkLock display has its own identity, and a smoother window

`dist\LinkLock-Setup-0.2.4-alpha.exe`. Driver package unchanged (`DriverVer 12/03/2026,0.2.0.0`): app only.

Report on 0.2.3: LinkLock turned on for the leftmost Samsung, but Windows mirrored the new LinkLock
display onto the *right* Samsung, and the app never acknowledged any LinkLock. The log and Windows'
display database said why:

- The LinkLock monitor's identity came from its slot number (EDID serial `0x4C4B0000+slot`, serial
  string `LLK-4C00`). Windows keys its saved display arrangements on the monitors' identities, and it
  still had the 0.2.2 test's entry pairing `LLK4C00` with the right Samsung
  (`SAM7692HK2L100033*LLK4C00...` in `GraphicsDrivers\Configuration`). A slot 0 made for the left
  Samsung was the same monitor to Windows, so it arrived already paired with the right one (tagged
  `t=0x0F000100` sharing t=37123's source).
- A display that is already in a clone pair cannot be put in another one: every `display clone` shape
  answered "not buildable here" / 87 / 31, the engine retried with back-off forever, and the window
  said "LinkLock not attached".

Fixed in `app\lktray.cpp`:

- **Each slot carries its own identity** (`MakeIdent`): a fresh EDID serial and serial string
  (`LLxxxxxxxx`) whenever the slot is given to a panel, saved as the 9th field of the `[pairs]` line.
  Memory written by 0.2.2/0.2.3 gets a fresh identity on the first start, so old database entries no
  longer match. A set of identities Windows has never seen arrives extended, the app's clone request
  decides the pair, and Windows saves *that* pairing for the next time.
- **A LinkLock display that Windows pairs with a screen LinkLock is not on for is made again under a
  new identity** (up to three times, then it is taken out until LinkLock is turned on again). A pair
  with another *linked* screen is still adopted as in 0.2.3.

The window (`app\lkui.cpp`) is drawn with Direct2D and DirectWrite instead of GDI: anti-aliased
rounded shapes and text, soft shadows instead of the solid offset slab, a gap between neighbouring
display tiles (their borders used to run into one thick seam), a segmented tab control with a sliding
pill, and hover that fades in and out instead of jumping. The layout is unchanged. GDI stays as the
fallback when Direct2D cannot start. Also fixed: `Mix()` blended the blue channel from the wrong
colour, and the Size / Scaling / Refresh labels are drawn by the page like the rest of the text.

## alpha 0.2.3 - accept the pair Windows makes

`dist\LinkLock-Setup-0.2.3-alpha.exe`. Driver package unchanged (`DriverVer 12/03/2026,0.2.0.0`): app only.

Report on 0.2.2: LinkLock on for both Samsungs, then one monitor's cable pulled - every virtual display
was gone and the remaining screens were rearranged. The log showed the displays had been removed by
LinkLock itself at 13:00:48, before the cable was pulled:

- When LinkLock 2 arrived, Windows paired the two 3840x2160 Samsungs **crosswise** from its display
  database (LinkLock 1 rode the right panel, LinkLock 2 the left). Both panels were mirrored and
  protected.
- The engine only accepted "panel X with its own slot". `lkctl display clone` answered "already shares
  its source: paired" and changed nothing, the check failed, and after three rounds the engine called
  it a refusal and **removed both displays**. With nothing holding the area, the cable pull let Windows
  close the gap and rearrange the desktop.

Fixed in `app\lktray.cpp`:

- **The slot follows the pair** (`AdoptPairs`). When a linked panel is mirrored with another linked
  slot's LinkLock display, the two slots swap owners in `[pairs]`. A slot keeps its mode, size and
  EDID, so nothing is re-created and Windows' saved pairing is left alone.
- **A pairing is never a reason to remove displays.** No clone is attempted for a panel that is
  already mirrored with any LinkLock display, and a slot whose display mirrors some screen is never
  taken out after failed attempts. Only a LinkLock display paired with nothing is removed.

Window (`app\lkui.cpp`):

- The status line named the wrong display ("LinkLock is on for Beyond TV"): it kept a pointer into the
  panel list, which the refresh after the click had replaced. It now keeps a copy of the name and is
  cleared when the set of displays changes.
- The "LinkLock on" card cut its paragraph off at "Right now one is": its buffer was 220 characters.

## alpha 0.2.2 - LinkLocks that stay put, and a tray that behaves

`dist\LinkLock-Setup-0.2.2-alpha.exe`. Driver package unchanged (`DriverVer 12/03/2026,0.2.0.0`): this
is an app + tool release.

Packaging: the installer no longer puts `README.md` or `CHANGELOG.md` into `C:\Program Files\LinkLock\docs`
(only `LICENSE` stays there) and the wizard no longer offers to open a read-me or adds a "Read me"
Start Menu shortcut; an upgrade over an earlier 0.2.x deletes those leftovers. The documents live in
the GitHub repository.

Feedback on 0.2.1: the first Samsung linked, the second did not, and switching a LinkLock off was hit
and miss. The user's `lktray.log` said why, and it was the guard, not the pairing recipe:

- **Mirrors were matched to panels by size.** Both Samsungs run 3840x2160, so "turn LinkLock on" for
  the second one logged "a LinkLock display of 3840x2160 is already kept for it" (the first one's) and
  returned before any display was made or any clone was asked for.
- **A mirror budget re-ranked the panels.** `max_mirrors` and the ranking in `AssignPanels` decided
  which panel got which slot, so switching one panel off could create a display for another, and
  switching the other off removed nothing.
- **Two threads ran the engine with no lock.** The window thread (a click) and the watch thread (every
  5 s) both ran `EnsureMirrors`, and their `lkctl set` calls interleaved.

**New engine** (`app\lktray.cpp`, replacing about 2100 lines of the 0.1 guard: takeover records,
mirror budget, size matching, unpairable-slot heuristics):

- **One engine thread** makes every change to the display set. The window's buttons ask it for a pass
  and wait (the window keeps pumping messages so `WM_DISPLAYCHANGE` broadcasts are not stalled), and a
  display change wakes it at once.
- **Every linked panel owns a slot for good.** `[pairs]` in `%LOCALAPPDATA%\LinkLock\lktray.ini`
  holds panel -> slot with the panel's mode, physical size, name and when it was last linked. The same
  panel gets the same slot - so the same monitor identity, the same EDID and the same Windows
  display-database entry - every time. A new panel takes a free slot, or the one whose panel was
  unlinked longest ago; a linked panel's slot is never taken.
- **Generated, saved EDIDs.** Each slot gets a 128-byte EDID 1.4 written to
  `%LOCALAPPDATA%\LinkLock\edid\slotN.bin`: vendor `LLK`, product `0x4C00+slot`, name `LinkLock N`
  (standalone displays: `LinkLock V1..V4`), the panel's physical size, and the slot's mode as the first
  detailed timing - the one timing the driver's `LkParseMonitorDescription` reads. The file is
  rewritten only when its bytes would change. A slot that does not arrive with its EDID falls back to
  the EDID-less monitor 0.2.1 proved and remembers that (`noEdid`). Modes whose pixel clock does not
  fit an EDID timing (4K above ~100 Hz, 8K) get no EDID.
- **A slot whose mode or EDID has to change is taken out first and made again**: the driver keeps a
  live monitor's identity and only applies a new one to a monitor it creates.
- **Pairing by slot, not by size.** For every linked panel on the desktop whose slot's display does not
  share the panel's source, the engine runs `lkctl display clone`. Three refusals and that slot leaves
  the set until LinkLock is turned on for the panel again, so no unpaired canvas lingers next to the
  panels.
- **Off means off.** "Turn LinkLock off" drops the panel from the wanted set and its display departs;
  the slot and EDID stay remembered for the next time. A panel that is away (asleep, switched off) keeps
  its display - holding its desktop area is the point - but no display is created for a panel that
  is not there.
- **Exit** removes the LinkLock displays and keeps the requests, so the next start brings the same
  LinkLocks back. The tray's "Use LinkLock displays" switch removes or restores them in one pass.

**Tray and startup:**

- **Start with Windows starts the app, hidden.** The installer's "Start LinkLock in the background"
  now writes the per-user Run value `"...\lktray.exe" --background` - the one the window's checkbox
  reads and writes - and deletes 0.2.1's all-users value, which had no switch and could not be seen or
  switched off from the app.
- **The first run opens the window** (no settings file yet), and so does any start without
  `--background` (Start menu, the wizard's "Start LinkLock now", which now runs unelevated).
- **Single instance:** a second start by hand brings the running window to the front; a second logon
  start exits quietly.
- **Tooltip:** the icon now shows one (`NIF_SHOWTIP` was missing with `NOTIFYICON_VERSION_4`), and it
  says what is going on: "LinkLock 0.2.2 - 2 of 2 display(s) linked".
- The wizard no longer ships the developer's `lktray.ini`.

**lkctl:** `set --edid/--name` take full paths (the per-entry store was 64 characters and would have
cut `%LOCALAPPDATA%\...\slotN.bin`); `display edid` clears the extension count of the base block it
hands over and re-checksums.

## alpha 0.2.1 - LinkLocks end to end

`dist\LinkLock-Setup-0.2.1-alpha.exe`, 2,344,803 bytes,
sha256 `9e9ff62b846edfd308ce82534297712475d739acfc541f752eb06d0ce6fb6b48`. Driver package unchanged
(`DriverVer 12/03/2026,0.2.0.0`, same `lkidd.dll` source as 0.2.0).

- **`lkctl display clone` makes the pair that 0.2.0 found** (see README, "How a proper LinkLock is
  made"). Two fixes over the 0.2.0 build that first ran on the desktop: the LinkLock source is resized
  to the panel's size inside the same request (a display without an EDID arrives with a 1080p desktop,
  which made every overlap shape unbuildable), and the result check compares the panels with their
  *gap-closed* places instead of their places before the apply - Windows closes the strip the LinkLock
  display leaves, which is correct, and the first runs rolled back a real pair for it. A panel that is
  still off its place is put back in one more apply while the pair holds. On rejection the verb prints
  which panel moved where, and where the LinkLock display ended up.
- **Setup: the adapter node is re-enumerated after it is created** (`pnputil /scan-devices`), the step
  that brought the adapter up by hand on 2026-12-03.
- **Uninstall leaves nothing behind.** New `lkctl device remove`: the adapter node is parent-present, so
  `pnputil /remove-device` alone only removed it until the next enumeration (it came back driverless,
  problem 28); the uninstall now resets the node's lifetime first. `HKLM\SOFTWARE\LinkLock` is deleted
  with `reg.exe` (PowerShell's `Remove-Item` is refused on this machine). Measured during the full
  removal on 2026-12-04: the driver host still crashes once (10111/10120) when the node is removed
  **with zero monitors**, so uninstall crash #3 is in the driver's own teardown, not in the step order.
- Docs: README gained the pairing recipe; CHANGELOG 0.2.0 corrected (`0x887A0026` is
  `DXGI_ERROR_ACCESS_LOST`); HANDOFF pass 35; TAKEOVER rewritten for the current state.
- Not yet verified: the wizard + tray on a clean machine (this release is the first to be installed that
  way after the 0.2.0 finding), pairing all four panels in one pass, and the panel sleep/unplug test.

## alpha 0.2.0 - ask Windows for the clone pair, and prove it

`dist\LinkLock-Setup-0.2.0-alpha.exe`, 2,342,244 bytes,
sha256 `cd680656df61574bc5dfcfd02ddaacb6d56f6d6f2a741bb70c1fa8da54c2f692`. Driver package
`DriverVer 12/03/2026,0.2.0.0`. **The setup itself has not been run on this machine** (only the driver
package was installed, at 23:53, and `lkctl ping` answered `adapter ready=1`).

**Verified 2026-12-04 00:01 on this machine - the first pair the app ever asked for and got:**

    lkctl set 3840x2160@60 --mirror --slot 0      -> slot 0 arrived, t=256 (1920x1080 desktop, parked at (3840,0))
    lkctl display clone 37125 256
      shape 0 VA overlap + clone group  validate -> 0, apply -> 0
      paired; putting the panels back on their places -> 0
      PAIRED: panel t=37125 shares its source with t=251658496 (0x0f000100); panels unmoved; saved
    lkctl display panels (10 s later)
      t=37125     LS27D70xE at (0,0) source=00017198:3 shared_with=251658496
      t=251658496 linklock  at (0,0) source=00017198:3 shared_with=37125 tagged=tag=0f low=100
      the other three panels exactly on their original rectangles

What made it work: the virtual-mode-aware request, the LinkLock source resized to the panel's size and
put on the panel's rectangle in the same request, and NO `SDC_ALLOW_CHANGES`. Windows then closes the
strip the LinkLock display left (panels to its right move back left - to where they were before it
arrived - but it also shifted the TV above by -3840), so the verb checks panels against their
gap-closed places and puts any stray one back in one more apply while the pair holds. The panel-source
shapes still answer 87 and topology-only answers 31.

- **New `lkctl display clone <panelT> <linklockT> [--validate] [--allow-changes]`** (`tools\lk_clone_core.h`).
  Every earlier pairing request used `SDC_ALLOW_CHANGES` (which lets Windows resolve an overlap by moving
  the *panel*), the non-virtual-mode-aware path layout (no clone-group field at all), and never saved to
  the database - while the only pairs ever seen (12-02, and 12:50 on 12-03) were Windows *restoring* a
  stored arrangement. The verb tries the untried shapes in a safe order (virtual-mode-aware overlap +
  clone group, panel source + clone group, panel source, plain overlap, topology-only), each
  `SDC_VALIDATE` first, applies the first accepted one **with `SDC_SAVE_TO_DATABASE`**, and keeps it only
  if the panel then shares its source with the LinkLock display **and no panel rectangle moved**;
  otherwise it puts the previous configuration back itself. `--allow-changes` adds the shapes that can
  move a panel for a moment (still verified and reverted). Exit 0 paired, 3 no verified pair, 4
  validate-only and something validated, 1 targets not active.
- **The tray asks for the pair.** Where the guard used to drop a panel's request as soon as Windows had
  not paired at arrival, it now runs `display clone` first and only drops the request if that fails.
- **No takeover left in the guard.** The "completing the interrupted takeover" branch still called
  `lkctl display takeover` (switches a live panel off) - against the product rule. It now runs
  `display clone` for the panel and its waiting display.
- **Driver: swap-chain logging + retry.** `0x887A0026` is `DXGI_ERROR_ACCESS_LOST` (an earlier note
  called it not-currently-available): the OS abandons the first swap-chain at arrival and assigns a
  second one. On the RTX 5080 that second one attaches - `swapchain: SetDevice ok` in `driver.log`, the
  first success in this project. The driver now logs the render adapter LUID and the outcome, and
  retries `DXGI_ERROR_NOT_CURRENTLY_AVAILABLE` for ~2 s.
- **`lkctl device ensure` re-enumerates PnP** when the node it created does not answer within 10 s
  (measured: a node created right after the old one was removed sat unconfigured until
  `pnputil /scan-devices`, then answered at once).
- `tools\lk_clone.cpp` / `out\lk_clone.exe`: the same code as a probe (`--dump` prints the
  virtual-mode-aware topology with real clone-group ids).

How to check it on a desktop where moving displays is fine:

    lkctl set 3840x2160@60 --mirror --slot 0          # one LinkLock display, panel-sized
    lk_clone --dump                                    # note its target id (adapter != the GPU's)
    lkctl display clone 37125 <thatId> --validate      # which shapes Windows accepts, nothing applied
    lkctl display clone 37125 <thatId>                 # PAIRED: ... or reverted
    lkctl clear

## alpha 0.1.9 - the machine loads the driver, not the window

`dist\LinkLock-Setup-0.1.9-alpha.exe`, 2,332,969 bytes,
sha256 `1b5b4cceba7a6ada0e950a3325695639f7766d8f0bc97769889bb46481d613f`. Installed on this machine at
20:50 and verified.

- **The adapter is now kept loaded by the machine.** The wizard installs a task
  `LinkLock-Ensure-Adapter` (Run As User: SYSTEM, every minute, `lkctl.exe device ensure`, short path so
  `schtasks` cannot mangle the quoted `C:\Program Files` path). `lkctl device ensure` is idempotent: it
  opens the control interface and does nothing if the adapter answers, and creates the software-device
  node if it does not. Measured after install: `pnputil /remove-device SWD\LKIDD\LKIDD` →
  `adapter ready=1` again within 15 s with no human involved (`Last Result: 0`). Before this, an adapter
  that disappeared - the crash restart limit of 19:56, or simply a reboot - left every button in the
  program doing nothing, with no way for the user to see that the only thing missing was a node.
- `lkctl device add` now answers **5** (not 1) for `SwDeviceCreate` failing with
  `ERROR_ALREADY_EXISTS`, which is the specific state after a crash-restart-limit: the node is gone from
  `pnputil`, gone from `Enum`, and still refused. That is what a reboot clears, and it is now
  distinguishable from a broken package.
- The tray's guard re-asks once a minute when LinkLock is wanted but the desktop holds no LinkLock
  display; `DoSync` calls `device ensure` first and says in the log when the adapter cannot be created
  from an unprivileged process.
- `lkctl display seed` fixed: it matched `NOEDID_1414_008B`, and Windows abbreviates long joined layout
  key names (`NOEDID_1414_00^<MD5>`), so it had found nothing while thirty layouts were there. It now
  matches the abbreviated form, tokenises a copy of the key name (`wcstok` was writing NULs into the path
  it later opened), and falls back to layouts that name the slot without matching today's rectangles.
- Uninstall removes the task before it removes the device node, so the watchdog cannot recreate the node
  in the middle of an uninstall.

What 0.1.9 does NOT fix, measured the same evening:

- A mirror still does not pair with its panel. The seeding theory is disproved: with the slot's saved
  place written to the clicked panel's rectangle (0,0), the arrival did NOT clone onto the panel -
  Windows re-placed it at (-3840,0), the nearest free space, and left it `shared_with=(alone)`.
- `IddCxSwapChainSetDevice` fails with `0x887A0026` for every monitor, so the driver never owns the
  picture it draws (`swapchain: SetDevice failed 0x887A0026`, once per monitor, no success line).
- Uninstalling still crashes `WUDFHost` (events at 20:50:20 and 20:50:33, third reproduction).

## alpha 0.1.8 - the arrival place is written before the display arrives

The click path changed, because the failure was measured rather than guessed (`HANDOFF.md` pass 31b).
One sentence of the theory: **Windows decides where a display arrives**, from the desktop place it has
saved for that monitor under `HKLM\SYSTEM\CurrentControlSet\Control\GraphicsDrivers\Configuration`,
and a mirror that arrives in a rectangle no live panel covers can never be cloned onto one. The user's click at
19:36:20 wrote its own layout key with the LinkLock child at (9600,0) - parked - and died exactly there.

- `lkctl display seed <panelTargetId> <slot> [--dry] [--restore]` (`tools\lk_disp.cpp`): finds every stored
  layout whose non-LinkLock children already match the live panel set, and writes the clicked panel's
  rectangle into the slot's saved place. It names the child it changed and what was there before, and
  records the old values in `%LOCALAPPDATA%\LinkLock\placement-restore.txt`; `--restore` puts them back.
  A layout whose LinkLock entries are stored abbreviated (`^MD5`, no slot tail) and cannot be attributed to
  one slot is skipped out loud instead of guessed at.
- The tray agent calls it for every panel just before it sends the wanted set (`app\lktray.cpp`), and logs
  the outcome when the store refuses: exit 5 means the placement-store permission is missing, exit 3 means
  no stored layout names this panel set.
- The setup wizard gained the step **'placement store permission'**, because that key denies even READS to
  an ordinary account: it grants read and SetValue on that one key and its subkeys to the account running
  the wizard, saves the previous DACL next to the log, and the uninstall step **'put the placement store
  DACL back'** restores it. What the store recorded is never cleared - those places describe the real
  panels too.
- Unchanged: the driver (`LK_DRIVER_VERSION` still 0.1.5.0, `DriverVer` unmoved), so installing 0.1.8 takes
  no adapter down.

Not proven yet: whether a seeded place is enough for Windows to clone-attach the arrival. 0.1.8 is the
build that answers that on a real desktop, and it fails the old way (release, nothing left on the desktop)
if it is not.

## alpha 0.1.7 - packaged and INSTALLED on this machine

Packaged as `dist\LinkLock-Setup-0.1.7-alpha.exe` (2,325,212 bytes,
sha256 `dd42e658a2820562ecc10895320eeeef2a15f505a0220593660efd0c78ca3635`), and installed over 0.1.6 at
19:09-19:28: `{app}` files all FileVersion 0.1.7 alpha, uninstall entry `LinkLock 0.1.7 alpha`, Run value
restored, adapter `SWD\LKIDD\LKIDD` Status Started bound to `oem57.inf`, `lkctl ping` ->
`adapter ready=1 monitors=0`, desktop untouched. The driver package itself is unchanged on purpose
(DriverVer 12/03/2026,0.1.5.0), so the install took no adapter down.

**Open bug seen during that swap, cause not pinned** (see HANDOFF pass 31): `WUDFHost.exe` crashed twice
with heap corruption (`0xc0000374`, WER APPCRASH, System events 10111/10120) at 19:09:41 and 19:09:53,
inside the window in which 0.1.6's own uninstaller was running. Which step did it is NOT established: the
uninstaller writes `C:\ProgramData\LinkLock\setup.log`, and the install 14 seconds later overwrote it.
The shape of the crash matches the one `installer\linklock-setup-helpers.ps1` already documents for
`pnputil /delete-driver /uninstall /force` on a running adapter, and the 0.1.7 helpers take the device down
and wait for the host before that call - so the installed 0.1.6 package (built before that fix) is the
suspect. A 0.1.8 uninstall on this machine is the test; if it crashes again, the driver has to be made
tolerant of its own key and package disappearing, which is a driver pass and needs a DriverVer bump.

### Changed (built into `out\lkctl.exe`)

* **`display panels` can now tell a pair from a park.** The verb runs a second query with
  `QDC_VIRTUAL_MODE_AWARE | QDC_VIRTUAL_REFRESH_RATE_AWARE` purely to read the clone group, and prints two
  new columns: `clone=` (the real `cloneGroupId`; `-` means 0xffff = `DISPLAYCONFIG_PATH_CLONE_GROUP_INVALID`,
  which is what every path on this machine reads) and `tagged=` (`tag=<byte> slot=<hex>` when Windows has
  re-addressed a LinkLock slot as (panel adapter, tag<<24 | 0x100+slot), `-` otherwise). Measured after the
  change: five rows, four panels unmoved, `clone=- tagged=-` everywhere. The first attempt used the
  aware query for the whole verb and **broke the mode and rectangle columns** - with that flag Windows
  renumbers the mode array (15 entries instead of 10 here) - so the primary query stays
  `QDC_ONLY_ACTIVE_PATHS` and only the group number is borrowed. The json line grows `|clone=|tagged=` at
  the end; the tray looks fields up by key, so it is unaffected. `LkQueryTopo` gained a `quiet` argument so
  a refused secondary query cannot write into the tray's json stream.
* **`display collide` now measures both of its shapes.** The verb has two: shape A, where the mirror
  keeps its own surface and only its desktop rectangle moves onto the panel's, and shape B, where the
  mirror's source record is emptied (`sourceInfo.id = 0`, mode index INVALID, `statusFlags = 0`, the path
  left ACTIVE so the OS has to fill the source in). The loop read
  `for (int shape = 0; shape < 2 && (validateOnly || okShape < 0))` - on an apply it stopped at the first
  shape that answered 0, and shape A always answers 0, so **shape B has never been sent by any build**.
  It matters because shape B is the only collide request that does not name a source, and naming a source
  is what every one of the 261 measured pair shapes failed at. The attempt is now its own function,
  `CollideApply(topo, panelIdx, mirrorIdx, px, py, pw, ph, shape, validateOnly)`: both shapes get
  validated and printed on every run, `--validate` reports which ones validate, and an apply names the
  shape before touching the desktop. Smoke test with no LinkLock display up: `lkctl display collide 37125
  256 --validate` -> "t=256 is not in the active set", exit 1, `display panels` identical before/after.

### Changed (the window's own words, `out\lktray.exe`)

* **The details card stopped promising takeover.** Four strings in `app\lkui.cpp` still described the
  0.1.5 mechanism - "it waits outside the panels' area while the screen is awake, and takes this area
  over when the screen sleeps or is unplugged" - which is precisely the behaviour 0.1.6 deleted: holding a
  rectangle by switching a panel's own output off is a failure state, not a LinkLock. They now say what
  this build does: a LinkLock display is mirrored with the screen, one surface, both showing the same
  picture, and that shared surface is what keeps the area and its windows put when the screen sleeps, is
  switched off or loses its cable; a LinkLock display that is paired with nothing gets released instead of
  standing on the desktop. Checked read-only through `out\lktray.exe --view` + `out\ui_tool.exe shot`
  (`build\logs\view-035*.png`): no line clipped, nothing overlapping the buttons under the paragraph.

### Measured this pass (nothing applied; every SetDisplayConfig call carried `SDC_VALIDATE`)

* `SDC_TOPOLOGY_SUPPLIED` (0x10) does not open the pair route either. Five shapes - mirror sharing the
  panel's **source mode index**, both paths on one target mode entry, `cloneGroupId` set to the panel path's
  index (the group-leader reading), the mirror's target mode entry retyped to the panel's, and identical
  target modes with a shared source - each run with the modes supplied and with none supplied, across seven
  flag sets: **65 validations, 87 every time** (`build\logs\pairflags-02.txt`). The desktop's path dump was
  byte-identical before and after.
* **What actually produced a pair at 12:50** (re-read of `build\logs\mech-015r.log`, lines 10-64): one
  single call, four slots, per-slot modes - `lkctl set "0:3840x2160@60,1:3840x2160@60,2:3840x2160@60,3:1920x1080@60"
  --mirror-slots "0,1,2,3"`. Slots 0 and 1 arrived *already paired*: `t=1677721856` at (0,0) sharing
  source `00015ffe:0` with the left Samsung, `t=1711276289` at (3840,0) sharing source `00015ffe:1` with the
  right one. Slot 2 - also 3840x2160 - parked on our own adapter at (9600,0), slot 3 at (13440,0). So the
  pairing was Windows' own arrival-time placement, and two of four slots got it.
* Two more details from the same rows: the paired mirror kept **its own timings** (target 3840x2160,
  total 4400x2250, 60/1, 594 MHz) rather than taking the panel's (total 4000x2222, 59997/1000, 533 MHz), and
  `owner=linklock` printed for the tagged rows - the LinkLock monitor identity follows the target onto the
  panel's adapter, which is why today's `panels` attribution already works for a pair.
* Cost of that batch, so it is on the record: for the ~4 seconds it lasted Windows nudged the Beyond TV
  rectangle (1848,-2160 -> 1893,-2160) and the PVM (7680,1075 -> 7680,1080); the script's clear step at
  12:50:25 put all four rectangles back.

### What is left for 0.1.7

* **First deliberate arrival test run (`build\mech-033.ps1`, owner approved one slot):** one slot requested
  at the desktop's 3840x2160 did **not** pair - it arrived as plain `t=256` on our own adapter and stayed
  `clone=- tagged=- shared_with=(alone)` for the whole 8 s of polling. The four panels ended on exactly the
  rectangles they started from and no LinkLock display was left behind, but Windows relocated six of the
  owner's windows during the four seconds of churn (the before-rectangles are kept in
  `build\logs\mech-033-before-wins.txt`, nothing has been moved back). So a pair needs more than one slot at
  the right mode; the next test is the four-slot batch with the mode mix varied.
* Keying the tray off the pair itself is already true: `MirroredWith` compares `src=` and `srcad=` from
  `display panels --json`, and a paired mirror reports the PANEL's source there; the slot number still
  comes out of a tagged id as `(t & 0xFFFF) - 0x100`. No part of the tray decides a pair from
  `t = 0x100 + slot`.
* `build\mech-035.ps1` is written and **not run**: the four-slot batch again, 8 s of polling for
  `clone=`/`tagged=`/`shared_with=`, then `display collide <panel> <mirror> --validate` against every
  parked slot - the first real measurement of shape B - then `clear`, with display dumps and every window
  rectangle snapshotted before and after, and the agent stopped for the run (and deliberately not
  restarted by the elevated script). Waiting on the owner: about 10 s of churn, the last equivalent moved
  six windows and left all four panels on their own rectangles.
* Pitfall worth knowing when a screenshot is used as proof: `out\lktray.exe` writes its settings **next to
  the exe** when that directory is writable, so the repo copy reads `out\lktray.ini` (`link_all_displays=1`
  from an old dev run) while the installed agent reads `%LOCALAPPDATA%\LinkLock\lktray.ini`
  (`link_all_displays=0`). A view window opened from `out\` therefore shows every panel as "asked for",
  and the same is true of its log, `out\lktray.log`.

## alpha 0.1.6 — 2026-12-03 (built and installed 15:22, NOT packaged, NOT to be shipped until a click makes a pair)

Owner's line on this version: "don't need to ship version 0.1.6 if it doesn't work and is useless".
So 0.1.6 stays out of the wizard and out of `out\pkg` until the one basic thing — click a display,
get a LinkLock mirrored with it, click again, get it gone — measures as working.

### Changed (built into 0.1.6, installed at `C:\Program Files\LinkLock`)

* **The takeover path is gone.** 0.1.5's click ran `lkctl display takeover`, which switches the
  panel's own output off - that is how the user's leftmost Samsung (t=37125) went dark at 14:35:58
  (`after: t=37125 off (its output sleeps), t=256 live at (0,0)`). A LinkLock is a mirror, and a
  mirror that kills the thing it mirrors is not a LinkLock. `SetPanelTaken`/takeover calls were
  removed from the toggle and the guard; `lktray.ini`'s `taken=` records are retired once at startup
  (measured 15:22:36: `0.1.6: 2 takeover record(s) retired; LinkLock is mirror-only from here on`,
  desktop unchanged, records cleared).
* **`taken=` did not survive a restart - and that is why a dark panel stayed dark.** The parser
  accepted `:` only, while `RebuildTakenText` writes `%u:%ld,%ld,%u,%u,%u,%u:%u:%u` - a comma inside
  the rectangle. Every restart dropped the records, so the guard defended a panel's rectangle for one
  session and forgot it in the next. Both separators are accepted now.
* **A parked LinkLock display is refused, not kept, and the click says so.** Measured through the user's
  real window (mouse and keyboard driven by the agent, 15:30:12-15:30:15): tile for t=37123 selected
  (`target id: 37123` in the details column), `Turn LinkLock on` pressed, `desired set [set
  0:3840x2160@60 --mirror-slots 0] -> 0`, the display arrived **parked at (9600,0)**, the app marked
  the slot, dropped the request, released the display and cleared the adapter - `panels` afterwards
  showed the four original physical rectangles and `shared_with=(alone)` everywhere. No dead link, no
  second canvas. That is the safety half of the job; the useful half is still missing.

### What is still broken, and what was measured about it

* The click cannot make a pair yet, and the reason is now identified: **`display pair` names a display
  that does not exist.**  Read the one measured pairing again, the way it is actually recorded
  (`build/logs/mech-015r.log`, 12:50:21): the two slots Windows paired did NOT show up as
  `(our adapter 536b002a, t=256/257)`.  They showed up **on the panel's own adapter**, under a *tagged*
  id — `00015ffe / 1677721856` (= `0x64000100`) riding source `00015ffe:0` on panel t=37125's rectangle,
  and `00015ffe / 1711276289` (= `0x66000101`) riding source `00015ffe:1` on t=37123's rectangle.  The
  unpaired slots stayed `536b002a / 258` and `536b002a / 259`.  A paired LinkLock display is therefore
  addressed as **(panel adapter, (tag << 24) | (0x100 + slot))**, with a tag Windows picks per arrival.
  Every pair attempt ever made supplied `our adapter + 0x100+slot`, or (in the `reattributeTarget`
  shape) `panel adapter + 0x100+slot` — a target the NVIDIA adapter has never had.  87 is the correct
  answer to that request; it is not a Windows limit.  Measured 17:05 (`tools/lk_pairflags.cpp`,
  `build/logs/pairflags-01.txt`): all 348 paths in `QDC_ALL_PATHS` contain **no** target id above
  `0xFFFFFF`, and `0x64000100`/`0x66000100` are absent — the tagged id cannot be addressed before
  Windows creates it, so the request has to make Windows produce that number rather than guess it.
* **The `cloneGroup=` column in the raw-path dumps never showed a clone group.**  Without
  `QDC_VIRTUAL_MODE_AWARE` Windows returns `modeInfoIdx` as one number, and the dump split that number:
  "cloneGroup=1" was the *source-mode index* (proof in the same log — active paths printed 1,3,5,7,9,
  exactly the indices of their own SOURCE mode entries; inactive paths printed 65535 = 0xffffffff).
  Queried with `QDC_ALL_PATHS | QDC_VIRTUAL_MODE_AWARE | QDC_VIRTUAL_REFRESH_RATE_AWARE` the fields come
  apart properly (`srcModeIdx` 1,4,7,10,13 / `tgtModeIdx` 0,3,6,9,12) and every `cloneGroupId` reads
  65535 = `DISPLAYCONFIG_PATH_CLONE_GROUP_INVALID`: no clone exists on this desktop right now.  The
  "shared clone group" line in the 0.1.5 pass was this same artifact; what actually identifies the 12:50
  pairs is **shared source + same rectangle + tagged target id**.  `LkQueryTopo` never passes the
  virtual-aware flag, so no part of the app has ever read a real clone group.
* **Flag space does not move the 87.**  28 validate-only shapes at 17:05: own adapter/id vs tagged id,
  with and without an explicit `cloneGroupId`, times seven flag sets including every flag never used
  here — `SDC_VIRTUAL_MODE_AWARE`, `SDC_VIRTUAL_REFRESH_RATE_AWARE`, `SDC_NO_OPTIMIZATION`,
  `SDC_PATH_PERSIST_IF_REQUIRED`, `SDC_FORCE_MODE_ENUMERATION` — all 87, and the desktop was byte-identical
  before and after the run.  What *does* validate: `SDC_VALIDATE | SDC_TOPOLOGY_CLONE` → **0** (plain and
  with the virtual flag) and `SDC_USE_DATABASE_CURRENT` → **0**.  Windows' clone machinery is reachable;
  `SDC_TOPOLOGY_CLONE` is not something to apply here — it clones the whole set, every display in one
  group, which on this five-display desktop means rearranging the user's panels.  The untried and targeted lever
  is **`SDC_TOPOLOGY_SUPPLIED` (0x10)** on the one-surface-two-paths config: that flag makes the supplied
  config a topology *request*, which is where Windows does its own clone bookkeeping (tagged id,
  re-parenting onto the panel's adapter) instead of demanding we already know a number it has not issued.
* **Giving the slot the panel's own EDID does not create the pair** (mech-017, 15:33:32):
  `display edid 37123 --out ... --name 'LinkLock 1' --slot 0` then
  `set 0:3840x2160@60 --mirror-slots 0 --edid <file>` -> `created=1`, and the row came back
  `t=256 ... at ( 9600, 0) owner=linklock source=59beffcf:0 shared_with=(alone)` while t=37123 stayed
  live at (3840,0). The panel was never touched; the pair never happened. Taken down with
  `build\clear-017.ps1` (four original rectangles restored).
* **The `SourcedPath` lever this pass proposed earlier is dead on this build**: mech-032b (16:47) scanned the whole
  `GraphicsDrivers\Configuration` store and found **0 `SourcedPath` values**, and hand-written `Clone`
  records in `Connectivity` are ignored (mech-029, mech-031: Windows rewrote `Recent`/`eXtend` back to
  extend form within ~1 s of a re-arrival and left the planted `Clone` value alone). The store is
  Windows' output, not an input.

### Verify

    build\mech-017.ps1            # EDID theory: exported EDID + mirror-flag set; parked, so the theory is out
    out\lk_pairflags.exe 37125 256 > build\logs\pairflags-01.txt
                                  # QueryDisplayConfig + SDC_VALIDATE ONLY - it cannot change the desktop.
                                  # Dumps the path list three ways (plain, QDC_ALL_PATHS, and with
                                  # QDC_VIRTUAL_MODE_AWARE so cloneGroupId is real), reports whether the
                                  # tagged pair id exists, tries 28 pair shapes, then re-queries to show
                                  # the desktop is exactly as it was.  Compiled by build\build-probes.ps1
    build\clear-017.ps1           # takes mech-017's display down, clears `unpairable=`/`paired=`, prints panels + AllScreens
    "C:\Program Files\LinkLock\lkctl.exe" display panels    # must show the four t=3712x rows, shared_with=(alone)
    build\stop-agent.ps1 ; build\start-agent.ps1            # the agent that runs is C:\Program Files\LinkLock\lktray.exe (FileVersion 0.1.6 alpha)
    build\build-tray.ps1 ; build\run-elevated.ps1 -File ".\build\deploy-exe.ps1" -Log C:\Users\Public\lk_deploy.log

Driving the window by hand works and is the way to test the UI: `Start-Process 'C:\Program Files\LinkLock\lktray.exe'`
opens the running agent's window (a second instance posts `kOpenUiMsg` and exits), arrow keys walk the
tiles, and the tile centres map from the desktop rectangles - `out\ui_tool.exe press` does NOT reach
the custom-drawn tile controls.


## alpha 0.1.4 — 2026-12-03 (shipped 10:11, documented retroactively in the 0.1.5 pass)

The complaint that started it: "whenever you uninstall and install a new version, we start at 0 - no
displays are linked", plus displays the user had removed coming back a few seconds after the removal button.

* **"Remove all virtual displays" now means it.** It used to run `lkctl clear` and leave the requests
  in place; the guard's next tick rebuilt every removed display from the wanted set - measured
  08:00:35 `clear (mirrors) -> 0` then 08:00:38 `desired set [set 3840x2160@60 --mirror] -> 0`. The
  button now clears `linked`, `no_link`, the virtual displays and the `link_all_displays` default in
  one click, so nothing is rebuilt.
* **A fresh install starts with nothing guarded** (`link_all_displays` absent, `linked` empty) and the
  window says so; an older ini keeps the list it was left with. Guarding a display is one click in
  the window from then on.
* `lkctl clear` measured `-> 0 slot(s)` right after install, with the four physical panels unchanged.

## alpha 0.1.5 — 2026-12-03 (installed 13:30; final tray rebuild 13:55, setup wizard rebuilt 14:18)

The user's demand, restated: click a display, turn LinkLock on, and its LinkLock display ends up ON that
display - never a parked second canvas at (9600,0) or (7680,0); turning it off terminates that display.

### What was measured first (this is the whole design)

* `lkctl display pair <panel> <mirror> --validate` answers **87** for every shape tried, against a
  parked mirror and against a live panel, at any wait time. The 0.1.4 pair-after-attach retry could
  never have worked (lktray.log 11:08:31, build/pair-test2.log).
* **Windows clone-pairs LinkLock monitors by itself at arrival** - shared NVIDIA source id, shared
  clone group, the mirror exactly on the panel's rectangle, desktop bounding box unchanged - but only
  for the mirror slots it has pairing memory for. Measured 12:26-12:50 (mech-015h..r, build/logs/):
  slots 0/1 pair, slots 2/3 park at (9600,0)/(13440,0). Attach order does not matter (mech-015p),
  neither does the mode, and rewriting the stored desktop places under
  `HKLM\...\GraphicsDrivers\Configuration` does not change it (mech-015m/o/q). The memory is keyed
  on the slot's monitor identity; the app cannot train it.
* `lkctl display takeover <panel-target> <mirror-target>` (lk_disp.cpp, client-side SetDisplayConfig:
  the mirror's source moves onto the panel's rectangle and the panel's path is switched off) validates
  and applies cleanly: `takeover keeping the source record -> 0`, `after: t=37121 off (its output
  sleeps), t=256 live at (7680,1080) -> the handoff is clean`. `display release <panel> <mirror>`
  re-detects from the OS database and the panel wakes on its own output.

### Changed

* **One GUI toggle = one measured sequence** (LinkLockPanel): request the mirror at the panel's mode,
  wait for arrival, and if it is not already clone-paired onto a panel, take the panel's rectangle
  over (validate, then apply). Measured end-to-end on the smallest panel (build/logs/mech-015s.log):
  mirror sits at (7680,1075) exactly, AllScreens shows the mirror there with no extra display object,
  the canvas stayed `9600x4315` before and after, and the PVM's output sleeps while LinkLock holds
  its rectangle.
* **LinkLock off terminates the display and wakes the panel** (UnlinkPanel): `display release` first,
  then the exact set without that slot - measured `release ... t=37121 live at (7680,1080)`, then
  `set/clear -> removed=1 count=0`, and the four original rectangles came back exactly
  (PVM (7680,1075), LS27D70xE (3840,0), Beyond TV (1848,-2160), LS27D70xE (0,0)).
* **A parked LinkLock display is released, not kept.** The guard releases any mirror standing at a
  rectangle with no live panel, no ghost rectangle and no takeover record behind it, and remembers
  the slot in `lktray.ini` as `unpairable=` so it is not re-created every tick ("second canvas I did
  not ask for", gone). Clicking LinkLock on a display clears that memory once - the retry is the
  user's, the refusal to keep the canvas is Windows'.
* **A live panel gets a display next to it only when one is genuinely riding it (Windows' own clone,
  kept as found) or the user just clicked it.** The guard no longer attaches a mirror beside a live
  panel by itself - that beside-standing display is precisely the parked canvas this release removes.
  The click is the takeover request, and the takeover needs the display to exist first, so the click
  path attaches, waits, and takes the rectangle over (measured live: `lktray.ini` with `linked=37121`
  and the PVM awake -> agent starts, `0 slot(s)`, four panels untouched, no parked display appears;
  build/logs/agentrule-015c.log).
* The mirror budget only counts pairable slots, and mirror slots are chosen from 0..3 only (virtual
  displays live at 4+ and are never mirror-flagged).
* `app\version.h` is the single stamp again, guard moved to `!= 105`; `LK_DRIVER_VERSION` and the
  `.inf` DriverVer moved to 0.1.5.0 even though `lkidd.dll` itself did not change (the wizard ships
  the same binary; the number moved because the package ships with a changed app contract).

### Known limit, logged rather than papered over

Windows pairs slots 0/1 only on this machine, so "on" for the other two panels goes through takeover:
the LinkLock display takes the rectangle and the panel's own output sleeps until LinkLock is turned
off. The log says exactly which of the three outcomes happened: `already sits on this display`,
`is clone-paired ... but not with the clicked panel`, or `neither paired with a panel nor took over
... it has been released again, nothing extra is left on the desktop`.

## alpha 0.1.3 — not packaged yet (worked on 2026-12-03, 08:30-09:10)

The other half of the button audit: what "on" means for a display, how many displays get it, and
whether the window tells the truth about it. Triggered by the same report as 0.1.2 - a guard the user never
asked for on one screen and no guard on another.

### Changed

* **LinkLock is wanted on every real display; a display is off only if it is on the opt-out list.**
  `lktray.ini` gains `link_all_displays=1` and the per-display opt-outs live in `no_link=<target ids>`.
  Before, `linked=<target ids>` had to name every display, so a fresh install guarded nothing and the
  only way to get a guard was to notice and click. An ini written before the key exists keeps the old
  set and says so: `settings from before 'link_all_displays': keeping ...`.
* **The requests are the mirror budget, not the `max_mirrors` number.** On this machine `max_mirrors=2`
  while four panels are plugged in, which silently left two panels unguarded and forced the app to
  raise the number behind the user's back when they clicked. Now one guarded panel = one LinkLock
  display, `max_mirrors` only ever raises that, and the adapter's four mirror slots cap it - logged once
  as `LinkLock: N displays are guarded, the adapter has M mirror slots - t=... and up get none`, and a
  raise is logged as `LinkLock 37125: raising max_mirrors 2 -> 4`.
* **A version that cannot disagree with itself.** `app\\version.h` carries its number twice - the
  `LK_RELEASE_*` macros for the file resource, and five hand-written text literals for the window title,
  the `lkctl version` output and the wizard. 0.1.3 built saying "0.1.2" for a while for exactly that
  reason. The literals now sit under a compile-time check (`#if (MAJOR*10000 + MINOR*100 + PATCH) != 103`
  -> `#error`), so moving the macros without the text stops the build instead of shipping a release whose
  exe and wizard disagree - which is how 0.1.1 went out.
* **One state per display in the window.** Tile chip, details chip, paragraph and the button all ask
  `LinkLockRequested` (what was asked for). They used to disagree: the chip in the details column asked
  "is a LinkLock display sitting on this rectangle this instant", which is false for every awake guarded
  panel because a waiting display deliberately parks clear of the panels - so clicking "Turn LinkLock
  off" left a card reading "LinkLock on" above a button reading "Turn LinkLock on". Where a display
  happens to be sitting is now one extra sentence - "Right now one is attached to this area." - and the
  details text stopped printing a raw monitor id in prose.

### Verified on this machine, through the window (`out/ui_tool.exe press "LinkLock" ...`)

* "Turn LinkLock off" on LS27D70xE t=37125: `LinkLock for panel t=37125 is now off by request`,
  `desired set [set 3840x2160@60,3840x2160@60,3840x2160@60 --mirror] -> 0`, `no_link=37125` in the ini,
  the 1920x1080 LinkLock display left the desktop, and the status line read "LinkLock off for
  LS27D70xE." The other three guards were untouched.
* "Turn LinkLock on" for the same display: `LinkLock for panel t=37125 is now on again` plus
  `a LinkLock display of 3840x2160 is already kept for it` - it re-joined without re-modelling the set.
* "Remove all virtual displays" and its confirm text ("... LinkLock is also switched off for every
  display, so nothing is rebuilt afterwards; 'Turn LinkLock on' starts one again."):
  `clear (every request and every virtual display) -> 0`, all four LinkLock displays gone,
  `link_all_displays=0`, `no_link=` cleared, and the guard stayed off - it did not rebuild.
* Restoring `link_all_displays=1` and starting the agent: `desired set
  [set 3840x2160@60,3840x2160@60,3840x2160@60,1920x1080@60 --mirror] -> 0` and
  `guard baseline: 4 panel(s) watched`; the four panels kept their positions.

### Not exercised this pass

* The Virtual displays page: "Add one virtual display", "Remove selected display", the scale and size
  lists. Read, not clicked: the Remove button is enabled only when a LinkLock display is selected. The
  page tabs are custom-drawn, not tab controls, and `ui_tool press` only takes Buttons - a synthetic tab
  click has to be aimed at `gTabRect` (page 2 tab is at client x 139-254, y 17-52 at this DPI).
* 0.1.3 has no installer yet. This machine is running `out\lktray.exe`; `C:\Program Files\LinkLock`
  is still 0.1.2, so a logon would start the older agent until the wizard is run again.

### Open after this pass

Windows put two of the four LinkLock displays back as clone pairs on their panels (display paths that
share a panel's source) and parked the other two at (9600,0) and (13440,0). The guarantee holds either
way, but the desktop's bounding box is now 15360 px wide because of the parked ones. Where a waiting
display parks, and whether that box should be trimmed, is still undecided.

### Installed copy (09:10-09:40, same day)

`build\update-pkg-tray.ps1` and `build\install-tray.ps1` copied the programs into
`C:\Program Files\LinkLock\pkg`, which is where the *driver package* lives. The wizard installs
`lktray.exe` and `lkctl.exe` in the install root and points the autostart at
`C:\Program Files\LinkLock\lktray.exe` - so every "installed copy updated" line in those scripts'
output was comparing a file in `pkg` against the build, while the file the Run key executes stayed at
0.1.2. Both scripts now write both directories; `update-pkg-tray` additionally prints what the Run
key points at and the version of that exe, because that is the only number that matters.

What that cost: the 0.1.2 wizard (built 08:27, `dist\LinkLock-Setup-0.1.2-alpha.exe`) finished its
silent run at 09:17 and re-installed the 0.1.2 programs over the install root, then started that
agent. It has no `link_all_displays` key, so it read the old `linked=37121` from
`%LOCALAPPDATA%\LinkLock\lktray.ini`, wanted one mirror, and cleared the rest - which is where the
moving windows came from. Recovered by copying 0.1.3 over the install root, rewriting that settings
file to the 0.1.3 defaults (`link_all_displays=1`, empty `no_link`/`linked`), and restarting it:
`guard baseline: 4 panel(s) watched`.

The desktop then still carried two LinkLock displays at (9600,0) and (13440,0) with no panel under
them. My first reading of them was wrong in two ways, recorded here so the next reader does not repeat
it: `Screen::AllScreens` gives the *scaled* desktop size, so a 3840x2160 panel at 150% reads as
2560x1440 and the wanted set looked impossible when it is exactly right for these panels; and a mirror
that Windows clone-attaches to a panel has no `\\.\DISPLAYnnn` of its own, so the two guards that were
working were invisible to that list while the two useless parked ones were visible. My first
`lkctl set 2:...,3:... --mirror` deleted the working pair and left the clutter. `lkctl display pair
37120 258` and `pair 37121 259` both refused with 87. What removed them: put the two displays in the
agent's opt-out list (`no_link=37120,37121`) first, then `lkctl set 0:3840x2160@60,1:3840x2160@60
--mirror` (`created=0 removed=2 count=2`), then restart the agent - the guard otherwise rebuilds the
excluded mirrors at its next start.

## alpha 0.1.2 — 2026-12-03

The button audit: what every control in the window promises, and what it actually did. From the report
at 08:00 ("Turn LinkLock on stopped working… I ended up with a separate virtual display I did not ask
for and I can't turn off through the app anymore"). `dist\LinkLock-Setup-0.1.2-alpha.exe`,
2 300 626 bytes, `sha256 D2F13977593E29FCF01CDB4336975E22E6A64C1589FF72D8E582491CFF16DB50`.
Driver package unchanged (`DriverVer 12/03/2026,0.1.0.1`).

### Fixed

* **"Remove all virtual displays" removed them for about four seconds.** It cleared the adapter but
  kept the per-display LinkLock requests in `lktray.ini`, so the guard's next pass rebuilt every
  mirror from the wanted set: `clear (mirrors) -> 0` at 08:00:35, `desired set [set 3840x2160@60
  --mirror] -> 0` at 08:00:38. The button now forgets the requests (linked, opted-out and standalone)
  in the same click, and the confirm dialog says so.
* **A pairing that cannot be made left a display standing on its own patch of desktop, forever.**
  Nine attempts in one minute (`pair t=256 onto panel t=37125` / `pair came apart`) with the mirror
  parked at (9600,0) — that was the display the user "did not ask for". Pairing now counts misses per
  panel: after three, LinkLock is switched off for that display and the exact set shrinks, which lets
  the leftover monitor depart.
* **"Remove selected display" did nothing to such a parked display.** It ran `lkctl display off
  <target>`, which only removes the path from the live desktop; the monitor stays on the adapter and
  the guard's exact-set call puts the path back within a second. It now removes the *request* behind
  that mirror (the panel that asked for LinkLock and could not be paired), which is what actually
  releases the monitor.
* **`lkctl display restore` is gone from that button.** It replays a `lkctl display save` snapshot this
  app never takes: without one it fails (`display restore -> 1`) and with one it re-arranges the
  physical panels, the opposite of what "the panels keep their own areas" promises.
* **The mirror that "serves" a panel is now the one already riding its rectangle.** Claiming mirrors by
  size alone let a parked mirror count as serving a panel, so the pass answered "already the wanted
  shape" while a display stood alone on the desktop and nothing was ever rebuilt.

### Changed

* `installer\LinkLock.iss` no longer carries a hand-written version; the build script reads it from
  `app\version.h` (see the header of this file).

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
