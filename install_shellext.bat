@echo off
setlocal

set "SRC_DLL=%~dp0RecentFoldersShellExt.dll"
if not exist "%SRC_DLL%" set "SRC_DLL=%~dp0build\Release\RecentFoldersShellExt.dll"
set "DST_DIR=%LOCALAPPDATA%\RecentFoldersWatcher"
set "DST_DLL=%DST_DIR%\RecentFoldersShellExt.dll"

if not exist "%SRC_DLL%" (
    echo [ERROR] Built DLL not found next to script or in build\Release\RecentFoldersShellExt.dll.
    echo Run build.bat first or extract all files from the release zip.
    exit /b 1
)

if not exist "%DST_DIR%" mkdir "%DST_DIR%"

if exist "%DST_DLL%.old" del /F /Q "%DST_DLL%.old" >nul 2>&1
if exist "%DST_DLL%" (
    move /Y "%DST_DLL%" "%DST_DLL%.old" >nul 2>&1
)

copy /Y "%SRC_DLL%" "%DST_DLL%" >nul
if errorlevel 1 (
    echo [ERROR] Could not write %DST_DLL%.
    exit /b 1
)

regsvr32 /s "%DST_DLL%"
if errorlevel 1 (
    echo [ERROR] regsvr32 registration failed with exit code %ERRORLEVEL%.
    exit /b 1
)

echo [OK] Registered per-user Shell Namespace Extension: %DST_DLL%
echo Open a new File Explorer window to see "Recent Folders" on the Navigation Pane.
endlocal
