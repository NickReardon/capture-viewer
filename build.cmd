@echo off
rem Double-click wrapper for build.ps1. Arguments are passed through, for example: build.cmd -Run
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0build.ps1" %*
set build_exit_code=%errorlevel%
if not %build_exit_code%==0 pause
exit /b %build_exit_code%
