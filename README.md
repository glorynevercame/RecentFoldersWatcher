# RecentFoldersWatcher

A lightweight native Windows 10 background utility + COM Shell Namespace Extension (`IShellFolder2`) that adds an instant, true **Most Recently Used (MRU)** **`Recent Folders`** tree directly to the File Explorer Navigation Pane—right below **Quick access**, with a native expand/collapse arrow.

Unlike Windows's built-in **Frequent folders** (which uses frequency scoring and delays updates), every folder you open or switch to in File Explorer moves to **#1** immediately.

## Features

- **Native Explorer Navigation Pane integration (`RecentFoldersShellExt.dll`):**
  - Registers a standalone **`Recent Folders`** node below **Quick access** with an expand/collapse arrow (`>` / `v`).
  - Delegates icons, context menus, drag-and-drop, and target navigation (`IShellLinkW`) directly to the real folders so clicking an item jumps the address bar straight to the real path.
  - Uses immutable path-only child PIDLs (`RFW2`) with a snapshot-consistent rank cache so the tree updates cleanly without scrambling or reloading all icons.
  - Reads `history.tsv` strictly read-only inside `explorer.exe`.
- **Lightweight background watcher (`RecentFoldersWatcher.exe`):**
  - Tracks Explorer window navigation and focus changes out-of-process via `IShellWindows` and `SetWinEventHook` (~4–5 MB Private RAM, zero injection into `explorer.exe`).
  - Emits granular Shell notifications (`SHCNE_RMDIR` / `SHCNE_MKDIR`) only for changed entries.
  - Persists MRU history to `%LOCALAPPDATA%\RecentFoldersWatcher\history.tsv` (UTF-8).
  - Runs completely headless (no System Tray icon) with simple CLI controls: `--exit`, `--clear`, `--autostart`, and `--no-autostart`.

## Requirements

- Windows 10 x64 (tested on Windows 10 Pro Build 19045)
- Visual Studio Build Tools / Visual Studio with MSVC x64 C++17 toolset & CMake (tested with VS 2017 Build Tools / Windows SDK `10.0.19041.0`)

## Build & Install

1. **Build Release x64** (`RecentFoldersWatcher.exe` and `RecentFoldersShellExt.dll`):
   ```bat
   build.bat
   ```
2. **Register the Explorer Navigation Pane extension:**
   ```bat
   install_shellext.bat
   ```
   Copies `RecentFoldersShellExt.dll` (and `RecentFoldersWatcher.exe` when present) and registers via `regsvr32 /s`:
   - Standard user: installs to `%LOCALAPPDATA%\RecentFoldersWatcher\` (registers per-user in `HKCU`).
   - Elevated / built-in `Administrator`: installs to `%ProgramFiles%\RecentFoldersWatcher\` (registers in `HKCU` + `HKLM` so High-Integrity File Explorer loads the DLL safely).
   Open a new File Explorer window on first install (or restart `explorer.exe` when upgrading).
3. **Run the background watcher:**
   Launch `RecentFoldersWatcher.exe` from the installed folder printed by `install_shellext.bat` (or `build\Release\RecentFoldersWatcher.exe`). It runs silently in the background with no tray icon. Optional CLI flags:
   - `RecentFoldersWatcher.exe --autostart` / `--no-autostart` — enable/disable Start with Windows (`HKCU\...\Run`).
   - `RecentFoldersWatcher.exe --clear` — clear MRU history immediately.
   - `RecentFoldersWatcher.exe --exit` — stop the running watcher cleanly.

## Uninstall

1. Stop the watcher and remove autostart if enabled:
   ```bat
   RecentFoldersWatcher.exe --exit
   RecentFoldersWatcher.exe --no-autostart
   ```
2. Unregister the Shell Namespace Extension:
   ```bat
   uninstall_shellext.bat
   ```
3. Restart `explorer.exe` and optionally delete `%LOCALAPPDATA%\RecentFoldersWatcher\`.

## Configuration

Edit `%LOCALAPPDATA%\RecentFoldersWatcher\config.ini` (created automatically on first run; restart the watcher after editing):

```ini
max_entries=25
poll_interval_ms=350
exclude_prefixes=
```

- `max_entries`: Maximum number of recent folders kept (`1`–`100`, default `25`).
- `poll_interval_ms`: Fallback `IShellWindows` poll interval in milliseconds (`100`–`5000`, default `350`).
- `exclude_prefixes`: Semicolon-separated folder prefixes to ignore (e.g., `C:\Temp;D:\Cache`).
