@echo off
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0Start-KMemCE.ps1" %*
exit /b %ERRORLEVEL%
