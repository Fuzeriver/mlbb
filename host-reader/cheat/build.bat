@echo off
setlocal
cd /d "%~dp0"

rem ---- locate Visual Studio 2022 vcvarsall ----
set "VCVARS=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvarsall.bat"
if not exist "%VCVARS%" (
    echo [!] vcvarsall.bat not found at: %VCVARS%
    exit /b 1
)
call "%VCVARS%" x64 >nul
if errorlevel 1 (
    echo [!] vcvars x64 setup failed
    exit /b 1
)

set "MH=..\minhook"
set "MHSRC=%MH%\src"
set "MHINC=%MH%\include"

echo === building mlbb_host.dll (x64 DLL) ===
cl /nologo /LD /MT /O2 /W3 /EHsc /std:c++17 ^
    /I "imgui" /I "imgui\backends" /I "%MHINC%" /I "%MHSRC%" /I "%MHSRC%\hde" ^
    main.cpp ^
    imgui\imgui.cpp imgui\imgui_draw.cpp imgui\imgui_tables.cpp imgui\imgui_widgets.cpp ^
    imgui\backends\imgui_impl_win32.cpp imgui\backends\imgui_impl_dx11.cpp ^
    "%MHSRC%\buffer.c" "%MHSRC%\hde\hde32.c" "%MHSRC%\hde\hde64.c" ^
    "%MHSRC%\hook.c" "%MHSRC%\trampoline.c" ^
    /Fe:mlbb_host.dll ^
    /link d3d11.lib dxgi.lib dwmapi.lib windowscodecs.lib ole32.lib user32.lib gdi32.lib iphlpapi.lib
if errorlevel 1 goto :err

del /q *.obj >nul 2>&1
echo.
echo [OK] Built: mlbb_host.dll
echo [OK] Inject:  ..\injector\injector.exe "%~dp0mlbb_host.dll"
echo        (BlueStacks 5 running with MLBB in a match)
echo [OK] Read:    cheat_log.txt  (next to the DLL)
echo [OK] Keys:    INSERT = menu, END = exit
exit /b 0

:err
del /q *.obj >nul 2>&1
echo [!] Build failed (see compiler errors above).
exit /b 1
