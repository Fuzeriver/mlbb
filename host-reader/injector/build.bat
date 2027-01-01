@echo off
setlocal
cd /d "%~dp0"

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

echo === building injector.exe (x64 console) ===
cl /nologo /MT /O2 /W3 injector.cpp /Fe:injector.exe
if errorlevel 1 goto :err

del /q *.obj >nul 2>&1
echo.
echo [OK] Built: injector.exe
echo [OK] Usage: injector.exe ^<full path to dll^>
exit /b 0

:err
del /q *.obj >nul 2>&1
echo [!] Build failed.
exit /b 1
