@echo off
setlocal
title Dead Space Extraction - uninstall

rem Removes what install.cmd built in this folder. Asks before touching your copy of the game (gamedata) and
rem your saves and settings (userdata). Only this folder is touched; nothing is stored in the registry.
rem With "delete the whole folder", a copy of this script in the temp folder removes the folder after this window closed.

set "ROOT=%~dp0"
if "%ROOT:~-1%"=="\" set "ROOT=%ROOT:~0,-1%"

if "%~1"=="--remove-folder" goto :remove_folder

echo.
echo  Dead Space Extraction - uninstall
echo  ---------------------------------
echo  Folder: %ROOT%
echo.
echo  Removed for sure: build, generated, generated_spu, play.cmd, install_state.txt
echo  Kept (the install log history in install_logs is kept as well).
echo.
set "ANS="
set /p "ANS=  Type YES and Enter to continue, or just Enter to cancel: "
if /i not "%ANS%"=="YES" goto :cancel

echo.
echo  Your choices (Enter = no):
set "DEL_GAME="
set /p "DEL_GAME=  Delete your copy of the game files in gamedata (about 3.5 GB)? [y/N] "
set "DEL_SAVES="
set /p "DEL_SAVES=  Delete your saves and settings in userdata? [y/N] "
set "DEL_ALL="
set /p "DEL_ALL=  Delete this whole folder when finished (the installer files too)? [y/N] "
rem only a folder that is this package: never one it was unpacked into together with other things
if not exist "%ROOT%\install.cmd" set "DEL_ALL="
if not exist "%ROOT%\VERSION.txt" set "DEL_ALL="
if not exist "%ROOT%\CMakeLists.txt" set "DEL_ALL="

set "LOGF=%ROOT%\install_logs\uninstall_%DATE:/=-%_%TIME::=-%.log"
set "LOGF=%LOGF: =0%"
if not exist "%ROOT%\install_logs" mkdir "%ROOT%\install_logs"
>> "%LOGF%" echo ==== Uninstall started %date% %time%

echo.
echo  Removing the built game ...
call :remove_dir "%ROOT%\build"
call :remove_dir "%ROOT%\generated"
call :remove_dir "%ROOT%\generated_spu"
call :remove_file "%ROOT%\play.cmd"
call :remove_file "%ROOT%\install_state.txt"
if /i "%DEL_GAME%"=="y" call :remove_dir "%ROOT%\gamedata\NPEB00347"
if /i "%DEL_SAVES%"=="y" call :remove_dir "%ROOT%\userdata"
if /i "%DEL_SAVES%"=="y" call :remove_file "%ROOT%\settings.ini"

if /i "%DEL_ALL%"=="y" goto :self_remove
echo.
echo  Uninstalled. The installer files stay in this folder; install.cmd installs again.
>> "%LOGF%" echo ==== Uninstall finished (folder kept) %date% %time%
echo.
pause
endlocal
exit /b 0

:self_remove
echo.
echo  The folder is removed when this window closes.
set "TMPCOPY=%TEMP%\dse_uninstall_%RANDOM%%RANDOM%.cmd"
copy /y "%~f0" "%TMPCOPY%" >nul
start "" /min cmd /c ""%TMPCOPY%" --remove-folder "%ROOT%""
endlocal
exit /b 0

:remove_folder
rem (runs from the temp copy: wait for the uninstall window to close, then remove the folder)
set "ROOT=%~2"
ping -n 4 127.0.0.1 >nul
rd /s /q "%ROOT%"
del /q "%~f0" >nul 2>&1
exit /b 0

:cancel
echo.
echo  Cancelled. Nothing was removed.
echo.
pause
endlocal
exit /b 0

:remove_dir
if not exist "%~1" exit /b 0
echo    %~nx1
>> "%LOGF%" echo removed folder %~1
rd /s /q "%~1"
exit /b 0

:remove_file
if not exist "%~1" exit /b 0
echo    %~nx1
>> "%LOGF%" echo removed file %~1
del /q "%~1"
exit /b 0
