@echo off
setlocal

set "SRC_DIR=%~dp0"
set "SRC_DLL=%SRC_DIR%RecentFoldersShellExt.dll"
if not exist "%SRC_DLL%" (
    set "SRC_DIR=%~dp0build\Release\"
    set "SRC_DLL=%~dp0build\Release\RecentFoldersShellExt.dll"
)
set "SRC_EXE=%SRC_DIR%RecentFoldersWatcher.exe"

if not exist "%SRC_DLL%" (
    echo [ERROR] Built DLL not found next to script or in build\Release\RecentFoldersShellExt.dll.
    echo Run build.bat first or extract all files from the release zip.
    exit /b 1
)

rem Elevated sessions install into Program Files so DllRegisterServer safely registers HKLM too
rem (required for High-Integrity Explorer sessions such as the built-in Administrator account).
set "IS_ADMIN=0"
fltmc >nul 2>&1
if not errorlevel 1 set "IS_ADMIN=1"

if "%IS_ADMIN%"=="1" (
    set "DST_DIR=%ProgramFiles%\RecentFoldersWatcher"
) else (
    set "DST_DIR=%LOCALAPPDATA%\RecentFoldersWatcher"
)
set "DST_DLL=%DST_DIR%\RecentFoldersShellExt.dll"
set "DST_EXE=%DST_DIR%\RecentFoldersWatcher.exe"

if not exist "%DST_DIR%" mkdir "%DST_DIR%"

del /F /Q "%DST_DIR%\RecentFoldersShellExt.dll.old*" >nul 2>&1
del /F /Q "%DST_DIR%\RecentFoldersWatcher.exe.old*" >nul 2>&1

set "UPGRADED=0"
if exist "%DST_DLL%" (
    set "UPGRADED=1"
    call :move_aside "%DST_DLL%"
    if errorlevel 1 (
        echo [ERROR] Could not move existing %DST_DLL% aside.
        exit /b 1
    )
)

copy /Y "%SRC_DLL%" "%DST_DLL%" >nul
if errorlevel 1 (
    echo [ERROR] Could not write %DST_DLL%.
    exit /b 1
)

if exist "%SRC_EXE%" (
    if exist "%DST_EXE%" call :move_aside "%DST_EXE%"
    copy /Y "%SRC_EXE%" "%DST_EXE%" >nul
)

regsvr32 /s "%DST_DLL%"
if errorlevel 1 (
    echo [ERROR] regsvr32 registration failed with exit code %ERRORLEVEL%.
    exit /b 1
)

if "%IS_ADMIN%"=="1" (
    echo [OK] Registered Shell Namespace Extension [HKCU + HKLM]: %DST_DLL%
) else (
    echo [OK] Registered per-user Shell Namespace Extension [HKCU]: %DST_DLL%
)
if exist "%DST_EXE%" echo [OK] Installed watcher executable: %DST_EXE%
if "%UPGRADED%"=="1" (
    echo Restart explorer.exe to load the updated Shell Extension DLL.
) else (
    echo Open a new File Explorer window or restart explorer.exe to see "Recent Folders" on the Navigation Pane.
)
exit /b 0

:move_aside
set "TARGET=%~1"
set "BAK=%TARGET%.old.%RANDOM%%RANDOM%"
move /Y "%TARGET%" "%BAK%" >nul 2>&1
exit /b %ERRORLEVEL%
