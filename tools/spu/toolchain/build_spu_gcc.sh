#!/usr/bin/env bash
# Builds a freestanding spu-elf cross toolchain (binutils 2.37 + GCC 9.5, C only, libgcc)
# from official GNU sources into C:\spu-toolchain. GCC 9 is the last series with the SPU target.
set -euo pipefail
export PATH=/ucrt64/bin:/usr/bin:$PATH
PREFIX=/c/spu-toolchain
WORK=/c/spu-build
log() { echo "[$(date +%H:%M:%S)] $*"; }

log "pacman: build dependencies"
pacman -S --noconfirm --needed base-devel texinfo bison flex \
  mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-make \
  mingw-w64-ucrt-x86_64-gmp mingw-w64-ucrt-x86_64-mpfr mingw-w64-ucrt-x86_64-mpc mingw-w64-ucrt-x86_64-isl

mkdir -p "$WORK" && cd "$WORK"
[ -f binutils-2.37.tar.xz ] || curl -fsSLO https://ftp.gnu.org/gnu/binutils/binutils-2.37.tar.xz
[ -f gcc-9.5.0.tar.xz ] || curl -fsSLO https://ftp.gnu.org/gnu/gcc/gcc-9.5.0/gcc-9.5.0.tar.xz
[ -d binutils-2.37 ] || tar xf binutils-2.37.tar.xz
[ -d gcc-9.5.0 ] || tar xf gcc-9.5.0.tar.xz

# Old sources vs. a modern host compiler: pin the language modes and silence new errors.
BASE_CFLAGS="-O2 -std=gnu11 -Wno-error -Wno-implicit-function-declaration -Wno-incompatible-pointer-types -Wno-int-conversion"

if [ ! -x "$PREFIX/bin/spu-elf-as" ]; then
  log "binutils: configure + build"
  # binutils 2.37 libiberty uses 'uint', which MinGW does not define.
  export CFLAGS="$BASE_CFLAGS -Duint=unsigned" CXXFLAGS="-O2 -std=gnu++14 -Wno-error"
  rm -rf build-binutils; mkdir -p build-binutils && cd build-binutils
  ../binutils-2.37/configure --target=spu-elf --prefix="$PREFIX" --disable-nls --disable-werror --disable-gdb >/dev/null
  make -j8 >/dev/null
  make install >/dev/null
  cd ..
fi
export PATH="$PREFIX/bin:$PATH"

log "gcc: configure + build (all-gcc, libgcc)"
# GCC 9 #defines abort(); pre-include the C++ headers that would otherwise re-declare it later.
PREINC="-include cstdlib -include cstring -include new -include memory -include algorithm -include utility -include string -include vector -include map -include set -include list"
export CFLAGS="$BASE_CFLAGS" CXXFLAGS="-O2 -std=gnu++14 -Wno-error -fpermissive $PREINC"
export CFLAGS_FOR_BUILD="$CFLAGS" CXXFLAGS_FOR_BUILD="$CXXFLAGS"
# Sources that include <windows.h> after system.h's abort() macro: suspend the macro around it.
for f in $(grep -lE '^#[[:space:]]*include[[:space:]]*<windows.h>' gcc-9.5.0/gcc/*.c gcc-9.5.0/gcc/config/i386/*.c 2>/dev/null); do
  grep -q 'rfom: abort macro' "$f" || sed -i -E 's|^(#[[:space:]]*include[[:space:]]*<windows.h>)|#undef abort /* rfom: abort macro */\n\1\n#define abort() fancy_abort (__FILE__, __LINE__, __FUNCTION__)|' "$f"
done
# The __ea software-cache libraries (cachemgr) do not assemble with this binutils; they are
# optional extras nothing here uses, so drop them from libgcc's SPU extra_parts.
if ! grep -q 'rfom: no softcache' gcc-9.5.0/libgcc/config.host; then
  perl -0pi -e 's/(spu-\*-elf\*\)\n\ttmake_file="\$tmake_file spu\/t-elf t-libgcc-pic t-fdpbit"\n\textra_parts=)"\$extra_parts \\\n(?:\t\t[^\n]*\n)*?\t\t[^\n]*"/$1"\$extra_parts" # rfom: no softcache/' gcc-9.5.0/libgcc/config.host
  rm -rf build-gcc/spu-elf/libgcc
fi
mkdir -p build-gcc && cd build-gcc
[ -f Makefile ] || ../gcc-9.5.0/configure --target=spu-elf --prefix="$PREFIX" --enable-languages=c --without-headers --with-newlib --enable-obsolete \
  --disable-nls --disable-shared --disable-threads --disable-libssp --disable-libquadmath --disable-libgomp \
  --disable-multilib --disable-win32-registry --with-gmp=/ucrt64 --with-mpfr=/ucrt64 --with-mpc=/ucrt64 >/dev/null
make -j8 all-gcc >/dev/null
make -j8 all-target-libgcc >/dev/null
make install-gcc install-target-libgcc >/dev/null
log "done: $("$PREFIX/bin/spu-elf-gcc" --version | head -1)"
