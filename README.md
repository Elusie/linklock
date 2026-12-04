<p align="center">
  <img src="assets/linklock-mark-pixel_128.png" width="96" alt="LinkLock logo">
</p>

<h1 align="center">LinkLock</h1>

<p align="center">
  Keep your windows where they are when a monitor sleeps, switches input or turns off.
</p>

<p align="center">
  <a href="https://github.com/Elusie/linklock/releases/latest/download/LinkLock-Setup.exe"><b>⬇ Download the latest installer</b></a>
  &nbsp;·&nbsp;
  <a href="https://github.com/Elusie/linklock/releases">All releases</a>
  &nbsp;·&nbsp;
  <a href="CHANGELOG.md">Changelog</a>
</p>

---

Many monitors, DisplayPort ones in particular, disappear from Windows when they go to sleep, switch to
another input or are turned off. Windows then removes them from the desktop and shoves every window on
them onto your other screens. When the monitor comes back, Windows tries to put everything back where
it was - but that doesn't always work, and some applications don't take well to being moved and resized
back and forth along the way.

LinkLock fixes that. For each monitor you choose, it adds a **virtual display that mirrors it**. While
the real monitor is there you won't notice a thing; when it drops off, the virtual display holds its
place on the desktop, so your windows stay exactly where they were.

> **Alpha.** LinkLock works on the machine it was developed on but has not been tested widely yet.
> Bug reports are very welcome in [Issues](https://github.com/Elusie/linklock/issues).

## Features

- **Per-monitor LinkLock** - pick which monitors are protected; any number of them, including
  several with the same resolution.
- **Remembers your setup** - each monitor gets its own virtual display with a generated, saved EDID,
  and gets the same one back every time.
- **Keeps the rest of your layout** - when a linked monitor switches off, every other screen stays
  where it was: other mirrors stay intact, and monitors you had switched off stay off.
- **Extra virtual displays** - add up to four standalone virtual displays at the size, refresh rate
  and scaling you choose.
- **Runs quietly** - optional start with Windows, hidden in the notification area, with a tooltip
  that shows how many monitors are linked.
- **Own driver** - a small IddCx indirect display driver; no third-party virtual display software.

## Requirements

- Windows 10 version 2004 (build 19041) or newer, or Windows 11, 64-bit (x86-64)
- Administrator rights to install (the display driver needs them)

## Install

1. Download [`LinkLock-Setup.exe`](https://github.com/Elusie/linklock/releases/latest/download/LinkLock-Setup.exe).
2. Run it. Windows SmartScreen may warn you because the installer isn't code-signed; choose
   **More info → Run anyway**.
3. Finish the wizard. LinkLock opens its window the first time it starts.

**About the driver certificate:** the display driver is signed with a self-signed test certificate.
Setup adds that certificate to the computer's *Trusted Root* and *Trusted Publishers* stores so
Windows will load the driver, and uninstalling removes it again. Only install LinkLock if you are
comfortable with that.

## Using LinkLock

Open LinkLock from the Start Menu or the tray icon.

- **LinkLock page** - one tile per monitor, laid out like your desktop. Select a monitor and click
  **Turn LinkLock on** (or off). **Remove all LinkLock displays** switches it off everywhere.
- **Virtual displays page** - add or remove standalone virtual displays.
- **Start with Windows** - starts LinkLock hidden in the tray when you sign in. Starting it again
  from the Start Menu brings up the running window.

Settings, the pairing memory and the log live in `%LOCALAPPDATA%\LinkLock`.

## Uninstall

**Settings → Apps → Installed apps → LinkLock → Uninstall** (or *Uninstall LinkLock* in the Start
Menu). This removes the program, the driver, the virtual displays and the test certificate.

## Building from source

You need the Visual Studio 2022 Build Tools (MSVC), the Windows SDK and WDK 10.0.26100, and
[Inno Setup 6](https://jrsoftware.org/isinfo.php) for the installer.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File build\build.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File build\build-tray.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File build\make-package.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File installer\build-installer.ps1
```

The first run of `make-package.ps1` creates your own driver signing certificate in `repo-key\`
(git-ignored). Keep that `.pfx` private. The installer lands in `dist\`.

| Folder | What's in it |
|---|---|
| `driver/` | The IddCx / UMDF 2 indirect display driver (`lkidd`) |
| `app/` | The LinkLock window and tray app (`lktray.exe`) |
| `tools/` | `lkctl.exe`, the command-line tool the app uses, plus diagnostics |
| `installer/` | The Inno Setup wizard and its install/uninstall helper |
| `build/` | Build and packaging scripts |
| `docs/` | [Technical notes](docs/TECHNICAL.md): how a LinkLock is made, design and history |

## License

[MIT](LICENSE)
