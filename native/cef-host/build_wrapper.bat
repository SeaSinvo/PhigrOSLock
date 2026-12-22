@echo off
setlocal
if defined VS_VCVARS call "%VS_VCVARS%" >nul 2>&1
if not defined VS_VCVARS if exist "D:\VSBuildTools\VC\Auxiliary\Build\vcvars64.bat" call "D:\VSBuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
where cl >nul 2>&1
if errorlevel 1 ( echo [error] 未找到 MSVC cl.exe & exit /b 1 )
if not defined CEF_ROOT ( echo [error] 请先设置 CEF_ROOT 指向 CEF 二进制发行版根目录 & exit /b 1 )
if not exist "%CEF_ROOT%\libcef_dll" ( echo [error] CEF_ROOT 下缺少 libcef_dll 目录 & exit /b 1 )
if not exist "%CEF_ROOT%\obj_wrapper" mkdir "%CEF_ROOT%\obj_wrapper"
if exist "%CEF_ROOT%\obj_wrapper\sources.txt" del "%CEF_ROOT%\obj_wrapper\sources.txt"
pushd "%CEF_ROOT%\libcef_dll"
for /r %%f in (*.cc) do >> "%CEF_ROOT%\obj_wrapper\sources.txt" echo %%f
popd
cl /nologo /c /MP /O2 /MD /EHsc /std:c++20 /W0 /DUNICODE /D_UNICODE /DNOMINMAX /DWIN32 /D_WINDOWS /DWRAPPING_CEF_SHARED /utf-8 ^
   /I"%CEF_ROOT%" /I"%CEF_ROOT%\include" ^
   /Fo"%CEF_ROOT%\obj_wrapper\\" @"%CEF_ROOT%\obj_wrapper\sources.txt" > "%CEF_ROOT%\obj_wrapper\build.log" 2>&1
if errorlevel 1 ( echo wrapper compile failed - see %CEF_ROOT%\obj_wrapper\build.log & exit /b 1 )
lib /nologo /OUT:"%CEF_ROOT%\obj_wrapper\libcef_dll_wrapper.lib" "%CEF_ROOT%\obj_wrapper\*.obj" >> "%CEF_ROOT%\obj_wrapper\build.log" 2>&1
if errorlevel 1 ( echo wrapper lib failed - see %CEF_ROOT%\obj_wrapper\build.log & exit /b 1 )
echo wrapper ok: %CEF_ROOT%\obj_wrapper\libcef_dll_wrapper.lib
endlocal