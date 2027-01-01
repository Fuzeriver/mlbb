@echo off
setlocal EnableExtensions
title MLBB Host Overlay
cd /d "%~dp0"

rem ---- checks ----
if not exist "cheat\mlbb_host.dll" (
    echo [!] cheat\mlbb_host.dll not found. Build it first: cheat\build.bat
    pause
    exit /b 1
)
if not exist "injector\injector.exe" (
    echo [!] injector\injector.exe not found.
    pause
    exit /b 1
)
tasklist /FI "IMAGENAME eq HD-Player.exe" 2>nul | "%SystemRoot%\System32\findstr.exe" /I "HD-Player.exe" >nul
if errorlevel 1 (
    echo [!] BlueStacks is not running.
    echo     Start BlueStacks 5, start Mobile Legends, then run this file again.
    pause
    exit /b 1
)

rem ---- unique copy so it works again after END without restarting BlueStacks ----
del /q "cheat\mlbb_host_run_*.dll" >nul 2>&1
for /f %%i in ('powershell -NoProfile -Command "Get-Date -Format HHmmss"') do set "STAMP=%%i"
set "DLL=cheat\mlbb_host_run_%STAMP%.dll"
copy /y "cheat\mlbb_host.dll" "%DLL%" >nul
if errorlevel 1 (
    echo [!] Could not copy cheat\mlbb_host.dll
    pause
    exit /b 1
)

echo Injecting %DLL% ...
injector\injector.exe "%CD%\%DLL%"

rem ---- wait for the overlay to start, then show the log ----
ping -n 4 127.0.0.1 >nul
echo.
echo --- cheat_log.txt (last lines) ---
powershell -NoProfile -Command "if (Test-Path 'cheat\cheat_log.txt') { Get-Content 'cheat\cheat_log.txt' -Tail 6 }"
echo.
echo Keys: INSERT = menu, END = close overlay and restore zoom.
pause
exit /b 0
