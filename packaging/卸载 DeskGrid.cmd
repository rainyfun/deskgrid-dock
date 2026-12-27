@echo off
chcp 65001 >nul
title 卸载 DeskGrid
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Uninstall-DeskGrid.ps1"
echo.
pause
