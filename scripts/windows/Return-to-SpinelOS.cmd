@echo off
setlocal
chcp 65001 >nul
title 返回 SpinelOS
echo 请先保存工作。此操作将重启电脑，按固件默认顺序启动。
echo 如果默认系统不是 SpinelOS，或 Windows 正在更新，请先取消。
"%SystemRoot%\System32\choice.exe" /C YN /M "现在重启并返回 SpinelOS 吗？"
if not "%errorlevel%"=="1" exit /b 0
"%SystemRoot%\System32\shutdown.exe" /r /t 0
if errorlevel 1 pause
