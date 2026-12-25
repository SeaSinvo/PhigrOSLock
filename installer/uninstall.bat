@echo off
setlocal EnableExtensions EnableDelayedExpansion
title PhigrOSLock 卸载程序
cd /d "%~dp0"

fltmc >nul 2>&1
if errorlevel 1 (
  echo 需要管理员权限，正在请求提升...
  powershell -NoProfile -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
  exit /b
)

set "BASE=%~dp0"
if "%BASE:~-1%"=="\" set "BASE=%BASE:~0,-1%"
set "TARGET="
for /f "tokens=2,*" %%a in ('reg query "HKLM\SOFTWARE\PhigrOSLock" /v InstallDir 2^>nul ^| findstr /i "InstallDir"') do set "TARGET=%%b"
if not defined TARGET set "TARGET=%BASE%"

echo ==========================================
echo   PhigrOSLock 自定义登录界面 - 卸载
echo   作者b站SeaSinvo
echo   安装位置: %TARGET%
echo ==========================================
echo [1/5] 正在关闭相关程序...
sc stop PhigrOSGuard >nul 2>&1
ping -n 2 127.0.0.1 >nul
taskkill /IM phigr_ui.exe /F >nul 2>&1
taskkill /IM phigr_cover.exe /F >nul 2>&1
taskkill /IM phigr_guard.exe /F >nul 2>&1
ping -n 2 127.0.0.1 >nul

echo [2/5] 正在移除开机启动保护...
sc stop PhigrOSGuard >nul 2>&1
sc delete PhigrOSGuard >nul 2>&1
schtasks /Delete /TN "PhigrOSGuard" /F >nul 2>&1

echo [3/5] 正在移除自定义登录界面...
set "CLSID={B7A3E1C2-9D4F-4E6A-A1B2-3C4D5E6F7081}"
reg delete "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Authentication\Credential Providers\%CLSID%" /f >nul 2>&1
reg delete "HKLM\SOFTWARE\Classes\CLSID\%CLSID%" /f >nul 2>&1
reg delete "HKLM\SOFTWARE\PhigrOSLock" /f >nul 2>&1

echo [4/5] 正在恢复 Windows 默认登录设置...
reg delete "HKLM\SOFTWARE\Policies\Microsoft\Windows\Personalization" /v NoLockScreen /f >nul 2>&1
reg add "HKLM\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon" /v Shell /t REG_SZ /d "explorer.exe" /f >nul 2>&1
reg delete "HKCU\Software\Microsoft\Windows NT\CurrentVersion\Winlogon" /v Shell /f >nul 2>&1

echo [5/6] 正在清理运行产生的日志与缓存...
if exist "C:\ProgramData\PhigrOSCP" rmdir /s /q "C:\ProgramData\PhigrOSCP"

echo [6/6] 正在检查卸载结果...
set "BAD=0"
reg query "HKLM\SOFTWARE\Classes\CLSID\%CLSID%" >nul 2>&1
if not errorlevel 1 set BAD=1
reg query "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Authentication\Credential Providers\%CLSID%" >nul 2>&1
if not errorlevel 1 set BAD=1
sc query PhigrOSGuard >nul 2>&1
if not errorlevel 1 set BAD=1
if "%BAD%"=="1" echo [警告] 部分登录设置未能完全移除，请手动检查注册表或服务状态
echo.
echo ==========================================
echo   卸载完成！系统已恢复为 Windows 原生登录界面。
echo   - 按 Win+L 或注销即可确认恢复原生界面
echo   - 本文件夹里的程序文件不会被删除，如需彻底清理请手动删除整个文件夹
echo ==========================================
pause
exit /b 0