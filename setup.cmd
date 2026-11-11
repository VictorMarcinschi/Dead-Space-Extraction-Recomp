@echo off
rem Setup for Heavenly Sword: your disc (ISO / extracted folder / drive) + your disc key + the
rem RPCS3-decrypted EBOOT.elf -> a playable game, built on this PC (INSTALL.txt, docs/PACKAGING.md).
rem Arguments go to tools\installer\setup.ps1, e.g.  setup.cmd -Iso D:\rips\BCES00078.iso -Key D:\rips\BCES00078.dkey
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0tools\installer\setup.ps1" %*
set RC=%ERRORLEVEL%
rem (started by double-click: keep the window open so the last message can be read)
if "%~1"=="" pause
exit /b %RC%
