@echo off
chcp 65001 >nul
title 安装 DeskGrid v1.0.0
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Install-DeskGrid.ps1"
echo.
pause
