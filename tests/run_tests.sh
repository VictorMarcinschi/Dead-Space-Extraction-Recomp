#!/usr/bin/env bash
# Developer test: compile C test programs for PPC64 (Cell), recompile them with
# rfom-recomp, build + run natively, and diff against a native reference build.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/tests"
mkdir -p "$OUT"
cmake --build "$ROOT/build" --target rfom-recomp >/dev/null
PPC_FLAGS="--target=powerpc64-unknown-linux-gnu -mcpu=970 -maltivec -O2 -ffreestanding -fno-builtin -ffp-contract=off -fno-math-errno -fno-pic -Wno-deprecated-altivec-src-compat"
fail=0
for src in "$ROOT"/tests/ppc/*.c; do
  name="$(basename "$src" .c)"
  echo "== $name"
  clang $PPC_FLAGS -c "$src" -o "$OUT/$name.o"
  ld.lld -static -e _start -Ttext=0x10000 "$OUT/$name.o" -o "$OUT/$name.elf"
  clang -O2 -ffp-contract=off -fno-math-errno "$src" -lm -o "$OUT/$name.host"
  "$ROOT/build/rfom-recomp" --elf "$OUT/$name.elf" --out "$OUT/$name.gen" ${RECOMP_FLAGS:-}
  cmake -S "$ROOT" -B "$OUT/$name.build" -G Ninja -DCMAKE_BUILD_TYPE=${BUILD_TYPE:-Release} \
        -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_C_COMPILER=clang \
        -DRFOM_GENERATED_DIR="$OUT/$name.gen" -DRFOM_TARGET_NAME="$name" >/dev/null
  cmake --build "$OUT/$name.build" --target "$name" >/dev/null
  "$OUT/$name.host" > "$OUT/$name.expected"
  "$OUT/$name.build/$name" --quiet --elf "$OUT/$name.elf" > "$OUT/$name.actual" || true
  if diff -u "$OUT/$name.expected" "$OUT/$name.actual"; then echo "PASS $name"; else echo "FAIL $name"; fail=1; fi
done
echo "== discdec"
cmake --build "$ROOT/build" --target rfom-discdec >/dev/null
D="$OUT/discdec"; rm -rf "$D"; mkdir -p "$D"
python3 -I "$ROOT/tests/discdec/make_test_iso.py" "$D/t.iso" "$D/t.dkey" "$D/expected" >/dev/null
if "$ROOT/build/rfom-discdec" --iso "$D/t.iso" --dkey "$D/t.dkey" --extract "$D/out" >/dev/null && diff -r "$D/expected" "$D/out" \
   && ! "$ROOT/build/rfom-discdec" --iso "$D/t.iso" --dkey 00112233445566778899AABBCCDDEEFF --check >/dev/null; then
  echo "PASS discdec"; else echo "FAIL discdec"; fail=1; fi
exit $fail
