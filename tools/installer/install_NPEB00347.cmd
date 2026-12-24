@echo off
setlocal
title Dead Space Extraction - installer

rem Dead Space Extraction (NPEB00347): installer wizard. Builds the game on this PC from YOUR OWN copy of the disc.
rem Portable: everything it creates lives in this folder (gamedata, build, generated, generated_spu, userdata,
rem play.cmd, install_logs, install_state.txt). No registry, no shortcuts, no paths outside this folder are stored.
rem Log: install_logs\install_<time>.log (every step, every tool's output). Resume: install_state.txt keeps the
rem steps that finished; a step is skipped only when its marker is set AND its files are there.
rem Read INSTALL.txt first. Nothing is downloaded or uploaded. This file is copied into the package as install.cmd.

set "ROOT=%~dp0"
if "%ROOT:~-1%"=="\" set "ROOT=%ROOT:~0,-1%"
set "ROOTFWD=%ROOT:\=/%"
set "TITLE_ID=NPEB00347"
set "EBOOT_SHA1=bff381d753083b5093bbef43e4a533c4aa21d58b"
set "JOBS=3"
set "TOTAL=6"
set "LOGDIR=%ROOT%\install_logs"
set "STATE=%ROOT%\install_state.txt"
set "GAME=%ROOT%\gamedata\%TITLE_ID%"
set "ELF=%GAME%\PS3_GAME\USRDIR\EBOOT.elf"
set "MSG="
set "CURSTEP=0"
if not exist "%LOGDIR%" mkdir "%LOGDIR%"
for /f %%t in ('powershell -NoProfile -Command "Get-Date -Format yyyyMMdd_HHmmss"') do set "STAMP=%%t"
set "LOG=%LOGDIR%\install_%STAMP%.log"
>> "%LOG%" echo ==== Installer started %date% %time%
>> "%LOG%" echo Folder: %ROOT%

rem finished steps: lines DONE_n=1 in the state file
set "DONE_1="
set "DONE_2="
set "DONE_3="
set "DONE_4="
set "DONE_5="
set "DONE_6="
if exist "%STATE%" for /f "usebackq tokens=1,2 delims==" %%a in ("%STATE%") do set "%%a=%%b"
rem a marker counts only while its files are there (the folder may have been changed by hand or moved)
if "%DONE_2%"=="1" if not exist "%ELF%" set "DONE_2="
if "%DONE_3%"=="1" if not exist "%ROOT%\build\rfom-spurecomp.exe" set "DONE_3="
if "%DONE_4%"=="1" if not exist "%ROOT%\generated\ppu_table.cpp" set "DONE_4="
if "%DONE_4%"=="1" if not exist "%ROOT%\generated_spu\spu_table.cpp" set "DONE_4="
if "%DONE_5%"=="1" if not exist "%ROOT%\build\rfom.exe" set "DONE_5="
if "%DONE_6%"=="1" if not exist "%ROOT%\play.cmd" set "DONE_6="

set "INSTALLED=0"
if exist "%ROOT%\build\rfom.exe" if exist "%ROOT%\play.cmd" if "%DONE_6%"=="1" set "INSTALLED=1"

cls
echo.
echo  Dead Space Extraction (%TITLE_ID%) - installer
echo  ---------------------------------------------
echo  Folder: %ROOT%
echo  Log:    %LOG%
echo.
if "%INSTALLED%"=="1" goto :menu_installed
goto :menu_new

rem ---------------------------------------------------------------------------------------------
:menu_installed
echo  The game is installed in this folder.
echo.
echo    1  Play
echo    2  Check and repair (runs the steps that are not finished)
echo    3  Uninstall
echo    4  Quit
echo.
set "CH="
set /p "CH=  Choose 1-4 and Enter: "
if "%CH%"=="1" goto :play
if "%CH%"=="2" goto :run_steps
if "%CH%"=="3" call "%ROOT%\uninstall.cmd" & goto :quit
if "%CH%"=="4" goto :quit
goto :menu_installed

:play
call :say "Starting play.cmd"
start "" "%ROOT%\play.cmd"
goto :quit

:menu_new
set "NEXT=6"
if not "%DONE_5%"=="1" set "NEXT=5"
if not "%DONE_4%"=="1" set "NEXT=4"
if not "%DONE_3%"=="1" set "NEXT=3"
if not "%DONE_2%"=="1" set "NEXT=2"
set "DONELIST="
if "%DONE_2%"=="1" set "DONELIST=%DONELIST% 2"
if "%DONE_3%"=="1" set "DONELIST=%DONELIST% 3"
if "%DONE_4%"=="1" set "DONELIST=%DONELIST% 4"
if "%DONE_5%"=="1" set "DONELIST=%DONELIST% 5"
if "%DONE_6%"=="1" set "DONELIST=%DONELIST% 6"
if defined DONELIST goto :menu_resume
echo  This is a new install. About one hour, mostly step 5.
echo  Steps: 1 checks this PC, 2 your game files, 3 build tools, 4 translate the
echo  game, 5 build the game, 6 write play.cmd.
echo.
echo    1  Install
echo    2  Quit
echo.
set "CH="
set /p "CH=  Choose 1-2 and Enter: "
if "%CH%"=="1" goto :run_steps
if "%CH%"=="2" goto :quit
goto :menu_new

:menu_resume
echo  An install was started before. Finished steps:%DONELIST%.
echo  Next step: %NEXT%.
echo.
echo    1  Resume from step %NEXT%
echo    2  Start over (your game copy in gamedata is kept)
echo    3  Quit
echo.
set "CH="
set /p "CH=  Choose 1-3 and Enter: "
if "%CH%"=="1" goto :run_steps
if "%CH%"=="2" goto :reset_state
if "%CH%"=="3" goto :quit
goto :menu_resume

:reset_state
set "DONE_1="
set "DONE_2="
set "DONE_3="
set "DONE_4="
set "DONE_5="
set "DONE_6="
call :save_state
call :say "Starting over: the finished-steps record was cleared."
goto :run_steps

rem ---------------------------------------------------------------------------------------------
:run_steps
call :say ""
call :say "Log: %LOG%"

:step1
set "CURSTEP=1"
call :say ""
call :say "[1/%TOTAL%] Checking this PC"
if /i not "%PROCESSOR_ARCHITECTURE%"=="AMD64" set "MSG=This needs 64-bit Windows 10 or 11." & goto :fail
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" set "MSG=Visual Studio is not installed. See INSTALL.txt, section 1." & goto :fail
set "VSDIR="
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR set "MSG=Visual Studio has no C++ tools. See INSTALL.txt, section 1." & goto :fail
if not exist "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" set "MSG=Visual Studio at %VSDIR% is incomplete. See INSTALL.txt, section 1." & goto :fail
if not exist "%VSDIR%\VC\Tools\Llvm\x64\bin\clang-cl.exe" set "MSG=The component C++ Clang tools for Windows is missing. See INSTALL.txt, section 1." & goto :fail
call :say "      Visual Studio: %VSDIR%"
call :setup_env >> "%LOG%" 2>&1
if errorlevel 1 set "MSG=CMake or Ninja was not found. See INSTALL.txt, section 1 (C++ CMake tools for Windows)." & goto :fail
set "FREE="
for /f "tokens=3" %%a in ('dir /-c "%ROOT%" ^| findstr /c:"bytes free"') do set "FREE=%%a"
if defined FREE set "FREE=%FREE:,=%"
if defined FREE if "%FREE:~10,1%"=="" set "MSG=Less than 10 GB free on this drive. The install needs about 20 GB." & goto :fail
if defined FREE call :say "      Free space on this drive: about %FREE:~0,-9% GB"
call :say "      OK"

:step2
set "CURSTEP=2"
call :say ""
call :say "[2/%TOTAL%] Your game files"
if "%DONE_2%"=="1" if exist "%ELF%" goto :step2_kept
call :say "      Enter the folder that contains PS3_GAME: your own disc, decrypted and extracted."
call :say "      Example: D:\dumps\NPEB00347   (this install only reads that folder)"
:step2_ask
set "SRC="
set /p "SRC=  Folder (or drag it into this window), then Enter: "
set "SRC=%SRC:"=%"
if not defined SRC goto :step2_ask
if not exist "%SRC%\PS3_GAME\PARAM.SFO" call :say "      No PS3_GAME folder with PARAM.SFO in that folder. Try again." & goto :step2_ask
findstr /c:"%TITLE_ID%" "%SRC%\PS3_GAME\PARAM.SFO" >nul 2>&1
if errorlevel 1 call :say "      That disc is not %TITLE_ID% (Dead Space Extraction). Try again." & goto :step2_ask
call :say "      Disc found: %TITLE_ID%"
:elf_check
if exist "%SRC%\PS3_GAME\USRDIR\EBOOT.elf" goto :elf_found
call :say ""
call :say "      The decrypted program is missing: PS3_GAME\USRDIR\EBOOT.elf"
call :say "      Make it once with RPCS3 (INSTALL.txt, section 2), then press Enter here."
set "ANS="
set /p "ANS=  Done? Enter to check again, or Q and Enter to quit: "
if /i "%ANS%"=="Q" goto :quit
goto :elf_check
:elf_found
call :say "      Checking EBOOT.elf (SHA-1) ..."
set "HASH="
for /f "skip=1 delims=" %%h in ('certutil -hashfile "%SRC%\PS3_GAME\USRDIR\EBOOT.elf" SHA1') do if not defined HASH set "HASH=%%h"
set "HASH=%HASH: =%"
if /i not "%HASH%"=="%EBOOT_SHA1%" set "MSG=EBOOT.elf is not the expected program (SHA-1 %HASH%). Decrypt EBOOT.BIN again from your disc with RPCS3 (INSTALL.txt, section 2)." & goto :fail
call :say "      EBOOT.elf is the expected program."
if /i "%SRC%\PS3_GAME"=="%GAME%\PS3_GAME" goto :copied
call :say "      Copying the game into this folder (gamedata\%TITLE_ID%, about 3.5 GB, a few minutes) ..."
robocopy "%SRC%\PS3_GAME" "%GAME%\PS3_GAME" /E /R:2 /W:2 /NP /NJH /NJS >> "%LOG%" 2>&1
if errorlevel 8 set "MSG=Copying the game failed (see the log). Check the free disk space." & goto :fail
:copied
if not exist "%ELF%" set "MSG=The copy is incomplete: EBOOT.elf is missing in gamedata. Run the installer again." & goto :fail
call :mark 2
call :say "      Game files are in this folder (gamedata\%TITLE_ID%). Your own folder is not needed any more."
call :say "      OK"
goto :step3
:step2_kept
call :say "      Done before: the game files are in gamedata\%TITLE_ID%."
call :say "      OK"

:step3
set "CURSTEP=3"
call :say ""
call :say "[3/%TOTAL%] Build tools (a few minutes the first time)"
cd /d "%ROOT%"
set "CACHE_OK=0"
if exist "build\CMakeCache.txt" findstr /c:"CMAKE_HOME_DIRECTORY:INTERNAL=%ROOTFWD%" "build\CMakeCache.txt" >nul 2>&1 && set "CACHE_OK=1"
if exist "build\CMakeCache.txt" if "%CACHE_OK%"=="0" call :say "      The build folder was made in another location (this folder was moved). Rebuilding it." & rd /s /q "build" & call :clear_mark 3 & call :clear_mark 5
if "%DONE_3%"=="1" if exist "build\rfom-spurecomp.exe" if exist "build\rfom-recomp.exe" call :say "      Done before: the tools are built." & call :say "      OK" & goto :step4
call :say "      Configuring ..."
cmake -S . -B build -G Ninja -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DCMAKE_BUILD_TYPE=Release >> "%LOG%" 2>&1
if errorlevel 1 set "MSG=CMake setup failed (see the log)." & goto :fail
call :say "      Compiling the tools ..."
cmake --build build -j %JOBS% --target rfom-recomp rfom-spurecomp >> "%LOG%" 2>&1
if errorlevel 1 set "MSG=Building the tools failed (see the log)." & goto :fail
call :mark 3
call :say "      OK"

:step4
set "CURSTEP=4"
call :say ""
call :say "[4/%TOTAL%] Translating the game to C++ (5-15 minutes the first time)"
if "%DONE_4%"=="1" if exist "%ROOT%\generated\ppu_table.cpp" if exist "%ROOT%\generated_spu\spu_table.cpp" call :say "      Done before: the translation is in place." & call :say "      OK" & goto :step5
call :say "      The game program ..."
build\rfom-recomp.exe --elf "%ELF%" --out generated --config tools\recomp\hooks_%TITLE_ID%.txt >> "%LOG%" 2>&1
if errorlevel 1 set "MSG=Translating the game program failed (see the log)." & goto :fail
call :say "      The SPU programs ..."
build\rfom-spurecomp.exe --elf "%ELF%" --images tools\spurecomp\images_%TITLE_ID%.txt --out generated_spu >> "%LOG%" 2>&1
if errorlevel 1 set "MSG=Translating the SPU programs failed (see the log)." & goto :fail
call :mark 4
call :say "      OK"

:step5
set "CURSTEP=5"
call :say ""
call :say "[5/%TOTAL%] Building the game (the longest step; the compiler writes to the log)"
if "%DONE_5%"=="1" if exist "%ROOT%\build\rfom.exe" call :say "      Done before: the game is built." & call :say "      OK" & goto :step6
cmake -S . -B build -G Ninja -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DCMAKE_BUILD_TYPE=Release "-DRFOM_GENERATED_DIR=%ROOT%\generated" "-DRFOM_SPU_GENERATED_DIR=%ROOT%\generated_spu" >> "%LOG%" 2>&1
if errorlevel 1 set "MSG=CMake setup for the game failed (see the log)." & goto :fail
cmake --build build -j %JOBS% --target rfom >> "%LOG%" 2>&1
if errorlevel 1 set "MSG=Building the game failed (see the log). If the compiler ran out of memory, set JOBS to 1 at the top of install.cmd and run it again." & goto :fail
if not exist "build\rfom.exe" set "MSG=The game was not built (build\rfom.exe is missing; see the log)." & goto :fail
call :mark 5
call :say "      Built: build\rfom.exe"
call :say "      OK"

:step6
set "CURSTEP=6"
call :say ""
call :say "[6/%TOTAL%] Writing play.cmd"
echo @echo off> "%ROOT%\play.cmd"
echo rem Starts Dead Space Extraction (written by install.cmd). Paths are relative to this folder.>> "%ROOT%\play.cmd"
echo cd /d "%%~dp0">> "%ROOT%\play.cmd"
echo start "" "build\rfom.exe" --elf "gamedata\%TITLE_ID%\PS3_GAME\USRDIR\EBOOT.elf" --game "gamedata\%TITLE_ID%">> "%ROOT%\play.cmd"
call :mark 6
call :say "      OK"

call :say ""
call :say " Installed. Start the game with play.cmd in this folder."
call :say " Saves and settings are kept in the userdata folder. To remove the game later: uninstall.cmd."
call :say " Log of this run: %LOG%"
echo.
pause
endlocal
exit /b 0

rem ---------------------------------------------------------------------------------------------
:say
if "%~1"=="" goto :say_blank
echo %~1
>> "%LOG%" echo %~1
exit /b 0
:say_blank
echo.
>> "%LOG%" echo.
exit /b 0

:mark
set "DONE_%~1=1"
call :save_state
exit /b 0

:clear_mark
set "DONE_%~1="
call :save_state
exit /b 0

:save_state
> "%STATE%" echo DONE_1=%DONE_1%
>> "%STATE%" echo DONE_2=%DONE_2%
>> "%STATE%" echo DONE_3=%DONE_3%
>> "%STATE%" echo DONE_4=%DONE_4%
>> "%STATE%" echo DONE_5=%DONE_5%
>> "%STATE%" echo DONE_6=%DONE_6%
exit /b 0

:setup_env
rem the VS x64 build environment (vcvars64), with CMake and Ninja on PATH; exit code 1 if they are missing
set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
where cmake >nul 2>&1
if errorlevel 1 call :add_tool cmake.exe
where ninja >nul 2>&1
if errorlevel 1 call :add_tool ninja.exe
where cmake >nul 2>&1
if errorlevel 1 exit /b 1
where ninja >nul 2>&1
if errorlevel 1 exit /b 1
exit /b 0

:add_tool
for /f "delims=" %%t in ('where /r "%VSDIR%\Common7\IDE\CommonExtensions\Microsoft\CMake" %1 2^>nul') do set "PATH=%%~dpt;%PATH%" & goto :eof
goto :eof

:quit
echo.
echo  Stopped. Run install.cmd again any time.
>> "%LOG%" echo ==== Installer stopped by the user %date% %time%
echo.
pause
endlocal
exit /b 0

:fail
echo.
echo  STOPPED at step %CURSTEP%: %MSG%
echo  Nothing is lost. The log is %LOG%
echo  Fix the problem and run install.cmd again: it resumes at step %CURSTEP%.
>> "%LOG%" echo ==== STOPPED at step %CURSTEP%: %MSG%
echo.
pause
endlocal
exit /b 1
