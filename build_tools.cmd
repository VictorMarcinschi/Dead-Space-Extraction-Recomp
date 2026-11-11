@echo off
rem Configure (Ninja + clang-cl) and build the host tools. Run from any prompt; sets up the VS x64 environment itself.
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d "%~dp0"
cmake -S . -B build -G Ninja -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DCMAKE_BUILD_TYPE=Release || exit /b 1
cmake --build build --target rfom-recomp rfom-discdec rfom-spurecomp rfom-spu-run rfom-rsx-replay rfom-shader-test
