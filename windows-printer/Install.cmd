@echo off
setlocal
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0scripts\Install-Printer.ps1" %*
set "install_result=%ERRORLEVEL%"
if not "%install_result%"=="0" echo Installation failed. Read the error above. Run this file as administrator.
pause
exit /b %install_result%
