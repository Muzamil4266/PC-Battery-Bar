# BatteryBar

A lightweight battery bar for the Windows 11 taskbar, written in native C++ (Win32 + GDI+). Neon glow design, live percentage, charging animation, and automatic startup at login. The exe is about 300 KB and has no dependencies.

<p align="center">
  <img src="visual%201.png" width="45%" alt="BatteryBar charging">
  <img src="visual%202.png" width="45%" alt="BatteryBar low battery">
</p>

## Features

- Neon battery bar with glow outline, gradient fill, and percentage on the left
- Charging animation, charger icon, and status text (`charging`, `on battery`, `low battery`)
- Fill turns red at 20% or below
- Sits in the left side of the taskbar and stays on top
- Re-raises itself on every app switch and every 0.3 s
- Re-places itself instantly when Explorer restarts or the display changes
- Waits for the taskbar at login before showing (up to 120 s)
- Autostart through two layers: HKCU Run key and a per-user, non-elevated Task Scheduler task (15 s delay)
- Single instance, so the two autostart layers never stack two bars
- DPI aware (100%, 125%, 150% and up)
- Colors can be changed and are saved between sessions
- Logs every error to a file instead of failing silently

## Usage

| Action | Result |
|---|---|
| Left click | Change the color of the current state |
| Right click > Change Colors | Same as left click |
| Right click > Exit Battery Bar | Close the bar for this session. Autostart stays, so it returns at next login |
| Right click > Remove from startup & exit | Remove autostart and close |

Run `BatteryBar.exe` once from a permanent folder (not Downloads or Desktop). It registers itself for startup using its full path, so do not move or rename it afterwards. If you do, run it once from the new location.

## Build

Single source file: `BatteryBar.cpp`.

**MinGW-w64 (WinLibs / MSYS2)**

```
g++ -O2 -s -static -mwindows BatteryBar.cpp -o BatteryBar.exe -lgdiplus -lgdi32 -luser32 -ladvapi32 -lcomdlg32
```

WinLibs can be installed with:

```
winget install BrechtSanders.WinLibs.POSIX.UCRT
```

**MSVC** (x64 Native Tools Command Prompt)

```
cl /nologo /O2 /EHsc /MT BatteryBar.cpp /link /SUBSYSTEM:WINDOWS /OUT:BatteryBar.exe
```

## Logs and troubleshooting

Logs are written to `%LOCALAPPDATA%\BatteryBar\`:

- `battery_bar.log` for normal events and errors (rotates at 200 KB)
- `crash.log` for hard crashes

If the bar is missing:

1. Check Task Manager > Details for `BatteryBar.exe`.
2. Open `battery_bar.log` and read the last lines from the most recent login.

| Log line | Meaning |
|---|---|
| `Starting...` then nothing | It crashed. Check `crash.log` |
| No `Starting` line at login | Autostart did not fire. Check Settings > Apps > Startup and Task Scheduler > BatteryBar |
| `Another instance is already running` | Another copy holds the lock. End all `BatteryBar.exe` in Task Manager and run once |
| `schtasks /Create failed` | An old task is blocking. Delete the old BatteryBar task in Task Scheduler |
| `Windows shows the startup entry as DISABLED` | Turn BatteryBar back on in Settings > Apps > Startup |

Unsigned executables that register for startup can be flagged by Windows Defender. If the exe disappears, check Windows Security > Protection history.

## Settings

Colors are stored in `HKCU\Software\BatteryBar` (`ColorCharging`, `ColorNormal`, `ColorLow`). Delete the key to restore defaults.

## Known limitations

- Placement assumes the taskbar is at the bottom of the primary monitor
- The bar may blink for a moment when switching apps. Windows briefly lifts the taskbar above other topmost windows, and the bar is raised again right after
- Not code signed

## How it works

| Part | Detail |
|---|---|
| Window | Borderless topmost tool window, drawn with double-buffered GDI+ |
| Placement | Finds `Shell_TrayWnd`, aligns to its left edge, vertically centered |
| Keep on top | `SetWindowPos(HWND_TOPMOST)` on a 0.3 s timer plus a `SetWinEventHook` foreground hook |
| Battery | `GetSystemPowerStatus`, polled every 4 s |
| Single instance | Named mutex `Local\BatteryBar_SingleInstance` |
| Autostart | `HKCU\...\Run` plus a Task Scheduler logon task created from XML via `schtasks` |


IN V2 FIXES 

THE PROBLEMS THAT WAS FIXED
There is nothing wrong with Battery Bar. The only problem is that on a random day when the laptop restarts, Battery Bar doesn't appear. Then when I restart again, it appears again. On nearly every restart of the laptop, Battery Bar appears. I usually shut down my laptop every day after work, and when I restart it, Battery Bar appears. But on a random day when I wake up my laptop, Battery Bar doesn't appear, and then I have to restart the laptop one more time—only then does it appear. Then it keeps appearing every day. Then again, on a random day, Battery Bar doesn't appear, and I restart my laptop again, and it appears again.

THE FIXES BY CLAUDE

Made 4 targeted fixes so BatteryBar.exe no longer silently dies or gets blocked during early Windows startup:

Retried Graphics Startup (GdiplusStartup) for 30 Seconds

Before: If BatteryBar launched too early at login before Windows finished loading the graphics stack, GdiplusStartup failed once and immediately exited the app.

Now: It retries once every second for up to 30 seconds (for (int i = 0; gs != Gdiplus::Ok && i < 30; ++i)) before giving up.

Retried Window Creation (CreateWindowExW) for 30 Seconds

Before: If creating the overlay window failed during heavy boot activity, the app immediately exited.

Now: It retries once every second for up to 30 seconds before exiting.

Added a Self-Healing Single-Instance Check (EnsureSingleInstance)

Before: If the HKCU Run instance started first, froze, or died without creating a window, the backup Task Scheduler instance (which runs 15 seconds later) saw the BatteryBar_SingleInstance lock and quietly exited—leaving you with zero bars.

Now: The first instance saves its Process ID (PublishOwnerPid()). If a second instance sees the lock, it waits up to 20 seconds to check if a real, responsive BatteryBarWindow exists (OwnerLooksHealthy()). If not, it forcefully terminates the stuck first process and takes over.

Added Extra Startup Diagnostic Logs

Added LogInfo checkpoints at each boot stage (GDI+ ready, Window created, Bar placed at ..., and Message loop started) so battery_bar.log shows the exact step if anything ever stalls again.

## License

GPL3
