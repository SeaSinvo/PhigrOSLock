@echo off
setlocal
if defined VS_VCVARS call "%VS_VCVARS%" >nul 2>&1
if not defined VS_VCVARS if exist "D:\VSBuildTools\VC\Auxiliary\Build\vcvars64.bat" call "D:\VSBuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
where cl >nul 2>&1
if errorlevel 1 ( echo [error] 未找到 MSVC cl.exe，请从 x64 Native Tools 命令行运行，或设置 VS_VCVARS 指向 vcvars64.bat & exit /b 1 )
if not defined CEF_ROOT ( echo [error] 请先设置 CEF_ROOT 指向 CEF 二进制发行版根目录 & exit /b 1 )
if not exist "%CEF_ROOT%\include\cef_app.h" ( echo [error] CEF_ROOT 无效：找不到 include\cef_app.h & exit /b 1 )
if not exist "%CEF_ROOT%\Release\libcef.lib" ( echo [error] CEF_ROOT 无效：找不到 Release\libcef.lib & exit /b 1 )
if not exist "%CEF_ROOT%\obj_wrapper\libcef_dll_wrapper.lib" ( echo [error] 缺少 libcef_dll_wrapper.lib，请先运行 build_wrapper.bat & exit /b 1 )
set "SRC=%~dp0src"
if not exist "%SRC%\build" mkdir "%SRC%\build"
cd /d "%SRC%"
cl /nologo /O2 /MD /EHsc /std:c++20 /W3 /DUNICODE /D_UNICODE /DNOMINMAX /DWIN32 /D_WINDOWS /D_CRT_SECURE_NO_WARNINGS /utf-8 ^
   /I"%CEF_ROOT%" /I"%CEF_ROOT%\include" ^
   /Fo"%SRC%\build\\" /Fe"%SRC%\build\phigr_ui.exe" ^
   "%SRC%\phigr_ui.cpp" ^
   /link /SUBSYSTEM:WINDOWS "%CEF_ROOT%\Release\libcef.lib" "%CEF_ROOT%\obj_wrapper\libcef_dll_wrapper.lib" ^
   user32.lib gdi32.lib ole32.lib oleaut32.lib shell32.lib shlwapi.lib advapi32.lib uuid.lib winmm.lib imm32.lib version.lib dbghelp.lib psapi.lib powrprof.lib ^
   /MANIFEST:EMBED /MANIFESTINPUT:"%SRC%\phigr_ui.manifest" ^
   /NODEFAULTLIB:libcmt.lib
if errorlevel 1 ( echo build failed & exit /b 1 )
echo build ok: %SRC%\build\phigr_ui.exe
endlocal