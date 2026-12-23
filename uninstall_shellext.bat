@echo off
setlocal

set "PF_DIR=%ProgramFiles%\RecentFoldersWatcher"
set "PF_DLL=%PF_DIR%\RecentFoldersShellExt.dll"
set "LA_DIR=%LOCALAPPDATA%\RecentFoldersWatcher"
set "LA_DLL=%LA_DIR%\RecentFoldersShellExt.dll"

set "TARGET_DLL="
if exist "%PF_DLL%" (
    set "TARGET_DLL=%PF_DLL%"
) else if exist "%LA_DLL%" (
    set "TARGET_DLL=%LA_DLL%"
)

if not defined TARGET_DLL (
    echo [INFO] DLL not found in %PF_DIR% or %LA_DIR%.
    exit /b 0
)

regsvr32 /u /s "%TARGET_DLL%"
if errorlevel 1 (
    echo [ERROR] regsvr32 unregister failed with exit code %ERRORLEVEL%.
    echo If installed in Program Files / HKLM, re-run uninstall_shellext.bat as Administrator.
    exit /b 1
)

del /F /Q "%PF_DIR%\RecentFoldersShellExt.dll.old*" >nul 2>&1
del /F /Q "%PF_DIR%\RecentFoldersWatcher.exe.old*" >nul 2>&1
del /F /Q "%LA_DIR%\RecentFoldersShellExt.dll.old*" >nul 2>&1
del /F /Q "%LA_DIR%\RecentFoldersWatcher.exe.old*" >nul 2>&1

echo [OK] Unregistered Shell Namespace Extension.
endlocal
