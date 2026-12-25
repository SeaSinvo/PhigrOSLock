@echo off
setlocal
if defined VS_VCVARS call "%VS_VCVARS%" >nul 2>&1
if not defined VS_VCVARS if exist "D:\VSBuildTools\VC\Auxiliary\Build\vcvars64.bat" call "D:\VSBuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
where cl >nul 2>&1
if errorlevel 1 ( echo [error] 未找到 MSVC cl.exe，请从 x64 Native Tools 命令行运行，或设置 VS_VCVARS 指向 vcvars64.bat & exit /b 1 )
set "ROOT=%~dp0"
if not exist "%ROOT%build" mkdir "%ROOT%build"
cl /nologo /LD /O2 /W3 /EHsc /utf-8 /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /D_CRT_SECURE_NO_WARNINGS ^
   /Fo"%ROOT%build\\" /Fe"%ROOT%build\PhigrOSCredentialProvider.dll" ^
   "%ROOT%src\PhigrOSCredentialProvider.cpp" ^
   /link /DEF:"%ROOT%src\PhigrOSCredentialProvider.def" ole32.lib shlwapi.lib secur32.lib advapi32.lib user32.lib gdi32.lib
if errorlevel 1 ( echo build failed & exit /b 1 )
echo build ok: %ROOT%build\PhigrOSCredentialProvider.dll
endlocal
