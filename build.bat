@echo off
setlocal enabledelayedexpansion
cd /d "%~dp0"

if not exist "third_party\webview2\WebView2LoaderStatic.lib" (
    powershell -NoProfile -ExecutionPolicy Bypass -File "scripts\fetch_deps.ps1"
    if !errorlevel! neq 0 exit /b !errorlevel!
)

if not defined VSCMD_VER (
    for %%P in (
        "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat"
        "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat"
        "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
        "C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
        "C:\Program Files (x86)\Microsoft Visual Studio\2019\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
        "C:\Program Files (x86)\Microsoft Visual Studio\2019\Community\VC\Auxiliary\Build\vcvars64.bat"
    ) do (
        if exist %%P (
            call %%P >nul
            goto :vc_ready
        )
    )
    echo [ERROR] Could not find Visual Studio x64 Build Tools ^(vcvars64.bat^).
    exit /b 1
)
:vc_ready

if not exist build mkdir build
if not exist build\loader mkdir build\loader
if not exist build\tests mkdir build\tests

echo [1/5] Compiling Universal Plugin Loader (build\dbghelp.dll)...
cl /nologo /utf-8 /std:c++17 /O2 /MT /EHsc /W3 /D_CRT_SECURE_NO_WARNINGS /DNOMINMAX /LD ^
   /Fo:build\loader\ /Fe:build\dbghelp.dll ^
   src\loader\dbghelp_proxy.cpp ^
   /link /DEF:src\loader\dbghelp.def
if !errorlevel! neq 0 exit /b !errorlevel!

echo [2/5] Compiling resources.rc (embedding UI, icon, and dbghelp.dll)...
rc /nologo /fo build\resources.res src\ui\resources.rc
if !errorlevel! neq 0 exit /b !errorlevel!

echo [3/5] Compiling miniz.c...
cl /nologo /O2 /MT /c /D_CRT_SECURE_NO_WARNINGS /Fo:build\miniz.obj third_party\miniz\miniz.c
if !errorlevel! neq 0 exit /b !errorlevel!

echo [4/5] Compiling GTMF-Mod-Manager.exe (static WebView2, zero DLL dependencies)...
cl /nologo /utf-8 /std:c++17 /O2 /MT /EHsc /W3 /D_CRT_SECURE_NO_WARNINGS /DNOMINMAX ^
   /Ithird_party /Ithird_party\webview2 ^
   /Fo:build\ /Fe:build\GTMF-Mod-Manager.exe ^
   src\core\azcf.cpp ^
   src\core\azcf_merge.cpp ^
   src\core\azp3.cpp ^
   src\core\process_guard.cpp ^
   src\core\steam_detect.cpp ^
   src\core\updater.cpp ^
   src\core\crash_reporter.cpp ^
   src\core\ini_config.cpp ^
   src\core\mod_manager.cpp ^
   src\ui\main.cpp ^
   build\miniz.obj ^
   build\resources.res ^
   third_party\webview2\WebView2LoaderStatic.lib ^
   /link /SUBSYSTEM:WINDOWS user32.lib gdi32.lib ole32.lib shell32.lib advapi32.lib dwmapi.lib shlwapi.lib version.lib winhttp.lib bcrypt.lib
if !errorlevel! neq 0 exit /b !errorlevel!

echo [5/5] Compiling and running C++ test suite + live plugin loader test...
cl /nologo /utf-8 /std:c++17 /O2 /MT /EHsc /W3 /D_CRT_SECURE_NO_WARNINGS /DNOMINMAX /LD ^
   /Fo:build\tests\ /Fe:build\tests\dummy_plugin.dll ^
   tests\dummy_plugin.cpp
if !errorlevel! neq 0 exit /b !errorlevel!

cl /nologo /utf-8 /std:c++17 /O2 /MT /EHsc /W3 /D_CRT_SECURE_NO_WARNINGS /DNOMINMAX ^
   /Ithird_party ^
   /Fo:build\tests\ /Fe:build\test_native.exe ^
   tests\test_native.cpp ^
   build\azcf.obj ^
   build\azcf_merge.obj ^
   build\azp3.obj ^
   build\process_guard.obj ^
   build\steam_detect.obj ^
   build\updater.obj ^
   build\crash_reporter.obj ^
   build\ini_config.obj ^
   build\mod_manager.obj ^
   build\miniz.obj ^
   /link /SUBSYSTEM:CONSOLE advapi32.lib shell32.lib ole32.lib winhttp.lib bcrypt.lib
if !errorlevel! neq 0 exit /b !errorlevel!

build\test_native.exe
if !errorlevel! neq 0 exit /b !errorlevel!

echo.
echo [OK] Built build\GTMF-Mod-Manager.exe cleanly and all native tests passed!
