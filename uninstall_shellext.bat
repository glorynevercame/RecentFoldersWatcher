@echo off
setlocal

set "DST_DLL=%LOCALAPPDATA%\RecentFoldersWatcher\RecentFoldersShellExt.dll"
if not exist "%DST_DLL%" (
    echo [INFO] DLL not found at %DST_DLL%
    exit /b 0
)

regsvr32 /u /s "%DST_DLL%"
if errorlevel 1 (
    echo [ERROR] regsvr32 unregister failed with exit code %ERRORLEVEL%.
    exit /b 1
)

echo [OK] Unregistered Shell Namespace Extension from HKCU.
endlocal
