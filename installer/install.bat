@echo off
setlocal EnableExtensions EnableDelayedExpansion
title PhigrOSLock 安装程序
cd /d "%~dp0"

fltmc >nul 2>&1
if errorlevel 1 (
  echo 需要管理员权限，正在请求提升...
  powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
  exit /b
)

set "BASE=%~dp0"
if "%BASE:~-1%"=="\" set "BASE=%BASE:~0,-1%"
if not exist "%BASE%\cp_probe\PhigrOSCredentialProvider.dll" (
  echo [错误] 找不到程序文件 cp_probe\PhigrOSCredentialProvider.dll。
  echo 请先把压缩包完整解压到同一个文件夹，再双击本目录的 install.bat，不要只复制单个文件。
  pause
  exit /b 1
)
if not exist "%BASE%\cef\phigr_ui.exe" (
  echo [错误] 找不到程序文件 cef\phigr_ui.exe，请确认压缩包已完整解压。
  pause
  exit /b 1
)
if not exist "%BASE%\merged_ui\index.html" (
  echo [错误] 找不到界面文件 merged_ui\index.html，请确认压缩包已完整解压。
  pause
  exit /b 1
)

echo ==========================================
echo   PhigrOSLock 自定义登录界面 - 安装
echo   作者b站SeaSinvo
echo   安装位置: %BASE%
echo ==========================================
echo [1/6] 正在关闭旧版本程序...
sc stop PhigrOSGuard >nul 2>&1
ping -n 2 127.0.0.1 >nul
taskkill /IM phigr_ui.exe /F >nul 2>&1
taskkill /IM phigr_cover.exe /F >nul 2>&1
taskkill /IM phigr_guard.exe /F >nul 2>&1
ping -n 2 127.0.0.1 >nul

echo [2/6] 正在启用自定义登录界面...
set "CLSID={B7A3E1C2-9D4F-4E6A-A1B2-3C4D5E6F7081}"
set "CPDLL=%BASE%\cp_probe\PhigrOSCredentialProvider.dll"
reg add "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Authentication\Credential Providers\%CLSID%" /ve /t REG_SZ /d "PhigrOS Credential Provider" /f >nul
reg add "HKLM\SOFTWARE\Classes\CLSID\%CLSID%" /ve /t REG_SZ /d "PhigrOSCredentialProvider" /f >nul
reg add "HKLM\SOFTWARE\Classes\CLSID\%CLSID%\InprocServer32" /ve /t REG_SZ /d "%CPDLL%" /f >nul
reg add "HKLM\SOFTWARE\Classes\CLSID\%CLSID%\InprocServer32" /v ThreadingModel /t REG_SZ /d "Apartment" /f >nul
reg add "HKLM\SOFTWARE\PhigrOSLock" /v InstallDir /t REG_SZ /d "%BASE%" /f >nul

echo [3/6] 正在关闭 Windows 自带的锁屏画面...
reg add "HKLM\SOFTWARE\Policies\Microsoft\Windows\Personalization" /v NoLockScreen /t REG_DWORD /d 1 /f >nul

echo [4/6] 正在确认系统桌面能正常启动...
reg add "HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon" /v Shell /t REG_SZ /d "explorer.exe" /f >nul
reg delete "HKCU\Software\Microsoft\Windows NT\CurrentVersion\Winlogon" /v Shell /f >nul 2>&1

echo [5/6] 正在配置开机启动保护...
set "GUARD=%BASE%\cef\phigr_guard.exe"
schtasks /Delete /TN "PhigrOSGuard" /F >nul 2>&1
sc stop PhigrOSGuard >nul 2>&1
sc delete PhigrOSGuard >nul 2>&1
ping -n 2 127.0.0.1 >nul
sc create PhigrOSGuard binPath= "\"%GUARD%\" --service" start= auto DisplayName= "PhigrOSLock 登录保护" group= "Event Log" >nul
if errorlevel 1 (
  echo [警告] 标准方式配置失败，正在尝试备用方式...
  schtasks /Create /TN "PhigrOSGuard" /TR "\"%GUARD%\"" /SC ONSTART /RU SYSTEM /RL HIGHEST /F >nul
  schtasks /Run /TN "PhigrOSGuard" >nul 2>&1
) else (
  sc description PhigrOSGuard "PhigrOSLock 开机登录保护" >nul 2>&1
  sc start PhigrOSGuard >nul 2>&1
)

echo [6/6] 正在检查安装结果...
set "OK=1"
if not exist "%BASE%\cp_probe\PhigrOSCredentialProvider.dll" set OK=0
if not exist "%BASE%\cp_probe\probe.on" set OK=0
if not exist "%BASE%\cef\phigr_ui.exe" set OK=0
if not exist "%BASE%\cef\phigr_guard.exe" set OK=0
if not exist "%BASE%\cef\libcef.dll" set OK=0
if not exist "%BASE%\merged_ui\index.html" set OK=0
reg query "HKLM\SOFTWARE\Classes\CLSID\%CLSID%\InprocServer32" >nul 2>&1
if errorlevel 1 set OK=0
if "%OK%"=="0" (
  echo [错误] 安装检查未通过，请检查程序文件是否完整，或确认安全软件没有拦截。
  pause
  exit /b 1
)

echo.
echo ==========================================
echo   安装完成！安装位置：%BASE%
echo   - 现在按 Win+L 即可看到新的登录界面，密码仍是原 Windows 密码
echo   - 重启电脑后也会自动生效
echo   - 请不要移动或删除本文件夹；需要恢复原生界面时，双击同目录的 uninstall.bat
echo   - uninstall.bat 只还原登录设置，不会删除本文件夹里的程序文件
echo   - 默认使用 Windows 密码登录；如需使用 PIN 解锁，
echo     请编辑本目录 config.ini，把 login.pinMode=off 改为 login.pinMode=on
echo   - 若在 PIN 模式下连续多次输错密码被系统暂时锁定，请按 Esc 退出到 Windows 原生登录界面，
echo     在原生界面解锁即可
echo ==========================================
pause
exit /b 0