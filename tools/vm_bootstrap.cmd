@echo off
chcp 65001 >nul
title VM bootstrap (SSH pipeline)
"C:\Program Files\Git\bin\bash.exe" -l "%~dp0vm_bootstrap.sh" %*
echo.
echo ==== finished - you can close this window ====
pause >nul
