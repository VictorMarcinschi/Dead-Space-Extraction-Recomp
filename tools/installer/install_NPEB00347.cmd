@echo off
setlocal
title Dead Space Extraction - install

rem Dead Space Extraction (NPEB00347): builds the game on this PC from YOUR OWN copy of the disc.
rem Read INSTALL.txt first. Nothing is downloaded or uploaded. The output of each tool goes to install_logs.
rem This file is copied into the package as install.cmd.

set "ROOT=%~dp0"
if "%ROOT:~-1%"=="\" set "ROOT=%ROOT:~0,-1%"
set "TITLE_ID=NPEB00347"
set "EBOOT_SHA1=bff381d753083b5093bbef43e4a533c4aa21d58b"
set "JOBS=3"
set "TOTAL=6"
set "LOGS=%ROOT%\install_logs"
set "GAME=%ROOT%\gamedata\%TITLE_ID%"
set "ELF=%GAME%\PS3_GAME\USRDIR\EBOOT.elf"
set "MSG="
if not exist "%LOGS%" mkdir "%LOGS%"

cls
echo.
echo  Dead Space Extraction (%TITLE_ID%) - install
echo  --------------------------------------------
echo  This builds the game on this PC from your own copy of the disc.
echo  It takes about one hour; step 5, the build, is the longest part.
echo  The output of each tool is kept in: %LOGS%
echo.
set "ANS="
set /p "ANS=  Press Enter to start, or type Q and Enter to quit: "
if /i "%ANS%"=="Q" goto :quit
echo  Starting.

rem ---------------------------------------------------------------------------------------------
:step1
echo.
echo [1/%TOTAL%] Checking this PC
if /i not "%PROCESSOR_ARCHITECTURE%"=="AMD64" set "MSG=This needs 64-bit Windows 10 or 11." & goto :fail
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" set "MSG=Visual Studio is not installed. See INSTALL.txt, section 1." & goto :fail
set "VSDIR="
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR set "MSG=Visual Studio has no C++ tools. See INSTALL.txt, section 1." & goto :fail
if not exist "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" set "MSG=Visual Studio at %VSDIR% is incomplete. See INSTALL.txt, section 1." & goto :fail
if not exist "%VSDIR%\VC\Tools\Llvm\x64\bin\clang-cl.exe" set "MSG=The component C++ Clang tools for Windows is missing. See INSTALL.txt, section 1." & goto :fail
echo       Visual Studio: %VSDIR%
set "FREE="
for /f "tokens=3" %%a in ('dir /-c "%ROOT%" ^| findstr /c:"bytes free"') do set "FREE=%%a"
if defined FREE set "FREE=%FREE:,=%"
if defined FREE if "%FREE:~10,1%"=="" set "MSG=Less than 10 GB free on this drive. The install needs about 20 GB." & goto :fail
if defined FREE echo       Free space on this drive: about %FREE:~0,-9% GB
echo       OK.

rem ---------------------------------------------------------------------------------------------
:step2
echo.
echo [2/%TOTAL%] Your game files
echo       Enter the folder that contains PS3_GAME: your own disc, decrypted and extracted.
echo       Example: D:\dumps\NPEB00347
echo       This install only reads that folder.
echo.
set "SRC="
set /p "SRC=  Folder (or drag it into this window), then Enter: "
set "SRC=%SRC:"=%"
if not defined SRC goto :step2
if not exist "%SRC%\PS3_GAME\PARAM.SFO" echo       No PS3_GAME folder with PARAM.SFO in that folder. Try again. & goto :step2
findstr /c:"%TITLE_ID%" "%SRC%\PS3_GAME\PARAM.SFO" >nul 2>&1
if errorlevel 1 echo       That disc is not %TITLE_ID% (Dead Space Extraction). Try again. & goto :step2
echo       Disc found: %TITLE_ID%

:elf
if exist "%SRC%\PS3_GAME\USRDIR\EBOOT.elf" goto :elf_found
echo.
echo       The decrypted program is missing: PS3_GAME\USRDIR\EBOOT.elf
echo       Make it once with RPCS3 (INSTALL.txt, section 2):
echo         1. start RPCS3 with the PS3 system software installed in it
echo         2. Utilities, then Decrypt PS3 Binaries, and pick PS3_GAME\USRDIR\EBOOT.BIN
echo         3. RPCS3 writes EBOOT.elf in the same folder
echo.
set "ANS="
set /p "ANS=  Done? Press Enter to check again, or type Q and Enter to quit: "
if /i "%ANS%"=="Q" goto :quit
goto :elf

:elf_found
echo       Checking EBOOT.elf (SHA-1) ...
set "HASH="
for /f "skip=1 delims=" %%h in ('certutil -hashfile "%SRC%\PS3_GAME\USRDIR\EBOOT.elf" SHA1') do if not defined HASH set "HASH=%%h"
set "HASH=%HASH: =%"
if /i not "%HASH%"=="%EBOOT_SHA1%" set "MSG=EBOOT.elf is not the expected program (SHA-1 %HASH%). Decrypt EBOOT.BIN again from your disc with RPCS3 (INSTALL.txt, section 2)." & goto :fail
echo       EBOOT.elf is the expected program.
if /i "%SRC%\PS3_GAME"=="%GAME%\PS3_GAME" goto :copied
echo       Copying the game into gamedata\%TITLE_ID% (about 3.5 GB, a few minutes) ...
robocopy "%SRC%\PS3_GAME" "%GAME%\PS3_GAME" /E /R:2 /W:2 /NP /NJH /NJS > "%LOGS%\copy.log" 2>&1
if errorlevel 8 set "MSG=Copying the game failed (see %LOGS%\copy.log). Check the free disk space." & goto :fail
:copied
echo       Game files ready in gamedata\%TITLE_ID%.
echo       OK.

