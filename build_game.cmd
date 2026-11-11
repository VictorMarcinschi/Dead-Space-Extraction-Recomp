@echo off
rem Build the game executable from the user's recompiled code in generated\ (run build_tools.cmd and
rem rfom-recomp first, and rfom-spurecomp --elf EBOOT.elf --images tools\spurecomp\images_NPEB00347.txt --out generated_spu).
rem Sets up the VS x64 environment itself.
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d "%~dp0"
cmake -S . -B build -G Ninja -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DCMAKE_BUILD_TYPE=Release "-DRFOM_GENERATED_DIR=%~dp0generated" "-DRFOM_SPU_GENERATED_DIR=%~dp0generated_spu" || exit /b 1
cmake --build build --target rfom
