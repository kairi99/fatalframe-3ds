@echo off
rem Windows installer: double-click, or  install.bat C:\path\game.iso  (options: --yes --no-movies). Uses WSL, see install.ps1.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0install.ps1" %*
pause