rem ---------------------------------------------------------------------------------------------
:step3
echo.
echo [3/%TOTAL%] Build tools (a few minutes)
set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH%"
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d "%ROOT%"
where cmake >nul 2>&1
if errorlevel 1 call :add_tool cmake.exe
where ninja >nul 2>&1
if errorlevel 1 call :add_tool ninja.exe
where cmake >nul 2>&1
if errorlevel 1 set "MSG=CMake was not found. See INSTALL.txt, section 1 (C++ CMake tools for Windows)." & goto :fail
where ninja >nul 2>&1
if errorlevel 1 set "MSG=Ninja was not found. See INSTALL.txt, section 1 (C++ CMake tools for Windows)." & goto :fail
echo       Configuring ...
cmake -S . -B build -G Ninja -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DCMAKE_BUILD_TYPE=Release > "%LOGS%\configure.log" 2>&1
if errorlevel 1 set "MSG=CMake setup failed (see %LOGS%\configure.log)." & goto :fail
echo       Compiling the tools ...
cmake --build build -j %JOBS% --target rfom-recomp rfom-spurecomp > "%LOGS%\tools.log" 2>&1
if errorlevel 1 set "MSG=Building the tools failed (see %LOGS%\tools.log)." & goto :fail
echo       OK.

rem ---------------------------------------------------------------------------------------------
:step4
echo.
echo [4/%TOTAL%] Translating the game to C++ (5-15 minutes)
echo       The game program ...
build\rfom-recomp.exe --elf "%ELF%" --out generated --config tools\recomp\hooks_%TITLE_ID%.txt > "%LOGS%\recomp.log" 2>&1
if errorlevel 1 set "MSG=Translating the game program failed (see %LOGS%\recomp.log)." & goto :fail
echo       The SPU programs ...
build\rfom-spurecomp.exe --elf "%ELF%" --images tools\spurecomp\images_%TITLE_ID%.txt --out generated_spu > "%LOGS%\spurecomp.log" 2>&1
if errorlevel 1 set "MSG=Translating the SPU programs failed (see %LOGS%\spurecomp.log)." & goto :fail
echo       OK.

rem ---------------------------------------------------------------------------------------------
:step5
echo.
echo [5/%TOTAL%] Building the game (20-60 minutes, the longest step)
echo       The compiler works quietly. Its progress is written to %LOGS%\build.log
cmake -S . -B build -G Ninja -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DCMAKE_BUILD_TYPE=Release "-DRFOM_GENERATED_DIR=%ROOT%\generated" "-DRFOM_SPU_GENERATED_DIR=%ROOT%\generated_spu" > "%LOGS%\configure2.log" 2>&1
if errorlevel 1 set "MSG=CMake setup for the game failed (see %LOGS%\configure2.log)." & goto :fail
cmake --build build -j %JOBS% --target rfom > "%LOGS%\build.log" 2>&1
if errorlevel 1 set "MSG=Building the game failed (see %LOGS%\build.log). If the compiler ran out of memory, set JOBS to 1 at the top of install.cmd and run it again." & goto :fail
if not exist "build\rfom.exe" set "MSG=The game was not built (build\rfom.exe is missing; see %LOGS%\build.log)." & goto :fail
echo       Built: build\rfom.exe
echo       OK.

rem ---------------------------------------------------------------------------------------------
:step6
echo.
echo [6/%TOTAL%] Writing play.cmd
echo @echo off> "%ROOT%\play.cmd"
echo rem Starts Dead Space Extraction (written by install.cmd).>> "%ROOT%\play.cmd"
echo cd /d "%%~dp0">> "%ROOT%\play.cmd"
echo start "" "build\rfom.exe" --elf "gamedata\%TITLE_ID%\PS3_GAME\USRDIR\EBOOT.elf" --game "gamedata\%TITLE_ID%">> "%ROOT%\play.cmd"
echo       OK.

echo.
echo  Installed. Start the game with play.cmd in this folder.
echo  Saves and settings are kept in the userdata folder.
echo.
pause
endlocal
exit /b 0

rem ---------------------------------------------------------------------------------------------
:add_tool
for /f "delims=" %%t in ('where /r "%VSDIR%\Common7\IDE\CommonExtensions\Microsoft\CMake" %1 2^>nul') do set "PATH=%%~dpt;%PATH%" & goto :eof
goto :eof

:quit
echo.
echo  Stopped. Run install.cmd again to continue.
echo.
pause
endlocal
exit /b 0

:fail
echo.
echo  STOPPED: %MSG%
echo  Nothing is lost. Fix the problem above and run install.cmd again.
echo.
pause
endlocal
exit /b 1
