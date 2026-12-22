@echo off
setlocal
if defined VS_VCVARS call "%VS_VCVARS%" >nul 2>&1
if not defined VS_VCVARS if exist "D:\VSBuildTools\VC\Auxiliary\Build\vcvars64.bat" call "D:\VSBuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
where cl >nul 2>&1
if errorlevel 1 ( echo [error] 未找到 MSVC cl.exe，请从 x64 Native Tools 命令行运行，或设置 VS_VCVARS 指向 vcvars64.bat & exit /b 1 )
set "ROOT=%~dp0"
if not exist "%ROOT%build" mkdir "%ROOT%build"
cl /nologo /O2 /MD /W3 /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS /utf-8 ^
   /Fo"%ROOT%build\\" /Fe"%ROOT%build\phigr_cover.exe" ^
   "%ROOT%phigr_cover.cpp" ^
   /link /SUBSYSTEM:WINDOWS user32.lib gdi32.lib
if errorlevel 1 ( echo build failed & exit /b 1 )
echo build ok: %ROOT%build\phigr_cover.exe
endlocal