@echo off
rem The start window: play, settings, controls. Extra arguments go to build\rfom.exe.
cd /d "%~dp0"
if not exist build\rfom.exe (
  echo build\rfom.exe is not there yet: run setup.cmd or build_game.cmd first.
  pause
  exit /b 1
)
start "" build\rfom.exe --elf gamedata\NPEB00347\PS3_GAME\USRDIR\EBOOT.elf --game gamedata\NPEB00347 --launcher %*
